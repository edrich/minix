/*
 * The internal scheduling calls behind <sched.h> (NetBSD's sys/sched.c
 * wrappers) and libpthread (PLAN.md Phase 13.4).
 *
 * As far as these calls go, MINIX runs every user thread under one policy
 * (SCHED_OTHER) at one priority (0; nice values are separate, see
 * setpriority(2)), on one CPU.  So they check their target and report or
 * accept exactly that.
 */

#include <sys/cdefs.h>
#include "namespace.h"

#include <sys/types.h>
#include <sys/sched.h>
#include <errno.h>
#include <lwp.h>
#include <sched.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>

int	_sys_sched_yield(void);

/* The process (0: the caller's) and, within the caller's process, the
 * thread (0: all) must exist. */
static int
sched_target(pid_t pid, lwpid_t lid)
{
	if (pid != 0 && pid != getpid()) {
		if (lid != 0) {
			errno = ESRCH;
			return -1;
		}
		return kill(pid, 0);
	}
	if (lid != 0 && _lwp_kill(lid, 0) == -1)
		return -1;
	return 0;
}

int
_sched_getparam(pid_t pid, lwpid_t lid, int *policy, struct sched_param *sp)
{
	if (sched_target(pid, lid) == -1)
		return -1;
	if (policy != NULL)
		*policy = SCHED_OTHER;
	memset(sp, 0, sizeof(*sp));
	return 0;
}

int
_sched_setparam(pid_t pid, lwpid_t lid, int policy,
    const struct sched_param *sp)
{
	if (sched_target(pid, lid) == -1)
		return -1;
	if (policy == SCHED_FIFO || policy == SCHED_RR) {
		errno = EPERM;
		return -1;
	}
	if ((policy != SCHED_NONE && policy != SCHED_OTHER) ||
	    (sp->sched_priority != 0 && sp->sched_priority != -1)) {
		errno = EINVAL;
		return -1;
	}
	return 0;
}

int
_sched_getaffinity(pid_t pid, lwpid_t lid, size_t size, cpuset_t *cpuset)
{
	if (sched_target(pid, lid) == -1)
		return -1;
	if (size == 0) {
		errno = EINVAL;
		return -1;
	}
	memset(cpuset, 0, size);
	*(unsigned char *)cpuset = 1;		/* CPU 0 */
	return 0;
}

int
_sched_setaffinity(pid_t pid, lwpid_t lid, size_t size,
    const cpuset_t *cpuset)
{
	if (sched_target(pid, lid) == -1)
		return -1;
	if (size == 0 || !(*(const unsigned char *)cpuset & 1)) {
		errno = EINVAL;		/* the set must include CPU 0 */
		return -1;
	}
	return 0;
}

/* Priority ceiling of a PTHREAD_PRIO_PROTECT mutex: with one priority there
 * is nothing to raise. */
int
_sched_protect(int priority)
{
	if (priority != -1 && priority != 0) {
		errno = EINVAL;
		return -1;
	}
	return 0;
}

/* sched_yield() of a threaded process (libpthread; without threads the libc
 * stub returns at once).  A round trip to PM: the caller blocks, and on the
 * reply the kernel puts it at the back of its run queue, behind the other
 * ready threads. */
int
_sys_sched_yield(void)
{
	(void)_lwp_self();
	return 0;
}

/* The real call under its own name (<sched.h> maps sched_yield() to
 * __libc_thr_yield(), which libpthread provides and the thread stubs make
 * a no-op without threads; libpthread itself calls this name). */
#undef sched_yield
int
sched_yield(void)
{
	return _sys_sched_yield();
}
