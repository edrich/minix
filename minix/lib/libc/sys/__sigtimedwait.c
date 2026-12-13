/* ____sigtimedwait50: the system call under sigtimedwait(2), sigwait(3)
 * and sigwaitinfo(2) (NetBSD's wrappers in lib/libc/sys).  PM returns the
 * signal number; siginfo carries only si_signo and SI_USER.
 */
#include <sys/cdefs.h>
#include <lib.h>
#include "namespace.h"

#include <string.h>
#include <signal.h>
#include <time.h>

int
__sigtimedwait(const sigset_t * __restrict set, siginfo_t * __restrict info,
    struct timespec * __restrict timeout)
{
	message m;
	int r;

	memset(&m, 0, sizeof(m));
	m.m_lc_pm_sigwait.set = *set;
	m.m_lc_pm_sigwait.timeout = (vir_bytes)timeout;
	r = _syscall(PM_PROC_NR, PM_SIGTIMEDWAIT, &m);
	if (r > 0 && info != NULL) {
		memset(info, 0, sizeof(*info));
		info->si_signo = r;
		info->si_code = SI_USER;
	}
	return r;
}
