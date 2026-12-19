/* test110: kernel threads and VFS (PLAN.md Phase 13, milestone 13.3):
 * threads block in VFS independently and share the process's file
 * descriptors, directories and credentials; fork, exec and exit from
 * threads; signals interrupt a thread blocked in VFS; many threads in
 * select() at once, and select() results delivered after another thread
 * forked (copy-on-write stack).
 *
 * Threads report through shared variables; only the main thread prints.
 */
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/lwp.h>
#include <lwp.h>
#include <ucontext.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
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
#define NSTACKS		40
#define TIMEOUT		10		/* seconds for any wait */

static char *stacks[NSTACKS];
static volatile int flag[NSTACKS];
static volatile int res[NSTACKS];
static volatile int err2[NSTACKS];
static volatile int stop;
static volatile int fds[4];
static char argv0[PATH_MAX];		/* absolute: start() changes dir */
static char testdir[PATH_MAX];

static lwpid_t
spawn_ex(void (*fn)(void *), int i, unsigned long flags)
{
	ucontext_t uc;
	lwpid_t lid;

	_lwp_makecontext(&uc, fn, (void *)(intptr_t)i, NULL, stacks[i],
	    STACK_SIZE);
	if (_lwp_create(&uc, flags, &lid) != 0) return -1;
	return lid;
}

static lwpid_t
spawn(void (*fn)(void *), int i)
{
	return spawn_ex(fn, i, LWP_DETACHED);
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

static void
handler(int sig)
{
	(void)sig;
}

/* ---- a: blocking in VFS in several threads at once ---------------- */

static void
pipe_reader(void *arg)
{
	/* Blocks in read() until another thread writes. */
	int i = (int)(intptr_t)arg;
	char c = 0;

	flag[i] = 1;
	if (read(fds[0], &c, 1) != 1) err2[i] = 1;
	else res[i] = c;
	_lwp_exit();
}

static void
pipe_writer(void *arg)
{
	int i = (int)(intptr_t)arg;
	char c = 'w';

	flag[i] = 1;
	if (write(fds[1], &c, 1) != 1) err2[i] = 1;
	res[i] = 1;
	_lwp_exit();
}

static void
sock_reader(void *arg)
{
	/* Blocks in recv() on a UNIX socket. */
	int i = (int)(intptr_t)arg;
	char c = 0;

	flag[i] = 1;
	if (recv(fds[2], &c, 1, 0) != 1) err2[i] = 1;
	else res[i] = c;
	_lwp_exit();
}

static void
selecter(void *arg)
{
	/* Blocks in select() on the pipe. */
	int i = (int)(intptr_t)arg;
	fd_set set;
	struct timeval tv;

	FD_ZERO(&set);
	FD_SET(fds[0], &set);
	tv.tv_sec = TIMEOUT;
	tv.tv_usec = 0;
	flag[i] = 1;
	if (select(fds[0] + 1, &set, NULL, NULL, &tv) != 1) err2[i] = 1;
	else res[i] = 1;
	_lwp_exit();
}

static void
test110a(void)
{
	int sv[2], n;
	char c;

	subtest = 1;

	if (pipe((int *)fds) != 0) e(1);
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) e(2);
	fds[2] = sv[0];
	fds[3] = sv[1];

	/* A reader blocks; the main thread still runs and makes VFS calls;
	 * a second thread writes and wakes the reader.
	 */
	flag[0] = res[0] = err2[0] = 0;
	if (spawn(pipe_reader, 0) == -1) e(3);
	if (!wait_for(&flag[0])) e(4);
	spin(3000000);
	if (access("/", F_OK) != 0) e(5);
	if (res[0] != 0) e(6);
	flag[1] = res[1] = err2[1] = 0;
	if (spawn(pipe_writer, 1) == -1) e(7);
	if (!wait_for(&res[0]) || res[0] != 'w' || err2[0]) e(8);
	if (!wait_for(&res[1]) || err2[1]) e(9);

	/* Readers on a pipe, a socket and select() at once. */
	flag[2] = res[2] = err2[2] = 0;
	flag[3] = res[3] = err2[3] = 0;
	flag[4] = res[4] = err2[4] = 0;
	if (spawn(pipe_reader, 2) == -1) e(10);
	if (spawn(sock_reader, 3) == -1) e(11);
	if (spawn(selecter, 4) == -1) e(12);
	for (n = 2; n <= 4; n++)
		if (!wait_for(&flag[n])) e(13);
	spin(3000000);
	if (res[2] || res[3] || res[4]) e(14);
	c = 's';
	if (send(fds[3], &c, 1, 0) != 1) e(15);
	if (!wait_for(&res[3]) || res[3] != 's' || err2[3]) e(16);
	if (res[2] || res[4]) e(17);
	c = 'p';
	if (write(fds[1], &c, 1) != 1) e(18);
	if (!wait_for(&res[2]) || res[2] != 'p' || err2[2]) e(19);
	if (!wait_for(&res[4]) || err2[4]) e(20);

	close(fds[2]);
	close(fds[3]);
}

