#include <sys/cdefs.h>
#include "namespace.h"
#include <lib.h>

#include <string.h>
#include <errno.h>
#include <signal.h>

/*
 * sigaltstack(2): the calling thread's alternate signal stack, kept by PM.
 * PM does not know the stack pointer, so whether the thread runs on the
 * stack (SS_ONSTACK; it may not change the stack then) is found out here.
 */
int
sigaltstack(const stack_t * __restrict ss, stack_t * __restrict oss)
{
	message m;
	vir_bytes sp, base, size;
	int onstack;

	memset(&m, 0, sizeof(m));
	if (_syscall(PM_PROC_NR, PM_SIGALTSTACK, &m) < 0)
		return -1;
	base = m.m_pm_lc_sigaltstack.sp;
	size = m.m_pm_lc_sigaltstack.size;
	sp = (vir_bytes)&m;
	onstack = !(m.m_pm_lc_sigaltstack.flags & SS_DISABLE) &&
	    sp > base && sp <= base + size;

	if (oss != NULL) {
		oss->ss_sp = (void *)base;
		oss->ss_size = size;
		oss->ss_flags = m.m_pm_lc_sigaltstack.flags |
		    (onstack ? SS_ONSTACK : 0);
	}

	if (ss == NULL)
		return 0;
	if (onstack) {
		errno = EPERM;
		return -1;
	}

	memset(&m, 0, sizeof(m));
	m.m_lc_pm_sigaltstack.sp = (vir_bytes)ss->ss_sp;
	m.m_lc_pm_sigaltstack.size = ss->ss_size;
	m.m_lc_pm_sigaltstack.flags = ss->ss_flags;
	m.m_lc_pm_sigaltstack.set = 1;
	return _syscall(PM_PROC_NR, PM_SIGALTSTACK, &m) < 0 ? -1 : 0;
}

#if defined(__minix) && defined(__weak_alias)
__weak_alias(sigaltstack, __sigaltstack14)
#endif
