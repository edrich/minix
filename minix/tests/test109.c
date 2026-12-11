/* test109: kernel threads, PM semantics (PLAN.md Phase 13, milestone 13.2):
 * _lwp_park/_lwp_unpark/_lwp_unpark_all, _lwp_wait/_lwp_detach, signals per
 * thread, the first thread ending first, wait4() from a thread, private
 * pointers and names.
 *
 * Threads may not make VFS calls yet (13.3), so they never print (nor call
 * e()); they report through shared variables that the main thread checks.
 *
 * "test109 256" runs a park/unpark ping-pong benchmark (PLAN.md O2) and
 * prints its rate next to a pipe ping-pong between two processes.
 */
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <sys/lwp.h>
#include <lwp.h>
#include <ucontext.h>
#include <errno.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define ITERATIONS 1

#include "common.h"

#define STACK_SIZE	(64 * 1024)
#define NSTACKS		32
#define LOOPS		600
#define TIMEOUT		10		/* seconds for any wait */

struct tls {
	struct tls *self;
	int id;
};

static struct tls tls[NSTACKS], other_tls, main_tls;
static char *stacks[NSTACKS];

static volatile int flag[NSTACKS];
static volatile int res[NSTACKS];
static volatile int err2[NSTACKS];
static volatile lwpid_t lids[NSTACKS];
static volatile int stop;
static volatile int turn;
static volatile lwpid_t main_lid;

static volatile lwpid_t handler_lid;
static volatile int handler_sig;
static volatile int handler_count;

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
spawn_ex(void (*fn)(void *), int i, unsigned long flags, const sigset_t *mask)
{
	ucontext_t uc;
	lwpid_t lid;

	tls[i].self = &tls[i];
	tls[i].id = i;
	_lwp_makecontext(&uc, fn, (void *)(intptr_t)i, &tls[i], stacks[i],
	    STACK_SIZE);
	if (mask != NULL) {
		uc.uc_sigmask = *mask;
		uc.uc_flags |= _UC_SIGMASK;
	}
	if (_lwp_create(&uc, flags, &lid) != 0) return -1;
	lids[i] = lid;
	return lid;
}

static lwpid_t
spawn(void (*fn)(void *), int i)
{
	return spawn_ex(fn, i, LWP_DETACHED, NULL);
}

static int
wait_for(volatile int *p)
{
	time_t t0 = time(NULL);

	while (!*p)
		if (time(NULL) - t0 > TIMEOUT) return 0;
	return 1;
}

static void
spin(unsigned long n)
{
	volatile unsigned long i;

	for (i = 0; i < n; i++)
		;
}

/* Send 'sig' to thread 'lid' until *done is set (it may arrive before
 * the thread sleeps, and must then be sent again); 0 on timeout.
 */
static int
kill_until(lwpid_t lid, int sig, volatile int *done)
{
	time_t t0 = time(NULL);

	while (!*done) {
		if (_lwp_kill(lid, sig) != 0) return 0;
		spin(1000000);
		if (time(NULL) - t0 > TIMEOUT) return 0;
	}
	return 1;
}

static void
handler(int sig)
{
	handler_lid = _lwp_self();
	handler_sig = sig;
	handler_count++;
}

static void
set_handler(int sig, void (*fn)(int))
{
	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = fn;
	sigemptyset(&sa.sa_mask);
	if (sigaction(sig, &sa, NULL) != 0) e(80);
}

static void
block(int how, int sig)
{
	sigset_t set;

	sigemptyset(&set);
	sigaddset(&set, sig);
	if (sigprocmask(how, &set, NULL) != 0) e(81);
}

static double
now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* ---- a: park / unpark --------------------------------------------- */

static void
pong(void *arg)
{
	int i = (int)(intptr_t)arg, n;

	for (n = 0; n < res[i]; n++) {
		while (turn == 0)
			_lwp_park(CLOCK_MONOTONIC, 0, NULL, 0, NULL, NULL);
		turn = 0;
		_lwp_unpark(main_lid, NULL);
	}
	flag[i] = 1;
	_lwp_exit();
}

/* n round trips between the main thread and a thread; returns seconds. */
static double
pingpong(int n)
{
	double t0;
	int i;

	main_lid = _lwp_self();
	turn = 0;
	flag[0] = 0;
	res[0] = n;
	if (spawn(pong, 0) == -1) e(70);
	t0 = now();
	for (i = 0; i < n; i++) {
		turn = 1;
		_lwp_unpark(lids[0], NULL);
		while (turn == 1)
			_lwp_park(CLOCK_MONOTONIC, 0, NULL, 0, NULL, NULL);
	}
	t0 = now() - t0;
	if (!wait_for(&flag[0])) e(71);
	return t0;
}

