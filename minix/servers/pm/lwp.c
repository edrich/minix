/* Threads (PLAN.md Phase 13).
 *
 * A thread is a process table slot, in the kernel and in every server, that
 * shares the address space of its process (VM: VMF_LWP).  PM keeps it in
 * mproc with the LWP flag; mp_leader is the slot of the process (its first
 * thread), which owns the pid, credentials, parent, children, timers and
 * signal actions.  A thread's id (lwpid) is its endpoint; the first thread's
 * is the process's endpoint.
 *
 * Per thread (own slot): signal mask, thread-directed pending signals,
 * calls suspended in PM (sigsuspend, wait4, _lwp_wait, _lwp_park), TLS base
 * (mp_private), name.  The process's catch/ignore sets and sigreturn address
 * are copied into every thread slot when they change (lwp_sync_sigstate),
 * and mp_sigact of a thread points to the leader's actions, so PM's per-slot
 * signal code works on a thread slot as on a process.
 *
 * A thread that ends and is not detached stays a PM "zombie" slot (LWP_ZOMBIE;
 * the kernel, scheduler and VM slots are freed at once) until _lwp_wait()
 * reaps it.  The first thread may end with _lwp_exit() while others run
 * (LEADER_EXITED): its slot then only holds the process; the last thread to
 * end exits the process with status 0.
 *
 * VFS does not know threads yet (13.3): a thread may not make the calls PM
 * forwards to VFS (fork, exec, set*id, setsid, ...), see lwp_call().
 *
 * The entry points into this file are:
 *   do_lwp_*:		the PM_LWP_* calls
 *   lwp_call:		dispatch a call made by a thread
 *   lwp_destroy_all:	end all threads of a process (exit, exec)
 *   lwp_pick:		a thread to take a signal for its process
 *   lwp_sync_sigstate:	copy the process's signal actions to its threads
 *   lwp_check_group_pending: a thread takes the process's pending signals
 *   lwp_unpark_cancel:	a parked thread is interrupted
 */

#include "pm.h"
#include <minix/callnr.h>
#include <minix/com.h>
#include <minix/sched.h>
#include <minix/vm.h>
#include <sys/wait.h>
#include <sys/ucontext.h>
#include <sys/lwp.h>
#include <signal.h>
#include <string.h>
#include <time.h>
#include <assert.h>
#include "mproc.h"

#define UNPARK_ALL_MAX	1024	/* _lwp_unpark_all(NULL, ...) */

/* The calls PM suspends a slot in; a caught signal interrupts them. */
#define PM_SUSPENDED	(WAITING | SIGSUSPENDED | PARKED | LWP_WAITING)

static void park_timeout(int arg);

/*===========================================================================*
 *				lwp_leader_of				     *
 *===========================================================================*/
static int lwp_leader_of(struct mproc *rmp)
{
  return (rmp->mp_flags & LWP) ? rmp->mp_leader : (int) (rmp - mproc);
}

/*===========================================================================*
 *				lwp_next				     *
 *===========================================================================*/
static struct mproc *lwp_next(struct mproc *rmt, int leader)
{
/* The next thread slot of process 'leader' after 'rmt' (NULL: the first),
 * zombies included; NULL at the end.
 */
  rmt = (rmt == NULL) ? &mproc[0] : rmt + 1;
  for (; rmt < &mproc[NR_PROCS]; rmt++)
	if ((rmt->mp_flags & (IN_USE | LWP)) == (IN_USE | LWP) &&
	    rmt->mp_leader == leader)
		return rmt;
  return NULL;
}

/*===========================================================================*
 *				lwp_live				     *
 *===========================================================================*/
static int lwp_live(struct mproc *rmt)
{
/* Is this a running (not ended, not exiting) thread? */
  return (rmt->mp_flags & (IN_USE | EXITING | LWP_ZOMBIE | LEADER_EXITED)) ==
      IN_USE;
}

/*===========================================================================*
 *				lwp_nlive				     *
 *===========================================================================*/
static int lwp_nlive(int leader)
{
/* The number of running threads of the process, other than its first. */
  struct mproc *rmt;
  int n = 0;

  for (rmt = lwp_next(NULL, leader); rmt != NULL; rmt = lwp_next(rmt, leader))
	if (!(rmt->mp_flags & LWP_ZOMBIE))
		n++;
  return n;
}

