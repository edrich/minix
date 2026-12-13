/* The kernel call that is implemented in this file:
 *	m_type: SYS_SIGSEND
 *
 * The parameters for this kernel call are:
 * 	m_sigcalls.endpt	# process to call signal handler
 *	m_sigcalls.sigctx	# pointer to sigcontext structure
 *
 */

#include "kernel/system.h"
#include <signal.h>
#include <string.h>

#if USE_SIGSEND

#if defined(__x86_64__)
/*===========================================================================*
 *			      fill_siginfo				     *
 *===========================================================================*/
static void fill_siginfo(struct proc *rp, int signo, int fpe_code,
	siginfo_t *si)
{
/* The siginfo_t of an SA_SIGINFO handler.  Only a signal raised by a fault of
 * the process itself (see p_fault) has details.
 */
  memset(si, 0, sizeof(*si));
  si->si_signo = signo;
  if (rp->p_fault.sig != signo) {
	si->si_code = SI_NOINFO;
	return;
  }
  si->si_trap = rp->p_fault.trapno;
  si->si_trap2 = rp->p_fault.err;

  switch (signo) {
  case SIGSEGV:
	if (rp->p_fault.trapno == PAGE_FAULT_VECTOR) {
		/* Error code bit 0: the page was present (protection). */
		si->si_code = (rp->p_fault.err & 1) ? SEGV_ACCERR : SEGV_MAPERR;
		si->si_addr = (void *) rp->p_fault.addr;
	} else
		si->si_code = SEGV_ACCERR;	/* e.g. #GP: no address */
	break;
  case SIGBUS:
	si->si_code = (rp->p_fault.trapno == ALIGNMENT_CHECK_VECTOR) ?
	    BUS_ADRALN : BUS_OBJERR;
	si->si_addr = (void *) rp->p_fault.addr;
	break;
  case SIGFPE:
	if (rp->p_fault.trapno == DIVIDE_VECTOR)
		si->si_code = FPE_INTDIV;
	else if (rp->p_fault.trapno == OVERFLOW_VECTOR)
		si->si_code = FPE_INTOVF;
	else
		si->si_code = fpe_code ? fpe_code : FPE_FLTINV;
	si->si_addr = (void *) rp->p_fault.addr;
	break;
  case SIGILL:
	si->si_code = (rp->p_fault.trapno == INVAL_OP_VECTOR) ?
	    ILL_ILLOPC : ILL_PRVOPC;
	si->si_addr = (void *) rp->p_fault.addr;
	break;
  case SIGTRAP:
	si->si_code = (rp->p_fault.trapno == BREAKPOINT_VECTOR) ?
	    TRAP_BRKPT : TRAP_TRACE;
	si->si_addr = (void *) rp->p_fault.addr;
	break;
  default:
	si->si_code = SI_NOINFO;
  }
}

/*===========================================================================*
 *			      fill_ucontext				     *
 *===========================================================================*/
static void fill_ucontext(ucontext_t *uc, const struct sigcontext *sc,
	const struct sigmsg *smsg, int onstack)
{
/* The ucontext_t of an SA_SIGINFO handler: the interrupted context. */
  __greg_t *g = uc->uc_mcontext.__gregs;

  memset(uc, 0, sizeof(*uc));
  uc->uc_flags = _UC_SIGMASK | _UC_STACK | _UC_CPU;
  uc->uc_sigmask = smsg->sm_mask;
  uc->uc_stack.ss_sp = (void *) smsg->sm_ss_sp;
  uc->uc_stack.ss_size = smsg->sm_ss_size;
  uc->uc_stack.ss_flags = (smsg->sm_ss_flags & SS_DISABLE) ? SS_DISABLE :
	(onstack ? SS_ONSTACK : 0);

  g[_REG_RDI] = sc->sc_rdi;
  g[_REG_RSI] = sc->sc_rsi;
  g[_REG_RDX] = sc->sc_rdx;
  g[_REG_RCX] = sc->sc_rcx;
  g[_REG_R8] = sc->sc_r8;
  g[_REG_R9] = sc->sc_r9;
  g[_REG_R10] = sc->sc_r10;
  g[_REG_R11] = sc->sc_r11;
  g[_REG_R12] = sc->sc_r12;
  g[_REG_R13] = sc->sc_r13;
  g[_REG_R14] = sc->sc_r14;
  g[_REG_R15] = sc->sc_r15;
  g[_REG_RBP] = sc->sc_rbp;
  g[_REG_RBX] = sc->sc_rbx;
  g[_REG_RAX] = sc->sc_rax;
  g[_REG_TRAPNO] = sc->sc_trapno;
  g[_REG_ERR] = sc->sc_err;
  g[_REG_RIP] = sc->sc_rip;
  g[_REG_CS] = sc->sc_cs;
  g[_REG_RFLAGS] = sc->sc_rflags;
  g[_REG_RSP] = sc->sc_rsp;
  g[_REG_SS] = sc->sc_ss;
  uc->uc_mcontext.mc_magic = MCF_MAGIC;	/* setcontext(3) accepts it */

  if (sc->sc_flags & MF_FPU_INITIALIZED) {
	memcpy(&uc->uc_mcontext.__fpregs, &sc->sc_fpu_state,
	    sizeof(uc->uc_mcontext.__fpregs));
	uc->uc_mcontext.mc_flags = _MC_FPU_SAVED;
	uc->uc_flags |= _UC_FPU;
  }
}
#endif /* __x86_64__ */