static void
parker(void *arg)
{
	int i = (int)(intptr_t)arg;

	err2[i] = 0;
	flag[i] = 1;			/* ready */
	while (!stop)
		_lwp_park(CLOCK_MONOTONIC, 0, NULL, 0, NULL, NULL);
	res[i] = 1;
	_lwp_exit();
}

static void
test109a(void)
{
	struct timespec ts;
	lwpid_t all[3];
	double t;
	int i;

	subtest = 1;

	/* An unpark before the park is not lost. */
	if (_lwp_unpark(_lwp_self(), NULL) != 0) e(1);
	if (_lwp_park(CLOCK_MONOTONIC, 0, NULL, 0, NULL, NULL) != -1) e(2);
	if (errno != EALREADY) e(3);

	/* Timeouts: relative, absolute in the past, bad. */
	ts.tv_sec = 0;
	ts.tv_nsec = 100 * 1000 * 1000;
	t = now();
	if (_lwp_park(CLOCK_MONOTONIC, 0, &ts, 0, NULL, NULL) != -1) e(4);
	if (errno != ETIMEDOUT) e(5);
	t = now() - t;
	if (t < 0.08 || t > 2.0) e(6);

	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_sec -= 1;
	t = now();
	if (_lwp_park(CLOCK_REALTIME, TIMER_ABSTIME, &ts, 0, NULL, NULL) != -1)
		e(7);
	if (errno != ETIMEDOUT) e(8);
	if (now() - t > 0.5) e(9);

	clock_gettime(CLOCK_MONOTONIC, &ts);
	ts.tv_nsec = 0;
	ts.tv_sec += 1;
	t = now();
	if (_lwp_park(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, 0, NULL, NULL) != -1)
		e(10);
	if (errno != ETIMEDOUT) e(11);
	if (now() - t > 1.5) e(12);

	ts.tv_sec = 0;
	ts.tv_nsec = 2000000000L;
	if (_lwp_park(CLOCK_MONOTONIC, 0, &ts, 0, NULL, NULL) != -1) e(13);
	if (errno != EINVAL) e(14);
	ts.tv_nsec = 1000;
	if (_lwp_park(1234, 0, &ts, 0, NULL, NULL) != -1) e(15);
	if (errno != EINVAL) e(16);

	if (_lwp_unpark(12345, NULL) != -1) e(17);
	if (errno != ESRCH) e(18);

	/* Ping-pong: every wakeup arrives. */
	(void)pingpong(2000);

	/* _lwp_unpark_all. */
	if (_lwp_unpark_all(NULL, 0, NULL) <= 0) e(19);
	stop = 0;
	for (i = 1; i <= 3; i++) {
		flag[i] = res[i] = 0;
		if ((all[i - 1] = spawn(parker, i)) == -1) e(20);
	}
	for (i = 1; i <= 3; i++)
		if (!wait_for(&flag[i])) e(21);
	spin(2000000);			/* let them park */
	stop = 1;
	if (_lwp_unpark_all(all, 3, NULL) != 0) e(22);
	for (i = 1; i <= 3; i++)
		if (!wait_for(&res[i])) e(23);
}

/* ---- b: _lwp_wait / _lwp_detach ------------------------------------ */

static void
quitter(void *arg)
{
	int i = (int)(intptr_t)arg;

	flag[i] = 1;
	_lwp_exit();
}

static void
holder(void *arg)
{
	int i = (int)(intptr_t)arg;

	flag[i] = 1;
	while (!stop)
		;
	_lwp_exit();
}

static void
test109b(void)
{
	lwpid_t lid, d;
	int n;

	subtest = 2;

	/* Wait for a given thread, then for any. */
	flag[4] = 0;
	if ((lid = spawn_ex(quitter, 4, 0, NULL)) == -1) e(1);
	if (_lwp_wait(lid, &d) != 0) e(2);
	if (d != lid) e(3);
	if ((lid = spawn_ex(quitter, 4, 0, NULL)) == -1) e(4);
	if (_lwp_wait(0, &d) != 0) e(5);
	if (d != lid) e(6);

	/* Deadlocks and errors. */
	if (_lwp_wait(_lwp_self(), NULL) != -1 || errno != EDEADLK) e(7);
	if (_lwp_wait(0, NULL) != -1 || errno != EDEADLK) e(8);
	if (_lwp_wait(12345, NULL) != -1 || errno != ESRCH) e(9);

	/* A detached thread cannot be waited for. */
	stop = 0;
	flag[5] = 0;
	if ((lid = spawn(holder, 5)) == -1) e(10);
	if (!wait_for(&flag[5])) e(11);
	if (_lwp_wait(lid, NULL) != -1 || errno != EINVAL) e(12);
	if (_lwp_detach(lid) != -1 || errno != EINVAL) e(13);
	stop = 1;

	/* Detaching an undetached thread: it is reaped when it ends. */
	flag[6] = 0;
	if ((lid = spawn_ex(quitter, 6, 0, NULL)) == -1) e(14);
	if (!wait_for(&flag[6])) e(15);
	if (_lwp_detach(lid) != 0) e(16);
	if (_lwp_wait(lid, NULL) != -1) e(17);
	if (errno != ESRCH && errno != EINVAL) e(18);

	/* Many more threads than slots, each waited for: the stack is free
	 * again as soon as _lwp_wait() returns.
	 */
	for (n = 0; n < LOOPS; n++) {
		if ((lid = spawn_ex(quitter, 7, 0, NULL)) == -1) { e(19); break; }
		if (_lwp_wait(lid, &d) != 0 || d != lid) { e(20); break; }
	}
}

/* ---- c: signals ---------------------------------------------------- */

static sigjmp_buf jb;
static volatile lwpid_t segv_lid;

static void
segv_handler(int sig)
{
	(void)sig;
	segv_lid = _lwp_self();
	siglongjmp(jb, 1);
}

static void
waiter_for_sig(void *arg)
{
	/* Spins until a handler ran in this thread. */
	int i = (int)(intptr_t)arg;

	flag[i] = 1;
	while (handler_count == 0)
		;
	res[i] = 1;
	_lwp_exit();
}

static void
faulter(void *arg)
{
	int i = (int)(intptr_t)arg;

	if (sigsetjmp(jb, 1) == 0)
		*(volatile int *)8 = 1;
	else
		res[i] = 1;		/* recovered */
	_lwp_exit();
}

static void
unblocker(void *arg)
{
	/* Unblocks SIGUSR2, then waits for it. */
	int i = (int)(intptr_t)arg;
	sigset_t set;

	sigemptyset(&set);
	sigaddset(&set, SIGUSR2);
	if (sigprocmask(SIG_UNBLOCK, &set, NULL) != 0) err2[i] = 1;
	flag[i] = 1;
	while (handler_count == 0)
		;
	res[i] = 1;
	_lwp_exit();
}

static void
late_unblocker(void *arg)
{
	/* Unblocks SIGUSR2 once told to. */
	int i = (int)(intptr_t)arg;
	sigset_t set;

	flag[i] = 1;
	while (!stop)
		;
	sigemptyset(&set);
	sigaddset(&set, SIGUSR2);
	if (sigprocmask(SIG_UNBLOCK, &set, NULL) != 0) err2[i] = 1;
	res[i] = 1;
	_lwp_exit();
}

static void
park_intr(void *arg)
{
	/* Parks until a park returns EINTR. */
	int i = (int)(intptr_t)arg;

	flag[i] = 1;
	for (;;) {
		if (_lwp_park(CLOCK_MONOTONIC, 0, NULL, 0, NULL, NULL) == -1 &&
		    errno == EINTR)
			break;
	}
	res[i] = 1;
	_lwp_exit();
}

static void
suspender(void *arg)
{
	int i = (int)(intptr_t)arg;
	int r;
	sigset_t empty;

	sigemptyset(&empty);
	flag[i] = 1;
	if ((r = sigsuspend(&empty)) != -1 || errno != EINTR)
		err2[i] = 1000 + r * 100 + errno;
	res[i] = 1;
	_lwp_exit();
}

static void
mask_reporter(void *arg)
{
	int i = (int)(intptr_t)arg;
	sigset_t set;

	if (sigprocmask(SIG_BLOCK, NULL, &set) != 0) err2[i] = 1;
	res[i] = sigismember(&set, SIGUSR1) ? 2 : 1;
	_lwp_exit();
}

