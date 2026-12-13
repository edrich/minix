/* test114: accept4(2)/paccept(2), clock_nanosleep(2), sigaltstack(2) and
 * SA_ONSTACK, and (amd64) SA_SIGINFO handlers: siginfo_t of faults and a
 * ucontext_t whose changes take effect when the handler returns.
 */
#include <sys/types.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include "common.h"

int max_error = 4;

#define SOCKNAME "sock114"

/*
 * accept4() and paccept()
 */
static int
listener(int nonblock)
{
	struct sockaddr_un sun;
	int fd;

	(void)unlink(SOCKNAME);
	if ((fd = socket(AF_UNIX, SOCK_STREAM | (nonblock ? SOCK_NONBLOCK : 0),
	    0)) < 0) e(1);
	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	strlcpy(sun.sun_path, SOCKNAME, sizeof(sun.sun_path));
	if (bind(fd, (struct sockaddr *)&sun, sizeof(sun)) != 0) e(2);
	if (listen(fd, 5) != 0) e(3);
	return fd;
}

static int
connector(void)
{
	struct sockaddr_un sun;
	int fd;

	if ((fd = socket(AF_UNIX, SOCK_STREAM, 0)) < 0) e(4);
	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	strlcpy(sun.sun_path, SOCKNAME, sizeof(sun.sun_path));
	if (connect(fd, (struct sockaddr *)&sun, sizeof(sun)) != 0) e(5);
	return fd;
}

static void
check_flags(int fd, int cloexec, int nonblock)
{
	int fl;

	if ((fl = fcntl(fd, F_GETFD)) == -1) e(10);
	if (!!(fl & FD_CLOEXEC) != cloexec) e(11);
	if ((fl = fcntl(fd, F_GETFL)) == -1) e(12);
	if (!!(fl & O_NONBLOCK) != nonblock) e(13);
}

static void
test_accept4(void)
{
	struct sockaddr_un sun;
	socklen_t len;
	sigset_t mask;
	pid_t pid;
	int lfd, cfd, afd, status;

	subtest = 1;

	/* Flags given; accept() inherits those of a non-blocking listener,
	 * accept4() does not.
	 */
	lfd = listener(1);
	cfd = connector();
	len = sizeof(sun);
	if ((afd = accept4(lfd, (struct sockaddr *)&sun, &len,
	    SOCK_CLOEXEC | SOCK_NONBLOCK)) < 0) e(20);
	check_flags(afd, 1, 1);
	if (sun.sun_family != AF_UNIX) e(21);
	close(afd); close(cfd);

	cfd = connector();
	if ((afd = accept4(lfd, NULL, NULL, 0)) < 0) e(22);
	check_flags(afd, 0, 0);
	close(afd); close(cfd);

	cfd = connector();
	if ((afd = accept(lfd, NULL, NULL)) < 0) e(23);
	check_flags(afd, 0, 1);
	close(afd); close(cfd);

	cfd = connector();
	if ((afd = accept4(lfd, NULL, NULL, SOCK_CLOEXEC)) < 0) e(24);
	check_flags(afd, 1, 0);
	close(afd); close(cfd);

	/* Errors. */
	if (accept4(lfd, NULL, NULL, 0) != -1 || errno != EAGAIN) e(25);
	if (accept4(lfd, NULL, NULL, 0x00010000) != -1 || errno != EINVAL)
		e(26);
	if (accept4(-1, NULL, NULL, 0) != -1 || errno != EBADF) e(27);

	/* paccept() with a signal mask. */
	cfd = connector();
	sigemptyset(&mask);
	sigaddset(&mask, SIGUSR1);
	if ((afd = paccept(lfd, NULL, NULL, &mask, SOCK_NONBLOCK)) < 0) e(28);
	check_flags(afd, 0, 1);
	if (sigprocmask(SIG_SETMASK, NULL, &mask) != 0) e(29);
	if (sigismember(&mask, SIGUSR1)) e(30);
	close(afd); close(cfd);
	close(lfd);

	/* A blocking accept4() that has to wait: its flags must survive the
	 * suspension of the call.
	 */
	lfd = listener(0);
	if ((pid = fork()) == -1) e(31);
	if (pid == 0) {
		usleep(200000);
		cfd = connector();
		usleep(200000);
		exit(0);
	}
	if ((afd = accept4(lfd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK)) < 0)
		e(32);
	check_flags(afd, 1, 1);
	if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) ||
	    WEXITSTATUS(status) != 0) e(33);
	close(afd);
	close(lfd);
	(void)unlink(SOCKNAME);
}

