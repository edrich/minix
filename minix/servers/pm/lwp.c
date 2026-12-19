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
 * VFS knows threads too (13.3): a new thread is scheduled once VFS has its
 * slot (VFS_PM_LWP_CREATE), and a thread ends in two steps, VFS first
 * (VFS_PM_EXIT for its slot, which interrupts a call blocked there), then
 * the kernel, scheduler and VM (lwp_exit_restart).  exit() and exec() "drain"
 * the process first: its other threads end (and for exec from a thread, the
 * first thread's sleep is interrupted), and only then does the exit or exec
 * go on, on the first thread's slot (LWP_DRAIN).
 *
 * The entry points into this file are:
 *   do_lwp_*:		the PM_LWP_* calls
 *   lwp_call:		dispatch a call made by a thread
 *   lwp_drain:		end the other threads of a process (exit, exec)
 *   lwp_drain_poke:	something a drain waits for happened
 *   lwp_vfs_created:	VFS knows a new thread
 *   lwp_exit_restart:	VFS released an ending thread
 *   lwp_exec_restart:	the exec of a drained process finished
 *   lwp_pick:		a thread to take a signal for its process
 *   lwp_sync_sigstate:	copy the process's signal actions to its threads
 *   lwp_check_group_pending: a thread takes the process's pending signals
 *   lwp_unpark_cancel:	a parked thread is interrupted
 *   do_sigtimedwait:	sigtimedwait(2): wait for a signal of a set
 *   lwp_sigwaiter:	a thread waiting in sigtimedwait() for a signal
 *   lwp_sigwait_deliver: hand it the signal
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

/* lwp_as_process(): the thread making the call, which VFS requests are for
 * (do_set); NULL otherwise.
 */
struct mproc *lwp_caller = NULL;

static void park_timeout(int arg);
static void lwp_ended(struct mproc *rmt);
static void lwp_leader_ended(struct mproc *rml);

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
  return (rmt->mp_flags & (IN_USE | EXITING | LWP_ZOMBIE | LEADER_EXITED |
      LWP_ENDING)) == IN_USE;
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
	if (lwp_live(rmt))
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
  if ((rmt->mp_flags & (LWP_ZOMBIE | EXITING | LWP_ENDING)) && !zombies)
	return NULL;			/* ended, or ending */
  return rmt;
}

/*===========================================================================*
 *				lwp_leader				     *
 *===========================================================================*/
struct mproc *lwp_leader(struct mproc *rmp)
{
/* The slot of the process 'rmp' is (a thread of). */
  return &mproc[lwp_leader_of(rmp)];
}

/*===========================================================================*
 *				lwp_end					     *
 *===========================================================================*/
static void lwp_end(struct mproc *rmt)
{
/* Start ending the thread 'rmt': stop it, drop what it sleeps on in PM, and
 * have VFS release its slot (interrupting a call blocked there).  The rest
 * follows in lwp_exit_restart() once VFS (and process event subscribers)
 * are done.  If VFS is busy with a request for the slot, that is first.
 */
  message m;
  int r;

  assert((rmt->mp_flags & (IN_USE | LWP)) == (IN_USE | LWP));
  if (rmt->mp_flags & (EXITING | LWP_ZOMBIE))
	return;				/* ending already */

  if (!(rmt->mp_flags & PROC_STOPPED)) {
	if ((r = sys_stop(rmt->mp_endpoint)) != OK)
		panic("lwp_end: sys_stop failed: %d", r);
	rmt->mp_flags |= PROC_STOPPED;
  }
  if (rmt->mp_flags & PARKED)
	lwp_unpark_cancel(rmt);
  rmt->mp_flags &= ~(WAITING | SIGSUSPENDED | LWP_WAITING | UNPARK_PENDING);

  if (rmt->mp_flags & (VFS_CALL | EVENT_CALL)) {
	rmt->mp_flags |= LWP_ENDING;	/* see lwp_drain_poke() */
	return;
  }

  rmt->mp_flags &= ~(LWP_ENDING | UNPAUSED | DELAY_CALL);
  memset(&m, 0, sizeof(m));
  m.m_type = VFS_PM_EXIT;
  m.VFS_PM_ENDPT = rmt->mp_endpoint;
  tell_vfs(rmt, &m);
  rmt->mp_flags |= EXITING;
}

