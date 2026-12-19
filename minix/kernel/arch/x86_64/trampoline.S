/* Copied below 1 MB. SIPI starts us at CS:0, with CS = vector << 8.
 * Until the far jump all addresses are relative to that segment. */
#include "kernel/kernel.h"
#include "archconst.h"

.text
.code16
.globl ap_trampoline, ap_params, ap_trampoline_end
ap_trampoline:
	cli
	cld
	movw	%cs, %ax
	movw	%ax, %ds
	movzwl	%ax, %eax
	shll	$4, %eax
	addl	%eax, (gdt_base - ap_trampoline)
	addl	%eax, (long_jump - ap_trampoline)
	lgdtl	(gdt_ptr - ap_trampoline)

	movl	%cr4, %eax
	orl	$I386_CR4_PAE, %eax
	movl	%eax, %cr4
	movl	(ap_params - ap_trampoline), %eax
	movl	%eax, %cr3
	movl	$AMD_MSR_EFER, %ecx
	rdmsr
	orl	$AMD_EFER_LME, %eax
	wrmsr
	movl	%cr0, %eax
	/* Drop the reset cache-disable and not-write-through bits. */
	andl	$0x9fffffff, %eax
	orl	$(I386_CR0_PE | I386_CR0_PG | I386_CR0_WP), %eax
	movl	%eax, %cr0
	ljmpl	*(long_jump - ap_trampoline)

.code64
long_mode:
	movw	$KERN_DS_SELECTOR, %ax
	movw	%ax, %ds
	movw	%ax, %es
	movw	%ax, %ss
	xorl	%ebp, %ebp
	movl	ap_params+4(%rip), %edi
	movq	ap_params+8(%rip), %rsp
	movabsq	$smp_ap_boot, %rax
	call	*%rax
1:	hlt
	jmp	1b

.balign 8
boot_gdt:
	.quad	0
	.quad	0x00209a0000000000	/* KERN_CS_SELECTOR */
	.quad	0x0000920000000000	/* KERN_DS_SELECTOR */
gdt_ptr:
	.short	gdt_ptr - boot_gdt - 1
gdt_base:
	.long	boot_gdt - ap_trampoline
long_jump:
	.long	long_mode - ap_trampoline
	.short	KERN_CS_SELECTOR

.balign 8
ap_params:				/* struct ap_params */
	.long	0			/* bootstrap CR3 */
	.long	0			/* logical CPU */
	.quad	0			/* kernel stack */
ap_trampoline_end:
