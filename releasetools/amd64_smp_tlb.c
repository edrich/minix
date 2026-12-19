/* QEMU amd64 guest test. Keep a translation hot on an AP while VM
 * (on CPU 0) changes it. Between priming the TLB and checking access
 * the worker only polls memory, with no voluntary kernel entries.
 * A thread on another CPU drives the checks; with three or more CPUs
 * SCHED keeps user threads off the BSP, so that is another AP. */
#include <sys/mman.h>
#include <sys/wait.h>
#include <err.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

enum { WAIT, PRIME, CHECK_RO, CHECK_NONE, CHECK_NEW, WRITE, STOP };
static int command, ready, selected, controller, go;
static void run_checks(void);
static volatile int *page;
static sigjmp_buf fault;
static volatile sig_atomic_t armed, faults;

static unsigned
apic_id(void)
{
	unsigned a, b, c, d;

	__asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
	    : "a"(1), "c"(0));
	return b >> 24;
}

static void
segv(int sig, siginfo_t *info, void *context)
{
	if (!armed || sig != SIGSEGV || info->si_addr != (void *)page ||
	    apic_id() != selected)
		_exit(10);
	armed = 0;
	faults++;
	siglongjmp(fault, 1);
}

static void *
worker(void *unused)
{
	int op, expected = 0;
	unsigned cpu = apic_id(), sel;

	/* Hold all candidates until the scheduler has placed them. The
	 * first thread on an AP polls; one on any other CPU drives the
	 * checks, so that neither starves the other. */
	while (!__atomic_load_n(&go, __ATOMIC_ACQUIRE))
		usleep(1000);
	if (!cpu || !__atomic_compare_exchange_n(&selected, &expected, cpu,
	    0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		while (!(sel = __atomic_load_n(&selected, __ATOMIC_ACQUIRE)))
			usleep(1000);
		if (cpu != sel &&
		    !__atomic_exchange_n(&controller, 1, __ATOMIC_ACQ_REL))
			run_checks();
		return NULL;
	}
	if (sigsetjmp(fault, 1) != 0)
		__atomic_store_n(&command, WAIT, __ATOMIC_RELEASE);
	__atomic_store_n(&ready, 1, __ATOMIC_RELEASE);
	for (;;) {
		while ((op = __atomic_load_n(&command, __ATOMIC_ACQUIRE)) == WAIT)
			__asm__ volatile("pause");
		if (apic_id() != cpu)
			_exit(11);
		switch (op) {
		case PRIME:
			*page = 42;
			break;
		case CHECK_RO:
			armed = 1;
			*page = 99;
			_exit(12);
		case CHECK_NONE:
			armed = 1;
			(void)*page;
			_exit(13);
		case CHECK_NEW:
			if (*page != 77)
				_exit(14);
			break;
		case WRITE:
			*page = 123;
			break;
		case STOP:
			return NULL;
		}
		__atomic_store_n(&command, WAIT, __ATOMIC_RELEASE);
	}
}

static void
request(int op)
{
	__atomic_store_n(&command, op, __ATOMIC_RELEASE);
	while (__atomic_load_n(&command, __ATOMIC_ACQUIRE) != WAIT)
		__asm__ volatile("pause");
}

static void
run_checks(void)
{
	size_t size = getpagesize();
	int i, fd[2], status;
	const int rw = PROT_READ | PROT_WRITE;
	const int flags = MAP_PRIVATE | MAP_ANON;
	pid_t pid;
	char token;

	while (!__atomic_load_n(&ready, __ATOMIC_ACQUIRE))
		__asm__ volatile("pause");

	request(PRIME);
	if (mprotect((void *)page, size, PROT_READ))
		err(1, "mprotect read");
	request(CHECK_RO);
	if (faults != 1 || *page != 42)
		errx(1, "read-only page changed or missing write fault");
	if (mprotect((void *)page, size, rw))
		err(1, "mprotect write");
	request(PRIME);
	if (mprotect((void *)page, size, PROT_NONE))
		err(1, "mprotect none");
	request(CHECK_NONE);
	if (mprotect((void *)page, size, rw))
		err(1, "restore");
	if (faults != 2 || *page != 42)
		errx(1, "inaccessible page changed or missing read fault");
	for (i = 0; i < 128; i++) {
		request(PRIME);
		if (mmap((void *)page, size, rw, flags | MAP_FIXED, -1, 0)
		    != page)
			err(1, "remap");
		*page = 77;
		request(CHECK_NEW);
	}

	/* Fork must revoke the worker's writable translation before the
	 * child can observe a write through the parent's old mapping. */
	if (pipe(fd))
		err(1, "pipe");
	request(PRIME);
	if ((pid = fork()) < 0)
		err(1, "fork");
	if (!pid) {
		close(fd[1]);
		_exit(read(fd[0], &token, 1) == 1 && *page == 42 ? 0 : 15);
	}
	close(fd[0]);
	request(WRITE);
	if (*page != 123 || write(fd[1], "x", 1) != 1 ||
	    waitpid(pid, &status, 0) != pid || status != 0)
		errx(1, "copy-on-write isolation");
	close(fd[1]);
	__atomic_store_n(&command, STOP, __ATOMIC_RELEASE);
}

int
main(void)
{
	pthread_t threads[8];
	size_t size = getpagesize();
	int i;
	const int rw = PROT_READ | PROT_WRITE;
	const int flags = MAP_PRIVATE | MAP_ANON;
	struct sigaction sa = { .sa_sigaction = segv, .sa_flags = SA_SIGINFO };

	alarm(60);
	sigemptyset(&sa.sa_mask);
	if (sigaction(SIGSEGV, &sa, NULL) < 0)
		err(1, "sigaction");
	page = mmap(NULL, size, rw, flags, -1, 0);
	if (page == MAP_FAILED)
		err(1, "mmap");
	for (i = 0; i < 8; i++)
		if (pthread_create(&threads[i], NULL, worker, NULL))
			errx(1, "pthread_create");
	__atomic_store_n(&go, 1, __ATOMIC_RELEASE);
	for (i = 0; i < 8; i++)
		if (pthread_join(threads[i], NULL))
			errx(1, "pthread_join");
	if (!controller || !selected || command != STOP || faults != 2)
		errx(1, "cross-CPU checks did not complete");
	printf("SMP TLB passed on APIC %d\n", selected);
	return 0;
}