/*===========================================================================*
 *				lwp_end_detached			     *
 *===========================================================================*/
void lwp_end_detached(struct mproc *rmt)
{
/* End the thread 'rmt' and reap it at once (the caller of an exec). */
  rmt->mp_flags |= DETACHED_LWP;
  lwp_end(rmt);
}

/*===========================================================================*
 *				lwp_exit_restart			     *
 *===========================================================================*/
void lwp_exit_restart(struct mproc *rmt)
{
/* VFS has released the ending thread 'rmt': take it out of the scheduler,
 * the kernel and VM (which leaves the shared address space alone).  The PM
 * slot stays until the thread is reaped.
 */
  endpoint_t ep = rmt->mp_endpoint;
  int r;

  assert((rmt->mp_flags & (IN_USE | LWP | EXITING)) == (IN_USE | LWP | EXITING));

  if (rmt->mp_scheduler != KERNEL && rmt->mp_scheduler != NONE &&
      (r = sched_stop(rmt->mp_scheduler, ep)) != OK)
	printf("PM: lwp_exit_restart: sched_stop of %d failed: %d\n", ep, r);
  rmt->mp_scheduler = NONE;
  if ((r = vm_willexit(ep)) != OK)
	panic("lwp_exit_restart: vm_willexit failed: %d", r);
  if ((r = sys_clear(ep)) != OK)
	panic("lwp_exit_restart: sys_clear failed: %d", r);
  if ((r = vm_exit(ep)) != OK)
	panic("lwp_exit_restart: vm_exit failed: %d", r);

  rmt->mp_flags = IN_USE | LWP | LWP_ZOMBIE | (rmt->mp_flags & DETACHED_LWP);
  lwp_ended(rmt);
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
 *				lwp_drain_step				     *
 *===========================================================================*/
static int lwp_drain_step(struct mproc *rml)
{
/* Make progress on draining process 'rml' (see lwp_drain()): end its other
 * threads, free the ended ones, interrupt the first thread for an exec from
 * another one.  TRUE when nothing is left to wait for.
 */
  struct mproc *rmt, *next, *caller = NULL;
  int leader = (int) (rml - mproc), busy = 0, slot;
  message m;

  if (rml->mp_lwp_caller != NONE &&
      pm_isokendpt(rml->mp_lwp_caller, &slot) == OK)
	caller = &mproc[slot];

  for (rmt = lwp_next(NULL, leader); rmt != NULL; rmt = next) {
	next = lwp_next(rmt, leader);
	if (rmt == caller)
		continue;
	if (rmt->mp_flags & LWP_ZOMBIE) {
		lwp_free(rmt);
		continue;
	}
	lwp_end(rmt);
	busy++;
  }

  /* The first thread may be busy in VFS: exit and exec need it idle. */
  if (rml->mp_flags & (VFS_CALL | EVENT_CALL))
	return(FALSE);
  if (!(rml->mp_flags & DRAIN_EXEC))
	rml->mp_flags |= EXITING;	/* takes no signals, sends no calls */

  /* exec from another thread runs on the first thread's slot: it stops,
   * and stops sleeping in PM, VFS or elsewhere (LEADER_EXITED).
   */
  if (caller != NULL && caller != rml && !(rml->mp_flags & LEADER_EXITED)) {
	if (!(rml->mp_flags & PROC_STOPPED)) {
		if (sys_stop(rml->mp_endpoint) != OK)
			panic("lwp_drain_step: sys_stop failed");
		rml->mp_flags |= PROC_STOPPED;
	}
	if (rml->mp_flags & PARKED)
		lwp_unpark_cancel(rml);
	if (rml->mp_flags & (WAITING | SIGSUSPENDED | LWP_WAITING)) {
		rml->mp_flags &= ~(WAITING | SIGSUSPENDED | LWP_WAITING);
		lwp_leader_ended(rml);
	} else {
		/* Possibly blocked in VFS; restart_sigs() goes on. */
		memset(&m, 0, sizeof(m));
		m.m_type = VFS_PM_UNPAUSE;
		m.VFS_PM_ENDPT = rml->mp_endpoint;
		tell_vfs(rml, &m);
		return(FALSE);
	}
  }

  return(busy == 0);
}

/*===========================================================================*
 *				lwp_drained				     *
 *===========================================================================*/
static void lwp_drained(struct mproc *rml)
{
/* Process 'rml' is drained: go on with its exit or exec. */
  struct mproc *saved_mp;

  rml->mp_flags &= ~LWP_DRAIN;
  if (rml->mp_flags & DRAIN_EXEC) {
	rml->mp_flags &= ~DRAIN_EXEC;
	lwp_exec_drained(rml);
	return;
  }

  /* exit_proc() looks at the caller for a session leader's exit. */
  saved_mp = mp;
  mp = rml;
  exit_proc(rml, rml->mp_exitstatus, !!(rml->mp_flags & DRAIN_CORE));
  mp = saved_mp;
}

/*===========================================================================*
 *				lwp_drain				     *
 *===========================================================================*/
int lwp_drain(struct mproc *rml, struct mproc *caller, int exit_status,
	int dump_core)
{
/* Before process 'rml' exits (caller NULL) or the thread 'caller' execs, end
 * the other threads.  TRUE if done at once; otherwise the exit or exec goes
 * on later (lwp_drained).  An exit overrides an exec that is draining.
 */
  int r;

  assert(!(rml->mp_flags & LWP));

  if (caller == NULL) {
	/* The process goes: nothing of it runs anymore, nor takes signals. */
	rml->mp_flags &= ~(DRAIN_EXEC | DRAIN_CORE);
	rml->mp_lwp_caller = NONE;
	rml->mp_exitstatus = (char) exit_status;
	if (dump_core)
		rml->mp_flags |= DRAIN_CORE;
	if (!(rml->mp_flags & PROC_STOPPED)) {
		if ((r = sys_stop(rml->mp_endpoint)) != OK)
			panic("lwp_drain: sys_stop failed: %d", r);
		rml->mp_flags |= PROC_STOPPED;
	}
	if (rml->mp_flags & PARKED)
		lwp_unpark_cancel(rml);
	rml->mp_flags &= ~(WAITING | SIGSUSPENDED | LWP_WAITING);
	sigfillset(&rml->mp_sigmask);	/* EXITING once idle in VFS */
  } else {
	rml->mp_flags |= DRAIN_EXEC;
	rml->mp_lwp_caller = caller->mp_endpoint;
  }

  rml->mp_flags |= LWP_DRAIN;
  if (!lwp_drain_step(rml))
	return(FALSE);
  rml->mp_flags &= ~(LWP_DRAIN | DRAIN_EXEC | DRAIN_CORE);
  return(TRUE);
}

/*===========================================================================*
 *				lwp_drain_poke				     *
 *===========================================================================*/
void lwp_drain_poke(struct mproc *rmp)
{
/* VFS answered for slot 'rmp', or a thread slot was freed: an ending thread
 * goes on ending, a drain may be done.
 */
  struct mproc *rml;

  if ((rmp->mp_flags & (IN_USE | LWP_ENDING)) == (IN_USE | LWP_ENDING) &&
      !(rmp->mp_flags & (VFS_CALL | EVENT_CALL))) {
	rmp->mp_flags &= ~LWP_ENDING;
	lwp_end(rmp);
  }

  rml = lwp_leader(rmp);
  if ((rml->mp_flags & (IN_USE | LWP_DRAIN)) == (IN_USE | LWP_DRAIN) &&
      lwp_drain_step(rml))
	lwp_drained(rml);
}

/*===========================================================================*
 *				lwp_restart_sigs			     *
 *===========================================================================*/
int lwp_restart_sigs(struct mproc *rmp)
{
/* restart_sigs() for 'rmp', idle in VFS again: an ending thread goes on
 * ending; the first thread of a draining process, or of one whose first
 * thread ended, stays stopped (for an exec from another thread, it has now
 * stopped sleeping).  TRUE if handled here.
 */
  if (rmp->mp_flags & LWP_ENDING) {
	lwp_drain_poke(rmp);
	return(TRUE);
  }
  if ((rmp->mp_flags & (LWP | LWP_DRAIN)) == LWP_DRAIN) {
	if (rmp->mp_flags & UNPAUSED) {
		rmp->mp_flags &= ~UNPAUSED;
		if (rmp->mp_flags & DRAIN_EXEC)
			lwp_leader_ended(rmp);
	}
	lwp_drain_poke(rmp);
	return(TRUE);
  }
  if ((rmp->mp_flags & (LWP | LEADER_EXITED)) == LEADER_EXITED) {
	rmp->mp_flags &= ~UNPAUSED;
	return(TRUE);
  }
  return(FALSE);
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

  if (rml->mp_flags & LWP_DRAIN) {
	lwp_free(rmt);
	lwp_drain_poke(rml);
	return;
  }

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
			if ((rmw->mp_flags & LWP_WAITING) && lwp_live(rmw) &&
			    (rmw->mp_wlid == lid || rmw->mp_wlid == 0))
				break;
	}
	if (rmw != NULL) {
		rmw->mp_flags &= ~LWP_WAITING;
		lwp_free(rmt);
		reply((int) (rmw - mproc), lid);
	}
  }

  if ((rml->mp_flags & (LEADER_EXITED | EXITING)) == LEADER_EXITED &&
      lwp_nlive(leader) == 0)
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
  message m;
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
  rmt->mp_ss_sp = 0;			/* no alternate signal stack */
  rmt->mp_ss_size = 0;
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
  rmt->mp_lwp_caller = NONE;
  rmt->mp_forker = NONE;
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

  /* The thread is scheduled once VFS knows it (lwp_vfs_created). */
  memset(&m, 0, sizeof(m));
  m.m_type = VFS_PM_LWP_CREATE;
  m.VFS_PM_ENDPT = ep;
  m.VFS_PM_PENDPT = who_e;
  tell_vfs(rmt, &m);

  return(ep);
}