static void
self_killer(void *arg)
{
	int i = (int)(intptr_t)arg;
	sigset_t set;

	sigemptyset(&set);
	sigaddset(&set, SIGUSR2);
	if (sigprocmask(SIG_UNBLOCK, &set, NULL) != 0) err2[i] = 1;
	if (kill(getpid(), SIGUSR2) != 0) err2[i] = 2;
	/* Only this thread takes SIGUSR2: the handler has run here by now. */
	if (handler_count != 1 || handler_lid != _lwp_self()) err2[i] = 3;
	res[i] = 1;
	_lwp_exit();
}

static void
actor(void *arg)
{
	int i = (int)(intptr_t)arg;
	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = handler;
	sigemptyset(&sa.sa_mask);
	if (sigaction(SIGUSR1, &sa, NULL) != 0) err2[i] = 1;
	res[i] = 1;
	_lwp_exit();
}

static void
spinner(void *arg)
{
	(void)arg;
	for (;;)
		;
}

static void
term_spinner(void *arg)
{
	sigset_t set;

	(void)arg;
	sigemptyset(&set);
	sigaddset(&set, SIGTERM);
	sigprocmask(SIG_UNBLOCK, &set, NULL);
	for (;;)
		;
}

static void
child_term_routed(void)
{
	sigset_t set;

	/* The first thread blocks SIGTERM; the other thread does not. */
	sigemptyset(&set);
	sigaddset(&set, SIGTERM);
	sigprocmask(SIG_BLOCK, &set, NULL);
	if (spawn(term_spinner, 1) == -1) _exit(98);
	for (;;)
		;
}

static int
in_child(void (*fn)(void), int sig_after)
{
	pid_t pid;
	int status;

	if ((pid = fork()) == -1) e(90);
	if (pid == 0) {
		fn();
		_exit(99);
	}
	if (sig_after) {
		usleep(500000);
		kill(pid, sig_after);
	}
	if (waitpid(pid, &status, 0) != pid) e(91);
	return status;
}

static void
test109c(void)
{
	sigset_t set;
	lwpid_t lid;
	int i, s;

	subtest = 3;

	set_handler(SIGUSR1, handler);
	set_handler(SIGUSR2, handler);

	/* _lwp_kill: the handler runs in the target thread. */
	handler_count = 0;
	flag[9] = res[9] = 0;
	if ((lid = spawn(waiter_for_sig, 9)) == -1) e(1);
	if (!wait_for(&flag[9])) e(2);
	if (_lwp_kill(lid, SIGUSR1) != 0) e(3);
	if (!wait_for(&res[9])) e(4);
	if (handler_lid != lid || handler_sig != SIGUSR1) e(5);

	/* A trap in a thread runs the handler in that thread. */
	set_handler(SIGSEGV, segv_handler);
	res[10] = 0;
	segv_lid = 0;
	if ((lid = spawn(faulter, 10)) == -1) e(6);
	if (!wait_for(&res[10])) e(7);
	if (segv_lid != lid) e(8);
	set_handler(SIGSEGV, SIG_DFL);

	/* A signal for the process goes to a thread that does not block it. */
	block(SIG_BLOCK, SIGUSR2);
	handler_count = 0;
	flag[11] = res[11] = err2[11] = 0;
	if ((lid = spawn(unblocker, 11)) == -1) e(9);
	if (!wait_for(&flag[11])) e(10);
	if (kill(getpid(), SIGUSR2) != 0) e(11);
	if (!wait_for(&res[11])) e(12);
	if (handler_lid != lid || err2[11]) e(13);

	/* ... and stays pending until one unblocks it. */
	handler_count = 0;
	stop = 0;
	flag[12] = res[12] = err2[12] = 0;
	if ((lid = spawn(late_unblocker, 12)) == -1) e(14);
	if (!wait_for(&flag[12])) e(15);
	if (kill(getpid(), SIGUSR2) != 0) e(16);
	spin(5000000);
	if (handler_count != 0) e(17);
	if (sigpending(&set) != 0 || !sigismember(&set, SIGUSR2)) e(18);
	stop = 1;
	if (!wait_for(&res[12])) e(19);
	if (handler_count != 1 || handler_lid != lid || err2[12]) e(20);

	/* kill() of its own process from the only thread that takes it. */
	handler_count = 0;
	res[13] = err2[13] = 0;
	if (spawn(self_killer, 13) == -1) e(21);
	if (!wait_for(&res[13])) e(22);
	if (err2[13]) e(23);
	block(SIG_UNBLOCK, SIGUSR2);

	/* A caught signal interrupts _lwp_park(). */
	handler_count = 0;
	flag[14] = res[14] = 0;
	if ((lid = spawn(park_intr, 14)) == -1) e(24);
	if (!wait_for(&flag[14])) e(25);
	if (!kill_until(lid, SIGUSR1, &res[14])) e(27);

	/* So does _lwp_wakeup(), which fails for a thread that is not
	 * sleeping.
	 */
	flag[15] = res[15] = 0;
	if ((lid = spawn(park_intr, 15)) == -1) e(28);
	if (!wait_for(&flag[15])) e(29);
	for (i = 0; i < 1000 && _lwp_wakeup(lid) != 0; i++) {
		if (errno != ENODEV) e(30);
		spin(100000);
	}
	if (!wait_for(&res[15])) e(31);
	if (_lwp_wakeup(_lwp_self()) != -1 || errno != ENODEV) e(32);

	/* And sigsuspend() in a thread. */
	flag[16] = res[16] = err2[16] = 0;
	if ((lid = spawn(suspender, 16)) == -1) e(33);
	if (!wait_for(&flag[16])) e(34);
	if (!kill_until(lid, SIGUSR1, &res[16])) e(36);
	if (err2[16]) { printf("sigsuspend: %d\n", err2[16]); e(46); }

	/* A new thread gets the creator's mask, or the context's. */
	block(SIG_BLOCK, SIGUSR1);
	res[17] = err2[17] = 0;
	if (spawn(mask_reporter, 17) == -1) e(37);
	if (!wait_for(&res[17]) || res[17] != 2 || err2[17]) e(38);
	sigemptyset(&set);
	res[18] = err2[18] = 0;
	if (spawn_ex(mask_reporter, 18, LWP_DETACHED, &set) == -1) e(39);
	if (!wait_for(&res[18]) || res[18] != 1 || err2[18]) e(40);
	block(SIG_UNBLOCK, SIGUSR1);

	/* sigaction() in a thread sets the process's action. */
	set_handler(SIGUSR1, SIG_IGN);
	res[19] = err2[19] = 0;
	if (spawn(actor, 19) == -1) e(41);
	if (!wait_for(&res[19]) || err2[19]) e(42);
	handler_count = 0;
	if (kill(getpid(), SIGUSR1) != 0) e(43);
	if (handler_count != 1 || handler_lid != _lwp_self()) e(44);

	/* A terminating signal that only a thread takes ends the process. */
	s = in_child(child_term_routed, SIGTERM);
	if (!WIFSIGNALED(s) || WTERMSIG(s) != SIGTERM) e(45);

	set_handler(SIGUSR1, SIG_DFL);
	set_handler(SIGUSR2, SIG_DFL);
}

