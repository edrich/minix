#include "namespace.h"

#include <sys/cdefs.h>
#include <lib.h>

#include <string.h>
#include <assert.h>
#include <signal.h>
#include <string.h>
#include <sys/signal.h>
#include <machine/signal.h>
#if defined(__x86_64__)
#include <stddef.h>
#include <machine/frame.h>

/* The handler of an SA_SIGINFO signal got the interrupted context as a
 * ucontext_t, which it may have changed (to resume elsewhere, say): carry its
 * registers, signal mask and FPU state over into the sigcontext that the
 * kernel restores.  Segment registers and the system flags stay the kernel's.
 */
static void
uc_to_sc(struct sigcontext *scp)
{
  const struct sigframe_sigcontext_siginfo *fsp = (const struct sigframe_sigcontext_siginfo *)
	((char *)scp - offsetof(struct sigframe_sigcontext_siginfo, sf.sf_sc));
  const ucontext_t *uc = &fsp->sf_uc;
  const __greg_t *g = uc->uc_mcontext.__gregs;

  if (uc->uc_flags & _UC_CPU) {
	scp->sc_rdi = g[_REG_RDI];
	scp->sc_rsi = g[_REG_RSI];
	scp->sc_rdx = g[_REG_RDX];
	scp->sc_rcx = g[_REG_RCX];
	scp->sc_r8 = g[_REG_R8];
	scp->sc_r9 = g[_REG_R9];
	scp->sc_r10 = g[_REG_R10];
	scp->sc_r11 = g[_REG_R11];
	scp->sc_r12 = g[_REG_R12];
	scp->sc_r13 = g[_REG_R13];
	scp->sc_r14 = g[_REG_R14];
	scp->sc_r15 = g[_REG_R15];
	scp->sc_rbp = g[_REG_RBP];
	scp->sc_rbx = g[_REG_RBX];
	scp->sc_rax = g[_REG_RAX];
	scp->sc_rip = g[_REG_RIP];
	scp->sc_rflags = g[_REG_RFLAGS];
	scp->sc_rsp = g[_REG_RSP];
  }
  if (uc->uc_flags & _UC_SIGMASK)
	scp->sc_mask = uc->uc_sigmask;
  if (uc->uc_flags & _UC_FPU)
	memcpy(&scp->sc_fpu_state, &uc->uc_mcontext.__fpregs,
	    sizeof(uc->uc_mcontext.__fpregs));
}
#endif

int sigreturn(struct sigcontext *scp)
{
  sigset_t set;

  /* Each thread needs its own message: with a static one, threads returning
   * from handlers at once (on different CPUs) overwrite each other's request,
   * and PM restores the wrong context or rejects the call.  On the stack is
   * safe: PM's reply to a successful call arrives after the context has been
   * restored, but the kernel built the signal frame below the interrupted
   * stack pointer and its red zone, so it lands on dead stack; on failure the
   * handler's stack is still ours.
   */
  message m;

#if defined(__x86_64__)
  if (scp->sc_flags & SC_UCONTEXT)
	uc_to_sc(scp);
#endif

  /* Protect against race conditions by blocking all interrupts. */
  sigfillset(&set);		/* splhi */
  sigprocmask(SIG_SETMASK, &set, NULL);

  memset(&m, 0, sizeof(m));
  m.m_lc_pm_sigset.set = scp->sc_mask;
  m.m_lc_pm_sigset.ctx = (vir_bytes)scp;
  return(_syscall(PM_PROC_NR, PM_SIGRETURN, &m)); /* normally doesn't return */
}
