/* test111: libpthread on kernel threads (PLAN.md Phase 13, milestone 13.4):
 * threads that block in system calls while others run, per-thread errno,
 * contended mutexes, condition variables and rwlocks, malloc and stdio from
 * many threads, fork from a threaded process while another thread holds
 * the malloc lock, dlopen from several threads, semaphores, C11 threads,
 * cancellation and pthread_kill; sigwait(3), sigwaitinfo(2) and
 * sigtimedwait(2), also from a dedicated signal thread; per-thread locales
 * (uselocale(3)).
 *
 * Every subtest runs under an alarm: a hang ends the test with SIGALRM.
 */
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <locale.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <threads.h>
#include <time.h>
#include <unistd.h>

#define ITERATIONS 1

#include "common.h"

#define NTHREADS	8
#define TIMEOUT		120		/* seconds per subtest */

static volatile int stop;

static void
xcreate(pthread_t *t, void *(*fn)(void *), void *arg)
{
	int r;

	if ((r = pthread_create(t, NULL, fn, arg)) != 0) {
		printf("pthread_create: %s\n", strerror(r));
		e(0);
	}
}

static void *
xjoin(pthread_t t)
{
	void *v = NULL;

	if (pthread_join(t, &v) != 0) e(0);
	return v;
}

/*
 * a. Basics: create/join with results, pthread_self, keys, and errno
 * belonging to each thread.
 */
static pthread_key_t key_a;
static volatile int dtor_runs;

static void
dtor_a(void *p)
{
	(void)p;
	dtor_runs++;
}

static void *
errno_thread(void *arg)
{
	int i, me = (int)(intptr_t)arg, want, bad = 0;

	if (pthread_setspecific(key_a, arg) != 0) return (void *)-1;
	for (i = 0; i < 2000; i++) {
		/* Alternate between two failing calls with different errnos;
		 * another thread's failure must not show through. */
		if (me & 1) {
			(void)close(-1);
			want = EBADF;
		} else {
			(void)open("/nonexistent/test111", O_RDONLY);
			want = ENOENT;
		}
		if (i % 64 == 0)
			sched_yield();
		if (errno != want)
			bad++;
		if (pthread_getspecific(key_a) != arg)
			bad++;
	}
	return (void *)(intptr_t)(bad + 1000 * me);
}

static void
test111a(void)
{
	pthread_t t[NTHREADS];
	int i;

	subtest = 1;
	alarm(TIMEOUT);

	if (pthread_key_create(&key_a, dtor_a) != 0) e(1);
	dtor_runs = 0;
	for (i = 0; i < NTHREADS; i++)
		xcreate(&t[i], errno_thread, (void *)(intptr_t)(i + 1));
	for (i = 0; i < NTHREADS; i++) {
		if (pthread_equal(t[i], pthread_self())) e(2);
		if ((intptr_t)xjoin(t[i]) != 1000 * (i + 1)) e(3);
	}
	if (dtor_runs != NTHREADS) e(4);
	if (pthread_key_delete(key_a) != 0) e(5);

	alarm(0);
}

/*
 * b. A thread blocked in read() does not stop the others (under the old
 * user-level threads it stopped the whole process); one sleeping in
 * nanosleep() neither.
 */
static int pfd_b[2];
static volatile int got_b;

static void *
reader_b(void *arg)
{
	char c;

	(void)arg;
	if (read(pfd_b[0], &c, 1) != 1) return (void *)-1;
	got_b = c;
	return NULL;
}

static void *
sleeper_b(void *arg)
{
	struct timespec ts = { 0, 300 * 1000 * 1000 };

	(void)arg;
	nanosleep(&ts, NULL);
	return NULL;
}

static void
test111b(void)
{
	pthread_t r, s;
	volatile unsigned long n = 0;
	time_t t0;

	subtest = 2;
	alarm(TIMEOUT);

	if (pipe(pfd_b) != 0) e(1);
	got_b = 0;
	xcreate(&r, reader_b, NULL);
	xcreate(&s, sleeper_b, NULL);
	t0 = time(NULL);
	while (time(NULL) - t0 < 2)	/* main keeps running meanwhile */
		n++;
	if (n == 0 || got_b != 0) e(2);
	if (write(pfd_b[1], "x", 1) != 1) e(3);
	if (xjoin(r) != NULL) e(4);
	if (got_b != 'x') e(5);
	(void)xjoin(s);
	close(pfd_b[0]);
	close(pfd_b[1]);

	alarm(0);
}

