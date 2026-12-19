/* amd64 application processor startup. Scheduling is opt-in during bring-up. */
#include <assert.h>
#include <string.h>
#include <stdlib.h>
#include "kernel/clock.h"
#include "kernel/kernel.h"
#include "acpi.h"
#include "apic.h"

extern char ap_trampoline[], ap_trampoline_end[], ap_params[];
struct ap_params {
	u32_t cr3;
	u32_t cpu;
	reg_t stack;
};

unsigned char cpuid2apicid[CONFIG_MAX_CPUS];
static u64_t ap_pml4[512] __aligned(I386_PAGE_SIZE);
static unsigned arrived, start_scheduling;
static int schedule_aps;
static unsigned halted[CONFIG_MAX_CPUS];

void arch_spinlock_lock(atomic_t *lock)
{
	while (__atomic_exchange_n(lock, 1, __ATOMIC_ACQUIRE))
		while (__atomic_load_n(lock, __ATOMIC_RELAXED))
			arch_pause();
}

void arch_spinlock_unlock(atomic_t *lock)
{
	__atomic_store_n(lock, 0, __ATOMIC_RELEASE);
}

static void park_cpu(void)
{
	for (;;)
		__asm__ volatile("cli; hlt");
}

void smp_ap_boot(unsigned cpu)
{
	prot_load_selectors(cpu);
	vm_enable_paging();
	if (cpuid != cpu || apicid() != cpuid2apicid[cpu] || !lapic_enable(cpu))
		park_cpu();

	cpu_identify();
	fpu_init();
	get_cpulocal_var(proc_ptr) = get_cpulocal_var_ptr(idle_proc);
	get_cpulocal_var(bill_ptr) = get_cpulocal_var_ptr(idle_proc);

	/* The BSP can reuse the trampoline. Wait for VM to install its
	 * permanent page table before entering the idle loop. */
	__atomic_store_n(&arrived, cpu, __ATOMIC_RELEASE);
	if (!schedule_aps)
		park_cpu();
	while (!__atomic_load_n(&start_scheduling, __ATOMIC_ACQUIRE))
		arch_pause();
	if (cpu >= ncpus)
		park_cpu();

	BKL_LOCK();
	cpu_set_freq(cpu, cpu_get_freq(bsp_cpu_id));
	cpu_info[cpu].freq = cpu_info[bsp_cpu_id].freq;
	cycles_accounting_init();
	if (app_cpu_init_timer(system_hz))
		panic("SMP: CPU %u timer initialization failed", cpu);
	ap_boot_finished(cpu);
	switch_to_user();
	NOT_REACHABLE;
}

void smp_start_scheduling(void)
{
	if (schedule_aps && !__atomic_load_n(&start_scheduling, __ATOMIC_RELAXED)) {
		__atomic_store_n(&start_scheduling, 1, __ATOMIC_RELEASE);
		if (ncpus > 1)
			wait_for_APs_to_finish_booting();
	}
}

static unsigned discover_cpus(void)
{
	struct acpi_madt_lapic *entry;
	unsigned count = 1, i;

	cpuid2apicid[0] = bsp_lapic_id;
	while (count < CONFIG_MAX_CPUS && (entry = acpi_get_lapic_next())) {
		/* Skip the BSP, duplicate entries and the broadcast ID. */
		for (i = 0; i < count; i++)
			if (cpuid2apicid[i] == entry->apic_id)
				break;
		if (i == count && entry->apic_id != 0xff)
			cpuid2apicid[count++] = entry->apic_id;
	}
	return count;
}

