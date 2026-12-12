/* test107: mprotect(2), madvise(2), posix_madvise(3), mmap(2) protection;
 * mmap(MAP_ALIGNED), partial munmap(2) of a very large mapping, and
 * posix_memalign(3) beyond the page size (subtest 7, Phase 13.6: WebKit).
 */
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define ITERATIONS 2

#include "common.h"

static long pagesz;

/* Run fn(arg) in a child; return the signal that ended it, 0 if it exited 0,
 * -1 otherwise.
 */
static int
in_child(void (*fn)(volatile char *), volatile char *arg)
{
	pid_t pid;
	int status;

	if ((pid = fork()) == -1) e(0);
	if (pid == 0) {
		fn(arg);
		_exit(0);
	}
	if (waitpid(pid, &status, 0) != pid) e(0);
	if (WIFSIGNALED(status)) return WTERMSIG(status);
	if (WIFEXITED(status) && WEXITSTATUS(status) == 0) return 0;
	return -1;
}

static void do_read(volatile char *p) { (void)*p; }
static void do_write(volatile char *p) { *p = 'w'; }

/* Read-only, read-write and no-access pages inside one mapping. */
static void
test107a(void)
{
	char *p;
	int fd[2];

	subtest = 1;

	p = mmap(NULL, 4 * pagesz, PROT_READ | PROT_WRITE,
	    MAP_ANON | MAP_PRIVATE, -1, 0);
	if (p == MAP_FAILED) e(0);
	memset(p, 'a', 4 * pagesz);

	/* Middle page read-only: the mapping is split around it. */
	if (mprotect(p + pagesz, pagesz, PROT_READ) != 0) e(0);
	if (p[pagesz] != 'a') e(0);
	if (in_child(do_write, p + pagesz) != SIGSEGV) e(0);
	if (in_child(do_read, p + pagesz) != 0) e(0);
	if (in_child(do_write, p) != 0) e(0);
	if (in_child(do_write, p + 2 * pagesz) != 0) e(0);
	p[0] = 'b';
	p[2 * pagesz] = 'c';

	/* Writable again, contents kept. */
	if (mprotect(p + pagesz, pagesz, PROT_READ | PROT_WRITE) != 0) e(0);
	p[pagesz] = 'd';
	if (p[0] != 'b' || p[pagesz] != 'd' || p[2 * pagesz] != 'c') e(0);

	/* Unaligned length rounds up to whole pages. */
	if (mprotect(p + 2 * pagesz, 1, PROT_READ) != 0) e(0);
	if (in_child(do_write, p + 3 * pagesz - 1) != SIGSEGV) e(0);
	if (in_child(do_write, p + 3 * pagesz) != 0) e(0);

	/* No access at all, for the process and for kernel copies. */
	if (mprotect(p + 3 * pagesz, pagesz, PROT_NONE) != 0) e(0);
	if (in_child(do_read, p + 3 * pagesz) != SIGSEGV) e(0);
	if (in_child(do_write, p + 3 * pagesz) != SIGSEGV) e(0);
	if (pipe(fd) != 0) e(0);
	if (write(fd[1], p + 3 * pagesz, 16) != -1 || errno != EFAULT) e(0);
	if (write(fd[1], "0123456789abcdef", 16) != 16) e(0);
	if (read(fd[0], p + 3 * pagesz, 16) != -1 || errno != EFAULT) e(0);
	if (close(fd[0]) != 0 || close(fd[1]) != 0) e(0);
	if (mprotect(p + 3 * pagesz, pagesz, PROT_READ | PROT_WRITE) != 0)
		e(0);
	if (p[3 * pagesz] != 'a') e(0);

	/* One call across several regions (the earlier splits). */
	if (mprotect(p, 4 * pagesz, PROT_READ) != 0) e(0);
	if (in_child(do_write, p) != SIGSEGV) e(0);
	if (in_child(do_write, p + 3 * pagesz) != SIGSEGV) e(0);
	if (mprotect(p, 4 * pagesz, PROT_READ | PROT_WRITE) != 0) e(0);
	memset(p, 'e', 4 * pagesz);

	if (munmap(p, 4 * pagesz) != 0) e(0);
}