/*===========================================================================*
 *				lwp_find				     *
 *===========================================================================*/
static struct mproc *lwp_find(int leader, lwpid_t lid, int zombies)
{
/* The thread 'lid' of process 'leader', the first thread included (unless it
 * has ended); ended threads only if 'zombies' is set.  NULL if none.
 */
  struct mproc *rmt;
  int slot;

  if (pm_isokendpt((endpoint_t) lid, &slot) != OK)
	return NULL;
  rmt = &mproc[slot];
  if (!(rmt->mp_flags & IN_USE) || rmt->mp_endpoint != (endpoint_t) lid)
	return NULL;
  if (slot == leader) {
	if (rmt->mp_flags & (LEADER_EXITED | EXITING))
		return NULL;
	return rmt;
  }
  if (!(rmt->mp_flags & LWP) || rmt->mp_leader != leader)
	return NULL;
  if ((rmt->mp_flags & LWP_ZOMBIE) && !zombies)
	return NULL;
  return rmt;
}

/*===========================================================================*
 *				lwp_teardown				     *
 *===========================================================================*/
static void lwp_teardown(struct mproc *rmt)
{
/* A thread ends: stop it, then take it out of the kernel, the scheduler and
 * VM (which leaves the shared address space alone).  The PM slot stays.
 */
  endpoint_t ep;
  int r;

  assert((rmt->mp_flags & (IN_USE | LWP | LWP_ZOMBIE)) == (IN_USE | LWP));
  ep = rmt->mp_endpoint;

  if (rmt->mp_flags & PARKED)
	cancel_timer(&rmt->mp_park_timer);
  if (!(rmt->mp_flags & PROC_STOPPED)) {
	if ((r = sys_stop(ep)) != OK)
		panic("lwp_teardown: sys_stop failed: %d", r);
  }
  if ((r = vm_willexit(ep)) != OK)
	panic("lwp_teardown: vm_willexit failed: %d", r);
  if (rmt->mp_scheduler != KERNEL && rmt->mp_scheduler != NONE &&
      (r = sched_stop(rmt->mp_scheduler, ep)) != OK)
	printf("PM: lwp_teardown: sched_stop of %d failed: %d\n", ep, r);
  if ((r = sys_clear(ep)) != OK)
	panic("lwp_teardown: sys_clear failed: %d", r);
  if ((r = vm_exit(ep)) != OK)
	panic("lwp_teardown: vm_exit failed: %d", r);

  rmt->mp_flags = IN_USE | LWP | LWP_ZOMBIE | (rmt->mp_flags & DETACHED_LWP);
  rmt->mp_scheduler = NONE;
}

/*===========================================================================*
 *				lwp_free				     *
 *===========================================================================*/
static void lwp_free(struct mproc *rmt)
{
/* Release the PM slot of an ended thread. */
  struct mproc *rml = &mproc[rmt->mp_leader];

  assert((rmt->mp_flags & (IN_USE | LWP | LWP_ZOMBIE)) ==
      (IN_USE | LWP | LWP_ZOMBIE));
  assert(rml->mp_nlwps > 0);
  rml->mp_nlwps--;

  rmt->mp_pid = 0;
  rmt->mp_flags = 0;
  rmt->mp_nlwps = 0;
  rmt->mp_sigact = mpsigact[rmt - mproc];
  procs_in_use--;
}

/*===========================================================================*
 *				lwp_destroy_all				     *
 *===========================================================================*/
void lwp_destroy_all(struct mproc *rml)
{
/* End every thread of the process 'rml' (exit, exec), ended ones included. */
  struct mproc *rmt;
  int leader = (int) (rml - mproc);

  assert(!(rml->mp_flags & LWP));
  for (rmt = lwp_next(NULL, leader); rmt != NULL; rmt = lwp_next(rmt, leader)) {
	if (!(rmt->mp_flags & LWP_ZOMBIE))
		lwp_teardown(rmt);
	lwp_free(rmt);
  }
  assert(rml->mp_nlwps == 0);
}

/*===========================================================================*
 *				lwp_ended				     *
 *===========================================================================*/