/*===========================================================================*
 *				lwp_vfs_created				     *
 *===========================================================================*/
void lwp_vfs_created(struct mproc *rmt)
{
/* VFS knows the new thread 'rmt': let it run. */
  int r;

  if (rmt->mp_flags & LWP_ENDING) {
	/* Exit raced with VFS creation. SCHED never saw this thread,
	 * so lwp_exit_restart must not stop the inherited scheduler. */
	rmt->mp_scheduler = NONE;
	return;
  }
  if (rmt->mp_scheduler != KERNEL && rmt->mp_scheduler != NONE &&
      (r = sched_start_user(rmt->mp_scheduler, rmt)) != OK) {
	printf("PM: cannot schedule thread %d: %d\n", rmt->mp_endpoint, r);
	rmt->mp_scheduler = NONE;
	lwp_end(rmt);
  }
}

/*===========================================================================*
 *				lwp_leader_ended			     *
 *===========================================================================*/
static void lwp_leader_ended(struct mproc *rml)
{
/* The first thread of a process no longer runs and takes no signals (they
 * go to the other threads); its slot holds the process.
 */
  if (!(rml->mp_flags & PROC_STOPPED)) {
	if (sys_stop(rml->mp_endpoint) != OK)
		panic("lwp_leader_ended: sys_stop failed");
	rml->mp_flags |= PROC_STOPPED;
  }
  rml->mp_flags |= LEADER_EXITED;
  sigfillset(&rml->mp_sigmask);
  sigdelset(&rml->mp_sigmask, SIGKILL);
  sigdelset(&rml->mp_sigmask, SIGSTOP);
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
	lwp_leader_ended(mp);
	for (rmt = lwp_next(NULL, who_p); rmt != NULL;
	    rmt = lwp_next(rmt, who_p))
		if (lwp_live(rmt))
			lwp_check_group_pending(rmt);
	return(SUSPEND);
  }

  lwp_end(mp);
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
/* The parked thread 'rmt' is woken by other means (a signal); also one
 * waiting in sigtimedwait().
 */
  assert(rmt->mp_flags & PARKED);
  cancel_timer(&rmt->mp_park_timer);
  rmt->mp_flags &= ~(PARKED | SIGWAITING);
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
  if ((rmt->mp_flags & (PARKED | SIGWAITING)) == PARKED) {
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

  /* A deadline that has passed wins over a pending unpark, which stays
   * pending (a spurious wakeup of the next park): pthread_cond_timedwait
   * with a past deadline must time out even when another thread's timed-out
   * wait just passed it a signal (it passes the signal on in turn).
   */
  if (m_in.m_lc_pm_lwp.ptr != 0 && ticks == 0)
	return(ETIMEDOUT);
  if (mp->mp_flags & UNPARK_PENDING) {
	mp->mp_flags &= ~UNPARK_PENDING;
	return(EALREADY);
  }
  if (m_in.m_lc_pm_lwp.ptr != 0)
	set_timer(&mp->mp_park_timer, ticks, park_timeout, mp->mp_endpoint);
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
  if (rmt->mp_flags & SIGWAITING) {
	rmt->mp_flags &= ~(PARKED | SIGWAITING);
	reply(slot, EAGAIN);		/* sigtimedwait() */
	return;
  }
  rmt->mp_flags &= ~PARKED;
  reply(slot, ETIMEDOUT);
}

