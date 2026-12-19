#include <assert.h>

#include "smp.h"
#include "interrupt.h"
#include "clock.h"

unsigned ncpus;
unsigned ht_per_core;
unsigned bsp_cpu_id;

struct cpu cpus[CONFIG_MAX_CPUS];

/* info passed to another cpu along with a sched ipi */
struct sched_ipi_data {
	u32_t flags;
	struct proc *data;
};

static struct sched_ipi_data  sched_ipi_data[CONFIG_MAX_CPUS];

#define SCHED_IPI_STOP_PROC	1
#define SCHED_IPI_VM_INHIBIT	2
#define SCHED_IPI_SAVE_CTX	4
#define SCHED_IPI_FLUSH_TLB	8

static volatile unsigned ap_cpus_booted;

SPINLOCK_DEFINE(big_kernel_lock)
SPINLOCK_DEFINE(boot_lock)

void wait_for_APs_to_finish_booting(void)
{
	unsigned n = 0;
	int i;

	/* check how many cpus are actually alive */
	for (i = 0 ; i < ncpus ; i++) {
		if (cpu_test_flag(i, CPU_IS_READY))
			n++;
	}
	if (n != ncpus)
		printf("WARNING only %d out of %d cpus booted\n", n, ncpus);

	/* we must let the other CPUs to run in kernel mode first */
	BKL_UNLOCK();
	while (ap_cpus_booted != (n - 1))
		arch_pause();
	/* now we have to take the lock again as we continue execution */
	BKL_LOCK();
}

void ap_boot_finished(unsigned cpu)
{
	ap_cpus_booted++;
}

void smp_ipi_halt_handler(void)
{
	ipi_ack();
	stop_local_timer();
	arch_smp_halt_cpu();
}

void smp_schedule(unsigned cpu)
{
	arch_send_smp_schedule_ipi(cpu);
}

/* Wait without the BKL. Two CPUs may send requests to each other
 * while interrupts are disabled, so service our own mailbox too. */
static void wait_for_ipi(unsigned cpu)
{
	unsigned self = cpuid;
	u64_t start, now;

	read_tsc_64(&start);
	BKL_UNLOCK();
	while (__atomic_load_n(&sched_ipi_data[cpu].flags, __ATOMIC_ACQUIRE)) {
		if (__atomic_load_n(&sched_ipi_data[self].flags, __ATOMIC_RELAXED)) {
			BKL_LOCK();
			smp_sched_handler();
			BKL_UNLOCK();
		}
		arch_pause();
		read_tsc_64(&now);
		if (now - start > 5 * cpu_get_freq(self)) {
			BKL_LOCK();
			if (__atomic_load_n(&sched_ipi_data[cpu].flags,
			    __ATOMIC_ACQUIRE))
				panic("SMP: CPU %u did not acknowledge IPI", cpu);
			return;
		}
	}
	BKL_LOCK();
}

static void smp_schedule_sync(unsigned cpu, struct proc *p, unsigned task)
{
	struct sched_ipi_data *req;

	assert(cpu != cpuid && cpu < ncpus && cpu_is_ready(cpu));
	req = &sched_ipi_data[cpu];
	/* Recheck after taking the BKL since another sender can get it first. */
	while (__atomic_load_n(&req->flags, __ATOMIC_ACQUIRE))
		wait_for_ipi(cpu);

	req->data = p;
	__atomic_store_n(&req->flags, task, __ATOMIC_RELEASE);
	arch_send_smp_schedule_ipi(cpu);
	wait_for_ipi(cpu);
}

#ifdef __x86_64__
/* VM has already changed the PTEs. Each CPU either reloads CR3 before
 * acknowledging or switches roots (which also flushes non-global entries).
 * Check the loaded root, since an LWP can use the leader's page table.
 * No process pointer needs to survive the wait with the BKL dropped. */
void smp_flush_tlb(phys_bytes root)
{
	unsigned cpu;

	for (cpu = 0; cpu < ncpus; cpu++) {
		if (cpu == cpuid || !cpu_is_ready(cpu))
			continue;
		if (get_cpu_var(cpu, active_cr3) == root)
			smp_schedule_sync(cpu, NULL, SCHED_IPI_FLUSH_TLB);
	}
}
#endif