/* A JIT's pattern: write code into RW memory, then run it as RX. */
static void
test107b(void)
{
	/* mov $42, %eax; ret  (the same bytes on i386 and x86_64) */
	static const unsigned char code[] = { 0xb8, 0x2a, 0, 0, 0, 0xc3 };
	int (*fn)(void);
	char *p;

	subtest = 2;

	p = mmap(NULL, pagesz, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE,
	    -1, 0);
	if (p == MAP_FAILED) e(0);
	memcpy(p, code, sizeof(code));
	if (mprotect(p, pagesz, PROT_READ | PROT_EXEC) != 0) e(0);
	fn = (int (*)(void))(uintptr_t)p;
	if (fn() != 42) e(0);
	if (in_child(do_write, p) != SIGSEGV) e(0);
	if (mprotect(p, pagesz, PROT_READ | PROT_WRITE | PROT_EXEC) != 0)
		e(0);
	p[1] = 7;
	if (fn() != 7) e(0);
	if (munmap(p, pagesz) != 0) e(0);
}

/* fork: the child inherits the protection; copy-on-write still works. */
static void
test107c(void)
{
	char *p;
	pid_t pid;
	int status;

	subtest = 3;

	p = mmap(NULL, 2 * pagesz, PROT_READ | PROT_WRITE,
	    MAP_ANON | MAP_PRIVATE, -1, 0);
	if (p == MAP_FAILED) e(0);
	memset(p, 'p', 2 * pagesz);
	if (mprotect(p, pagesz, PROT_READ) != 0) e(0);

	if ((pid = fork()) == -1) e(0);
	if (pid == 0) {
		if (in_child(do_write, p) != SIGSEGV) _exit(1);
		if (mprotect(p, pagesz, PROT_READ | PROT_WRITE) != 0)
			_exit(2);
		p[0] = 'c';
		p[pagesz] = 'c';
		_exit(0);
	}
	if (waitpid(pid, &status, 0) != pid) e(0);
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) e(0);
	/* The child's changes did not reach the parent. */
	if (p[0] != 'p' || p[pagesz] != 'p') e(0);
	if (in_child(do_write, p) != SIGSEGV) e(0);

	/* Write access back after fork: the page must be copied. */
	if ((pid = fork()) == -1) e(0);
	if (pid == 0) {
		sleep(1);
		_exit(p[0] == 'p' ? 0 : 1);
	}
	if (mprotect(p, pagesz, PROT_READ | PROT_WRITE) != 0) e(0);
	p[0] = 'q';
	if (waitpid(pid, &status, 0) != pid) e(0);
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) e(0);

	if (munmap(p, 2 * pagesz) != 0) e(0);
}