static void lwp_ended(struct mproc *rmt)
{
/* The thread 'rmt' has been torn down.  Reap it if it is detached or a
 * thread is waiting for it; end the process if it was its last thread and
 * the first one has ended.
 */
  struct mproc *rml, *rmw;
  int leader = rmt->mp_leader;
  endpoint_t lid = rmt->mp_endpoint;

  rml = &mproc[leader];

  if (rmt->mp_flags & DETACHED_LWP) {
	lwp_free(rmt);
  } else {
	/* A waiter for this thread, or for any thread. */
	rmw = NULL;
	if ((rml->mp_flags & LWP_WAITING) &&
	    (rml->mp_wlid == lid || rml->mp_wlid == 0))
		rmw = rml;
	else {
		for (rmw = lwp_next(NULL, leader); rmw != NULL;
		    rmw = lwp_next(rmw, leader))
			if ((rmw->mp_flags & LWP_WAITING) &&
			    (rmw->mp_wlid == lid || rmw->mp_wlid == 0))
				break;
	}
	if (rmw != NULL) {
		rmw->mp_flags &= ~LWP_WAITING;
		lwp_free(rmt);
		reply((int) (rmw - mproc), lid);
	}
  }

  if ((rml->mp_flags & LEADER_EXITED) && lwp_nlive(leader) == 0)
	exit_proc(rml, 0, FALSE /*dump_core*/);
}

/*===========================================================================*
 *				do_lwp_create				     *
 *===========================================================================*/
int do_lwp_create(void)
{
/* Create a thread of the caller's process, starting from the ucontext_t at
 * m_lc_pm_lwp.ptr.  The caller may itself be a thread.  Returns the new
 * thread's id, which is its endpoint.
 */
  static unsigned int next_slot = 0;
  static ucontext_t uc;
  struct mproc *rml, *rmt;
  endpoint_t ep;
  int leader, slot, n, i, r, flags;

  leader = lwp_leader_of(mp);
  rml = &mproc[leader];
  flags = m_in.m_lc_pm_lwp.arg;

  /* System services stay single-threaded (Phase 13, C2). */
  if (rml->mp_flags & PRIV_PROC)
	return(EPERM);
  if (flags & ~LWP_DETACHED)
	return(EINVAL);		/* LWP_SUSPENDED: not yet */

  /* The signal mask and TLS base of the new thread. */
  if ((r = sys_datacopy(who_e, m_in.m_lc_pm_lwp.ptr, SELF, (vir_bytes) &uc,
      sizeof(uc))) != OK)
	return(EFAULT);

  /* The same reserve as fork() keeps for root. */
  if ((procs_in_use == NR_PROCS) ||
      (procs_in_use >= NR_PROCS-LAST_FEW && rml->mp_effuid != 0))
	return(EAGAIN);

  n = 0;
  do {
	next_slot = (next_slot+1) % NR_PROCS;
	n++;
  } while((mproc[next_slot].mp_flags & IN_USE) && n <= NR_PROCS);
  if (n > NR_PROCS)
	return(EAGAIN);
  slot = next_slot;

  /* The kernel copies the calling thread and loads the new context; a bad
   * context fails here, before anything changed.
   */
  if ((r = vm_lwp_create(who_e, slot, m_in.m_lc_pm_lwp.ptr, &ep)) != OK)
	return(r);

  rmt = &mproc[slot];
  procs_in_use++;
  *rmt = *rml;				/* credentials, nice, name, actions */
  rmt->mp_sigact = rml->mp_sigact;	/* shared with the process */
  rmt->mp_flags = IN_USE | LWP;
  if (flags & LWP_DETACHED)
	rmt->mp_flags |= DETACHED_LWP;
  rmt->mp_pid = 0;
  rmt->mp_procgrp = 0;
  rmt->mp_parent = leader;		/* the scheduler inherits from it */
  rmt->mp_leader = leader;
  rmt->mp_nlwps = 0;
  rmt->mp_tracer = NO_TRACER;
  rmt->mp_trace_flags = 0;
  rmt->mp_eventsub = NO_EVENTSUB;
  rmt->mp_endpoint = ep;
  rmt->mp_exitstatus = 0;
  rmt->mp_sigstatus = 0;
  rmt->mp_child_utime = 0;
  rmt->mp_child_stime = 0;
  rmt->mp_wlid = 0;
  if (uc.uc_flags & _UC_SIGMASK)
	rmt->mp_sigmask = uc.uc_sigmask;
  else
	rmt->mp_sigmask = mp->mp_sigmask;	/* the creator's */
  sigdelset(&rmt->mp_sigmask, SIGKILL);
  sigdelset(&rmt->mp_sigmask, SIGSTOP);
  rmt->mp_private = (uc.uc_flags & _UC_TLSBASE) ?
      (vir_bytes) uc.uc_mcontext._mc_tlsbase : 0;
  (void) sigemptyset(&rmt->mp_sigpending);
  (void) sigemptyset(&rmt->mp_ksigpending);
  (void) sigemptyset(&rmt->mp_sigtrace);
  for (i = 0; i < NR_ITIMERS; i++)
	rmt->mp_interval[i] = 0;
  init_timer(&rmt->mp_timer);
  init_timer(&rmt->mp_park_timer);
  rmt->mp_started = getticks();
  rml->mp_nlwps++;

  /* The thread runs once it is scheduled. */
  if (rml->mp_scheduler != KERNEL && rml->mp_scheduler != NONE) {
	if ((r = sched_start_user(rml->mp_scheduler, rmt)) != OK) {
		rmt->mp_scheduler = NONE;
		lwp_teardown(rmt);
		lwp_free(rmt);
		return(r);
	}
  }

  return(ep);
}