/* A process made unrunnable from another CPU (e.g. by cause_sig) keeps
 * executing in user mode until its own CPU next enters the kernel; until then
 * its saved context is stale.  Under the BKL, that CPU's proc_ptr still names
 * it exactly in that window.
 */
static int proc_needs_ipi(struct proc * p)
{
	return proc_is_runnable(p) ||
	    (p->p_cpu != cpuid && get_cpu_var(p->p_cpu, proc_ptr) == p);
}

void smp_schedule_stop_proc(struct proc * p)
{
	if (proc_needs_ipi(p))
		smp_schedule_sync(p->p_cpu, p, SCHED_IPI_STOP_PROC);
	else
		RTS_SET(p, RTS_PROC_STOP);
	assert(RTS_ISSET(p, RTS_PROC_STOP));
}

void smp_schedule_vminhibit(struct proc * p)
{
	if (proc_needs_ipi(p))
		smp_schedule_sync(p->p_cpu, p, SCHED_IPI_VM_INHIBIT);
	else
		RTS_SET(p, RTS_VMINHIBIT);
	assert(RTS_ISSET(p, RTS_VMINHIBIT));
}

void smp_schedule_stop_proc_save_ctx(struct proc * p)
{
	/*
	 * stop the processes and force the complete context of the process to
	 * be saved (i.e. including FPU state and such)
	 */
	smp_schedule_sync(p->p_cpu, p, SCHED_IPI_STOP_PROC | SCHED_IPI_SAVE_CTX);
	assert(RTS_ISSET(p, RTS_PROC_STOP));
}

void smp_schedule_migrate_proc(struct proc * p, unsigned dest_cpu)
{
	/*
	 * stop the processes and force the complete context of the process to
	 * be saved (i.e. including FPU state and such)
	 */
	smp_schedule_sync(p->p_cpu, p, SCHED_IPI_STOP_PROC | SCHED_IPI_SAVE_CTX);
	assert(RTS_ISSET(p, RTS_PROC_STOP));
	
	/* assign the new cpu and let the process run again */
	p->p_cpu = dest_cpu;
	RTS_UNSET(p, RTS_PROC_STOP);
}

void smp_sched_handler(void)
{
	unsigned flgs;
	unsigned cpu = cpuid;

	flgs = __atomic_load_n(&sched_ipi_data[cpu].flags, __ATOMIC_ACQUIRE);

	if (flgs) {
		struct proc * p;
		p = sched_ipi_data[cpu].data;

#ifdef __x86_64__
		if (flgs & SCHED_IPI_FLUSH_TLB)
			reload_cr3();
#endif
		if (flgs & SCHED_IPI_STOP_PROC) {
			RTS_SET(p, RTS_PROC_STOP);
		}
		if (flgs & SCHED_IPI_SAVE_CTX) {
			/* all context has been saved already, FPU remains */
			if (proc_used_fpu(p) &&
					get_cpulocal_var(fpu_owner) == p) {
				disable_fpu_exception();
				save_local_fpu(p, FALSE /*retain*/);
				/* we're preparing to migrate somewhere else */
				release_fpu(p);
			}
		}
		if (flgs & SCHED_IPI_VM_INHIBIT) {
			RTS_SET(p, RTS_VMINHIBIT);
		}
		/* Publish completion only after the requested work is done. */
		__atomic_store_n(&sched_ipi_data[cpu].flags, 0, __ATOMIC_RELEASE);
	}
}

/*
 * This function gets always called only after smp_sched_handler() has been
 * already called. It only serves the purpose of acknowledging the IPI and
 * preempting the current process if the CPU was not idle.
 */
void smp_ipi_sched_handler(void)
{
	struct proc * curr;

	ipi_ack();

	curr = get_cpulocal_var(proc_ptr);
	if (curr->p_endpoint != IDLE) {
		RTS_SET(curr, RTS_PREEMPTED);
	}
}

