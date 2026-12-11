#ifndef _X86_64_TYPES_H
#define _X86_64_TYPES_H

#include <minix/sys_config.h>
#include <machine/stackframe.h>
#include <machine/fpu.h>
#include <sys/cdefs.h>

struct segdesc_s {		/* segment descriptor */
  u16_t limit_low;
  u16_t base_low;
  u8_t base_middle;
  u8_t access;		/* |P|DL|1|X|E|R|A| */
  u8_t granularity;	/* |G|D|L|A|LIMT| */
  u8_t base_high;
} __attribute__((packed));

/* System descriptors (TSS, LDT) are 16 bytes in long mode: a legacy
 * descriptor followed by the upper half of the base.
 */
struct sysdesc_s {
  struct segdesc_s low;
  u32_t base_upper;
  u32_t reserved;
} __attribute__((packed));

struct gatedesc_s {		/* 16-byte long mode interrupt/trap gate */
  u16_t offset_low;
  u16_t selector;
  u8_t ist;                     /* |00000|IST| */
  u8_t p_dpl_type;              /* |P|DL|0|TYPE| */
  u16_t offset_middle;
  u32_t offset_high;
  u32_t reserved;
} __attribute__((packed));

struct desctableptr_s {
  u16_t limit;
  u64_t base;
} __attribute__((packed));

typedef struct segframe {
	reg_t	p_cr3;		/* page table root (physical) */
	u64_t	*p_cr3_v;	/* same, as seen through the kernel direct map */
	char	*fpu_state;
	int	p_kern_trap_style;
	reg_t	p_tlsbase;	/* thread's TLS base (Phase 13); 0: none */
} segframe_t;

struct cpu_info {
	u8_t	vendor;
	u8_t	family;
	u8_t	model;
	u8_t	stepping;
	u32_t	freq;		/* in MHz */
	u32_t	flags[2];
};

typedef u32_t atomic_t;	/* access to an aligned 32bit value is atomic */

#endif /* #ifndef _X86_64_TYPES_H */
