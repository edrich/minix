/* test108: kernel threads, first slice (PLAN.md Phase 13, milestone 13.1):
 * _lwp_create(2), _lwp_exit(2), _lwp_self(2), _lwp_makecontext(3).
 *
 * In 13.1 a thread may only compute and make the PM calls _lwp_*, getpid
 * and exit; VFS does not know threads yet, so the threads here never touch
 * a file descriptor (nor e(), which prints).  They report through shared
 * variables that the main thread checks.
 */
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <sys/lwp.h>
#include <lwp.h>
#include <ucontext.h>
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define ITERATIONS 1

#include "common.h"

#define STACK_SIZE	(64 * 1024)
#define MAX_THREADS	8
#define LOOPS		600		/* more than NR_PROCS slots in total */

/* The TLS block a thread's private pointer refers to: as with TLS variant
 * II, its first word points to itself, so %fs:0 (amd64) / %gs:0 (i386)
 * reads the block's own address.
 */
struct tls {
	struct tls *self;
	int id;
};

static struct tls tls[MAX_THREADS];
static char *stacks[MAX_THREADS];

static volatile int stop;
static volatile unsigned long count[MAX_THREADS];
static volatile int failed[MAX_THREADS];
static volatile lwpid_t self[MAX_THREADS];
static volatile int done[MAX_THREADS];
static volatile int result[MAX_THREADS];
static volatile int err[MAX_THREADS];

static void *
tls_get(void)
{
	void *p;

#if defined(__x86_64__)
	__asm__ __volatile__("movq %%fs:0, %0" : "=r" (p));
#elif defined(__i386__)
	__asm__ __volatile__("movl %%gs:0, %0" : "=r" (p));
#else
	p = NULL;
#endif
	return p;
}

static lwpid_t
spawn(void (*fn)(void *), int i)
{
	ucontext_t uc;
	lwpid_t lid;

	tls[i].self = &tls[i];
	tls[i].id = i;
	_lwp_makecontext(&uc, fn, (void *)(intptr_t)i, &tls[i], stacks[i],
	    STACK_SIZE);
	/* Detached: nobody calls _lwp_wait() here (an ended undetached
	 * thread keeps its slot until then).
	 */
	if (_lwp_create(&uc, LWP_DETACHED, &lid) != 0) return -1;
	return lid;
}

/* Spin until a thread sets *flag; give up after a few seconds. */
static int
wait_flag(volatile int *flag)
{
	time_t t0 = time(NULL);

	while (!*flag)
		if (time(NULL) - t0 > 10) return 0;
	return 1;
}

/* Spin until *count reaches n; give up after a few seconds. */
static int
wait_count(volatile int *count, int n)
{
	time_t t0 = time(NULL);

	while (*count != n)
		if (time(NULL) - t0 > 10) return 0;
	return 1;
}

/* Counts while checking its TLS base and its id, until told to stop. */
static void
counter(void *arg)
{
	int i = (int)(intptr_t)arg;

	self[i] = _lwp_self();
	while (!stop) {
		if (tls_get() != &tls[i]) failed[i] = 1;
		count[i]++;
	}
	done[i] = 1;
	_lwp_exit();
	failed[i] = 2;			/* not reached */
}

static void
test108a(void)
{
/* Threads run concurrently with the main thread and with each other, each
 * with its own TLS base and id, and end with _lwp_exit().
 */
	lwpid_t lid[3];
	unsigned long c0;
	time_t t0;
	int i;

	subtest = 1;

	stop = 0;
	for (i = 0; i < 3; i++) {
		count[i] = 0;
		failed[i] = done[i] = 0;
		self[i] = 0;
		if ((lid[i] = spawn(counter, i)) == -1) e(1);
	}

	/* All of them must count, and keep counting while the main thread
	 * spins (it only makes the odd time() call to PM).
	 */
	t0 = time(NULL);
	while (count[0] == 0 || count[1] == 0 || count[2] == 0)
		if (time(NULL) - t0 > 10) { e(2); break; }
	c0 = count[1];
	t0 = time(NULL);
	while (count[1] == c0)
		if (time(NULL) - t0 > 10) { e(3); break; }

	stop = 1;
	for (i = 0; i < 3; i++) {
		if (!wait_flag(&done[i])) e(4);
		if (failed[i]) e(5);
		if (self[i] != lid[i]) e(6);
		if (lid[i] == _lwp_self()) e(7);
	}
	if (lid[0] == lid[1] || lid[1] == lid[2]) e(8);
}