/*
 * c. Contended mutex, condition variable producer/consumer, rwlock.
 */
#define COUNT_C	20000
static pthread_mutex_t mtx_c = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv_c = PTHREAD_COND_INITIALIZER;
static pthread_rwlock_t rw_c = PTHREAD_RWLOCK_INITIALIZER;
static volatile long counter_c;
static int queue_c[16], qhead, qtail, qcount;
static volatile long consumed_c;
static long rwdata_c[4];

static void *
incr_c(void *arg)
{
	int i;

	(void)arg;
	for (i = 0; i < COUNT_C; i++) {
		pthread_mutex_lock(&mtx_c);
		counter_c++;
		pthread_mutex_unlock(&mtx_c);
	}
	return NULL;
}

static void *
producer_c(void *arg)
{
	int i;

	(void)arg;
	for (i = 1; i <= COUNT_C; i++) {
		pthread_mutex_lock(&mtx_c);
		while (qcount == 16)
			pthread_cond_wait(&cv_c, &mtx_c);
		queue_c[qtail] = i;
		qtail = (qtail + 1) % 16;
		qcount++;
		pthread_cond_broadcast(&cv_c);
		pthread_mutex_unlock(&mtx_c);
	}
	return NULL;
}

static void *
consumer_c(void *arg)
{
	long sum = 0;
	int i;

	(void)arg;
	for (i = 0; i < COUNT_C; i++) {
		pthread_mutex_lock(&mtx_c);
		while (qcount == 0)
			pthread_cond_wait(&cv_c, &mtx_c);
		sum += queue_c[qhead];
		qhead = (qhead + 1) % 16;
		qcount--;
		pthread_cond_broadcast(&cv_c);
		pthread_mutex_unlock(&mtx_c);
	}
	consumed_c = sum;
	return NULL;
}

static void *
rw_c_thread(void *arg)
{
	int i, j, w = (int)(intptr_t)arg, bad = 0;

	for (i = 0; i < COUNT_C / 4; i++) {
		if (w && i % 8 == 0) {
			pthread_rwlock_wrlock(&rw_c);
			for (j = 0; j < 4; j++)
				rwdata_c[j]++;
			pthread_rwlock_unlock(&rw_c);
		} else {
			pthread_rwlock_rdlock(&rw_c);
			for (j = 1; j < 4; j++)
				if (rwdata_c[j] != rwdata_c[0])
					bad++;
			pthread_rwlock_unlock(&rw_c);
		}
	}
	return (void *)(intptr_t)bad;
}

static void
test111c(void)
{
	pthread_t t[NTHREADS];
	struct timespec ts;
	int i;

	subtest = 3;
	alarm(TIMEOUT);

	counter_c = 0;
	for (i = 0; i < 4; i++)
		xcreate(&t[i], incr_c, NULL);
	for (i = 0; i < 4; i++)
		(void)xjoin(t[i]);
	if (counter_c != 4L * COUNT_C) e(1);

	qhead = qtail = qcount = 0;
	xcreate(&t[0], producer_c, NULL);
	xcreate(&t[1], consumer_c, NULL);
	(void)xjoin(t[0]);
	(void)xjoin(t[1]);
	if (consumed_c != (long)COUNT_C * (COUNT_C + 1) / 2) e(2);

	for (i = 0; i < 4; i++)
		xcreate(&t[i], rw_c_thread, (void *)(intptr_t)(i < 2));
	for (i = 0; i < 4; i++)
		if (xjoin(t[i]) != NULL) e(3);

	/* A timed wait that times out. */
	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_nsec += 100 * 1000 * 1000;
	if (ts.tv_nsec >= 1000000000) {
		ts.tv_sec++;
		ts.tv_nsec -= 1000000000;
	}
	pthread_mutex_lock(&mtx_c);
	if (pthread_cond_timedwait(&cv_c, &mtx_c, &ts) != ETIMEDOUT) e(4);
	pthread_mutex_unlock(&mtx_c);

	alarm(0);
}

/*
 * d. malloc/free and stdio from many threads: no corruption, and a line
 * written with one fprintf() is never split by another thread's.
 */
static FILE *fp_d;