/*===========================================================================*
 *				do_lwp_exit				     *
 *===========================================================================*/
int do_lwp_exit(void)
{
/* The calling thread ends.  If it is the process's first thread and others
 * still run, its slot stays to hold the process.
 */
  struct mproc *rmt;

  if (!(mp->mp_flags & LWP)) {
	if (lwp_nlive(who_p) == 0) {
		exit_proc(mp, 0, FALSE /*dump_core*/);
		return(SUSPEND);
	}

	/* The process lives on in its other threads.  Its first thread no
	 * longer runs and takes no signals: they go to the others.
	 */
	if (!(mp->mp_flags & PROC_STOPPED)) {
		if (sys_stop(mp->mp_endpoint) != OK)
			panic("do_lwp_exit: sys_stop failed");
		mp->mp_flags |= PROC_STOPPED;
	}
	mp->mp_flags |= LEADER_EXITED;
	sigfillset(&mp->mp_sigmask);
	sigdelset(&mp->mp_sigmask, SIGKILL);
	sigdelset(&mp->mp_sigmask, SIGSTOP);
	for (rmt = lwp_next(NULL, who_p); rmt != NULL;
	    rmt = lwp_next(rmt, who_p))
		if (lwp_live(rmt))
			lwp_check_group_pending(rmt);
	return(SUSPEND);
  }

  rmt = mp;
  lwp_teardown(rmt);
  lwp_ended(rmt);
  return(SUSPEND);		/* nobody to reply to */
}

/*===========================================================================*
 *				do_lwp_self				     *
 *===========================================================================*/
int do_lwp_self(void)
{
  return(who_e);
}

/*===========================================================================*
 *				do_lwp_wait				     *
 *===========================================================================*/
int do_lwp_wait(void)
{
/* Wait for the thread m_lc_pm_lwp.lid (0: any) of the process to end and
 * reap it; returns its id.
 */
  struct mproc *rmt;
  int leader = lwp_leader_of(mp);
  lwpid_t lid = m_in.m_lc_pm_lwp.lid;
  int others;

  if (lid == who_e)
	return(EDEADLK);

  if (lid != 0) {
	if ((rmt = lwp_find(leader, lid, TRUE)) == NULL ||
	    !(rmt->mp_flags & LWP))
		return(ESRCH);
	if (rmt->mp_flags & DETACHED_LWP)
		return(EINVAL);
	if (rmt->mp_flags & LWP_ZOMBIE) {
		lwp_free(rmt);
		return(lid);
	}
  } else {
	others = 0;
	for (rmt = lwp_next(NULL, leader); rmt != NULL;
	    rmt = lwp_next(rmt, leader)) {
		if (rmt == mp || (rmt->mp_flags & DETACHED_LWP))
			continue;
		if (rmt->mp_flags & LWP_ZOMBIE) {
			lid = rmt->mp_endpoint;
			lwp_free(rmt);
			return(lid);
		}
		if (!(rmt->mp_flags & LWP_WAITING))
			others++;
	}
	if (others == 0)
		return(EDEADLK);	/* nothing could ever end */
  }

  mp->mp_flags |= LWP_WAITING;
  mp->mp_wlid = lid;
  return(SUSPEND);
}

