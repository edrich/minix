/* This file handles the EXEC system call.  It performs the work as follows:
 *    - see if the permissions allow the file to be executed
 *    - read the header and extract the sizes
 *    - fetch the initial args and environment from the user space
 *    - allocate the memory for the new process
 *    - copy the initial stack from PM to the process
 *    - read in the text and data segments and copy to the process
 *    - take care of setuid and setgid bits
 *    - fix up 'mproc' table
 *    - tell kernel about EXEC
 *    - save offset to initial argc (for procfs)
 *
 * The entry points into this file are:
 *   do_exec:	 perform the EXEC system call
 *   do_newexec: handle PM part of exec call after VFS
 *   do_execrestart: finish the special exec call for RS
 *   exec_restart: finish a regular exec call
 */

#include "pm.h"
#include <sys/stat.h>
#include <minix/callnr.h>
#include <minix/endpoint.h>
#include <minix/com.h>
#include <minix/vm.h>
#include <signal.h>
#include <libexec.h>
#include <sys/ptrace.h>
#include "mproc.h"

#define ESCRIPT	(-2000)	/* Returned by read_header for a #! script. */
#define PTRSIZE	sizeof(char *) /* Size of pointers in argv[] and envp[]. */

/*===========================================================================*
 *				do_exec					     *
 *===========================================================================*/
static void
exec_start(struct mproc *rmp, message *m_ptr, int type)
{
	message m;

	/* Forward call to VFS: to exec, or only to check (VFS_PM_EXEC_CHECK) */
	memset(&m, 0, sizeof(m));
	m.m_type = type;
	m.VFS_PM_ENDPT = rmp->mp_endpoint;
	m.VFS_PM_PATH = (void *)m_ptr->m_lc_pm_exec.name;
	m.VFS_PM_PATH_LEN = m_ptr->m_lc_pm_exec.namelen;
	m.VFS_PM_FRAME = (void *)m_ptr->m_lc_pm_exec.frame;
	m.VFS_PM_FRAME_LEN = m_ptr->m_lc_pm_exec.framelen;
	m.VFS_PM_PS_STR = m_ptr->m_lc_pm_exec.ps_str;

	tell_vfs(rmp, &m);
}

int
do_exec(void)
{
	struct mproc *rml = lwp_leader(mp);

	/* The new program starts with one thread (Phase 13): the others end
	 * first.  VFS checks first whether the exec can succeed: a failed
	 * exec leaves the process as it was, threads and all (it only ends
	 * them if it then fails for want of resources).  An exec from a
	 * thread other than the first runs on the first thread's slot, which
	 * holds the process.  The caller takes no signals meanwhile.
	 */
	if (rml->mp_nlwps > 0 || rml != mp) {
		if (rml->mp_flags & (LWP_DRAIN | EXITING))
			return SUSPEND;	/* the process is ending this thread */
		mp->mp_lwp_msg = m_in;
		mp->mp_sigmask2 = mp->mp_sigmask;
		sigfillset(&mp->mp_sigmask);
		exec_start(mp, &m_in, VFS_PM_EXEC_CHECK);
		return SUSPEND;
	}

	exec_start(mp, &m_in, VFS_PM_EXEC);

	/* Do not reply */
	return SUSPEND;
}

/*===========================================================================*
 *				lwp_exec_checked			     *
 *===========================================================================*/
void
lwp_exec_checked(struct mproc *rmp, int result)
{
/* VFS checked the exec of thread 'rmp' (do_exec).  If it can succeed, end
 * the process's other threads, then exec.
 */
	struct mproc *rml = lwp_leader(rmp);

	/* The process is ending this thread (exit, or an exec from another
	 * thread): it gets no reply.
	 */
	if ((rmp->mp_flags & (LWP_ENDING | EXITING)) ||
	    (rml->mp_flags & (LWP_DRAIN | EXITING)))
		return;

	if (result != OK) {
		rmp->mp_sigmask = rmp->mp_sigmask2;
		reply(rmp - mproc, result);
		check_pending(rmp);
		return;
	}

	if (lwp_drain(rml, rmp, 0, FALSE))
		lwp_exec_drained(rml);
}