static void *
alloc_d(void *arg)
{
	unsigned int seed = (unsigned int)(intptr_t)arg;
	char *p[64];
	size_t sz[64];
	int i, j, bad = 0;

	memset(p, 0, sizeof(p));
	for (i = 0; i < 20000; i++) {
		j = rand_r(&seed) % 64;
		if (p[j] != NULL) {
			if (p[j][0] != (char)j || p[j][sz[j] - 1] != (char)j)
				bad++;
			free(p[j]);
		}
		sz[j] = 1 + rand_r(&seed) % 4000;
		if ((p[j] = malloc(sz[j])) == NULL)
			return (void *)-1;
		memset(p[j], j, sz[j]);
		if (i % 500 == 0)
			fprintf(fp_d, "thread %d line %d %s\n", (int)(intptr_t)arg,
			    i, "abcdefghijklmnopqrstuvwxyz0123456789");
	}
	for (j = 0; j < 64; j++)
		free(p[j]);
	return (void *)(intptr_t)bad;
}

static void
test111d(void)
{
	pthread_t t[NTHREADS];
	char line[256];
	int i, lines = 0;

	subtest = 4;
	alarm(TIMEOUT);

	if ((fp_d = tmpfile()) == NULL) e(1);
	for (i = 0; i < NTHREADS; i++)
		xcreate(&t[i], alloc_d, (void *)(intptr_t)(i + 1));
	for (i = 0; i < NTHREADS; i++)
		if (xjoin(t[i]) != NULL) e(2);
	rewind(fp_d);
	while (fgets(line, sizeof(line), fp_d) != NULL) {
		int th, n;
		char s[64];

		if (sscanf(line, "thread %d line %d %63s", &th, &n, s) != 3 ||
		    strcmp(s, "abcdefghijklmnopqrstuvwxyz0123456789") != 0) {
			printf("bad line: %s", line);
			e(3);
		}
		lines++;
	}
	if (lines != NTHREADS * 40) e(4);
	fclose(fp_d);

	alarm(0);
}

/*
 * e. fork() from a threaded process while other threads use malloc: the
 * child must be able to malloc (it must not inherit the malloc lock held
 * by a thread it does not have) and to create threads of its own.
 */
static void *
churn_e(void *arg)
{
	void *p;

	(void)arg;
	while (!stop) {
		p = malloc(100 + (rand() % 1000));
		free(p);
	}
	return NULL;
}

static void *
child_thread_e(void *arg)
{
	return arg;
}

static void
test111e(void)
{
	pthread_t t[3], ct;
	int i, status;
	pid_t pid;

	subtest = 5;
	alarm(TIMEOUT);

	stop = 0;
	for (i = 0; i < 3; i++)
		xcreate(&t[i], churn_e, NULL);
	for (i = 0; i < 40; i++) {
		if ((pid = fork()) == -1) e(1);
		if (pid == 0) {
			void *p, *v = NULL;
			int j;

			alarm(20);
			for (j = 0; j < 100; j++) {
				if ((p = malloc(1000 + j)) == NULL) _exit(2);
				free(p);
			}
			if (pthread_create(&ct, NULL, child_thread_e,
			    (void *)(intptr_t)7) != 0) _exit(3);
			if (pthread_join(ct, &v) != 0 || v != (void *)7)
				_exit(4);
			_exit(0);
		}
		if (waitpid(pid, &status, 0) != pid) e(2);
		if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
			printf("child %d: status 0x%x\n", i, status);
			e(3);
		}
	}
	stop = 1;
	for (i = 0; i < 3; i++)
		(void)xjoin(t[i]);

	alarm(0);
}

/*
 * f. dlopen/dlsym/dlclose from several threads at once.
 */
static const char *lib_f;

static void *
dl_f(void *arg)
{
	void *h;
	int i;

	(void)arg;
	for (i = 0; i < 200; i++) {
		if ((h = dlopen(lib_f, RTLD_NOW | RTLD_LOCAL)) == NULL)
			return (void *)1;
		if (dlsym(h, "cos") == NULL && dlsym(h, "zlibVersion") == NULL)
			return (void *)2;
		if (dlclose(h) != 0)
			return (void *)3;
	}
	return NULL;
}

static void
test111f(void)
{
	static const char *libs[] = { "libm.so", "libz.so", NULL };
	pthread_t t[4];
	void *h;
	int i;

	subtest = 6;
	alarm(TIMEOUT);

	for (i = 0; libs[i] != NULL; i++) {
		if ((h = dlopen(libs[i], RTLD_NOW)) != NULL) {
			lib_f = libs[i];
			dlclose(h);
			break;
		}
	}
	if (lib_f == NULL) {
		printf("test111f: no library to dlopen, skipped\n");
		alarm(0);
		return;
	}
	for (i = 0; i < 4; i++)
		xcreate(&t[i], dl_f, NULL);
	for (i = 0; i < 4; i++)
		if (xjoin(t[i]) != NULL) e(1);

	alarm(0);
}