/* ---- d: the first thread ends first -------------------------------- */

static volatile pid_t saved_pid;

static void
survivor(void *arg)
{
	(void)arg;
	spin(20000000);
	if (getpid() != saved_pid) _exit(97);
	if (kill(getpid(), 0) != 0) _exit(96);
	_exit(9);
}

static void
child_leader_first(void)
{
	saved_pid = getpid();
	if (spawn(survivor, 1) == -1) _exit(98);
	_lwp_exit();
	_exit(95);
}

static void
child_leader_first_killed(void)
{
	if (spawn(spinner, 1) == -1) _exit(98);
	_lwp_exit();
	_exit(95);
}

static void
test109d(void)
{
	int s;

	subtest = 4;

	s = in_child(child_leader_first, 0);
	if (!WIFEXITED(s) || WEXITSTATUS(s) != 9) e(1);

	/* Process signals go to the remaining threads. */
	s = in_child(child_leader_first_killed, SIGTERM);
	if (!WIFSIGNALED(s) || WTERMSIG(s) != SIGTERM) e(2);
}

/* ---- e: wait4 from a thread ---------------------------------------- */

static volatile pid_t child_pid;

static void
reaper(void *arg)
{
	int i = (int)(intptr_t)arg, status;
	pid_t r;

	r = waitpid(child_pid, &status, 0);
	if (r != child_pid) err2[i] = 1;
	else if (!WIFEXITED(status) || WEXITSTATUS(status) != 4) err2[i] = 2;
	if (waitpid(-1, &status, WNOHANG) != -1 || errno != ECHILD)
		err2[i] = 3;
	res[i] = 1;
	_lwp_exit();
}