/*
 * clock_nanosleep()
 */
static long long
now_ns(clockid_t clk)
{
	struct timespec ts;

	if (clock_gettime(clk, &ts) != 0) e(40);
	return (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void
on_alarm(int sig)
{
	(void)sig;
}

static void
test_clock_nanosleep(void)
{
	struct timespec ts, rem;
	struct sigaction sa;
	long long t0, t;

	subtest = 2;

	/* Relative. */
	ts.tv_sec = 0;
	ts.tv_nsec = 100000000;
	t0 = now_ns(CLOCK_MONOTONIC);
	if (clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, NULL) != 0) e(41);
	if (now_ns(CLOCK_MONOTONIC) - t0 < 100000000LL) e(42);

	/* Absolute, ahead and in the past; both clocks. */
	t0 = now_ns(CLOCK_MONOTONIC);
	t = t0 + 150000000LL;
	ts.tv_sec = t / 1000000000LL;
	ts.tv_nsec = t % 1000000000LL;
	if (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) != 0)
		e(43);
	if (now_ns(CLOCK_MONOTONIC) < t) e(44);
	t0 = now_ns(CLOCK_MONOTONIC);
	if (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) != 0)
		e(45);
	if (now_ns(CLOCK_MONOTONIC) - t0 > 50000000LL) e(46);

	t = now_ns(CLOCK_REALTIME) + 100000000LL;
	ts.tv_sec = t / 1000000000LL;
	ts.tv_nsec = t % 1000000000LL;
	if (clock_nanosleep(CLOCK_REALTIME, TIMER_ABSTIME, &ts, NULL) != 0)
		e(47);
	if (now_ns(CLOCK_REALTIME) < t) e(48);

	/* Errors come back as the result, not in errno. */
	errno = 0;
	ts.tv_sec = 0;
	ts.tv_nsec = 1000000000L;
	if (clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, NULL) != EINVAL) e(49);
	ts.tv_nsec = 0;
	if (clock_nanosleep((clockid_t)12345, 0, &ts, NULL) != EINVAL) e(50);
	if (errno != 0) e(51);

	/* Interrupted by a signal. */
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_alarm;
	if (sigaction(SIGALRM, &sa, NULL) != 0) e(52);
	alarm(1);
	ts.tv_sec = 5;
	ts.tv_nsec = 0;
	t0 = now_ns(CLOCK_MONOTONIC);
	if (clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, &rem) != EINTR) e(53);
	if (now_ns(CLOCK_MONOTONIC) - t0 > 4000000000LL) e(54);
	alarm(0);
	sa.sa_handler = SIG_DFL;
	(void)sigaction(SIGALRM, &sa, NULL);
}

/*
 * sigaltstack() and SA_ONSTACK
 */
static char *alt_base;
static size_t alt_size;
static volatile int h_onstack, h_ssflags, h_eperm, h_called, h_try;

static void
on_usr1(int sig)
{
	stack_t ss, nss;
	char here;

	(void)sig;
	h_called = 1;
	h_onstack = (&here >= alt_base && &here < alt_base + alt_size);
	if (sigaltstack(NULL, &ss) != 0)
		h_ssflags = -1;
	else
		h_ssflags = ss.ss_flags;
	if (h_try) {
		memset(&nss, 0, sizeof(nss));
		nss.ss_flags = SS_DISABLE;
		h_eperm = (sigaltstack(&nss, NULL) == -1 && errno == EPERM);
	}
}