/*===========================================================================*
 *				do_lwp_detach				     *
 *===========================================================================*/
int do_lwp_detach(void)
{
  struct mproc *rmt;

  if ((rmt = lwp_find(lwp_leader_of(mp), m_in.m_lc_pm_lwp.lid, TRUE)) ==
      NULL || !(rmt->mp_flags & LWP))
	return(ESRCH);
  if (rmt->mp_flags & DETACHED_LWP)
	return(EINVAL);
  rmt->mp_flags |= DETACHED_LWP;
  if (rmt->mp_flags & LWP_ZOMBIE)
	lwp_free(rmt);
  return(OK);
}

/*===========================================================================*
 *				do_lwp_kill				     *
 *===========================================================================*/
int do_lwp_kill(void)
{
/* A signal for one thread of the caller's process. */
  struct mproc *rmt;
  int signo = m_in.m_lc_pm_lwp.arg;

  if (signo < 0 || signo >= _NSIG)
	return(EINVAL);
  if ((rmt = lwp_find(lwp_leader_of(mp), m_in.m_lc_pm_lwp.lid, FALSE)) ==
      NULL)
	return(ESRCH);
  if (signo != 0)
	sig_proc(rmt, signo, TRUE /*trace*/, FALSE /*ksig*/);

  /* If the caller ended its own process, do not reply. */
  if ((mp->mp_flags & (IN_USE | EXITING | LWP_ZOMBIE)) != IN_USE ||
      (mproc[lwp_leader_of(mp)].mp_flags & EXITING))
	return(SUSPEND);
  return(OK);
}

/*===========================================================================*
 *				lwp_unpark_cancel			     *
 *===========================================================================*/
void lwp_unpark_cancel(struct mproc *rmt)
{
/* The parked thread 'rmt' is woken by other means (a signal). */
  assert(rmt->mp_flags & PARKED);
  cancel_timer(&rmt->mp_park_timer);
  rmt->mp_flags &= ~PARKED;
}

/*===========================================================================*
 *				do_lwp_wakeup				     *
 *===========================================================================*/
int do_lwp_wakeup(void)
{
/* Interrupt the target's _lwp_park() or _lwp_wait(): it returns EINTR. */
  struct mproc *rmt;

  if ((rmt = lwp_find(lwp_leader_of(mp), m_in.m_lc_pm_lwp.lid, FALSE)) ==
      NULL)
	return(ESRCH);
  if (rmt->mp_flags & PARKED)
	lwp_unpark_cancel(rmt);
  else if (rmt->mp_flags & LWP_WAITING)
	rmt->mp_flags &= ~LWP_WAITING;
  else
	return(ENODEV);		/* not sleeping */
  reply((int) (rmt - mproc), EINTR);
  return(OK);
}

/*===========================================================================*
 *				do_lwp_setprivate			     *
 *===========================================================================*/
int do_lwp_setprivate(void)
{
  int r;

  if ((r = sys_settlsbase(who_e, m_in.m_lc_pm_lwp.ptr)) != OK)
	return(r);
  mp->mp_private = m_in.m_lc_pm_lwp.ptr;
  return(OK);
}

/*===========================================================================*
 *				do_lwp_getprivate			     *
 *===========================================================================*/
int do_lwp_getprivate(void)
{
  mp->mp_reply.m_pm_lc_lwp.ptr = mp->mp_private;
  return(OK);
}

/*===========================================================================*
 *				do_lwp_setname				     *
 *===========================================================================*/
int do_lwp_setname(void)
{
  struct mproc *rmt;
  char name[PROC_NAME_LEN];
  int r;

  if ((rmt = lwp_find(lwp_leader_of(mp), m_in.m_lc_pm_lwp.lid, FALSE)) ==
      NULL)
	return(ESRCH);
  if ((r = sys_datacopy(who_e, m_in.m_lc_pm_lwp.ptr, SELF, (vir_bytes) name,
      sizeof(name))) != OK)
	return(r);
  name[sizeof(name) - 1] = '\0';
  /* The first thread's name is the process's (ps); keep it. */
  if (rmt->mp_flags & LWP)
	strlcpy(rmt->mp_name, name, sizeof(rmt->mp_name));
  return(OK);
}

/*===========================================================================*
 *				do_lwp_getname				     *
 *===========================================================================*/