static void
test109e(void)
{
	pid_t pid;

	subtest = 5;

	if ((pid = fork()) == -1) e(1);
	if (pid == 0) {
		usleep(300000);		/* the thread waits first */
		_exit(4);
	}
	child_pid = pid;
	res[20] = err2[20] = 0;
	if (spawn(reaper, 20) == -1) e(2);
	if (!wait_for(&res[20])) e(3);
	if (err2[20]) e(4);
}

/* ---- f, g: private pointers, names --------------------------------- */

static void
privatizer(void *arg)
{
	int i = (int)(intptr_t)arg;

	if (_lwp_getprivate() != &tls[i]) err2[i] = 1;
	if (tls_get() != &tls[i]) err2[i] = 2;
	other_tls.self = &other_tls;
	_lwp_setprivate(&other_tls);
	if (_lwp_getprivate() != &other_tls) err2[i] = 3;
	if (tls_get() != &other_tls) err2[i] = 4;
	res[i] = 1;
	_lwp_exit();
}

static void
named(void *arg)
{
	int i = (int)(intptr_t)arg;

	flag[i] = 1;
	while (!stop)
		;
	_lwp_exit();
}

static void
test109f(void)
{
	char buf[32];
	lwpid_t lid;

	subtest = 6;

	res[22] = err2[22] = 0;
	if (spawn(privatizer, 22) == -1) e(1);
	if (!wait_for(&res[22])) e(2);
	if (err2[22]) e(3);

	/* The first thread too. */
	main_tls.self = &main_tls;
	_lwp_setprivate(&main_tls);
	if (_lwp_getprivate() != &main_tls) e(4);
	if (tls_get() != &main_tls) e(5);
	_lwp_setprivate(NULL);
	if (_lwp_getprivate() != NULL) e(6);

	/* Names. */
	stop = 0;
	flag[23] = 0;
	if ((lid = spawn(named, 23)) == -1) e(7);
	if (!wait_for(&flag[23])) e(8);
	if (_lwp_setname(lid, "worker") != 0) e(9);
	memset(buf, 0, sizeof(buf));
	if (_lwp_getname(lid, buf, sizeof(buf)) != 0) e(10);
	if (strcmp(buf, "worker") != 0) e(11);
	if (_lwp_getname(_lwp_self(), buf, sizeof(buf)) != 0) e(12);
	if (strncmp(buf, "test109", 7) != 0) e(13);
	stop = 1;
}

/* ---- benchmark (O2) ------------------------------------------------- */

static void
bench(void)
{
	int p1[2], p2[2], n = 200000, i;
	double t;
	char c = 'x';
	pid_t pid;

	t = pingpong(n);
	printf("\npark/unpark ping-pong: %d round trips in %.3f s: "
	    "%.0f/s, %.1f us each\n", n, t, n / t, t / n * 1e6);

	if (pipe(p1) != 0 || pipe(p2) != 0) e(1);
	if ((pid = fork()) == 0) {
		for (i = 0; i < n; i++) {
			if (read(p1[0], &c, 1) != 1) _exit(1);
			if (write(p2[1], &c, 1) != 1) _exit(1);
		}
		_exit(0);
	}
	t = now();
	for (i = 0; i < n; i++) {
		if (write(p1[1], &c, 1) != 1) e(2);
		if (read(p2[0], &c, 1) != 1) e(3);
	}
	t = now() - t;
	waitpid(pid, NULL, 0);
	printf("pipe ping-pong (processes): %d round trips in %.3f s: "
	    "%.0f/s, %.1f us each\n", n, t, n / t, t / n * 1e6);
	close(p1[0]); close(p1[1]); close(p2[0]); close(p2[1]);
}

int
main(int argc, char **argv)
{
	struct rlimit rl;
	int i, m = 0x3F;

	start(109);

	rl.rlim_cur = rl.rlim_max = 0;
	if (setrlimit(RLIMIT_CORE, &rl) != 0) e(0);

	if (argc == 2)
		m = atoi(argv[1]);

	for (i = 0; i < NSTACKS; i++) {
		stacks[i] = mmap(NULL, STACK_SIZE, PROT_READ | PROT_WRITE,
		    MAP_ANON | MAP_PRIVATE, -1, 0);
		if (stacks[i] == MAP_FAILED) e(0);
	}

	for (i = 0; i < ITERATIONS; i++) {
		if (m & 0x1) test109a();
		if (m & 0x2) test109b();
		if (m & 0x4) test109c();
		if (m & 0x8) test109d();
		if (m & 0x10) test109e();
		if (m & 0x20) test109f();
	}
	if (m & 0x100) bench();

	quit();

	return 0;
}