/* ---- b: the fd table, cwd, umask, credentials are the process's ---- */

static void
opener(void *arg)
{
	int i = (int)(intptr_t)arg;

	res[i] = open("/", O_RDONLY);
	if (chdir("/usr") != 0) err2[i] = 1;
	umask(077);
	_lwp_exit();
}

static void
closer(void *arg)
{
	int i = (int)(intptr_t)arg;

	if (close(res[0]) != 0) err2[i] = 1;
	res[i] = 1;
	_lwp_exit();
}

static void
setid(void *arg)
{
	int i = (int)(intptr_t)arg;

	if (setgid(5) != 0) err2[i] = 1;
	if (getgid() != 5 || getegid() != 5) err2[i] = 2;
	res[i] = 1;
	_lwp_exit();
}

static void
test110b(void)
{
	char buf[PATH_MAX];
	struct stat st;
	mode_t old;
	int fd;

	subtest = 2;

	if (getcwd(testdir, sizeof(testdir)) == NULL) e(1);
	if (chdir("/") != 0) e(1);
	old = umask(022);

	/* A thread opens a file, changes directory and umask. */
	res[0] = -1;
	err2[0] = 0;
	if (spawn_ex(opener, 0, 0) == -1) e(2);
	if (_lwp_wait(0, NULL) != 0) e(3);
	if (res[0] < 0 || err2[0]) e(4);
	if (fstat(res[0], &st) != 0 || !S_ISDIR(st.st_mode)) e(5);
	if (getcwd(buf, sizeof(buf)) == NULL || strcmp(buf, "/usr") != 0) e(6);
	if (umask(022) != 077) e(7);

	/* Another one closes it. */
	res[1] = err2[1] = 0;
	if (spawn_ex(closer, 1, 0) == -1) e(8);
	if (_lwp_wait(0, NULL) != 0) e(9);
	if (err2[1]) e(10);
	if (fstat(res[0], &st) != -1 || errno != EBADF) e(11);

	/* Credentials (root only): in a child, as they cannot be undone. */
	if (getuid() == 0) {
		pid_t pid = fork();
		int status;

		if (pid == 0) {
			res[2] = err2[2] = 0;
			if (spawn_ex(setid, 2, 0) == -1) _exit(1);
			if (_lwp_wait(0, NULL) != 0) _exit(2);
			if (err2[2]) _exit(10 + err2[2]);
			if (getgid() != 5 || getegid() != 5) _exit(3);
			/* VFS checks the new group too: */
			if ((fd = open("/tmp", O_RDONLY)) < 0) _exit(4);
			close(fd);
			_exit(0);
		}
		if (waitpid(pid, &status, 0) != pid) e(12);
		if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) e(13);
	}

	if (chdir(testdir) != 0) e(14);
	umask(old);
}

