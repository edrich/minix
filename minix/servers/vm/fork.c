
#define _SYSTEM 1

#include <minix/callnr.h>
#include <minix/com.h>
#include <minix/config.h>
#include <minix/const.h>
#include <minix/ds.h>
#include <minix/endpoint.h>
#include <minix/minlib.h>
#include <minix/type.h>
#include <minix/ipc.h>
#include <minix/sysutil.h>
#include <minix/syslib.h>
#include <minix/debug.h>
#include <minix/bitmap.h>

#include <string.h>
#include <errno.h>
#include <assert.h>

#include "glo.h"
#include "vm.h"
#include "proto.h"
#include "util.h"
#include "sanitycheck.h"
#include "region.h"

/*===========================================================================*
 *				do_fork					     *
 *===========================================================================*/
int do_fork(message *msg)
{
  int r, proc, childproc;
  struct vmproc *vmp, *vmc;
  pt_t origpt;
  vir_bytes msgaddr;

  SANITYCHECK(SCL_FUNCTIONS);

  if(vm_isokendpt(msg->VMF_ENDPOINT, &proc) != OK) {
	printf("VM: bogus endpoint VM_FORK %d\n", msg->VMF_ENDPOINT);
  SANITYCHECK(SCL_FUNCTIONS);
	return EINVAL;
  }

  childproc = msg->VMF_SLOTNO;
  if(childproc < 0 || childproc >= NR_PROCS) {
	printf("VM: bogus slotno VM_FORK %d\n", msg->VMF_SLOTNO);
  SANITYCHECK(SCL_FUNCTIONS);
	return EINVAL;
  }

  vmp = &vmproc[proc];		/* parent */
  vmc = &vmproc[childproc];	/* child */
  assert(vmc->vm_slot == childproc);

  /* The child is basically a copy of the parent. */
  origpt = vmc->vm_pt;
  *vmc = *vmp;
  vmc->vm_slot = childproc;
  region_init(&vmc->vm_regions_avl);
  vmc->vm_endpoint = NONE;	/* In case someone tries to use it. */
  vmc->vm_pt = origpt;

#if VMSTATS
  vmc->vm_bytecopies = 0;
#endif

  if(pt_new(&vmc->vm_pt) != OK) {
	return ENOMEM;
  }

  SANITYCHECK(SCL_DETAIL);

  if(map_proc_copy(vmc, vmp) != OK) {
	printf("VM: fork: map_proc_copy failed\n");
	pt_free(&vmc->vm_pt);
	map_free_proc(vmc);
	return(ENOMEM);
  }

  /* Only inherit these flags.  The child has one thread. */
  vmc->vm_flags &= VMF_INUSE;
  vmc->vm_lwps = 0;

  /* Deal with ACLs. */
  acl_fork(vmc);

  /* Tell kernel about the (now successful) FORK.  The caller may be a
   * thread of vmp (Phase 13): the kernel copies the caller.
   */
  if((r=sys_fork(msg->VMF_ENDPOINT, childproc,
	&vmc->vm_endpoint, PFF_VMINHIBIT, &msgaddr)) != OK) {
        panic("do_fork can't sys_fork: %d", r);
  }

  if((r=pt_bind(&vmc->vm_pt, vmc)) != OK)
	panic("fork can't pt_bind: %d", r);

  {
	vir_bytes vir;
	/* making these messages writable is an optimisation
	 * and its return value needn't be checked.
	 */
	vir = msgaddr;
	if (handle_memory_once(vmc, vir, sizeof(message), 1) != OK)
	    panic("do_fork: handle_memory for child failed\n");
	vir = msgaddr;
	if (handle_memory_once(vmp, vir, sizeof(message), 1) != OK)
	    panic("do_fork: handle_memory for parent failed\n");
  }

  /* Inform caller of new child endpoint. */
  msg->VMF_CHILD_ENDPOINT = vmc->vm_endpoint;

  SANITYCHECK(SCL_FUNCTIONS);
  return OK;
}


/*===========================================================================*
 *				do_lwp_create				     *
 *===========================================================================*/
int do_lwp_create(message *msg)
{
/* PM creates a thread (Phase 13) of the process VMF_ENDPOINT (possibly
 * itself a thread) in slot VMF_SLOTNO.  The thread shares the address space,
 * so its slot gets no page table or regions: it only points at the slot
 * that owns them.  The kernel gives it the same page table root and starts
 * it from the ucontext_t at VMLC_CTX.
 */
  int r, proc, slot;
  struct vmproc *vmp, *vmt;

  if(vm_isokendpt(msg->VMF_ENDPOINT, &proc) != OK) {
	printf("VM: bogus endpoint VM_LWP_CREATE %d\n", msg->VMF_ENDPOINT);
	return EINVAL;
  }

  slot = msg->VMF_SLOTNO;
  if(slot < 0 || slot >= NR_PROCS) {
	printf("VM: bogus slotno VM_LWP_CREATE %d\n", slot);
	return EINVAL;
  }

  vmp = &vmproc[proc];		/* owner of the address space */
  vmt = &vmproc[slot];		/* the new thread */
  assert(vmt->vm_slot == slot);
  if(vmt->vm_flags & VMF_INUSE)
	return EINVAL;

  if((r=sys_lwp_create(msg->VMF_ENDPOINT, slot, (vir_bytes) msg->VMLC_CTX,
	&vmt->vm_endpoint)) != OK)
	return r;	/* e.g. a bad context pointer, or a system process */

  vmt->vm_flags = VMF_INUSE | VMF_LWP;
  vmt->vm_as = proc;
  vmt->vm_lwps = 0;
  vmt->vm_acl = vmp->vm_acl;
  acl_fork(vmt);	/* never a system process's ACL slot */
  region_init(&vmt->vm_regions_avl);
  vmt->vm_region_top = 0;
  vmp->vm_lwps++;

  msg->VMF_CHILD_ENDPOINT = vmt->vm_endpoint;
  return OK;
}