static void *
thread_ss(void *arg)
{
	stack_t ss;

	(void)arg;
	if (sigaltstack(NULL, &ss) != 0) return (void *)1;
	if (!(ss.ss_flags & SS_DISABLE)) return (void *)2;
	return NULL;
}

static void
test_sigaltstack(void)
{
	struct sigaction sa;
	stack_t ss, oss;
	pthread_t t;
	void *tr;
	pid_t pid;
	int status;

	subtest = 3;

	if (sigaltstack(NULL, &oss) != 0) e(60);
	if (!(oss.ss_flags & SS_DISABLE)) e(61);

	alt_size = SIGSTKSZ;
	if ((alt_base = malloc(alt_size)) == NULL) e(62);

	/* Errors. */
	ss.ss_sp = alt_base;
	ss.ss_size = MINSIGSTKSZ - 1;
	ss.ss_flags = 0;
	if (sigaltstack(&ss, NULL) != -1 || errno != ENOMEM) e(63);
	ss.ss_size = alt_size;
	ss.ss_flags = SS_ONSTACK;
	if (sigaltstack(&ss, NULL) != -1 || errno != EINVAL) e(64);

	ss.ss_flags = 0;
	if (sigaltstack(&ss, NULL) != 0) e(65);
	if (sigaltstack(NULL, &oss) != 0) e(66);
	if (oss.ss_sp != alt_base || oss.ss_size != alt_size ||
	    oss.ss_flags != 0) e(67);

	/* A handler with SA_ONSTACK runs on the stack, and cannot change it. */
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_usr1;
	sa.sa_flags = SA_ONSTACK;
	if (sigaction(SIGUSR1, &sa, NULL) != 0) e(68);
	h_called = h_onstack = h_ssflags = h_eperm = 0;
	h_try = 1;
	if (kill(getpid(), SIGUSR1) != 0) e(69);
	if (!h_called || !h_onstack) e(70);
	if (h_ssflags != SS_ONSTACK) e(71);
	if (!h_eperm) e(72);

	/* One without it does not. */
	sa.sa_flags = 0;
	if (sigaction(SIGUSR1, &sa, NULL) != 0) e(73);
	h_called = h_onstack = h_try = 0;
	if (kill(getpid(), SIGUSR1) != 0) e(74);
	if (!h_called || h_onstack) e(75);
	if (h_ssflags != 0) e(76);

	/* A new thread has none; a forked child keeps the caller's. */
	if (pthread_create(&t, NULL, thread_ss, NULL) != 0) e(77);
	if (pthread_join(t, &tr) != 0 || tr != NULL) e(78);
	if ((pid = fork()) == -1) e(79);
	if (pid == 0) {
		if (sigaltstack(NULL, &oss) != 0) exit(1);
		if (oss.ss_sp != alt_base) exit(2);
		if (oss.ss_size != alt_size) exit(3);
		exit(oss.ss_flags == 0 ? 0 : 4);
	}
	if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) ||
	    WEXITSTATUS(status) != 0) e(80);

	/* Disabling it. */
	ss.ss_flags = SS_DISABLE;
	if (sigaltstack(&ss, NULL) != 0) e(81);
	if (sigaltstack(NULL, &oss) != 0 || !(oss.ss_flags & SS_DISABLE))
		e(82);
	sa.sa_handler = SIG_DFL;
	(void)sigaction(SIGUSR1, &sa, NULL);
}

#ifdef SA_SIGINFO
/*
 * SA_SIGINFO (amd64)
 */
static volatile void *si_addr_seen;
static volatile int si_code_seen, si_signo_seen, mask_ok;
static sigjmp_buf jb;