/* ---- c: fork from a thread ------------------------------------------ */

static void
forker(void *arg)
{
	int i = (int)(intptr_t)arg, status;
	pid_t pid;
	char c;

	pid = fork();
	if (pid == 0) {
		/* The child: one thread, this one; the fd table is a copy. */
		if (_lwp_wait(0, NULL) != -1) _exit(20);
		if (write(fds[1], "c", 1) != 1) _exit(21);
		_exit(7);
	}
	if (pid < 0) {
		err2[i] = 1;
		_lwp_exit();
	}
	if (read(fds[0], &c, 1) != 1 || c != 'c') err2[i] = 2;
	if (waitpid(pid, &status, 0) != pid) err2[i] = 3;
	else if (!WIFEXITED(status) || WEXITSTATUS(status) != 7)
		err2[i] = 10 + WEXITSTATUS(status);
	res[i] = 1;
	_lwp_exit();
}

static void
test110c(void)
{
	subtest = 3;

	if (pipe((int *)fds) != 0) e(1);
	res[5] = err2[5] = 0;
	if (spawn(forker, 5) == -1) e(2);
	if (!wait_for(&res[5])) e(3);
	if (err2[5]) e(4);
	close(fds[0]);
	close(fds[1]);
}

/* ---- d: exec from a thread ------------------------------------------ */

static void
execer(void *arg)
{
	char *args[] = { argv0, "exec-child", NULL };

	(void)arg;
	execv(argv0, args);
	_exit(30);
}

static void
blocked_reader(void *arg)
{
	char c;

	(void)arg;
	(void)read(fds[0], &c, 1);	/* never returns */
	_exit(31);
}

static void
failing_execer(void *arg)
{
	int i = (int)(intptr_t)arg;
	char *args[] = { "/nonexistent/x", NULL };

	if (execv(args[0], args) != -1 || errno != ENOENT) err2[i] = 1;
	res[i] = 1;
	_lwp_exit();
}

static void
child_exec_from_thread(void)
{
	/* The first thread is blocked in VFS, another in PM; a third execs. */
	if (pipe((int *)fds) != 0) _exit(40);
	if (spawn(blocked_reader, 6) == -1) _exit(41);
	if (spawn(execer, 7) == -1) _exit(42);
	for (;;)
		_lwp_park(CLOCK_MONOTONIC, 0, NULL, 0, NULL, NULL);
}

static void
child_exec_from_main(void)
{
	char *args[] = { argv0, "exec-child", NULL };

	if (pipe((int *)fds) != 0) _exit(40);
	if (spawn(blocked_reader, 6) == -1) _exit(41);
	if (spawn(blocked_reader, 8) == -1) _exit(41);
	spin(2000000);
	execv(argv0, args);
	_exit(43);
}

static void
child_failed_exec(void)
{
	/* A failed exec from a thread changes nothing: that thread goes on,
	 * and so do the others, including one blocked in VFS.
	 */
	char c = 'x';

	if (pipe((int *)fds) != 0) _exit(40);
	flag[10] = res[10] = err2[10] = 0;
	if (spawn(pipe_reader, 10) == -1) _exit(41);
	if (!wait_for(&flag[10])) _exit(41);
	spin(2000000);
	res[9] = err2[9] = 0;
	if (spawn(failing_execer, 9) == -1) _exit(41);
	if (!wait_for(&res[9])) _exit(44);
	if (err2[9]) _exit(45);
	if (res[10] || err2[10]) _exit(46);	/* still blocked */
	if (write(fds[1], &c, 1) != 1) _exit(47);
	if (!wait_for(&res[10]) || res[10] != 'x' || err2[10]) _exit(48);
	_exit(8);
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
test110d(void)
{
	int s;

	subtest = 4;

	s = in_child(child_exec_from_thread, 0);
	if (!WIFEXITED(s) || WEXITSTATUS(s) != 6) e(1);
	s = in_child(child_exec_from_main, 0);
	if (!WIFEXITED(s) || WEXITSTATUS(s) != 6) e(2);
	s = in_child(child_failed_exec, 0);
	if (!WIFEXITED(s) || WEXITSTATUS(s) != 8) {
		printf("failed exec: status %#x\n", s);
		e(3);
	}
}

/* ---- e: exit and signals with threads blocked in VFS --------------- */

static void
child_exit_blocked(void)
{
	/* exit() while threads are blocked in a pipe, a socket, select. */
	int sv[2];

	if (pipe((int *)fds) != 0) _exit(40);
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) _exit(41);
	fds[2] = sv[0];
	if (spawn(pipe_reader, 10) == -1) _exit(42);
	if (spawn(sock_reader, 11) == -1) _exit(42);
	if (spawn(selecter, 12) == -1) _exit(42);
	if (!wait_for(&flag[10]) || !wait_for(&flag[11]) ||
	    !wait_for(&flag[12])) _exit(43);
	spin(3000000);
	exit(9);
}