int do_lwp_getname(void)
{
  struct mproc *rmt;
  size_t len;

  if ((rmt = lwp_find(lwp_leader_of(mp), m_in.m_lc_pm_lwp.lid, FALSE)) ==
      NULL)
	return(ESRCH);
  if (m_in.m_lc_pm_lwp.arg <= 0)
	return(EINVAL);
  len = strlen(rmt->mp_name) + 1;
  if (len > (size_t) m_in.m_lc_pm_lwp.arg)
	len = (size_t) m_in.m_lc_pm_lwp.arg;
  return sys_datacopy(SELF, (vir_bytes) rmt->mp_name, who_e,
      m_in.m_lc_pm_lwp.ptr, len);
}

/*===========================================================================*
 *				lwp_unpark_one				     *
 *===========================================================================*/
static int lwp_unpark_one(int leader, lwpid_t lid)
{
/* Wake the thread 'lid' if it is parked, or make its next park return at
 * once.
 */
  struct mproc *rmt;

  if ((rmt = lwp_find(leader, lid, FALSE)) == NULL)
	return(ESRCH);
  if (rmt->mp_flags & PARKED) {
	lwp_unpark_cancel(rmt);
	reply((int) (rmt - mproc), OK);
  } else
	rmt->mp_flags |= UNPARK_PENDING;
  return(OK);
}

/*===========================================================================*
 *				do_lwp_unpark				     *
 *===========================================================================*/
int do_lwp_unpark(void)
{
  return lwp_unpark_one(lwp_leader_of(mp), m_in.m_lc_pm_lwp.lid);
}

/*===========================================================================*
 *				do_lwp_unpark_all			     *
 *===========================================================================*/
int do_lwp_unpark_all(void)
{
  lwpid_t lids[64];
  int leader = lwp_leader_of(mp);
  int n, done, chunk, i, r;

  if (m_in.m_lc_pm_lwp.ptr == 0)
	return(UNPARK_ALL_MAX);
  n = m_in.m_lc_pm_lwp.arg;
  if (n < 0 || n > UNPARK_ALL_MAX)
	return(EINVAL);

  for (done = 0; done < n; done += chunk) {
	chunk = n - done;
	if (chunk > (int) __arraycount(lids))
		chunk = (int) __arraycount(lids);
	if ((r = sys_datacopy(who_e, m_in.m_lc_pm_lwp.ptr +
	    done * sizeof(lwpid_t), SELF, (vir_bytes) lids,
	    chunk * sizeof(lwpid_t))) != OK)
		return(r);
	for (i = 0; i < chunk; i++)
		(void) lwp_unpark_one(leader, lids[i]);
  }
  return(OK);
}

/*===========================================================================*
 *				park_ticks				     *
 *===========================================================================*/
static int park_ticks(clockid_t clock, int flags, vir_bytes tsp,
	clock_t *ticksp)
{
/* The timeout of a park in clock ticks; 0 if it has passed already. */
  struct timespec ts;
  clock_t uptime, realtime, clk;
  time_t boottime;
  uint64_t ns, now;
  int r;

  if (clock != CLOCK_REALTIME && clock != CLOCK_MONOTONIC)
	return(EINVAL);
  if ((r = sys_datacopy(who_e, tsp, SELF, (vir_bytes) &ts, sizeof(ts))) != OK)
	return(r);
  if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000L)
	return(EINVAL);
  ns = (uint64_t) ts.tv_sec * 1000000000ULL + (uint64_t) ts.tv_nsec;

  if (flags & TIMER_ABSTIME) {
	/* As clock_gettime(2) counts. */
	if ((r = getuptime(&uptime, &realtime, &boottime)) != OK)
		panic("park_ticks: getuptime failed: %d", r);
	clk = (clock == CLOCK_REALTIME) ? realtime : uptime;
	now = ((uint64_t) boottime + clk / system_hz) * 1000000000ULL +
	    (uint64_t) (clk % system_hz) * 1000000000ULL / system_hz;
	ns = (ns > now) ? ns - now : 0;
  }

  /* Round up: never return before the time. */
  ns = (ns * system_hz + 999999999ULL) / 1000000000ULL;
  if (ns > TMRDIFF_MAX)
	ns = TMRDIFF_MAX;
  *ticksp = (clock_t) ns;
  return(OK);
}