/* File mappings and errors. */
static void
test107d(void)
{
	char *p, buf[64];
	int fd;

	subtest = 4;

	if ((fd = open("file107", O_CREAT | O_TRUNC | O_RDWR, 0644)) < 0)
		e(0);
	memset(buf, 'f', sizeof(buf));
	if (write(fd, buf, sizeof(buf)) != sizeof(buf)) e(0);
	if (ftruncate(fd, pagesz) != 0) e(0);
	if (close(fd) != 0) e(0);

	/* Read-only fd, shared mapping: no write access, ever. */
	if ((fd = open("file107", O_RDONLY)) < 0) e(0);
	p = mmap(NULL, pagesz, PROT_READ, MAP_SHARED, fd, 0);
	if (p == MAP_FAILED) e(0);
	if (mprotect(p, pagesz, PROT_READ | PROT_WRITE) != -1 ||
	    errno != EACCES) e(0);
	if (p[0] != 'f') e(0);
	if (munmap(p, pagesz) != 0) e(0);

	/* Private mapping of the same fd: copy-on-write, so allowed. */
	p = mmap(NULL, pagesz, PROT_READ, MAP_PRIVATE, fd, 0);
	if (p == MAP_FAILED) e(0);
	if (mprotect(p, pagesz, PROT_READ | PROT_WRITE) != 0) e(0);
	p[0] = 'x';
	if (munmap(p, pagesz) != 0) e(0);
	if (pread(fd, buf, 1, 0) != 1 || buf[0] != 'f') e(0);
	if (close(fd) != 0) e(0);

	/* Writable shared mapping: read-only, then writable again. */
	if ((fd = open("file107", O_RDWR)) < 0) e(0);
	p = mmap(NULL, pagesz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (p == MAP_FAILED) e(0);
	if (mprotect(p, pagesz, PROT_READ) != 0) e(0);
	if (in_child(do_write, p) != SIGSEGV) e(0);
	if (mprotect(p, pagesz, PROT_READ | PROT_WRITE) != 0) e(0);
	p[1] = 's';
	if (munmap(p, pagesz) != 0) e(0);
	if (close(fd) != 0) e(0);
	if (unlink("file107") != 0) e(0);

	/* Errors. */
	p = mmap(NULL, 2 * pagesz, PROT_READ | PROT_WRITE,
	    MAP_ANON | MAP_PRIVATE, -1, 0);
	if (p == MAP_FAILED) e(0);
	if (mprotect(p + 1, pagesz, PROT_READ) != -1 || errno != EINVAL)
		e(0);
	if (mprotect(p, pagesz, 0x100) != -1 || errno != EINVAL) e(0);
	if (mprotect(p, 0, PROT_READ) != 0) e(0);
	if (munmap(p + pagesz, pagesz) != 0) e(0);
	/* Partly unmapped: fails, and the mapped part is unchanged. */
	if (mprotect(p, 2 * pagesz, PROT_READ) != -1 || errno != ENOMEM)
		e(0);
	if (in_child(do_write, p) != 0) e(0);
	if (munmap(p, pagesz) != 0) e(0);
	if (mprotect(p, pagesz, PROT_READ) != -1 || errno != ENOMEM) e(0);
}

/* Paging advice is accepted and changes nothing. */
static void
test107e(void)
{
	char *p;

	subtest = 5;

	p = mmap(NULL, pagesz, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE,
	    -1, 0);
	if (p == MAP_FAILED) e(0);
	p[0] = 'k';
	if (posix_madvise(p, pagesz, POSIX_MADV_DONTNEED) != 0) e(0);
	if (posix_madvise(p, pagesz, POSIX_MADV_WILLNEED) != 0) e(0);
	if (posix_madvise(p, pagesz, 99) != EINVAL) e(0);
	if (madvise(p, pagesz, MADV_FREE) != 0) e(0);
	if (madvise(p, pagesz, -1) != -1 || errno != EINVAL) e(0);
	if (p[0] != 'k') e(0);
	if (munmap(p, pagesz) != 0) e(0);
}

/* Anonymous mmap() honors its protection: PROT_NONE pages (libmthread's
 * stack guards) fault, PROT_READ pages read as zero but cannot be written,
 * and mprotect() opens either up.
 */
static void
test107f(void)
{
	char *p;
	int fd[2];

	subtest = 6;

	p = mmap(NULL, 2 * pagesz, PROT_NONE, MAP_ANON | MAP_PRIVATE, -1, 0);
	if (p == MAP_FAILED) e(0);
	if (in_child(do_read, p) != SIGSEGV) e(0);
	if (in_child(do_write, p + pagesz) != SIGSEGV) e(0);
	/* The kernel may not copy into it either. */
	if (pipe(fd) != 0) e(0);
	if (write(fd[1], "x", 1) != 1) e(0);
	if (read(fd[0], p, 1) != -1 || errno != EFAULT) e(0);
	if (mprotect(p, 2 * pagesz, PROT_READ | PROT_WRITE) != 0) e(0);
	if (read(fd[0], p, 1) != 1 || p[0] != 'x') e(0);
	if (p[pagesz] != 0) e(0);
	p[pagesz] = 'y';
	if (munmap(p, 2 * pagesz) != 0) e(0);

	/* A guard page placed over part of a stack-like mapping. */
	p = mmap(NULL, 3 * pagesz, PROT_READ | PROT_WRITE,
	    MAP_ANON | MAP_PRIVATE, -1, 0);
	if (p == MAP_FAILED) e(0);
	p[2 * pagesz] = 's';
	if (mmap(p, pagesz, PROT_NONE, MAP_ANON | MAP_PRIVATE | MAP_FIXED,
	    -1, 0) != p) e(0);
	if (in_child(do_write, p) != SIGSEGV) e(0);
	if (in_child(do_write, p + pagesz) != 0) e(0);
	if (p[2 * pagesz] != 's') e(0);
	if (munmap(p, 3 * pagesz) != 0) e(0);

	p = mmap(NULL, pagesz, PROT_READ, MAP_ANON | MAP_PRIVATE, -1, 0);
	if (p == MAP_FAILED) e(0);
	if (p[0] != 0) e(0);
	if (in_child(do_write, p) != SIGSEGV) e(0);
	if (write(fd[1], "z", 1) != 1) e(0);
	if (read(fd[0], p, 1) != -1 || errno != EFAULT) e(0);
	if (mprotect(p, pagesz, PROT_READ | PROT_WRITE) != 0) e(0);
	if (read(fd[0], p, 1) != 1 || p[0] != 'z') e(0);
	if (munmap(p, pagesz) != 0) e(0);
	close(fd[0]);
	close(fd[1]);
}

static void
test107g(void)
{
	char *p, *a;
	size_t big, al, len;
	void *v[16];
	int n, k;

	subtest = 7;

	/* MAP_ALIGNED(n): the start is a multiple of 2^n, also when the hint
	 * is not.
	 */
	for (n = 16; n <= 26; n += 2) {
		al = (size_t)1 << n;
		p = mmap(NULL, 3 * pagesz, PROT_READ | PROT_WRITE,
		    MAP_ANON | MAP_PRIVATE | MAP_ALIGNED(n), -1, 0);
		if (p == MAP_FAILED) e(1);
		if ((uintptr_t)p & (al - 1)) e(2);
		p[0] = 1; p[3 * pagesz - 1] = 2;
		if (munmap(p, 3 * pagesz) != 0) e(3);
		p = mmap((void *)(uintptr_t)(al + pagesz), pagesz,
		    PROT_READ | PROT_WRITE,
		    MAP_ANON | MAP_PRIVATE | MAP_ALIGNED(n), -1, 0);
		if (p == MAP_FAILED) e(4);
		if ((uintptr_t)p & (al - 1)) e(5);
		if (munmap(p, pagesz) != 0) e(6);
	}

	/* Unmapping the head, the tail and a middle part of a very large
	 * lazily allocated mapping (VM once read past its page array and
	 * crashed).  JavaScriptCore reserves this way.
	 */
	big = (sizeof(long) == 8) ? ((size_t)8 << 30) : ((size_t)512 << 20);
	p = mmap(NULL, big, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE,
	    -1, 0);
	if (p == MAP_FAILED) e(7);
	p[big / 2] = 'm';
	a = p + 7 * pagesz;
	if (munmap(p, 7 * pagesz) != 0) e(8);
	len = big - 7 * pagesz;
	if (munmap(a + len - 5 * pagesz, 5 * pagesz) != 0) e(9);
	len -= 5 * pagesz;
	if (a[big / 2 - 7 * pagesz] != 'm') e(10);
	a[0] = 'h'; a[len - 1] = 't';
	if (munmap(a + pagesz, len / 2) != 0) e(11);
	if (a[0] != 'h' || a[len - 1] != 't') e(12);
	if (munmap(a, len) != 0) e(13);

	/* posix_memalign() with alignments above the page size. */
	for (k = 0; k < 16; k++) {
		al = (size_t)pagesz << (1 + k % 8);
		len = 1 + (size_t)k * 5000;
		if (posix_memalign(&v[k], al, len) != 0) e(14);
		if ((uintptr_t)v[k] & (al - 1)) e(15);
		memset(v[k], k, len);
		free(malloc(100 + k * 300));
	}
	for (k = 0; k < 16; k += 2)
		free(v[k]);
	for (k = 1; k < 16; k += 2) {
		len = 1 + (size_t)k * 5000;
		if (((unsigned char *)v[k])[len - 1] != k) e(16);
		free(v[k]);
	}
	if (posix_memalign(&v[0], 3 * pagesz, 10) != EINVAL) e(17);
}

int
main(int argc, char **argv)
{
	struct rlimit rl;
	int i, m = 0x7F;

	start(107);

	/* Children that fault on purpose: no core files. */
	rl.rlim_cur = rl.rlim_max = 0;
	if (setrlimit(RLIMIT_CORE, &rl) != 0) e(0);

	if (argc == 2)
		m = atoi(argv[1]);
	if ((pagesz = sysconf(_SC_PAGESIZE)) <= 0) e(0);

	for (i = 0; i < ITERATIONS; i++) {
		if (m & 0x1) test107a();
		if (m & 0x2) test107b();
		if (m & 0x4) test107c();
		if (m & 0x8) test107d();
		if (m & 0x10) test107e();
		if (m & 0x20) test107f();
		if (m & 0x40) test107g();
	}

	quit();

	return 0;
}