static void
on_segv(int sig, siginfo_t *si, void *ctx)
{
	ucontext_t *uc = ctx;

	si_signo_seen = si->si_signo;
	si_code_seen = si->si_code;
	si_addr_seen = si->si_addr;
	/* Skip the faulting "movq (%rdi), %rax" (3 bytes), as if it loaded
	 * 42.
	 */
	uc->uc_mcontext.__gregs[_REG_RIP] += 3;
	uc->uc_mcontext.__gregs[_REG_RAX] = 42;
	(void)sig;
}

static void
on_usr2(int sig, siginfo_t *si, void *ctx)
{
	ucontext_t *uc = ctx;

	si_signo_seen = si->si_signo;
	si_code_seen = si->si_code;
	mask_ok = sigismember(&uc->uc_sigmask, SIGHUP) &&
	    !sigismember(&uc->uc_sigmask, SIGUSR2) &&
	    (uc->uc_flags & _UC_CPU) && uc->uc_mcontext.__gregs[_REG_RSP] != 0;
	/* Changing the mask in the context changes it after the return. */
	sigdelset(&uc->uc_sigmask, SIGHUP);
	(void)sig;
}

static void
on_fpe(int sig, siginfo_t *si, void *ctx)
{
	si_signo_seen = si->si_signo;
	si_code_seen = si->si_code;
	si_addr_seen = si->si_addr;
	(void)sig; (void)ctx;
	siglongjmp(jb, 1);
}

static volatile int depth_reached;

static int
recurse(int n)
{
	volatile char buf[1024];

	buf[0] = (char)n;
	depth_reached = n;
	return recurse(n + 1) + buf[0];
}

static uintptr_t guard_lo, guard_hi;

static void
on_overflow(int sig, siginfo_t *si, void *ctx)
{
	uintptr_t a = (uintptr_t)si->si_addr;
	char here;

	(void)sig; (void)ctx;
	if ((char *)&here < alt_base || (char *)&here >= alt_base + alt_size)
		_exit(3);			/* not on the alternate stack */
	if (si->si_code != SEGV_MAPERR && si->si_code != SEGV_ACCERR)
		_exit(4);
	if (guard_hi != 0 && (a < guard_lo || a >= guard_hi))
		_exit(5);			/* not the guard */
	if (a == 0)
		_exit(6);
	_exit(7);
}

static void *
thread_overflow(void *arg)
{
	pthread_attr_t attr;
	void *stk;
	size_t size, gsize;
	stack_t ss;

	(void)arg;
	/* The thread's guard page is right below its stack. */
	if (pthread_getattr_np(pthread_self(), &attr) != 0) _exit(10);
	if (pthread_attr_getstack(&attr, &stk, &size) != 0) _exit(11);
	if (pthread_attr_getguardsize(&attr, &gsize) != 0 || gsize == 0)
		_exit(12);
	guard_lo = (uintptr_t)stk - gsize;
	guard_hi = (uintptr_t)stk;

	ss.ss_sp = alt_base;
	ss.ss_size = alt_size;
	ss.ss_flags = 0;
	if (sigaltstack(&ss, NULL) != 0) _exit(13);
	(void)recurse(0);
	_exit(14);
}