/*===========================================================================*
 *			      do_sigsend				     *
 *===========================================================================*/
int do_sigsend(struct proc * caller, message * m_ptr)
{
/* Handle sys_sigsend, POSIX-style signal handling. */

  struct sigmsg smsg;
  register struct proc *rp;
#if defined(__x86_64__)
  /* With the FPU state and, for SA_SIGINFO, a ucontext_t this is too big for
   * the kernel stack.  Kernel calls do not run concurrently.
   */
  static struct sigframe_sigcontext_siginfo frs;
#define fr (frs.sf)
  struct sigframe_sigcontext_siginfo *fsp;
  int siginfo;
  size_t frsize;
#else
  struct sigframe_sigcontext fr;
#endif
  struct sigframe_sigcontext *frp;
  vir_bytes sp, base;
  int proc_nr, r, onstack;
#if defined(__i386__) || defined(__x86_64__)
  reg_t new_fp;
#endif

  if (!isokendpt(m_ptr->m_sigcalls.endpt, &proc_nr)) return EINVAL;
  if (iskerneln(proc_nr)) return EPERM;
  rp = proc_addr(proc_nr);

  /* Get the sigmsg structure into our address space.  */
  if ((r = data_copy_vmcheck(caller, caller->p_endpoint,
		(vir_bytes)m_ptr->m_sigcalls.sigctx, KERNEL,
		(vir_bytes)&smsg, (phys_bytes) sizeof(struct sigmsg))) != OK)
	return r;

  /* WARNING: the following code may be run more than once even for a single
   * signal delivery. Do not change registers here. See the comment below.
   */

  /* Compute the user stack pointer where sigframe will start.  A handler
   * installed with SA_ONSTACK runs on the alternate signal stack
   * (sigaltstack(2)), if there is one and the process is not on it already.
   */
  smsg.sm_stkptr = arch_get_sp(rp);
  sp = smsg.sm_stkptr;
  onstack = !(smsg.sm_ss_flags & SS_DISABLE) && sp > smsg.sm_ss_sp &&
	sp <= smsg.sm_ss_sp + smsg.sm_ss_size;
  base = sp;
  if ((smsg.sm_flags & SA_ONSTACK) && !(smsg.sm_ss_flags & SS_DISABLE) &&
	!onstack)
	base = smsg.sm_ss_sp + smsg.sm_ss_size;

  frp = (struct sigframe_sigcontext *) base - 1;
#if defined(__x86_64__)
  /* Stay clear of the 128-byte red zone below the stack pointer that the
   * interrupted code may be using, and have the handler start with the
   * stack aligned as the ABI prescribes for function entry: 8 bytes (the
   * return address, sf_ra_sigreturn) below a 16 byte boundary.  An SA_SIGINFO
   * handler's frame has its siginfo_t and ucontext_t above that.
   */
  siginfo = (smsg.sm_flags & SA_SIGINFO) != 0;
  frsize = siginfo ? sizeof(struct sigframe_sigcontext_siginfo) :
	sizeof(struct sigframe_sigcontext);
  frp = (struct sigframe_sigcontext *) (((base - (base == sp ? 128 : 0) -
	frsize) & ~(vir_bytes)0xf) - 8);
  fsp = (struct sigframe_sigcontext_siginfo *) frp;
#endif

  /* Copy the registers to the sigcontext structure. */
  memset(&fr, 0, sizeof(fr));
  fr.sf_scp = &frp->sf_sc;

#if defined(__i386__)
  fr.sf_sc.sc_gs = rp->p_reg.gs;
  fr.sf_sc.sc_fs = rp->p_reg.fs;
  fr.sf_sc.sc_es = rp->p_reg.es;
  fr.sf_sc.sc_ds = rp->p_reg.ds;
  fr.sf_sc.sc_edi = rp->p_reg.di;
  fr.sf_sc.sc_esi = rp->p_reg.si;
  fr.sf_sc.sc_ebp = rp->p_reg.fp;
  fr.sf_sc.sc_ebx = rp->p_reg.bx;
  fr.sf_sc.sc_edx = rp->p_reg.dx;
  fr.sf_sc.sc_ecx = rp->p_reg.cx;
  fr.sf_sc.sc_eax = rp->p_reg.retreg;
  fr.sf_sc.sc_eip = rp->p_reg.pc;
  fr.sf_sc.sc_cs = rp->p_reg.cs;
  fr.sf_sc.sc_eflags = rp->p_reg.psw;
  fr.sf_sc.sc_esp = rp->p_reg.sp;
  fr.sf_sc.sc_ss = rp->p_reg.ss;
  fr.sf_fp = rp->p_reg.fp;
  fr.sf_signum = smsg.sm_signo;
  new_fp = (reg_t) &frp->sf_fp;
  fr.sf_scpcopy = fr.sf_scp;
  fr.sf_ra_sigreturn = smsg.sm_sigreturn;
  fr.sf_ra= rp->p_reg.pc;

  fr.sf_sc.trap_style = rp->p_seg.p_kern_trap_style;

  if (fr.sf_sc.trap_style == KTS_NONE) {
  	printf("do_sigsend: sigsend an unsaved process\n");
	return EINVAL;
  }

  if (proc_used_fpu(rp)) {
	/* save the FPU context before saving it to the sig context */
	save_fpu(rp);
	memcpy(&fr.sf_sc.sc_fpu_state, rp->p_seg.fpu_state, FPU_XFP_SIZE);
  }
#endif

#if defined(__x86_64__)
  fr.sf_sc.sc_r15 = rp->p_reg.r15;
  fr.sf_sc.sc_r14 = rp->p_reg.r14;
  fr.sf_sc.sc_r13 = rp->p_reg.r13;
  fr.sf_sc.sc_r12 = rp->p_reg.r12;
  fr.sf_sc.sc_r11 = rp->p_reg.r11;
  fr.sf_sc.sc_r10 = rp->p_reg.r10;
  fr.sf_sc.sc_r9 = rp->p_reg.r9;
  fr.sf_sc.sc_r8 = rp->p_reg.r8;
  fr.sf_sc.sc_rdi = rp->p_reg.di;
  fr.sf_sc.sc_rsi = rp->p_reg.si;
  fr.sf_sc.sc_rbp = rp->p_reg.fp;
  fr.sf_sc.sc_rbx = rp->p_reg.bx;
  fr.sf_sc.sc_rdx = rp->p_reg.dx;
  fr.sf_sc.sc_rcx = rp->p_reg.cx;
  fr.sf_sc.sc_rax = rp->p_reg.retreg;
  fr.sf_sc.sc_rip = rp->p_reg.pc;
  fr.sf_sc.sc_cs = rp->p_reg.cs;
  fr.sf_sc.sc_rflags = rp->p_reg.psw;
  fr.sf_sc.sc_rsp = rp->p_reg.sp;
  fr.sf_sc.sc_ss = rp->p_reg.ss;
  fr.sf_fp = rp->p_reg.fp;
  fr.sf_signum = smsg.sm_signo;
  new_fp = (reg_t) &frp->sf_fp;
  fr.sf_scpcopy = fr.sf_scp;
  fr.sf_ra_sigreturn = smsg.sm_sigreturn;
  fr.sf_ra= rp->p_reg.pc;

  fr.sf_sc.trap_style = rp->p_seg.p_kern_trap_style;

  if (fr.sf_sc.trap_style == KTS_NONE) {
  	printf("do_sigsend: sigsend an unsaved process\n");
	return EINVAL;
  }

  if (proc_used_fpu(rp)) {
	/* save the FPU context before saving it to the sig context */
	save_fpu(rp);
	memcpy(&fr.sf_sc.sc_fpu_state, rp->p_seg.fpu_state, FPU_XFP_SIZE);
  }
#endif

#if defined(__arm__)
  fr.sf_sc.sc_spsr = rp->p_reg.psr;
  fr.sf_sc.sc_r0 = rp->p_reg.retreg;
  fr.sf_sc.sc_r1 = rp->p_reg.r1;
  fr.sf_sc.sc_r2 = rp->p_reg.r2;
  fr.sf_sc.sc_r3 = rp->p_reg.r3;
  fr.sf_sc.sc_r4 = rp->p_reg.r4;
  fr.sf_sc.sc_r5 = rp->p_reg.r5;
  fr.sf_sc.sc_r6 = rp->p_reg.r6;
  fr.sf_sc.sc_r7 = rp->p_reg.r7;
  fr.sf_sc.sc_r8 = rp->p_reg.r8;
  fr.sf_sc.sc_r9 = rp->p_reg.r9;
  fr.sf_sc.sc_r10 = rp->p_reg.r10;
  fr.sf_sc.sc_r11 = rp->p_reg.fp;
  fr.sf_sc.sc_r12 = rp->p_reg.r12;
  fr.sf_sc.sc_usr_sp = rp->p_reg.sp;
  fr.sf_sc.sc_usr_lr = rp->p_reg.lr;
  fr.sf_sc.sc_svc_lr = 0;	/* ? */
  fr.sf_sc.sc_pc = rp->p_reg.pc;	/* R15 */
#endif

  /* Finish the sigcontext initialization. */
  fr.sf_sc.sc_mask = smsg.sm_mask;
  fr.sf_sc.sc_flags = rp->p_misc_flags & MF_FPU_INITIALIZED;
  fr.sf_sc.sc_magic = SC_MAGIC;

  /* Initialize the sigframe structure. */
  fpu_sigcontext(rp, &fr, &fr.sf_sc);

#if defined(__x86_64__)
  fr.sf_sc.sc_onstack = onstack;
  if (rp->p_fault.sig == smsg.sm_signo) {
	fr.sf_sc.sc_trapno = rp->p_fault.trapno;
	fr.sf_sc.sc_err = rp->p_fault.err;
  }
  if (siginfo) {
	fill_siginfo(rp, smsg.sm_signo, fr.sf_code, &frs.sf_si);
	fill_ucontext(&frs.sf_uc, &fr.sf_sc, &smsg, onstack);
	fr.sf_sc.sc_flags |= SC_UCONTEXT;
  }

  /* Copy the sigframe structure to the user's stack. */
  if ((r = data_copy_vmcheck(caller, KERNEL, (vir_bytes)&frs,
		m_ptr->m_sigcalls.endpt, (vir_bytes)frp,
		(vir_bytes)frsize)) != OK)
      return r;
#else
  /* Copy the sigframe structure to the user's stack. */
  if ((r = data_copy_vmcheck(caller, KERNEL, (vir_bytes)&fr,
		m_ptr->m_sigcalls.endpt, (vir_bytes)frp,
		(vir_bytes)sizeof(struct sigframe_sigcontext))) != OK)
      return r;
#endif

  /* WARNING: up to the statement above, the code may run multiple times, since
   * copying out the frame/context may fail with VMSUSPEND the first time. For
   * that reason, changes to process registers *MUST* be deferred until after
   * this last copy -- otherwise, these changes will be made several times,
   * possibly leading to corrupted process state.
   */

  /* Reset user registers to execute the signal handler. */
  rp->p_reg.sp = (reg_t) frp;
  rp->p_reg.pc = (reg_t) smsg.sm_sighandler;

#if defined(__i386__)
  rp->p_reg.fp = new_fp;
#elif defined(__x86_64__)
  rp->p_reg.fp = new_fp;
  /* pass signal handler parameters in registers */
  rp->p_reg.di = (reg_t) smsg.sm_signo;
  if (siginfo) {
	rp->p_reg.si = (reg_t) &fsp->sf_si;
	rp->p_reg.dx = (reg_t) &fsp->sf_uc;
  } else {
	rp->p_reg.si = (reg_t) fr.sf_code;
	rp->p_reg.dx = (reg_t) fr.sf_scp;
  }
#elif defined(__arm__)
  /* use the ARM link register to set the return address from the signal
   * handler
   */
  rp->p_reg.lr = (reg_t) smsg.sm_sigreturn;
  if(rp->p_reg.lr & 1) { printf("sigsend: LSB LR makes no sense.\n"); }

  /* pass signal handler parameters in registers */
  rp->p_reg.retreg = (reg_t) smsg.sm_signo;
  rp->p_reg.r1 = 0;	/* sf_code */
  rp->p_reg.r2 = (reg_t) fr.sf_scp;
  rp->p_misc_flags |= MF_CONTEXT_SET;
#endif

  /* The fault behind the signal has been reported. */
  if (rp->p_fault.sig == smsg.sm_signo)
	rp->p_fault.sig = 0;

  /* Signal handler should get clean FPU. */
  rp->p_misc_flags &= ~MF_FPU_INITIALIZED;

  if(!RTS_ISSET(rp, RTS_PROC_STOP)) {
	printf("system: warning: sigsend a running process\n");
	printf("caller stack: ");
	proc_stacktrace(caller);
  }

  return OK;
}
#if defined(__x86_64__)
#undef fr
#endif

#endif /* USE_SIGSEND */

