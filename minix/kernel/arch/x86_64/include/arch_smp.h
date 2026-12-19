#ifndef __SMP_X86_H__
#define __SMP_X86_H__

#include "arch_proto.h" /* K_STACK_SIZE */

#define MAX_NR_INTERRUPT_ENTRIES	128

#ifndef __ASSEMBLY__

/* GS points at this processor's __cpu_local_vars in kernel mode.
 * Reading the first word also works on the bootstrap and IST stacks. */
static inline unsigned
cpu_number(void)
{
	unsigned id;

	__asm__ volatile("movl %%gs:0, %0" : "=r" (id));
	return id;
}
#define cpuid cpu_number()

void smp_ap_boot(unsigned cpu);
void smp_start_scheduling(void);
void smp_flush_tlb(phys_bytes root);
extern unsigned char cpuid2apicid[CONFIG_MAX_CPUS];

#endif

#endif /* __SMP_X86_H__ */

