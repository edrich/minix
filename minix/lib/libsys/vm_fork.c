
#include "syslib.h"

#include <string.h>
#include <minix/vm.h>

/*===========================================================================*
 *                                vm_fork				     *
 *===========================================================================*/
int vm_fork(endpoint_t ep, int slot, endpoint_t *childep)
{
    message m;
    int result;

    memset(&m, 0, sizeof(m));
    m.VMF_ENDPOINT = ep;
    m.VMF_SLOTNO = slot;

    result = _taskcall(VM_PROC_NR, VM_FORK, &m);

    *childep = m.VMF_CHILD_ENDPOINT;

    return(result);
}


/*===========================================================================*
 *                                vm_lwp_create				     *
 *===========================================================================*/
int vm_lwp_create(endpoint_t ep, int slot, vir_bytes ctx, endpoint_t *childep)
{
/* A new thread of 'ep' in 'slot', starting from the ucontext_t at 'ctx'. */
    message m;
    int result;

    memset(&m, 0, sizeof(m));
    m.VMF_ENDPOINT = ep;
    m.VMF_SLOTNO = slot;
    m.VMLC_CTX = (char *) ctx;

    result = _taskcall(VM_PROC_NR, VM_LWP_CREATE, &m);

    *childep = m.VMF_CHILD_ENDPOINT;

    return(result);
}
