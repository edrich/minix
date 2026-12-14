/*
 * APIC interrupt entry points for amd64: the I/O APIC's interrupts (vectors
 * LAPIC_VECTOR(0..63)) and the local APIC's own (timer, spurious, error,
 * SMP IPIs).  Same structure as hwint() in mpx.S: an interrupt that arrives
 * while a process runs saves its context and goes through the scheduler,
 * one that arrives while the kernel is idle returns to it with interrupts
 * disabled.  I/O APIC interrupts go through apic_irq_handle() (edge
 * triggered ones that arrive while masked wait for the unmask) and are
 * acknowledged by irq_handle() (hw_intr_ack -> ioapic_eoi), local APIC
 * ones here.
 */
#include "kernel/kernel.h"
#include <machine/vm.h>
#include <minix/config.h>
#include <minix/const.h>
#include <minix/ipcconst.h>
#include <minix/com.h>
#include <machine/asm.h>
#include <machine/interrupt.h>
#include "archconst.h"
#include "kernel/const.h"
#include "kernel/proc.h"
#include "sconst.h"
#include "apic.h"
#include "arch_proto.h" /* K_STACK_SIZE */

.text

#define APIC_IRQ_HANDLER(irq)	\
	movl	$irq, %edi						;\
	call	_C_LABEL(apic_irq_handle) /* apic_irq_handle(irq) */	;

#define apic_hwint(irq)							\
ENTRY(apic_hwint##irq)							\
	TEST_INT_IN_KERNEL(0, 0f)					;\
									\
	SAVE_PROCESS_CTX(0, KTS_INT_HARD)				;\
	RESET_K_STACK(0)						;\
	movq	%rbp, %rdi						;\
	xorl	%ebp, %ebp	/* for stack trace */			;\
	call	_C_LABEL(context_stop)					;\
	APIC_IRQ_HANDLER(irq)						;\
	jmp	_C_LABEL(switch_to_user)				;\
									\
0:									\
	PUSH_SCRATCH_REGS						;\
	cld								;\
	call	_C_LABEL(context_stop_idle)				;\
	APIC_IRQ_HANDLER(irq)						;\
	CLEAR_IF((SCRATCH_REGS_SIZE + TRAP_RFLAGS)(%rsp))		;\
	POP_SCRATCH_REGS						;\
	iretq								;

/* A local APIC interrupt: the handler, then end of interrupt. */
#define LAPIC_INTR_HANDLER(func)					\
	call	_C_LABEL(func)						;\
	movq	_C_LABEL(lapic_eoi_addr)(%rip), %rax			;\
	movl	$0, (%rax)						;

#define lapic_intr(func)						\
	TEST_INT_IN_KERNEL(0, 0f)					;\
									\
	SAVE_PROCESS_CTX(0, KTS_INT_HARD)				;\
	RESET_K_STACK(0)						;\
	movq	%rbp, %rdi						;\
	xorl	%ebp, %ebp	/* for stack trace */			;\
	call	_C_LABEL(context_stop)					;\
	LAPIC_INTR_HANDLER(func)					;\
	jmp	_C_LABEL(switch_to_user)				;\
									\
0:									\
	PUSH_SCRATCH_REGS						;\
	cld								;\
	call	_C_LABEL(context_stop_idle)				;\
	LAPIC_INTR_HANDLER(func)					;\
	CLEAR_IF((SCRATCH_REGS_SIZE + TRAP_RFLAGS)(%rsp))		;\
	POP_SCRATCH_REGS						;\
	iretq								;

/* apic timer tick handler */
ENTRY(lapic_timer_int_handler)
	lapic_intr(timer_int_handler)

ENTRY(apic_spurios_intr)
	lapic_intr(apic_spurios_intr_handler)

ENTRY(apic_error_intr)
	lapic_intr(apic_error_intr_handler)

#ifdef CONFIG_SMP
ENTRY(apic_ipi_sched_intr)
	lapic_intr(smp_ipi_sched_handler)

ENTRY(apic_ipi_halt_intr)
	lapic_intr(smp_ipi_halt_handler)
#endif /* CONFIG_SMP */

apic_hwint(0)
apic_hwint(1)
apic_hwint(2)
apic_hwint(3)
apic_hwint(4)
apic_hwint(5)
apic_hwint(6)
apic_hwint(7)
apic_hwint(8)
apic_hwint(9)
apic_hwint(10)
apic_hwint(11)
apic_hwint(12)
apic_hwint(13)
apic_hwint(14)
apic_hwint(15)
apic_hwint(16)
apic_hwint(17)
apic_hwint(18)
apic_hwint(19)
apic_hwint(20)
apic_hwint(21)
apic_hwint(22)
apic_hwint(23)
apic_hwint(24)
apic_hwint(25)
apic_hwint(26)
apic_hwint(27)
apic_hwint(28)
apic_hwint(29)
apic_hwint(30)
apic_hwint(31)
apic_hwint(32)
apic_hwint(33)
apic_hwint(34)
apic_hwint(35)
apic_hwint(36)
apic_hwint(37)
apic_hwint(38)
apic_hwint(39)
apic_hwint(40)
apic_hwint(41)
apic_hwint(42)
apic_hwint(43)
apic_hwint(44)
apic_hwint(45)
apic_hwint(46)
apic_hwint(47)
apic_hwint(48)
apic_hwint(49)
apic_hwint(50)
apic_hwint(51)
apic_hwint(52)
apic_hwint(53)
apic_hwint(54)
apic_hwint(55)
apic_hwint(56)
apic_hwint(57)
apic_hwint(58)
apic_hwint(59)
apic_hwint(60)
apic_hwint(61)
apic_hwint(62)
apic_hwint(63)