/*===========================================================================*
 *				lwp_exec_drained			     *
 *===========================================================================*/
void
lwp_exec_drained(struct mproc *rml)
{
/* The other threads of process 'rml' have ended for an exec: run it on the
 * process's slot.  See exec_restart() for the calling thread.
 */
	struct mproc *caller;
	int slot;

	if (pm_isokendpt(rml->mp_lwp_caller, &slot) != OK)
		panic("lwp_exec_drained: no caller");
	caller = &mproc[slot];
	if (caller == rml) {
		rml->mp_sigmask = rml->mp_sigmask2;
		rml->mp_lwp_caller = NONE;
	}
	exec_start(rml, &caller->mp_lwp_msg, VFS_PM_EXEC);
}


/*===========================================================================*
 *				do_newexec				     *
 *===========================================================================*/
int do_newexec(void)
{
	int proc_e, proc_n, allow_setuid;
	vir_bytes ptr;
	struct mproc *rmp;
	struct exec_info args;
	int r;

	if (who_e != VFS_PROC_NR && who_e != RS_PROC_NR)
		return EPERM;

	proc_e= m_in.m_lexec_pm_exec_new.endpt;
	if (pm_isokendpt(proc_e, &proc_n) != OK) {
		panic("do_newexec: got bad endpoint: %d", proc_e);
	}
	rmp= &mproc[proc_n];
	ptr= m_in.m_lexec_pm_exec_new.ptr;
	r= sys_datacopy(who_e, ptr, SELF, (vir_bytes)&args, sizeof(args));
	if (r != OK)
		panic("do_newexec: sys_datacopy failed: %d", r);

	allow_setuid = 0;	/* Do not allow setuid execution */
	rmp->mp_flags &= ~TAINTED;	/* By default not tainted */

	if (rmp->mp_tracer == NO_TRACER) {
		/* Okay, setuid execution is allowed */
		allow_setuid = 1;
	}

	if (allow_setuid && args.allow_setuid) {
		rmp->mp_effuid = args.new_uid;
		rmp->mp_effgid = args.new_gid;
	}

	/* Always update the saved user and group ID at this point. */
	rmp->mp_svuid = rmp->mp_effuid;
	rmp->mp_svgid = rmp->mp_effgid;

	/* A process is considered 'tainted' when it's executing with
	 * setuid or setgid bit set, or when the real{u,g}id doesn't
	 * match the eff{u,g}id, respectively. */
	if (allow_setuid && args.allow_setuid) {
		/* Program has setuid and/or setgid bits set */
		rmp->mp_flags |= TAINTED;
	} else if (rmp->mp_effuid != rmp->mp_realuid ||
		   rmp->mp_effgid != rmp->mp_realgid) {
		rmp->mp_flags |= TAINTED;
	}

	/* System will save command line for debugging, ps(1) output, etc. */
	strncpy(rmp->mp_name, args.progname, PROC_NAME_LEN-1);
	rmp->mp_name[PROC_NAME_LEN-1] = '\0';

	/* Save offset to initial argc (for procfs) */
	rmp->mp_frame_addr = (vir_bytes) args.stack_high - args.frame_len;
	rmp->mp_frame_len = args.frame_len;

	/* Kill process if something goes wrong after this point. */
	rmp->mp_flags |= PARTIAL_EXEC;

	mp->mp_reply.m_pm_lexec_exec_new.suid = (allow_setuid && args.allow_setuid);

	return r;
}

/*===========================================================================*
 *				do_execrestart				     *
 *===========================================================================*/