/*===========================================================================*
 *				do_lwp_park				     *
 *===========================================================================*/
int do_lwp_park(void)
{
/* Wait until another thread unparks the caller, the timeout passes or a
 * signal is caught; first unpark m_lc_pm_lwp.lid if it is not 0.
 */
  clock_t ticks = 0;
  int r;

  if (m_in.m_lc_pm_lwp.lid != 0)
	(void) lwp_unpark_one(lwp_leader_of(mp), m_in.m_lc_pm_lwp.lid);

  if (m_in.m_lc_pm_lwp.ptr != 0 &&
      (r = park_ticks((clockid_t) m_in.m_lc_pm_lwp.arg,
      m_in.m_lc_pm_lwp.arg2, m_in.m_lc_pm_lwp.ptr, &ticks)) != OK)
	return(r);

  if (mp->mp_flags & UNPARK_PENDING) {
	mp->mp_flags &= ~UNPARK_PENDING;
	return(EALREADY);
  }
  if (m_in.m_lc_pm_lwp.ptr != 0) {
	if (ticks == 0)
		return(ETIMEDOUT);
	set_timer(&mp->mp_park_timer, ticks, park_timeout, mp->mp_endpoint);
  }
  mp->mp_flags |= PARKED;
  return(SUSPEND);
}

/*===========================================================================*
 *				park_timeout				     *
 *===========================================================================*/
static void park_timeout(int arg)
{
  struct mproc *rmt;
  int slot;

  if (pm_isokendpt(arg, &slot) != OK)
	return;
  rmt = &mproc[slot];
  if ((rmt->mp_flags & (IN_USE | PARKED)) != (IN_USE | PARKED) ||
      rmt->mp_endpoint != arg)
	return;
  rmt->mp_flags &= ~PARKED;
  reply(slot, ETIMEDOUT);
}

/*===========================================================================*
 *				lwp_sync_sigstate			     *
 *===========================================================================*/
void lwp_sync_sigstate(struct mproc *rmp)
{
/* The signal actions of the process of 'rmp' changed: copy the leader's
 * catch/ignore sets and sigreturn address to all its slots, and drop
 * pending signals that are now ignored.
 */
  struct mproc *rml, *rmt;
  int leader, i;

  leader = lwp_leader_of(rmp);
  rml = &mproc[leader];
  if (rmp != rml) {
	/* A thread changed them (sigaction, SA_RESETHAND in sig_send). */
	rml->mp_catch = rmp->mp_catch;
	rml->mp_ignore = rmp->mp_ignore;
	rml->mp_sigreturn = rmp->mp_sigreturn;
	for (i = 1; i < _NSIG; i++) {
		if (sigismember(&rml->mp_ignore, i)) {
			sigdelset(&rml->mp_sigpending, i);
			sigdelset(&rml->mp_ksigpending, i);
		}
	}
  }
  if (rml->mp_nlwps == 0)
	return;
  for (rmt = lwp_next(NULL, leader); rmt != NULL; rmt = lwp_next(rmt, leader)) {
	rmt->mp_catch = rml->mp_catch;
	rmt->mp_ignore = rml->mp_ignore;
	rmt->mp_sigreturn = rml->mp_sigreturn;
	for (i = 1; i < _NSIG; i++) {
		if (sigismember(&rml->mp_ignore, i)) {
			sigdelset(&rmt->mp_sigpending, i);
			sigdelset(&rmt->mp_ksigpending, i);
		}
	}
  }
}

/*===========================================================================*
 *				lwp_pick				     *
 *===========================================================================*/
struct mproc *lwp_pick(struct mproc *rml, int signo)
{
/* A running thread of process 'rml' (other than the first) that does not
 * block 'signo'; one suspended in PM first.  NULL if none.
 */
  struct mproc *rmt, *any = NULL;
  int leader = (int) (rml - mproc);

  for (rmt = lwp_next(NULL, leader); rmt != NULL; rmt = lwp_next(rmt, leader)) {
	if (!lwp_live(rmt) || sigismember(&rmt->mp_sigmask, signo))
		continue;
	if (rmt->mp_flags & PM_SUSPENDED)
		return rmt;
	if (any == NULL)
		any = rmt;
  }
  return any;
}

/*===========================================================================*
 *				lwp_check_group_pending			     *
 *===========================================================================*/
