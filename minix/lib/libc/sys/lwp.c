/* Threads (PLAN.md Phase 13): _lwp_create(2), _lwp_exit(2), _lwp_self(2)
 * and _lwp_makecontext(3).  A thread id is the thread's endpoint.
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
#include <errno.h>

int
_lwp_create(const ucontext_t *ctx, unsigned long flags, lwpid_t *new_lwp)
{
	message m;
	int r;

	/* No join and no suspended start yet (13.2). */
	if (flags & ~LWP_DETACHED) {
		errno = EINVAL;
		return -1;
	}

	memset(&m, 0, sizeof(m));
	m.m_lc_pm_lwp_create.ctx = (vir_bytes)ctx;
	if ((r = _syscall(PM_PROC_NR, PM_LWP_CREATE, &m)) < 0)
		return -1;
	if (new_lwp != NULL)
		*new_lwp = (lwpid_t)r;
	return 0;
}

int
_lwp_exit(void)
{
	message m;

	/* Returns only on failure: the process's first thread cannot leave
	 * other threads behind yet.
	 */
	memset(&m, 0, sizeof(m));
	return _syscall(PM_PROC_NR, PM_LWP_EXIT, &m);
}

lwpid_t
_lwp_self(void)
{
	message m;

	memset(&m, 0, sizeof(m));
	return (lwpid_t)_syscall(PM_PROC_NR, PM_LWP_SELF, &m);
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