int do_execrestart(void)
{
	int proc_e, proc_n, result;
	struct mproc *rmp;
	vir_bytes pc, ps_str;

	if (who_e != RS_PROC_NR)
		return EPERM;

	proc_e = m_in.m_rs_pm_exec_restart.endpt;
	if (pm_isokendpt(proc_e, &proc_n) != OK) {
		panic("do_execrestart: got bad endpoint: %d", proc_e);
	}
	rmp = &mproc[proc_n];
	result = m_in.m_rs_pm_exec_restart.result;
	pc = m_in.m_rs_pm_exec_restart.pc;
	ps_str = m_in.m_rs_pm_exec_restart.ps_str;

	exec_restart(rmp, result, pc, rmp->mp_frame_addr, ps_str);

	return OK;
}

/*===========================================================================*
 *				exec_restart				     *
 *===========================================================================*/
void exec_restart(struct mproc *rmp, int result, vir_bytes pc, vir_bytes sp,
       vir_bytes ps_str)
{
	int r, sn, slot;
	struct mproc *caller = NULL;

	/* An exec from another thread (lwp_exec_drained) runs on this slot. */
	if (rmp->mp_lwp_caller != NONE &&
	    pm_isokendpt(rmp->mp_lwp_caller, &slot) == OK && slot != rmp - mproc)
		caller = &mproc[slot];
	rmp->mp_lwp_caller = NONE;

	if (result != OK)
	{
		if (rmp->mp_flags & PARTIAL_EXEC)
		{
			/* Use SIGKILL to signal that something went wrong */
			sys_kill(rmp->mp_endpoint, SIGKILL);
			return;
		}
		if (caller != NULL) {
			/* The calling thread goes on; the first thread stays
			 * ended (LEADER_EXITED), as do the others.
			 */
			caller->mp_sigmask = caller->mp_sigmask2;
			reply(caller-mproc, result);
			check_pending(caller);
			return;
		}
		reply(rmp-mproc, result);
		return;
	}

	rmp->mp_flags &= ~PARTIAL_EXEC;

	if (caller != NULL) {
		/* The process runs the new program on its own slot, with the
		 * calling thread's signal mask; the calling thread ends.
		 */
		rmp->mp_sigmask = caller->mp_sigmask2;
		rmp->mp_flags &= ~(LEADER_EXITED | UNPAUSED);
		lwp_end_detached(caller);
	}

	/* Fix 'mproc' fields, tell kernel that exec is done, reset caught
	 * sigs and the alternate signal stack.
	 */
	rmp->mp_ss_sp = 0;
	rmp->mp_ss_size = 0;
	for (sn = 1; sn < _NSIG; sn++) {
		if (sigismember(&rmp->mp_catch, sn)) {
			sigdelset(&rmp->mp_catch, sn);
			rmp->mp_sigact[sn].sa_handler = SIG_DFL;
			sigemptyset(&rmp->mp_sigact[sn].sa_mask);
		}
	}

	/* Cause a signal if this process is traced.
	 * Do this before making the process runnable again!
	 */
	if (rmp->mp_tracer != NO_TRACER && !(rmp->mp_trace_flags & TO_NOEXEC))
	{
		sn = (rmp->mp_trace_flags & TO_ALTEXEC) ? SIGSTOP : SIGTRAP;

		check_sig(rmp->mp_pid, sn, FALSE /* ksig */);
	}

	/* Call kernel to exec with SP and PC set by VFS. */
	r = sys_exec(rmp->mp_endpoint, sp, (vir_bytes)rmp->mp_name, pc, ps_str);
	if (r != OK) panic("sys_exec failed: %d", r);

	/* The first thread was stopped for an exec from another thread. */
	if (caller != NULL && (rmp->mp_flags & PROC_STOPPED) &&
	    !(rmp->mp_flags & TRACE_STOPPED)) {
		if ((r = sys_resume(rmp->mp_endpoint)) != OK)
			panic("exec_restart: sys_resume failed: %d", r);
		rmp->mp_flags &= ~PROC_STOPPED;
	}
}