/*
 * g. Semaphores and C11 threads.
 */
static sem_t sem_g;
static volatile int posted_g;
static mtx_t mtx_g;
static cnd_t cnd_g;
static volatile int c11_g;

static void *
post_g(void *arg)
{
	int i;

	(void)arg;
	for (i = 0; i < 1000; i++) {
		posted_g++;
		if (sem_post(&sem_g) != 0) return (void *)1;
	}
	return NULL;
}

static int
c11_thread(void *arg)
{
	mtx_lock(&mtx_g);
	c11_g = (int)(intptr_t)arg;
	cnd_signal(&cnd_g);
	mtx_unlock(&mtx_g);
	return 42;
}

static void
test111g(void)
{
	pthread_t t;
	thrd_t ct;
	struct timespec ts;
	int i, res, v;

	subtest = 7;
	alarm(TIMEOUT);

	if (sem_init(&sem_g, 0, 0) != 0) e(1);
	xcreate(&t, post_g, NULL);
	for (i = 0; i < 1000; i++)
		if (sem_wait(&sem_g) != 0) e(2);
	if (xjoin(t) != NULL) e(3);
	if (sem_trywait(&sem_g) != -1 || errno != EAGAIN) e(4);
	if (sem_getvalue(&sem_g, &v) != 0 || v != 0) e(5);
	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_nsec += 50 * 1000 * 1000;
	if (ts.tv_nsec >= 1000000000) {
		ts.tv_sec++;
		ts.tv_nsec -= 1000000000;
	}
	if (sem_timedwait(&sem_g, &ts) != -1 || errno != ETIMEDOUT) e(6);
	if (sem_destroy(&sem_g) != 0) e(7);

	if (mtx_init(&mtx_g, mtx_plain) != thrd_success) e(8);
	if (cnd_init(&cnd_g) != thrd_success) e(9);
	c11_g = 0;
	mtx_lock(&mtx_g);
	if (thrd_create(&ct, c11_thread, (void *)(intptr_t)5) != thrd_success)
		e(10);
	while (c11_g == 0)
		cnd_wait(&cnd_g, &mtx_g);
	mtx_unlock(&mtx_g);
	if (thrd_join(ct, &res) != thrd_success || res != 42) e(11);
	cnd_destroy(&cnd_g);
	mtx_destroy(&mtx_g);

	alarm(0);
}

/*
 * h. Cancellation at a pthread cancellation point, and pthread_kill to a
 * thread whose handler records the receiving thread.
 */
static pthread_mutex_t mtx_h = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv_h = PTHREAD_COND_INITIALIZER;
static volatile int cleanup_h, ready_h;
static pthread_t sigthread_h;
static volatile int sigseen_h;

static void
cleanup_fn(void *arg)
{
	(void)arg;
	cleanup_h = 1;
	pthread_mutex_unlock(&mtx_h);
}

static void *
waiter_h(void *arg)
{
	(void)arg;
	pthread_mutex_lock(&mtx_h);
	pthread_cleanup_push(cleanup_fn, NULL);
	ready_h = 1;
	for (;;)
		pthread_cond_wait(&cv_h, &mtx_h);
	pthread_cleanup_pop(1);
	return NULL;
}

static void
handler_h(int sig)
{
	(void)sig;
	sigthread_h = pthread_self();
	sigseen_h = 1;
}

static void *
spin_h(void *arg)
{
	(void)arg;
	while (!sigseen_h)
		sched_yield();
	return NULL;
}

static void
test111h(void)
{
	pthread_t t;
	struct sigaction sa;
	void *v;
	int i;

	subtest = 8;
	alarm(TIMEOUT);

	cleanup_h = ready_h = 0;
	xcreate(&t, waiter_h, NULL);
	for (i = 0; !ready_h && i < 10000; i++)
		sched_yield();
	pthread_mutex_lock(&mtx_h);	/* the waiter is in cond_wait now */
	pthread_mutex_unlock(&mtx_h);
	if (pthread_cancel(t) != 0) e(1);
	v = xjoin(t);
	if (v != PTHREAD_CANCELED) e(2);
	if (!cleanup_h) e(3);

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = handler_h;
	if (sigaction(SIGUSR1, &sa, NULL) != 0) e(4);
	sigseen_h = 0;
	xcreate(&t, spin_h, NULL);
	if (pthread_kill(t, SIGUSR1) != 0) e(5);
	(void)xjoin(t);
	if (!pthread_equal(sigthread_h, t)) e(6);
	signal(SIGUSR1, SIG_DFL);

	alarm(0);
}

