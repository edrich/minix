#ifndef __VFS_FPROC_H__
#define __VFS_FPROC_H__

#include "threads.h"

#include <sys/select.h>
#include <minix/safecopies.h>
#include <minix/sef.h>

/* This is the per-process information.  A slot is reserved for each potential
 * process. Thus NR_PROCS must be the same as in the kernel. It is not
 * possible or even necessary to tell when a slot is free here.
 *
 * A thread (PLAN.md Phase 13) has a slot of its own, for its own blocked call,
 * worker and pending work, but shares the per-process part (struct
 * fproc_proc: pid, directories, file descriptors, credentials, ...) with its
 * process: fp_grp points to the slot holding it, which is the slot itself for
 * a process and the first thread's slot for a thread.  The macros below make
 * rfp->fp_filp etc. go through fp_grp, so most code need not care.  Code that
 * walks the whole table and works on processes (not slots) must skip thread
 * slots (fp_grp != the slot): it would see their process more than once.
 */
#define LOCK_DEBUG 0

struct fproc_proc {
  pid_t fpp_pid;			/* process id */

  struct vnode *fpp_wd;		/* working directory; NULL during reboot */
  struct vnode *fpp_rd;		/* root directory; NULL during reboot */

  struct filp *fpp_filp[OPEN_MAX];/* the file descriptor table (free if NULL) */
  fd_set fpp_cloexec_set;	/* bit map for POSIX Table 6-2 FD_CLOEXEC */

  dev_t fpp_tty;			/* major/minor of controlling tty */
  int fpp_sesldr;		/* set if process is session leader */

  uid_t fpp_realuid;		/* real user id */
  uid_t fpp_effuid;		/* effective user id */
  gid_t fpp_realgid;		/* real group id */
  gid_t fpp_effgid;		/* effective group id */
  int fpp_ngroups;		/* number of supplemental groups */
  gid_t fpp_sgroups[NGROUPS_MAX];/* supplemental groups */
  mode_t fpp_umask;		/* mask set by umask system call */

  char fpp_name[PROC_NAME_LEN];	/* Last exec() */
};

EXTERN struct fproc {
  unsigned fp_flags;

  endpoint_t fp_endpoint;	/* kernel endpoint number of this process */
  struct fproc *fp_grp;		/* the slot with the process's part */
  struct fproc_proc fp_p;	/* the process's part, if fp_grp is this */

  int fp_blocked_on;		/* what is it blocked on */
  union ixfer_fp_u {		/* state per blocking type */
	struct {			/* FP_BLOCKED_ON_PIPE */
		int callnr;		/* user call: VFS_READ or VFS_WRITE */
		int fd;			/* file descriptor for blocking call */
		vir_bytes buf;		/* user buffer address */
		size_t nbytes;		/* number of bytes left */
		size_t cum_io;		/* partial (write) result byte count */
	} u_pipe;
	struct {			/* FP_BLOCKED_ON_POPEN */
		int fd;			/* file descriptor for blocking call */
	} u_popen;
	struct {			/* FP_BLOCKED_ON_FLOCK */
		int fd;			/* file descriptor for blocking call */
		int cmd;		/* fcntl command, always F_SETLKW */
		vir_bytes arg;		/* user address of flock structure */
	} u_flock;
	/* nothing for FP_BLOCKED_ON_SELECT for now */
	struct {			/* FP_BLOCKED_ON_CDEV */
		dev_t dev;		/* device number for blocking call */
		endpoint_t endpt;	/* driver endpoint */
		cp_grant_id_t grant;	/* data grant */
		int nonblock;		/* a nonblocking read or write */
	} u_cdev;
	struct {			/* FP_BLOCKED_ON_SDEV */
		dev_t dev;		/* socket number for blocking call */
		int callnr;		/* user call: a VFS_ socket call */
		cp_grant_id_t grant[3];	/* data grant(s) */
		union ixfer_u_aux {
			int fd;		/* listener file descr. (VFS_ACCEPT) */
			vir_bytes buf;	/* user buffer address (VFS_RECVMSG) */
		} aux;			/* call-specific auxiliary data */
		int accflags;		/* VFS_ACCEPT: O_ flags of the new fd,
					 * or -1: those of the listener */
	} u_sdev;
  } fp_u;

  mutex_t fp_lock;		/* mutex to lock fproc object */
  struct worker_thread *fp_worker;/* active worker thread, or NULL */
  void (*fp_func)(void);		/* handler function for pending work */
  message fp_msg;		/* pending or active message from process */
  message fp_pm_msg;		/* pending/active postponed PM request */
#if LOCK_DEBUG
  int fp_vp_rdlocks;		/* number of read-only locks on vnodes */
  int fp_vmnt_rdlocks;		/* number of read-only locks on vmnts */
#endif
} fproc[NR_PROCS];