void smp_init(void)
{
	phys_bytes base;
	u64_t *root;
	unsigned count, cpu;
	const char *value;
	struct ap_params *args;
	size_t size = ap_trampoline_end - ap_trampoline;

	/* ncpus counts schedulable CPUs. Parked APs are never CPU_IS_READY. */
	ncpus = 1;
	bsp_cpu_id = 0;
	if (config_no_apic || !apic_bsp_init() || config_no_smp)
		return;
	value = env_get("smp_sched");
	schedule_aps = value && atoi(value) == 1;
	count = discover_cpus();
	if (count == 1)
		return;

	/* A separate supervisor-only root keeps the identity map out of VM.
	 * Reuse the direct map's lower levels for the low trampoline. */
	root = PHYS_TO_DMAP(read_cr3());
	ap_pml4[0] = root[KERNEL_DMAP_PML4E];
	ap_pml4[KERNEL_DMAP_PML4E] = root[KERNEL_DMAP_PML4E];
	ap_pml4[KERNEL_IMAGE_PML4E] = root[KERNEL_IMAGE_PML4E];

	assert(size <= I386_PAGE_SIZE);
	base = alloc_lowest(&kinfo, I386_PAGE_SIZE);
	if (!base || base >= 0x100000) {
		add_memmap(&kinfo, base, I386_PAGE_SIZE);
		kinfo.kernel_allocated_bytes_dynamic -= I386_PAGE_SIZE;
		printf("SMP: no low memory for AP startup\n");
		return;
	}
	args = (struct ap_params *)((char *)PHYS_TO_DMAP(base) +
	    (ap_params - ap_trampoline));
	for (cpu = 1; cpu < count; cpu++) {
		/* The real-mode code relocates its GDT and jump in place. */
		memcpy(PHYS_TO_DMAP(base), ap_trampoline, size);
		args->cr3 = vir2phys(ap_pml4);
		args->cpu = cpu;
		args->stack = (reg_t)get_k_stack_top(cpu) - X86_STACK_TOP_RESERVED;
		mfence();
		if (apic_send_startup_ipi(cpu, base))
			break;

		lapic_set_timer_one_shot(1000000);
		while (__atomic_load_n(&arrived, __ATOMIC_ACQUIRE) != cpu &&
		    lapic_read(LAPIC_TIMER_CCR))
			arch_pause();
		lapic_stop_timer();
		if (__atomic_load_n(&arrived, __ATOMIC_ACQUIRE) != cpu)
			break;
		if (schedule_aps) {
			cpu_set_flag(cpu, CPU_IS_READY);
			ncpus++;
		}
		printf("SMP: CPU %u (APIC %u) in long mode, %s\n",
		    cpu, cpuid2apicid[cpu], schedule_aps ? "ready" : "parked");
	}
	/* A late AP may still be reading its parameters. Never reuse the page
	 * after a failure or attempt to start another CPU with it. */
	if (cpu < count) {
		lapic_stop_timer();
		printf("SMP: CPU %u startup failed, stopping AP startup\n", cpu);
	} else {
		add_memmap(&kinfo, base, I386_PAGE_SIZE);
		kinfo.kernel_allocated_bytes_dynamic -= I386_PAGE_SIZE;
	}
}

void arch_send_smp_schedule_ipi(unsigned cpu)
{
	apic_send_ipi(APIC_SMP_SCHED_PROC_VECTOR, cpu, APIC_IPI_DEST);
}

void arch_smp_halt_cpu(void)
{
	unsigned cpu = cpuid;

	BKL_UNLOCK();
	__atomic_store_n(&halted[cpu], 1, __ATOMIC_RELEASE);
	park_cpu();
}

void smp_shutdown_aps(void)
{
	unsigned cpu;

	/* Shutdown is initiated by the boot CPU's clock interrupt. */
	assert(cpu_is_bsp(cpuid));
	for (cpu = 1; cpu < ncpus; cpu++)
		apic_send_ipi(APIC_SMP_CPU_HALT_VECTOR, cpu, APIC_IPI_DEST);
	BKL_UNLOCK();
	for (cpu = 1; cpu < ncpus; cpu++) {
		lapic_set_timer_one_shot(1000000);
		while (!__atomic_load_n(&halted[cpu], __ATOMIC_ACQUIRE) &&
		    lapic_read(LAPIC_TIMER_CCR))
			arch_pause();
		if (!__atomic_load_n(&halted[cpu], __ATOMIC_ACQUIRE))
			printf("SMP: CPU %u did not halt\n", cpu);
	}
	BKL_LOCK();
}