static void
child_kill_blocked(void)
{
	/* Killed while threads are blocked in VFS. */
	if (pipe((int *)fds) != 0) _exit(40);
	if (spawn(pipe_reader, 10) == -1) _exit(42);
	if (spawn(pipe_reader, 11) == -1) _exit(42);
	for (;;)
		;
}

static void
eintr_reader(void *arg)
{
	int i = (int)(intptr_t)arg;
	char c;

	flag[i] = 1;
	if (read(fds[0], &c, 1) != -1 || errno != EINTR) err2[i] = 1;
	__atomic_store_n(&res[i], 1, __ATOMIC_RELEASE);
	/* The sender may already be retrying on another CPU. */
	while (__atomic_load_n(&flag[i], __ATOMIC_ACQUIRE) != 2)
		;
	_lwp_exit();
}

static void
test110e(void)
{
	lwpid_t lid;
	struct sigaction sa;
	int s, i;

	subtest = 5;

	s = in_child(child_exit_blocked, 0);
	if (!WIFEXITED(s) || WEXITSTATUS(s) != 9) e(1);
	s = in_child(child_kill_blocked, SIGTERM);
	if (!WIFSIGNALED(s) || WTERMSIG(s) != SIGTERM) e(2);

	/* A caught signal interrupts a thread's read(). */
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = handler;
	sigemptyset(&sa.sa_mask);
	if (sigaction(SIGUSR1, &sa, NULL) != 0) e(3);
	if (pipe((int *)fds) != 0) e(4);
	flag[13] = res[13] = err2[13] = 0;
	if ((lid = spawn_ex(eintr_reader, 13, 0)) == -1) e(5);
	if (!wait_for(&flag[13])) e(6);
	for (i = 0; i < 100 && !res[13]; i++) {
		spin(1000000);
		if (__atomic_load_n(&res[13], __ATOMIC_ACQUIRE)) break;
		if (_lwp_kill(lid, SIGUSR1) != 0) e(7);
	}
	__atomic_store_n(&flag[13], 2, __ATOMIC_RELEASE);
	if (!wait_for(&res[13]) || err2[13]) e(8);
	else if (_lwp_wait(lid, NULL) != 0) e(9);
	close(fds[0]);
	close(fds[1]);
	sa.sa_handler = SIG_DFL;
	sigaction(SIGUSR1, &sa, NULL);
}

/* ---- f: many threads in VFS ---------------------------------------- */

static void
churner(void *arg)
{
	/* Opens, stats and closes in a loop. */
	int i = (int)(intptr_t)arg, n, fd;
	struct stat st;

	for (n = 0; n < 200 && !stop; n++) {
		if ((fd = open("/etc/passwd", O_RDONLY)) < 0) { err2[i] = 1; break; }
		if (fstat(fd, &st) != 0) err2[i] = 2;
		if (close(fd) != 0) err2[i] = 3;
	}
	res[i] = 1;
	_lwp_exit();
}