/* The per-process part, through the process's slot (see above).  Users of a
 * copy of the table outside VFS (IS) define FPROC_RAW and use fp_p.
 */
#ifndef FPROC_RAW
#define fp_pid          fp_grp->fp_p.fpp_pid
#define fp_wd           fp_grp->fp_p.fpp_wd
#define fp_rd           fp_grp->fp_p.fpp_rd
#define fp_filp         fp_grp->fp_p.fpp_filp
#define fp_cloexec_set  fp_grp->fp_p.fpp_cloexec_set
#define fp_tty          fp_grp->fp_p.fpp_tty
#define fp_sesldr       fp_grp->fp_p.fpp_sesldr
#define fp_realuid      fp_grp->fp_p.fpp_realuid
#define fp_effuid       fp_grp->fp_p.fpp_effuid
#define fp_realgid      fp_grp->fp_p.fpp_realgid
#define fp_effgid       fp_grp->fp_p.fpp_effgid
#define fp_ngroups      fp_grp->fp_p.fpp_ngroups
#define fp_sgroups      fp_grp->fp_p.fpp_sgroups
#define fp_umask        fp_grp->fp_p.fpp_umask
#define fp_name         fp_grp->fp_p.fpp_name
#endif

/* Is this slot a thread of a process (not its first)? */
#define fp_is_lwp(rfp)	((rfp)->fp_grp != (rfp))

/* Shortcuts for block state union substructures. */
#define fp_pipe		fp_u.u_pipe
#define fp_popen	fp_u.u_popen
#define fp_flock	fp_u.u_flock
#define fp_cdev		fp_u.u_cdev
#define fp_sdev		fp_u.u_sdev

/* fp_flags */
#define FP_NOFLAGS	 0000
#define FP_SRV_PROC	 0001	/* Set if process is a service */
#define FP_REVIVED	 0002	/* Indicates process is being revived */
/* 0004 was FP_SESLDR, now fp_sesldr (per process) */
#define FP_PENDING	 0010	/* Set if process has pending work */
#define FP_EXITING	 0020	/* Set if process is exiting */
#define FP_PM_WORK	 0040	/* Set if process has a postponed PM request */

/* Field values. */
#define NOT_REVIVING       0xC0FFEEE	/* process is not being revived */
#define REVIVING           0xDEEAD	/* process is being revived from suspension */
#define PID_FREE	   0	/* process slot free */

/*
 * Upon request from the MIB service, this table is filled with a relatively
 * small subset of per-process fields, so that the MIB service can avoid
 * pulling in the entire fproc table.  Other fields may be added to this
 * structure as required by the MIB service.
 */
EXTERN struct fproc_light {
  dev_t fpl_tty;		/* copy of fproc.fp_tty */
  int fpl_blocked_on;		/* copy of fproc.fp_blocked_on */
  endpoint_t fpl_task;		/* copy of fproc.fp_task */
} fproc_light[NR_PROCS];

#endif /* __VFS_FPROC_H__ */