/* Makes a few PM calls and reports the results. */
static void
caller(void *arg)
{
	int i = (int)(intptr_t)arg;

	result[i] = getpid();
	if (access("/", F_OK) != 0)
		err[i] = 1;		/* VFS knows threads since 13.3 */
	done[i] = 1;
	_lwp_exit();
}

static void
test108b(void)
{
/* Calls from a thread: getpid() is the process's; VFS calls work. */
	subtest = 2;

	done[3] = err[3] = 0;
	result[3] = -1;
	if (spawn(caller, 3) == -1) e(1);
	if (!wait_flag(&done[3])) e(2);
	if (result[3] != getpid()) e(3);
	if (err[3]) e(4);
}

static void
quick(void *arg)
{
	int i = (int)(intptr_t)arg;

	done[i]++;
	_lwp_exit();
}

static void
returner(void *arg)
{
	int i = (int)(intptr_t)arg;

	/* Return from the start function: ends in _lwp_exit(). */
	done[i]++;
}

static void
test108c(void)
{
/* Many more threads over time than there are process slots: an ended
 * thread's slot is free again.  Also bad arguments.
 */
	ucontext_t uc;
	int n, r, i;

	subtest = 3;

	/* Thread n runs on stack 4 + n % 4: a thread may still be on its
	 * way into _lwp_exit() (on its stack) after it set its flag, so its
	 * stack is not reused right away.
	 */
	for (i = 4; i < 8; i++) done[i] = 0;
	for (n = 0; n < LOOPS; n++) {
		i = 4 + n % 4;
		/* Earlier threads may not have ended yet. */
		while ((r = spawn((n & 1) ? returner : quick, i)) == -1 &&
		    errno == EAGAIN)
			;
		if (r == -1) { e(1); break; }
		if (!wait_count(&done[i], n / 4 + 1)) {
			printf("thread %d: done[%d] = %d\n", n, i, done[i]);
			e(6);
			break;
		}
	}

	/* A bad context pointer, bad flags. */
	if (_lwp_create((ucontext_t *)8, 0, NULL) != -1) e(2);
	if (errno != EFAULT) e(3);
	_lwp_makecontext(&uc, quick, 0, &tls[0], stacks[0], STACK_SIZE);
	if (_lwp_create(&uc, LWP_SUSPENDED, NULL) != -1) e(4);
	if (errno != EINVAL) e(5);
}

/* Runs fn in a child process; returns its wait status. */
static int
in_child(void (*fn)(void))
{
	pid_t pid;
	int status;

	if ((pid = fork()) == -1) e(90);
	if (pid == 0) {
		fn();
		_exit(99);
	}
	if (waitpid(pid, &status, 0) != pid) e(91);
	return status;
}

static void
spinner(void *arg)
{
	(void)arg;
	for (;;)
		;
}

static void
exiter(void *arg)
{
	(void)arg;
	_exit(42);
}

static void
segv(void *arg)
{
	(void)arg;
	*(volatile int *)8 = 1;
}

static void
child_thread_exits(void)
{
	spawn(spinner, 1);
	spawn(exiter, 0);
	for (;;)
		;
}

static void
child_thread_faults(void)
{
	spawn(spinner, 1);
	spawn(segv, 0);
	for (;;)
		;
}