/* ---- i: sigwait, sigwaitinfo, sigtimedwait ------------------------------ */

static volatile int got_i, last_i, intr_i, ready_i;

static void *
sigthread_i(void *arg)
{
	/* A signal thread: takes SIGUSR1s until SIGUSR2. */
	sigset_t set;
	int sig;

	(void)arg;
	sigemptyset(&set);
	sigaddset(&set, SIGUSR1);
	sigaddset(&set, SIGUSR2);
	ready_i = 1;
	for (;;) {
		if (sigwait(&set, &sig) != 0) { last_i = -1; break; }
		last_i = sig;
		if (sig == SIGUSR2) break;
		got_i++;
	}
	return NULL;
}

static void
handler_i(int sig)
{
	(void)sig;
}

static void *
intrthread_i(void *arg)
{
	/* Waits for SIGUSR2 with SIGUSR1 caught and unblocked: SIGUSR1 must
	 * interrupt the wait.
	 */
	sigset_t set, un;
	struct timespec ts = { 30, 0 };

	(void)arg;
	sigemptyset(&un);
	sigaddset(&un, SIGUSR1);
	pthread_sigmask(SIG_UNBLOCK, &un, NULL);
	sigemptyset(&set);
	sigaddset(&set, SIGUSR2);
	ready_i = 1;
	if (sigtimedwait(&set, NULL, &ts) == -1 && errno == EINTR)
		intr_i = 1;
	else
		intr_i = -1;
	return NULL;
}

static void
test111i(void)
{
	sigset_t set, old, pend;
	struct sigaction sa;
	struct timespec ts, t0, t1;
	siginfo_t info;
	pthread_t t;
	long ms;
	int i, n, sig;

	subtest = 9;
	alarm(TIMEOUT);

	sigemptyset(&set);
	sigaddset(&set, SIGUSR1);
	sigaddset(&set, SIGUSR2);
	if (pthread_sigmask(SIG_BLOCK, &set, &old) != 0) e(1);

	/* A pending signal is taken at once, and is no longer pending. */
	if (kill(getpid(), SIGUSR1) != 0) e(2);
	if (sigwait(&set, &sig) != 0 || sig != SIGUSR1) e(3);
	if (sigpending(&pend) != 0 || sigismember(&pend, SIGUSR1)) e(4);
	if (kill(getpid(), SIGUSR2) != 0) e(5);
	memset(&info, 0, sizeof(info));
	if (sigwaitinfo(&set, &info) != SIGUSR2 || info.si_signo != SIGUSR2)
		e(6);

	/* Timeouts: EAGAIN, after the time; at once for zero. */
	ts.tv_sec = 0; ts.tv_nsec = 0;
	if (sigtimedwait(&set, NULL, &ts) != -1 || errno != EAGAIN) e(7);
	clock_gettime(CLOCK_MONOTONIC, &t0);
	ts.tv_sec = 0; ts.tv_nsec = 300000000;
	if (sigtimedwait(&set, NULL, &ts) != -1 || errno != EAGAIN) e(8);
	clock_gettime(CLOCK_MONOTONIC, &t1);
	ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
	if (ms < 250 || ms > 5000) e(9);
	ts.tv_sec = 0; ts.tv_nsec = 1000000000;
	if (sigtimedwait(&set, NULL, &ts) != -1 || errno != EINVAL) e(10);

	/* A signal thread takes signals sent to the process (all threads
	 * block them) and one sent to it.
	 */
	got_i = last_i = ready_i = 0;
	xcreate(&t, sigthread_i, NULL);
	while (!ready_i) sched_yield();
	for (i = 0; i < 3; i++) {
		n = got_i;
		usleep(20000);
		if (kill(getpid(), SIGUSR1) != 0) e(11);
		while (got_i == n) sched_yield();
	}
	n = got_i;
	if (pthread_kill(t, SIGUSR1) != 0) e(12);
	while (got_i == n) sched_yield();
	if (kill(getpid(), SIGUSR2) != 0) e(13);
	(void)xjoin(t);
	if (got_i != 4 || last_i != SIGUSR2) e(14);

	/* A caught signal outside the set interrupts the wait. */
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = handler_i;
	if (sigaction(SIGUSR1, &sa, NULL) != 0) e(15);
	intr_i = ready_i = 0;
	xcreate(&t, intrthread_i, NULL);
	while (!ready_i) sched_yield();
	usleep(100000);
	if (pthread_kill(t, SIGUSR1) != 0) e(16);
	(void)xjoin(t);
	if (intr_i != 1) e(17);
	signal(SIGUSR1, SIG_DFL);

	if (pthread_sigmask(SIG_SETMASK, &old, NULL) != 0) e(18);
	alarm(0);
}