/*===========================================================================*
 *				sigwait_take				     *
 *===========================================================================*/
static int sigwait_take(struct mproc *rmp, sigset_t *set)
{
/* A signal of 'set' pending for the thread 'rmp' itself, else for its
 * process: no longer pending, returned.  0 if there is none.
 */
  struct mproc *rmx;
  int i, pass;

  for (pass = 0; pass < 2; pass++) {
	if (pass == 0)
		rmx = rmp;
	else if (rmp->mp_flags & LWP)
		rmx = &mproc[rmp->mp_leader];
	else
		break;
	for (i = 1; i < _NSIG; i++) {
		if (sigismember(set, i) && sigismember(&rmx->mp_sigpending, i)) {
			sigdelset(&rmx->mp_sigpending, i);
			sigdelset(&rmx->mp_ksigpending, i);
			return(i);
		}
	}
  }
  return(0);
}

/*===========================================================================*
 *				do_sigtimedwait				     *
 *===========================================================================*/
int do_sigtimedwait(void)
{
/* sigtimedwait(2): take a signal of the set that is pending for the calling
 * thread or its process, else wait for one, at most for the (relative)
 * timeout.  The wait is a park (PARKED + SIGWAITING): a caught signal that
 * is not in the set interrupts it with EINTR, as it does a park.  Returns
 * the signal number; EAGAIN when the time is up.
 */
  sigset_t set;
  clock_t ticks = 0;
  int r, signo;

  set = m_in.m_lc_pm_sigwait.set;
  sigdelset(&set, SIGKILL);
  sigdelset(&set, SIGSTOP);

  if ((signo = sigwait_take(mp, &set)) > 0)
	return(signo);

  if (m_in.m_lc_pm_sigwait.timeout != 0) {
	if ((r = park_ticks(CLOCK_MONOTONIC, 0, m_in.m_lc_pm_sigwait.timeout,
	    &ticks)) != OK)
		return(r);
	if (ticks == 0)
		return(EAGAIN);
	set_timer(&mp->mp_park_timer, ticks, park_timeout, mp->mp_endpoint);
  }
  mp->mp_sigwait = set;
  mp->mp_flags |= PARKED | SIGWAITING;
  return(SUSPEND);
}