void lwp_check_group_pending(struct mproc *rmt)
{
/* The thread 'rmt' may have unblocked signals that are pending for its
 * process (on the leader's slot): take them.
 */
  struct mproc *rml;
  int i, ksig;

  if (!(rmt->mp_flags & LWP) || !lwp_live(rmt))
	return;
  rml = &mproc[rmt->mp_leader];
  if (rml->mp_flags & EXITING)
	return;

  for (i = 1; i < _NSIG; i++) {
	if (!sigismember(&rml->mp_sigpending, i) ||
	    sigismember(&rmt->mp_sigmask, i))
		continue;
	ksig = sigismember(&rml->mp_ksigpending, i);
	sigdelset(&rml->mp_sigpending, i);
	sigdelset(&rml->mp_ksigpending, i);
	sig_proc(rmt, i, FALSE /*trace*/, ksig);
	if (!lwp_live(rmt) || (rml->mp_flags & EXITING))
		break;
  }
}

/*===========================================================================*
 *				lwp_as_process				     *
 *===========================================================================*/
static int lwp_as_process(int call_nr)
{
/* Run a call that works on the process (and does not suspend) for the
 * calling thread: as if the first thread made it, replying to the thread.
 */
  struct mproc *rmt = mp, *rml = &mproc[mp->mp_leader];
  int self = who_p, r;
  message saved;

  saved = rml->mp_reply;
  mp = rml;
  who_p = rmt->mp_leader;
  r = (*call_vec[call_nr - PM_BASE])();
  if ((rmt->mp_flags & (IN_USE | LWP_ZOMBIE)) == IN_USE)
	rmt->mp_reply = rml->mp_reply;
  rml->mp_reply = saved;
  mp = rmt;
  who_p = self;
  return(r);
}

/*===========================================================================*
 *				lwp_call				     *
 *===========================================================================*/
int lwp_call(int call_nr)
{
/* A call made by a thread (not the first one of its process). */
  struct mproc *rml = &mproc[mp->mp_leader];
  int r, i;

  switch (call_nr) {
  /* The thread's own business. */
  case PM_LWP_CREATE: case PM_LWP_EXIT: case PM_LWP_SELF:
  case PM_LWP_WAIT: case PM_LWP_DETACH: case PM_LWP_KILL:
  case PM_LWP_WAKEUP: case PM_LWP_SETPRIVATE: case PM_LWP_GETPRIVATE:
  case PM_LWP_PARK: case PM_LWP_UNPARK: case PM_LWP_UNPARK_ALL:
  case PM_LWP_SETNAME: case PM_LWP_GETNAME:
  case PM_GETMCONTEXT: case PM_SETMCONTEXT:
  case PM_SIGPROCMASK: case PM_SIGSUSPEND: case PM_SIGRETURN:
  case PM_SIGACTION:		/* shared actions; lwp_sync_sigstate() */
  case PM_WAIT4:
	return (*call_vec[call_nr - PM_BASE])();

  case PM_SIGPENDING:
	/* The thread's pending signals and the process's. */
	r = do_sigpending();
	for (i = 1; i < _NSIG; i++)
		if (sigismember(&rml->mp_sigpending, i))
			sigaddset(&mp->mp_reply.m_pm_lc_sigset.set, i);
	return(r);

  case PM_EXIT:
	/* exit() in a thread ends the process, this thread included. */
	mp = rml;
	who_p = mp - mproc;
	return do_exit();

  /* The process's business. */
  case PM_GETPID: case PM_GETUID: case PM_GETGID: case PM_GETGROUPS:
  case PM_GETPGRP: case PM_GETSID: case PM_ISSETUGID:
  case PM_KILL: case PM_ITIMER:
  case PM_GETPRIORITY: case PM_SETPRIORITY:
  case PM_GETTIMEOFDAY: case PM_CLOCK_GETRES: case PM_CLOCK_GETTIME:
  case PM_CLOCK_SETTIME: case PM_STIME:
  case PM_GETRUSAGE: case PM_SYSUNAME: case PM_RLIMIT:
  case PM_GETEPINFO: case PM_GETPROCNR: case PM_GETSYSINFO:
	return lwp_as_process(call_nr);

  default:
	/* fork, exec, set*id, setsid, ptrace, ...: 13.3 (VFS). */
	return(ENOSYS);
  }
}
