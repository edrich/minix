/* Threads (PLAN.md Phase 13): the _lwp_*(2) calls (PM) and
 * _lwp_makecontext(3).  A thread id is the thread's endpoint.
 *
 * No _SYSTEM here: errno values must stay positive.
 */
#include <sys/cdefs.h>
#include <lib.h>
#include "namespace.h"

#include <string.h>
#include <ucontext.h>
#include <lwp.h>
#include <sys/lwp.h>
#include <sys/lwpctl.h>
#include <errno.h>
#include <limits.h>
#include <time.h>

static int
lwpcall(int call, vir_bytes ptr, lwpid_t lid, int arg, int arg2,
    message *mp)
{
	message m;

	if (mp == NULL)
		mp = &m;
	memset(mp, 0, sizeof(*mp));
	mp->m_lc_pm_lwp.ptr = ptr;
	mp->m_lc_pm_lwp.lid = lid;
	mp->m_lc_pm_lwp.arg = arg;
	mp->m_lc_pm_lwp.arg2 = arg2;
	return _syscall(PM_PROC_NR, call, mp);
}

int
_lwp_create(const ucontext_t *ctx, unsigned long flags, lwpid_t *new_lwp)
{
	int r;

	if (flags & ~(unsigned long)LWP_DETACHED) {
		errno = EINVAL;		/* LWP_SUSPENDED: not yet */
		return -1;
	}
	if ((r = lwpcall(PM_LWP_CREATE, (vir_bytes)ctx, 0, (int)flags, 0,
	    NULL)) < 0)
		return -1;
	if (new_lwp != NULL)
		*new_lwp = (lwpid_t)r;
	return 0;
}

int
_lwp_exit(void)
{
	/* Returns only on failure. */
	return lwpcall(PM_LWP_EXIT, 0, 0, 0, 0, NULL);
}

lwpid_t
_lwp_self(void)
{
	return (lwpid_t)lwpcall(PM_LWP_SELF, 0, 0, 0, 0, NULL);
}

int
_lwp_wait(lwpid_t lid, lwpid_t *departed)
{
	int r;

	if ((r = lwpcall(PM_LWP_WAIT, 0, lid, 0, 0, NULL)) < 0)
		return -1;
	if (departed != NULL)
		*departed = (lwpid_t)r;
	return 0;
}

int
_lwp_detach(lwpid_t lid)
{
	return lwpcall(PM_LWP_DETACH, 0, lid, 0, 0, NULL);
}

int
_lwp_kill(lwpid_t lid, int sig)
{
	return lwpcall(PM_LWP_KILL, 0, lid, sig, 0, NULL);
}

int
_lwp_wakeup(lwpid_t lid)
{
	return lwpcall(PM_LWP_WAKEUP, 0, lid, 0, 0, NULL);
}

int
_lwp_suspend(lwpid_t lid)
{
	(void)lid;
	errno = ENOSYS;
	return -1;
}

int
_lwp_continue(lwpid_t lid)
{
	(void)lid;
	errno = ENOSYS;
	return -1;
}

void
_lwp_setprivate(void *p)
{
	(void)lwpcall(PM_LWP_SETPRIVATE, (vir_bytes)p, 0, 0, 0, NULL);
}

void *
_lwp_getprivate(void)
{
	message m;

	if (lwpcall(PM_LWP_GETPRIVATE, 0, 0, 0, 0, &m) < 0)
		return NULL;
	return (void *)m.m_pm_lc_lwp.ptr;
}

/* NetBSD maps a per-thread page the kernel updates with the CPU the thread
 * runs on; libpthread spins on a mutex while its owner is on a CPU.  MINIX
 * has no such page, even on SMP: every thread gets the same read-only answer
 * "not on a CPU".  libpthread therefore uses an interlocked mutex unlock. */
int
_lwp_ctl(int features, struct lwpctl **address)
{
	static lwpctl_t ctl = { .lc_curcpu = LWPCTL_CPU_NONE, .lc_pctr = 0 };

	if (features & ~(LWPCTL_FEATURE_CURCPU | LWPCTL_FEATURE_PCTR)) {
		errno = ENODEV;
		return -1;
	}
	*address = &ctl;
	return 0;
}

/* _lwp_park() in <lwp.h> is renamed to this (NetBSD 6 timespec ABI). */
int ___lwp_park60(clockid_t, int, const struct timespec *, lwpid_t,
    const void *, const void *);