/*===========================================================================*
 *				lwp_sigwaiter				     *
 *===========================================================================*/
struct mproc *lwp_sigwaiter(struct mproc *rmp, int signo)
{
/* The thread that takes 'signo', sent to 'rmp', in sigtimedwait(): 'rmp'
 * itself, or for a signal to a process any of its threads.  NULL if none
 * waits for it.
 */
  struct mproc *rmt;
  int leader;

  if ((rmp->mp_flags & (PARKED | SIGWAITING)) == (PARKED | SIGWAITING) &&
      sigismember(&rmp->mp_sigwait, signo))
	return(rmp);
  if ((rmp->mp_flags & LWP) || rmp->mp_nlwps == 0)
	return(NULL);		/* a signal for one thread, or no threads */

  leader = (int) (rmp - mproc);
  for (rmt = lwp_next(NULL, leader); rmt != NULL; rmt = lwp_next(rmt, leader))
	if (lwp_live(rmt) &&
	    (rmt->mp_flags & (PARKED | SIGWAITING)) == (PARKED | SIGWAITING) &&
	    sigismember(&rmt->mp_sigwait, signo))
		return(rmt);
  return(NULL);
}

/*===========================================================================*
 *				lwp_sigwait_deliver			     *
 *===========================================================================*/
void lwp_sigwait_deliver(struct mproc *rmt, int signo)
{
/* 'rmt' waits in sigtimedwait() for 'signo': its call returns it. */
  lwp_unpark_cancel(rmt);
  reply((int) (rmt - mproc), signo);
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
 *				lwp_set_nice				     *
 *===========================================================================*/
void lwp_set_nice(struct mproc *rml, int nice)
{
/* setpriority(2) changed the process 'rml': its threads follow. */
  struct mproc *rmt;
  int leader = (int) (rml - mproc);

  if (rml->mp_flags & LWP)
	return;
  for (rmt = lwp_next(NULL, leader); rmt != NULL; rmt = lwp_next(rmt, leader)) {
	if (!lwp_live(rmt))
		continue;
	if (sched_nice(rmt, nice) == OK)
		rmt->mp_nice = nice;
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
  lwp_caller = rmt;
  r = (*call_vec[call_nr - PM_BASE])();
  lwp_caller = NULL;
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
  case PM_SIGTIMEDWAIT:		/* the thread's and the process's signals */
  case PM_SIGALTSTACK:		/* the thread's own stack */
  case PM_SIGACTION:		/* shared actions; lwp_sync_sigstate() */
  case PM_WAIT4:
  case PM_EXEC:			/* runs on the first thread's slot */
	return (*call_vec[call_nr - PM_BASE])();

  case PM_FORK:
	/* The process forks; the child continues this thread. */
	return fork_proc(rml, mp);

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
  /* These tell VFS too, for the calling thread's slot (do_set). */
  case PM_SETUID: case PM_SETEUID: case PM_SETGID: case PM_SETEGID:
  case PM_SETGROUPS: case PM_SETSID:
  /* For system processes, which have no threads: they fail as usual. */
  case PM_REBOOT: case PM_SVRCTL: case PM_SPROF: case PM_PROCEVENTMASK:
  case PM_SRV_FORK: case PM_SRV_KILL: case PM_EXEC_NEW:
  case PM_EXEC_RESTART:
	return lwp_as_process(call_nr);

  default:
	/* ptrace of threads: not yet. */
	return(ENOSYS);
  }
}
