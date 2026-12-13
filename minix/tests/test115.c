/* test115: ELF thread-local storage (amd64) in dynamically linked programs.
 * The program's own TLS (static TLS block set up by ld.elf_so), copies per
 * thread, the %fs:0 self pointer of the variant II TCB, fork, signal
 * handlers, and the dynamic TLS of a module loaded with dlopen()
 * (__tls_get_addr).  argv[1] is the module (tlsmod).
 */
#include <sys/types.h>
#include <sys/wait.h>
#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "common.h"

int max_error = 4;

#if defined(__x86_64__)

#define NTHREADS 4

static __thread long t_init = 42;		/* .tdata */
static __thread long t_zero;			/* .tbss */
static __thread char t_buf[100] = "tls";
static __thread long t_aligned __attribute__((aligned(64))) = 7;

static void *
fs0(void)
{
	void *p;

	__asm__ volatile("movq %%fs:0, %0" : "=r" (p));
	return p;
}

/*
 * The main thread: initial values, alignment, the TCB layout.
 */
static void
test_main(void)
{
	char *tcb;

	subtest = 1;
	if (t_init != 42 || t_zero != 0 || strcmp(t_buf, "tls") != 0) e(1);
	if (t_aligned != 7) e(2);
	if (((uintptr_t)&t_aligned & 63) != 0) e(3);
	/* Variant II: the TCB starts with a pointer to itself, and the
	 * program's TLS block lies just below it. */
	tcb = fs0();
	if (tcb == NULL) e(4);
	if (*(char **)tcb != tcb) e(5);
	if ((char *)&t_init >= tcb || (char *)&t_init < tcb - 4096) e(6);
	t_init = 1000;
	t_zero = 1;
	strcpy(t_buf, "main");
}

/*
 * Threads: each starts from the initial image, with its own copy.
 */
struct targ {
	int n;
	long init_seen, zero_seen;
	char buf_seen[8];
	void *addr, *tcb;
	int aligned_ok;
};

static pthread_barrier_t barrier;

static void *
thread_main(void *arg)
{
	struct targ *a = arg;
	int i;

	a->init_seen = t_init;
	a->zero_seen = t_zero;
	strncpy(a->buf_seen, t_buf, sizeof(a->buf_seen) - 1);
	a->addr = &t_init;
	a->tcb = fs0();
	a->aligned_ok = ((uintptr_t)&t_aligned & 63) == 0 && t_aligned == 7;
	t_init = a->n;
	t_zero = a->n * 10;
	/* All threads are alive and have written their copies. */
	pthread_barrier_wait(&barrier);
	for (i = 0; i < 1000; i++) {
		if (t_init != a->n || t_zero != a->n * 10)
			return (void *)1;
		sched_yield();
	}
	return NULL;
}

static void
test_threads(void)
{
	pthread_t tid[NTHREADS];
	struct targ a[NTHREADS];
	void *r;
	int i, j;

	subtest = 2;
	if (pthread_barrier_init(&barrier, NULL, NTHREADS) != 0) e(1);
	memset(a, 0, sizeof(a));
	for (i = 0; i < NTHREADS; i++) {
		a[i].n = i + 1;
		if (pthread_create(&tid[i], NULL, thread_main, &a[i]) != 0)
			e(2);
	}
	for (i = 0; i < NTHREADS; i++) {
		if (pthread_join(tid[i], &r) != 0) e(3);
		if (r != NULL) e(4);
		if (a[i].init_seen != 42 || a[i].zero_seen != 0) e(5);
		if (strcmp(a[i].buf_seen, "tls") != 0) e(6);
		if (!a[i].aligned_ok) e(7);
		if (a[i].addr == &t_init) e(8);
		if (a[i].tcb == fs0() || a[i].tcb == NULL) e(9);
		for (j = 0; j < i; j++)
			if (a[j].addr == a[i].addr) e(10);
	}
	/* The main thread's copy is untouched. */
	if (t_init != 1000 || t_zero != 1 || strcmp(t_buf, "main") != 0)
		e(11);
	pthread_barrier_destroy(&barrier);
}

/*
 * fork: the child has the parent's values at the same addresses.
 */
static void
test_fork(void)
{
	pid_t pid;
	int status;
	long *addr = &t_init;

	subtest = 3;
	t_init = 2000;
	if ((pid = fork()) < 0) e(1);
	if (pid == 0) {
		if (t_init != 2000 || &t_init != addr || fs0() == NULL)
			_exit(1);
		t_init = 3000;
		_exit(0);
	}
	if (waitpid(pid, &status, 0) != pid) e(2);
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) e(3);
	if (t_init != 2000) e(4);
}

/*
 * A signal handler runs with the interrupted thread's TLS.
 */
static volatile long handler_saw;

static void
handler(int sig)
{
	(void)sig;
	handler_saw = t_init;
}

static void *
signal_thread(void *arg)
{
	(void)arg;
	t_init = 4242;
	pthread_kill(pthread_self(), SIGUSR1);
	return NULL;
}

static void
test_signal(void)
{
	pthread_t tid;

	subtest = 4;
	signal(SIGUSR1, handler);
	t_init = 5;
	raise(SIGUSR1);
	if (handler_saw != 5) e(1);
	if (pthread_create(&tid, NULL, signal_thread, NULL) != 0) e(2);
	if (pthread_join(tid, NULL) != 0) e(3);
	if (handler_saw != 4242) e(4);
	signal(SIGUSR1, SIG_DFL);
}

/*
 * dlopen(): the module's TLS, per thread, allocated on first use.
 */
static long *(*mod_addr)(void);
static long (*mod_bump)(long);

static void *
module_thread(void *arg)
{
	long *p = mod_addr();

	(void)arg;
	if (*p != 115) return (void *)1;
	if (mod_bump(5) != 120) return (void *)2;
	if (mod_bump(5) != 125) return (void *)3;
	return p;
}

static void
test_module(const char *path)
{
	void *h, *r;
	pthread_t tid;
	long *p;

	subtest = 5;
	if ((h = dlopen(path, RTLD_NOW)) == NULL) {
		fprintf(stderr, "dlopen %s: %s\n", path, dlerror());
		e(1);
		return;
	}
	mod_addr = (long *(*)(void))dlsym(h, "tlsmod_addr");
	mod_bump = (long (*)(long))dlsym(h, "tlsmod_bump");
	if (mod_addr == NULL || mod_bump == NULL) e(2);
	p = mod_addr();
	if (*p != 115) e(3);
	*p = 200;
	if (mod_bump(1) != 201) e(4);
	if (pthread_create(&tid, NULL, module_thread, NULL) != 0) e(5);
	if (pthread_join(tid, &r) != 0) e(6);
	if ((uintptr_t)r < 16) e(7);
	if (r == p) e(8);
	if (*p != 200 || mod_bump(0) != 201) e(9);
	dlclose(h);
}

int
main(int argc, char **argv)
{
	start(115);
	test_main();
	test_threads();
	test_fork();
	test_signal();
	if (argc > 1)
		test_module(argv[1]);
	else
		e(99);
	quit();
	return 0;
}

#else /* !__x86_64__ */

int
main(void)
{
	/* ELF TLS is amd64 only. */
	start(115);
	quit();
	return 0;
}

#endif