/* ---- j: uselocale --------------------------------------------------------- */

#define DE_J	"de_DE.ISO8859-1"	/* decimal comma */

static locale_t loc_j;
static volatile int bad_j;

static int
point_j(void)
{
	/* The decimal point that the thread's printf uses: '.' or ','. */
	char buf[16];

	snprintf(buf, sizeof(buf), "%.1f", 1.5);
	return (strlen(buf) == 3 && buf[0] == '1' && buf[2] == '5') ? buf[1] : 0;
}

static void *
locthread_j(void *arg)
{
	int i, own = (int)(intptr_t)arg, want;

	/* A new thread starts in the global locale. */
	if (uselocale((locale_t)0) != LC_GLOBAL_LOCALE || point_j() != '.')
		bad_j = 1;
	if (own && uselocale(loc_j) != LC_GLOBAL_LOCALE)
		bad_j = 2;
	want = own ? ',' : '.';
	for (i = 0; i < 2000 && !bad_j; i++) {
		if (point_j() != want)
			bad_j = 3;
		if (strtod(own ? "2,5" : "2.5", NULL) != 2.5)
			bad_j = 4;
		if (*localeconv()->decimal_point != want)
			bad_j = 5;
		if (i % 64 == 0)
			sched_yield();
	}
	return NULL;
}

static void
test111j(void)
{
	pthread_t t[4];
	int i;

	subtest = 10;
	alarm(TIMEOUT);

	if (setlocale(LC_NUMERIC, "C") == NULL) e(1);
	if ((loc_j = newlocale(LC_NUMERIC_MASK, DE_J, (locale_t)0)) == NULL)
		e(2);

	/* The calling thread. */
	if (uselocale((locale_t)0) != LC_GLOBAL_LOCALE) e(3);
	if (uselocale(loc_j) != LC_GLOBAL_LOCALE) e(4);
	if (uselocale((locale_t)0) != loc_j) e(5);
	if (point_j() != ',') e(6);
	if (strtod("2,5", NULL) != 2.5) e(7);
	if (strcmp(setlocale(LC_NUMERIC, NULL), "C") != 0) e(8);

	/* Threads, two in the locale and two in the global one, at once;
	 * this thread stays in its own.
	 */
	bad_j = 0;
	for (i = 0; i < 4; i++)
		xcreate(&t[i], locthread_j, (void *)(intptr_t)(i & 1));
	for (i = 0; i < 4; i++)
		(void)xjoin(t[i]);
	if (bad_j) e(10 + bad_j);
	if (point_j() != ',') e(9);

	/* Back to the global locale. */
	if (uselocale(LC_GLOBAL_LOCALE) != loc_j) e(20);
	if (uselocale((locale_t)0) != LC_GLOBAL_LOCALE) e(21);
	if (point_j() != '.') e(22);
	freelocale(loc_j);

	alarm(0);
}

int
main(int argc, char **argv)
{
	struct rlimit rl;
	int i, m = 0x3FF;

	start(111);

	rl.rlim_cur = rl.rlim_max = 0;
	if (setrlimit(RLIMIT_CORE, &rl) != 0) e(0);

	if (argc == 2)
		m = atoi(argv[1]);

	for (i = 0; i < ITERATIONS; i++) {
		if (m & 0x01) test111a();
		if (m & 0x02) test111b();
		if (m & 0x04) test111c();
		if (m & 0x08) test111d();
		if (m & 0x10) test111e();
		if (m & 0x20) test111f();
		if (m & 0x40) test111g();
		if (m & 0x80) test111h();
		if (m & 0x100) test111i();
		if (m & 0x200) test111j();
	}

	quit();

	return 0;
}
