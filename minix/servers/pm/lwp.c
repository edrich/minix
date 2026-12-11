/* Threads (PLAN.md Phase 13, milestone 13.1).
 *
 * A thread is a process table slot, in the kernel and in every server, that
 * shares the address space of its process (VM: VMF_LWP).  PM keeps it in
 * mproc with the LWP flag; mp_leader is the slot of the process, which owns
 * the pid, credentials, parent and signal actions.  The thread has its own
 * endpoint and blocks on its own in calls to servers.
 *
 * 13.1 is the first slice: threads compute and exit.  Calls from a thread
 * other than the ones below get ENOSYS (VFS does not know threads yet), a
 * kernel signal for a thread acts on its process, and exit() or a fatal
 * signal anywhere ends the process with all its threads.
 *
 * The entry points into this file are:
 *   do_lwp_create:	PM_LWP_CREATE, _lwp_create(2)
 *   do_lwp_exit:	PM_LWP_EXIT, _lwp_exit(2)
 *   lwp_call:		dispatch a call made by a thread
 *   lwp_destroy_all:	end all threads of a process (exit, exec)
 */

#include "pm.h"
#include <minix/callnr.h>
#include <minix/com.h>
#include <minix/sched.h>
#include <minix/vm.h>
#include <sys/wait.h>
#include <signal.h>
#include <string.h>
#include <assert.h>
#include "mproc.h"

/*===========================================================================*
 *				lwp_destroy				     *
 *===========================================================================*/
static void lwp_destroy(struct mproc *rmt)
{
/* End one thread: stop it, then take it out of the kernel, the scheduler
 * and VM (which leaves the shared address space alone), and free the slot.
 * VFS never knew the thread (13.1), so it is not told.
 */
  struct mproc *rml;
  endpoint_t ep;
  int r;

  assert((rmt->mp_flags & (IN_USE | LWP)) == (IN_USE | LWP));
  rml = &mproc[rmt->mp_leader];
  ep = rmt->mp_endpoint;

  if (!(rmt->mp_flags & PROC_STOPPED)) {
	if ((r = sys_stop(ep)) != OK)
		panic("lwp_destroy: sys_stop failed: %d", r);
	rmt->mp_flags |= PROC_STOPPED;
  }
  if ((r = vm_willexit(ep)) != OK)
	panic("lwp_destroy: vm_willexit failed: %d", r);
  if (rmt->mp_scheduler != KERNEL && rmt->mp_scheduler != NONE &&
      (r = sched_stop(rmt->mp_scheduler, ep)) != OK)
	printf("PM: lwp_destroy: sched_stop of %d failed: %d\n", ep, r);
  if ((r = sys_clear(ep)) != OK)
	panic("lwp_destroy: sys_clear failed: %d", r);
  if ((r = vm_exit(ep)) != OK)
	panic("lwp_destroy: vm_exit failed: %d", r);

  assert(rml->mp_nlwps > 0);
  rml->mp_nlwps--;

  rmt->mp_pid = 0;
  rmt->mp_flags = 0;
  rmt->mp_nlwps = 0;
  procs_in_use--;
}

/*===========================================================================*
 *				lwp_destroy_all				     *
 *===========================================================================*/
void lwp_destroy_all(struct mproc *rml)
{
/* End every thread of the process 'rml' (exit, exec). */
  struct mproc *rmt;
  int leader = (int) (rml - mproc);

  assert(!(rml->mp_flags & LWP));
  for (rmt = &mproc[0]; rmt < &mproc[NR_PROCS] && rml->mp_nlwps > 0; rmt++) {
	if ((rmt->mp_flags & (IN_USE | LWP)) == (IN_USE | LWP) &&
	    rmt->mp_leader == leader)
		lwp_destroy(rmt);
  }
  assert(rml->mp_nlwps == 0);
}

/*===========================================================================*
 *				do_lwp_create				     *
 *===========================================================================*/