static void
test_siginfo(void)
{
	struct sigaction sa;
	sigset_t mask;
	stack_t ss;
	pthread_t t;
	char *page;
	long v;
	pid_t pid;
	int status;
	volatile int zero = 0, r;

	subtest = 4;

	/* A fault: si_addr is the faulting address; the handler resumes the
	 * process elsewhere through the ucontext_t.
	 */
	if ((page = mmap(NULL, 4096, PROT_NONE, MAP_ANON | MAP_PRIVATE, -1,
	    0)) == MAP_FAILED) e(90);
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = on_segv;
	sa.sa_flags = SA_SIGINFO;
	if (sigaction(SIGSEGV, &sa, NULL) != 0) e(91);
	v = 0;
	__asm__ volatile("movq (%1), %0" : "=a"(v) : "D"(page + 8) : "memory");
	if (v != 42) e(92);
	if (si_signo_seen != SIGSEGV) e(93);
	if (si_addr_seen != page + 8) e(94);
	if (si_code_seen != SEGV_MAPERR && si_code_seen != SEGV_ACCERR) e(95);
	sa.sa_handler = SIG_DFL;
	sa.sa_flags = 0;
	(void)sigaction(SIGSEGV, &sa, NULL);
	munmap(page, 4096);

	/* A signal from kill(): no fault details; the context's mask. */
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = on_usr2;
	sa.sa_flags = SA_SIGINFO;
	if (sigaction(SIGUSR2, &sa, NULL) != 0) e(96);
	sigemptyset(&mask);
	sigaddset(&mask, SIGHUP);
	if (sigprocmask(SIG_SETMASK, &mask, NULL) != 0) e(97);
	si_addr_seen = (void *)1;
	if (kill(getpid(), SIGUSR2) != 0) e(98);
	if (si_signo_seen != SIGUSR2) e(99);
	if (si_code_seen == SEGV_MAPERR) e(100);
	if (!mask_ok) e(101);
	if (sigprocmask(SIG_SETMASK, NULL, &mask) != 0) e(102);
	if (sigismember(&mask, SIGHUP)) e(103);
	sa.sa_handler = SIG_DFL;
	sa.sa_flags = 0;
	(void)sigaction(SIGUSR2, &sa, NULL);

	/* Divide by zero. */
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = on_fpe;
	sa.sa_flags = SA_SIGINFO;
	if (sigaction(SIGFPE, &sa, NULL) != 0) e(104);
	si_addr_seen = NULL;
	if (sigsetjmp(jb, 1) == 0) {
		int d = zero, q;

		/* An actual division: clang turns 1 / x into compares. */
		__asm__ volatile("cltd; idivl %2" : "=a"(q) : "a"(1), "r"(d)
		    : "rdx");
		r = q;
		e(105);
	}
	if (si_signo_seen != SIGFPE || si_code_seen != FPE_INTDIV) e(106);
	if (si_addr_seen == NULL) e(107);
	sa.sa_handler = SIG_DFL;
	sa.sa_flags = 0;
	(void)sigaction(SIGFPE, &sa, NULL);

	/* Stack overflow of the main thread, caught on the alternate stack,
	 * in a child.
	 */
	if ((pid = fork()) == -1) e(108);
	if (pid == 0) {
		ss.ss_sp = alt_base;
		ss.ss_size = alt_size;
		ss.ss_flags = 0;
		if (sigaltstack(&ss, NULL) != 0) _exit(20);
		memset(&sa, 0, sizeof(sa));
		sa.sa_sigaction = on_overflow;
		sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
		if (sigaction(SIGSEGV, &sa, NULL) != 0) _exit(21);
		(void)recurse(0);
		_exit(22);
	}
	if (waitpid(pid, &status, 0) != pid) e(109);
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 7) {
		printf("main overflow: status 0x%x\n", status);
		e(110);
	}

	/* Stack overflow of a thread: the fault is in its guard page. */
	if ((pid = fork()) == -1) e(111);
	if (pid == 0) {
		memset(&sa, 0, sizeof(sa));
		sa.sa_sigaction = on_overflow;
		sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
		if (sigaction(SIGSEGV, &sa, NULL) != 0) _exit(23);
		if (pthread_create(&t, NULL, thread_overflow, NULL) != 0)
			_exit(24);
		(void)pthread_join(t, NULL);
		_exit(25);
	}
	if (waitpid(pid, &status, 0) != pid) e(112);
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 7) {
		printf("thread overflow: status 0x%x\n", status);
		e(113);
	}
}
#endif /* SA_SIGINFO */

int
main(void)
{
	start(114);
	test_accept4();
	test_clock_nanosleep();
	test_sigaltstack();
#ifdef SA_SIGINFO
	test_siginfo();
#endif
	quit();
	return 0;
}