static void
test110f(void)
{
	int i;

	subtest = 6;

	stop = 0;
	for (i = 14; i < 30; i++) {
		res[i] = err2[i] = 0;
		if (spawn(churner, i) == -1) e(1);
	}
	for (i = 14; i < 30; i++)
		if (!wait_for(&res[i]) || err2[i]) e(2);
}

/* ---- g: select() from many threads, and across a fork ---------------- */

static int
wait_val(volatile int *p, int v)
{
	time_t t0 = time(NULL);

	while (*p != v)
		if (time(NULL) - t0 > 2 * TIMEOUT) return 0;
	return 1;
}

static void
selector(void *arg)
{
	/* Waits in select() for fds[0] to become readable. */
	int i = (int)(intptr_t)arg;
	struct timeval tv;
	fd_set rd;

	FD_ZERO(&rd);
	FD_SET(fds[0], &rd);
	tv.tv_sec = TIMEOUT;
	tv.tv_usec = 0;
	flag[i] = 1;
	res[i] = select(fds[0] + 1, &rd, NULL, NULL, &tv);
	err2[i] = (res[i] < 0) ? errno : 0;
	flag[i] = 2;
	_lwp_exit();
}

static void
test110g(void)
{
	int i, sv[2];
	char c = 'x';
	pid_t pid;

	subtest = 7;

	/* More threads in select() than VFS once had select slots (25). */
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) e(1);
	fds[0] = sv[0];
	for (i = 0; i < 30; i++) {
		flag[i] = res[i] = err2[i] = 0;
		if (spawn(selector, i) == -1) e(2);
	}
	for (i = 0; i < 30; i++)
		if (!wait_for(&flag[i])) e(3);
	usleep(200000);		/* let them all block */
	if (write(sv[1], &c, 1) != 1) e(4);
	for (i = 0; i < 30; i++) {
		if (!wait_val(&flag[i], 2)) e(5);
		if (res[i] != 1 || err2[i] != 0) e(5);
	}
	if (close(sv[0]) != 0 || close(sv[1]) != 0) e(6);

	/* A fork while a thread waits makes the thread's stack copy-on-write;
	 * the result still has to reach it.  Readiness on a socket is
	 * reported to VFS by the socket driver (not by a VFS call), so VFS
	 * copies the result from its main thread.
	 */
	for (i = 0; i < 4; i++) {
		if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) e(7);
		fds[0] = sv[0];
		flag[0] = res[0] = err2[0] = 0;
		if (spawn(selector, 0) == -1) e(8);
		if (!wait_for(&flag[0])) e(9);
		usleep(100000);
		if ((pid = fork()) == -1) e(10);
		if (pid == 0) _exit(0);
		if (write(sv[1], &c, 1) != 1) e(11);
		if (!wait_val(&flag[0], 2)) e(12);
		if (res[0] != 1 || err2[0] != 0) e(12);
		if (waitpid(pid, NULL, 0) != pid) e(13);
		if (close(sv[0]) != 0 || close(sv[1]) != 0) e(14);
	}
}

int
main(int argc, char **argv)
{
	struct rlimit rl;
	int i, m = 0x7F;

	if (argc == 2 && strcmp(argv[1], "exec-child") == 0)
		_exit(6);		/* the exec'd program of subtest 4 */

	if (argv[0][0] == '/')
		strlcpy(argv0, argv[0], sizeof(argv0));
	else if (getcwd(argv0, sizeof(argv0)) != NULL) {
		strlcat(argv0, "/", sizeof(argv0));
		strlcat(argv0, argv[0], sizeof(argv0));
	}
	start(110);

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
		if (m & 0x1) test110a();
		if (m & 0x2) test110b();
		if (m & 0x4) test110c();
		if (m & 0x8) test110d();
		if (m & 0x10) test110e();
		if (m & 0x20) test110f();
		if (m & 0x40) test110g();
	}

	quit();

	return 0;
}