int do_lwp_create(void)
{
/* Create a thread of the caller's process, starting from the ucontext_t at
 * m_lc_pm_lwp_create.ctx.  The caller may itself be a thread.  Returns the
 * new thread's id, which is its endpoint.
 */
  static unsigned int next_slot = 0;
  struct mproc *rml, *rmt;
  endpoint_t ep;
  int leader, slot, n, i, r;

  leader = (mp->mp_flags & LWP) ? mp->mp_leader : who_p;
  rml = &mproc[leader];

  /* System services stay single-threaded (Phase 13, C2). */
  if (rml->mp_flags & PRIV_PROC)
	return(EPERM);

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
   * context pointer fails here, before anything changed.
   */
  if ((r = vm_lwp_create(who_e, slot, m_in.m_lc_pm_lwp_create.ctx,
      &ep)) != OK)
	return(r);

  rmt = &mproc[slot];
  procs_in_use++;
  *rmt = *rml;				/* credentials, nice, name */
  rmt->mp_sigact = mpsigact[slot];	/* own pointer; actions are rml's */
  rmt->mp_flags = IN_USE | LWP;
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
  (void) sigemptyset(&rmt->mp_sigpending);
  (void) sigemptyset(&rmt->mp_ksigpending);
  (void) sigemptyset(&rmt->mp_sigtrace);
  for (i = 0; i < NR_ITIMERS; i++)
	rmt->mp_interval[i] = 0;
  rmt->mp_started = getticks();
  rml->mp_nlwps++;

  /* The thread runs once it is scheduled. */
  if (rml->mp_scheduler != KERNEL && rml->mp_scheduler != NONE) {
	if ((r = sched_start_user(rml->mp_scheduler, rmt)) != OK) {
		rmt->mp_scheduler = NONE;
		lwp_destroy(rmt);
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
/* The calling thread ends.  The process itself (its first thread) can only
 * end this way when it has no other threads; until 13.2 it cannot leave
 * them running.
 */
  if (!(mp->mp_flags & LWP)) {
	if (mp->mp_nlwps > 0)
		return(EBUSY);
	exit_proc(mp, 0, FALSE /*dump_core*/);
	return(SUSPEND);
  }

  lwp_destroy(mp);
  return(SUSPEND);		/* nobody to reply to */
}

/*===========================================================================*
 *				lwp_call				     *
 *===========================================================================*/
int lwp_call(int call_nr)
{
/* A call made by a thread.  In 13.1 only these; anything else would need
 * per-thread state that PM and VFS do not have yet.
 */
  struct mproc *rml = &mproc[mp->mp_leader];

  switch (call_nr) {
  case PM_LWP_CREATE:
	return do_lwp_create();
  case PM_LWP_EXIT:
	return do_lwp_exit();
  case PM_LWP_SELF:
	return(who_e);
  case PM_GETPID:
	mp->mp_reply.m_pm_lc_getpid.parent_pid =
	    mproc[rml->mp_parent].mp_pid;
	return(rml->mp_pid);
  case PM_EXIT:
	/* exit() in a thread ends the process, this thread included. */
	mp = rml;
	return do_exit();
  default:
	return(ENOSYS);
  }
}

/*===========================================================================*
 *				do_lwp_self				     *
 *===========================================================================*/
int do_lwp_self(void)
{
/* _lwp_self(2) for a process's first thread: its endpoint, like any
 * thread's id.
 */
  return(who_e);
}

/*===========================================================================*
 *				lwp_ksig				     *
 *===========================================================================*/
int lwp_ksig(struct mproc *rmt, int signo)
{
/* The kernel raised 'signo' for the thread 'rmt'.  Until 13.2 delivers
 * signals to threads, it is the process's signal: a trap (SIGSEGV etc.)
 * cannot be resumed by a handler in another thread, so it ends the process
 * as if it were not caught; other signals go to the process.  Returns
 * EDEADEPT when the thread is gone afterwards.
 */
  struct mproc *rml = &mproc[rmt->mp_leader];
  endpoint_t ep = rmt->mp_endpoint;
  int slot = (int) (rmt - mproc);

  if (signo == SIGSEGV || signo == SIGBUS || signo == SIGILL ||
      signo == SIGFPE || signo == SIGTRAP || signo == SIGEMT) {
	if ((rml->mp_flags & (IN_USE | EXITING)) == IN_USE)
		sig_proc_exit(rml, signo);
  } else if (signo != SIGSNDELAY &&
      (rml->mp_flags & (IN_USE | EXITING)) == IN_USE) {
	/* SIGSNDELAY ends a delayed stop, which PM never asks of a thread. */
	sig_proc(rml, signo, TRUE /*trace*/, TRUE /*ksig*/);
  }

  if ((mproc[slot].mp_flags & (IN_USE | LWP)) != (IN_USE | LWP) ||
      mproc[slot].mp_endpoint != ep)
	return(EDEADEPT);
  return(OK);
}