int
___lwp_park60(clockid_t clock_id, int flags, const struct timespec *ts,
    lwpid_t unpark, const void *hint, const void *unparkhint)
{
	(void)hint;
	(void)unparkhint;
	return lwpcall(PM_LWP_PARK, (vir_bytes)ts, unpark, (int)clock_id,
	    flags, NULL);
}

int
_lwp_unpark(lwpid_t lid, const void *hint)
{
	(void)hint;
	return lwpcall(PM_LWP_UNPARK, 0, lid, 0, 0, NULL);
}

ssize_t
_lwp_unpark_all(const lwpid_t *targets, size_t ntargets, const void *hint)
{
	(void)hint;
	if (ntargets > INT_MAX) {
		errno = EINVAL;
		return -1;
	}
	return lwpcall(PM_LWP_UNPARK_ALL, (vir_bytes)targets, 0,
	    (int)ntargets, 0, NULL);
}

int
_lwp_setname(lwpid_t lid, const char *name)
{
	char buf[PROC_NAME_LEN];

	/* PM copies a fixed-size buffer. */
	strlcpy(buf, name, sizeof(buf));
	return lwpcall(PM_LWP_SETNAME, (vir_bytes)buf, lid, 0, 0, NULL);
}

int
_lwp_getname(lwpid_t lid, char *name, size_t len)
{
	if (len > INT_MAX)
		len = INT_MAX;
	return lwpcall(PM_LWP_GETNAME, (vir_bytes)name, lid, (int)len, 0,
	    NULL);
}

/* A thread's start function returns to __lwp_return, with the stack 8 (amd64)
 * or 4 (i386) bytes off the alignment the ABI promises at a function's
 * entry: it realigns the stack before C code (whose SSE stack stores need
 * it) runs.  Both are hidden, so the call needs no PLT (or %ebx).
 */
void __lwp_return(void) __attribute__((visibility("hidden")));
void __lwp_return_c(void) __attribute__((visibility("hidden"), noinline,
    noreturn, used));

void
__lwp_return_c(void)
{
	_lwp_exit();
	for (;;)
		;
}

#if defined(__x86_64__)
__asm__(".text\n"
	".p2align 4\n"
	".globl __lwp_return\n"
	".hidden __lwp_return\n"
	".type __lwp_return,@function\n"
	"__lwp_return:\n"
	"\tandq $-16, %rsp\n"
	"\tcall __lwp_return_c\n"
	"\thlt\n"
	".size __lwp_return, .-__lwp_return\n");
#elif defined(__i386__)
__asm__(".text\n"
	".p2align 4\n"
	".globl __lwp_return\n"
	".hidden __lwp_return\n"
	".type __lwp_return,@function\n"
	"__lwp_return:\n"
	"\tandl $-16, %esp\n"
	"\tcall __lwp_return_c\n"
	"\thlt\n"
	".size __lwp_return, .-__lwp_return\n");
#endif

void
_lwp_makecontext(ucontext_t *u, void (*start)(void *), void *arg,
    void *private, caddr_t stack_base, size_t stack_size)
{
	void **sp;

	/* Not getcontext(): that asks PM for the FPU state and signal mask.
	 * A new thread starts with a fresh FPU and only these registers.
	 */
	memset(u, 0, sizeof(*u));
	u->uc_flags = _UC_CPU;
	u->uc_link = NULL;
	u->uc_stack.ss_sp = stack_base;
	u->uc_stack.ss_size = stack_size;

#if defined(__x86_64__)
	u->uc_mcontext.__gregs[_REG_RIP] = (uintptr_t)start;
	sp = (void **)(((uintptr_t)(stack_base + stack_size)) & ~(uintptr_t)15);
	u->uc_mcontext.__gregs[_REG_RDI] = (__greg_t)arg;
	*--sp = (void *)__lwp_return;	/* start() returns into _lwp_exit() */
	u->uc_mcontext.__gregs[_REG_URSP] = (uintptr_t)sp;
#elif defined(__i386__)
	u->uc_mcontext.__gregs[_REG_EIP] = (uintptr_t)start;
	sp = (void **)((((uintptr_t)(stack_base + stack_size - 4)) &
	    ~(uintptr_t)15) + 4);
	*--sp = arg;
	*--sp = (void *)__lwp_return;
	u->uc_mcontext.__gregs[_REG_UESP] = (uintptr_t)sp;
#else
#error "_lwp_makecontext: unsupported architecture"
#endif

	u->uc_mcontext._mc_tlsbase = (uintptr_t)private;
	u->uc_flags |= _UC_TLSBASE;
}