static void
child_main_exits(void)
{
	int i;

	for (i = 0; i < 3; i++)
		if (spawn(spinner, i) == -1) _exit(98);
	_exit(7);
}

static void
child_killed(void)
{
	int i;

	for (i = 0; i < 3; i++)
		if (spawn(spinner, i) == -1) _exit(98);
	kill(getpid(), SIGKILL);
	for (;;)
		;
}

static void
last_one(void *arg)
{
	volatile unsigned long n;

	(void)arg;
	for (n = 0; n < 20000000UL; n++)
		;
	_lwp_exit();		/* the last thread: the process exits, 0 */
}

static void
child_leader_lwp_exit(void)
{
	/* The first thread may end while others run (13.2). */
	if (spawn(last_one, 1) == -1) _exit(98);
	_lwp_exit();
	_exit(97);		/* not reached */
}

static void
child_forks(void)
{
	pid_t pid;
	int status;

	/* The fork child has only the forking thread. */
	stop = 0;
	count[1] = 0;
	if (spawn(counter, 1) == -1) _exit(98);
	if ((pid = fork()) == -1) _exit(97);
	if (pid == 0) {
		unsigned long c = count[1];
		time_t t0 = time(NULL);
		while (time(NULL) - t0 < 2)
			if (count[1] != c) _exit(96);	/* a thread ran */
		_exit(3);
	}
	if (waitpid(pid, &status, 0) != pid) _exit(95);
	if (!WIFEXITED(status)) _exit(94);
	_exit(WEXITSTATUS(status));
}

static void
child_execs(void)
{
	int i;

	for (i = 0; i < 3; i++)
		if (spawn(spinner, i) == -1) _exit(98);
	execl("/bin/sh", "sh", "-c", "exit 6", (char *)NULL);
	_exit(97);
}

static void
test108d(void)
{
/* The ends of a threaded process: exit() in a thread, a fault in a thread,
 * exit() and SIGKILL while threads run, fork() and exec() with threads.
 */
	int s;

	subtest = 4;

	s = in_child(child_thread_exits);
	if (!WIFEXITED(s) || WEXITSTATUS(s) != 42) e(1);

	s = in_child(child_thread_faults);
	if (!WIFSIGNALED(s) || WTERMSIG(s) != SIGSEGV) e(2);

	s = in_child(child_main_exits);
	if (!WIFEXITED(s) || WEXITSTATUS(s) != 7) e(3);

	s = in_child(child_killed);
	if (!WIFSIGNALED(s) || WTERMSIG(s) != SIGKILL) e(4);

	s = in_child(child_leader_lwp_exit);
	if (!WIFEXITED(s) || WEXITSTATUS(s) != 0) e(5);

	s = in_child(child_forks);
	if (!WIFEXITED(s) || WEXITSTATUS(s) != 3) e(6);

	s = in_child(child_execs);
	if (!WIFEXITED(s) || WEXITSTATUS(s) != 6) e(7);
}

int
main(int argc, char **argv)
{
	struct rlimit rl;
	int i, m = 0xF;

	start(108);

	/* Children that fault on purpose: no core files. */
	rl.rlim_cur = rl.rlim_max = 0;
	if (setrlimit(RLIMIT_CORE, &rl) != 0) e(0);

	if (argc == 2)
		m = atoi(argv[1]);

	for (i = 0; i < MAX_THREADS; i++) {
		stacks[i] = mmap(NULL, STACK_SIZE, PROT_READ | PROT_WRITE,
		    MAP_ANON | MAP_PRIVATE, -1, 0);
		if (stacks[i] == MAP_FAILED) e(0);
	}

	for (i = 0; i < ITERATIONS; i++) {
		if (m & 0x1) test108a();
		if (m & 0x2) test108b();
		if (m & 0x4) test108c();
		if (m & 0x8) test108d();
	}

	quit();

	return 0;
}
