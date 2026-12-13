/* test113: the *at() calls (openat, fstatat, faccessat, unlinkat, mkdirat,
 * renameat, linkat, symlinkat, readlinkat, fchmodat, fchownat, mknodat,
 * mkfifoat, utimensat): paths relative to a directory fd (VFS_AT).
 */
#include <sys/types.h>
#include <sys/stat.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "common.h"

int max_error = 4;

static void
put(int dfd, const char *name, const char *data)
{
	int fd;

	if ((fd = openat(dfd, name, O_CREAT | O_TRUNC | O_WRONLY, 0644)) < 0)
		e(100);
	if (write(fd, data, strlen(data)) != (ssize_t)strlen(data)) e(101);
	if (close(fd) != 0) e(102);
}

static int
get(int dfd, const char *name, char *buf, size_t size)
{
	ssize_t n;
	int fd;

	if ((fd = openat(dfd, name, O_RDONLY)) < 0)
		return -1;
	if ((n = read(fd, buf, size - 1)) < 0) e(103);
	buf[n] = '\0';
	close(fd);
	return 0;
}

/* Files: openat, fstatat, faccessat, unlinkat; error cases. */
static void
test_files(void)
{
	struct stat st;
	char buf[64];
	int dfd, ffd;

	subtest = 1;
	if (mkdir("d1", 0755) != 0) e(1);
	if ((dfd = open("d1", O_RDONLY | O_DIRECTORY)) < 0) e(2);

	put(dfd, "f", "hello");
	if (get(dfd, "f", buf, sizeof(buf)) != 0) e(3);
	if (strcmp(buf, "hello") != 0) e(4);
	if (get(AT_FDCWD, "d1/f", buf, sizeof(buf)) != 0) e(5);
	if (access("f", F_OK) == 0) e(6);	/* not in the cwd */

	if (fstatat(dfd, "f", &st, 0) != 0) e(7);
	if (st.st_size != 5 || !S_ISREG(st.st_mode)) e(8);
	if (faccessat(dfd, "f", R_OK | W_OK, 0) != 0) e(9);
	if (faccessat(dfd, "f", R_OK, AT_EACCESS) != 0) e(10);
	if (faccessat(dfd, "f", X_OK, 0) != -1 && getuid() != 0) e(11);
	if (faccessat(dfd, "f", R_OK, 0x40000) != -1 || errno != EINVAL) e(12);
	if (fstatat(dfd, "nonexistent", &st, 0) != -1 || errno != ENOENT)
		e(13);

	/* ".." from the directory, and an absolute name ignores the fd */
	if (fstatat(dfd, "../d1/f", &st, 0) != 0) e(14);
	if (fstatat(-1, "/", &st, 0) != 0 || !S_ISDIR(st.st_mode)) e(15);

	/* a bad fd, or one that is not a directory, for a relative name */
	if (fstatat(-1, "f", &st, 0) != -1 || errno != EBADF) e(16);
	if (fstatat((int)sysconf(_SC_OPEN_MAX) - 1, "f", &st, 0) != -1 ||
	    errno != EBADF)
		e(17);
	if ((ffd = openat(dfd, "f", O_RDONLY)) < 0) e(18);
	if (fstatat(ffd, "f", &st, 0) != -1 || errno != ENOTDIR) e(19);
	if (openat(ffd, "g", O_CREAT | O_WRONLY, 0644) != -1 ||
	    errno != ENOTDIR) e(20);
	close(ffd);

	if (unlinkat(dfd, "f", 0) != 0) e(21);
	if (fstatat(dfd, "f", &st, 0) != -1 || errno != ENOENT) e(22);
	if (unlinkat(dfd, "f", 0x40000) != -1 || errno != EINVAL) e(23);

	close(dfd);
	if (rmdir("d1") != 0) e(24);
}

/* Directories and links: mkdirat, unlinkat(AT_REMOVEDIR), renameat between
 * two directories, linkat, symlinkat, readlinkat.
 */
static void
test_links(void)
{
	struct stat st, st2;
	char buf[PATH_MAX];
	ssize_t n;
	int d1, d2;

	subtest = 2;
	if (mkdir("a", 0755) != 0 || mkdir("b", 0755) != 0) e(1);
	if ((d1 = open("a", O_RDONLY | O_DIRECTORY)) < 0) e(2);
	if ((d2 = open("b", O_RDONLY | O_DIRECTORY)) < 0) e(3);

	if (mkdirat(d1, "sub", 0700) != 0) e(4);
	if (stat("a/sub", &st) != 0 || !S_ISDIR(st.st_mode)) e(5);
	if ((st.st_mode & 0777) != 0700) e(6);
	if (unlinkat(d1, "sub", 0) != -1) e(7);	/* a directory */
	if (unlinkat(d1, "sub", AT_REMOVEDIR) != 0) e(8);
	if (stat("a/sub", &st) != -1) e(9);

	put(d1, "x", "data");
	if (renameat(d1, "x", d2, "y") != 0) e(10);
	if (stat("a/x", &st) != -1 || stat("b/y", &st) != 0) e(11);
	if (renameat(d2, "y", AT_FDCWD, "a/z") != 0) e(12);
	if (stat("a/z", &st) != 0) e(13);
	if (renameat(AT_FDCWD, "a/z", d2, "z") != 0) e(14);
	if (stat("b/z", &st) != 0) e(15);

	/* symlinkat: the contents are not looked up; readlinkat */
	if (symlinkat("z", d2, "lnk") != 0) e(16);
	if ((n = readlinkat(d2, "lnk", buf, sizeof(buf))) != 1) e(17);
	if (buf[0] != 'z') e(18);
	if (fstatat(d2, "lnk", &st, AT_SYMLINK_NOFOLLOW) != 0) e(19);
	if (!S_ISLNK(st.st_mode)) e(20);
	if (fstatat(d2, "lnk", &st, 0) != 0 || !S_ISREG(st.st_mode)) e(21);

	/* linkat: name1 from one directory, name2 in another */
	if (linkat(d2, "z", d1, "hard", 0) != 0) e(22);
	if (stat("a/hard", &st) != 0 || stat("b/z", &st2) != 0) e(23);
	if (st.st_ino != st2.st_ino || st.st_nlink != 2) e(24);
	/* a symbolic link itself, unless AT_SYMLINK_FOLLOW */
	if (linkat(d2, "lnk", d1, "hl", 0) != 0) e(25);
	if (lstat("a/hl", &st) != 0 || !S_ISLNK(st.st_mode)) e(26);
	if (linkat(d2, "lnk", d1, "hf", AT_SYMLINK_FOLLOW) != 0) e(27);
	if (lstat("a/hf", &st) != 0 || st.st_ino != st2.st_ino) e(28);
	if (linkat(d2, "lnk", d1, "bad", 0x40000) != -1 || errno != EINVAL)
		e(29);
	/* plain link() still follows a symbolic link */
	if (link("b/lnk", "a/hp") != 0) e(30);
	if (lstat("a/hp", &st) != 0 || st.st_ino != st2.st_ino) e(31);

	if (unlinkat(d1, "hard", 0) || unlinkat(d1, "hl", 0) ||
	    unlinkat(d1, "hf", 0) || unlinkat(d1, "hp", 0) ||
	    unlinkat(d2, "lnk", 0) || unlinkat(d2, "z", 0)) e(32);
	close(d1);
	close(d2);
	if (rmdir("a") != 0 || rmdir("b") != 0) e(33);
}

/* fchmodat, fchownat, utimensat, mknodat, mkfifoat. */
static void
test_attrs(void)
{
	struct timespec ts[2];
	struct stat st;
	int dfd;

	subtest = 3;
	if (mkdir("c", 0755) != 0) e(1);
	if ((dfd = open("c", O_RDONLY | O_DIRECTORY)) < 0) e(2);
	put(dfd, "f", "x");

	if (fchmodat(dfd, "f", 0600, 0) != 0) e(3);
	if (stat("c/f", &st) != 0 || (st.st_mode & 0777) != 0600) e(4);
	if (fchownat(dfd, "f", getuid(), getgid(), 0) != 0) e(5);

	/* on a symbolic link: fchmodat refuses, fchownat does nothing */
	if (symlinkat("f", dfd, "l") != 0) e(6);
	if (fchmodat(dfd, "l", 0644, AT_SYMLINK_NOFOLLOW) != -1 ||
	    errno != EOPNOTSUPP) e(7);
	if (fchownat(dfd, "l", getuid(), getgid(), AT_SYMLINK_NOFOLLOW) != 0)
		e(8);
	if (fchmodat(dfd, "f", 0644, AT_SYMLINK_NOFOLLOW) != 0) e(9);
	if (stat("c/f", &st) != 0 || (st.st_mode & 0777) != 0644) e(10);

	ts[0].tv_sec = 1000000000; ts[0].tv_nsec = 0;
	ts[1].tv_sec = 1200000000; ts[1].tv_nsec = 0;
	if (utimensat(dfd, "f", ts, 0) != 0) e(11);
	if (stat("c/f", &st) != 0) e(12);
	if (st.st_atime != 1000000000 || st.st_mtime != 1200000000) e(13);

	if (mkfifoat(dfd, "fifo", 0600) != 0) e(14);
	if (fstatat(dfd, "fifo", &st, 0) != 0 || !S_ISFIFO(st.st_mode)) e(15);
	if (mknodat(dfd, "fifo2", S_IFIFO | 0600, 0) != 0) e(16);
	if (stat("c/fifo2", &st) != 0 || !S_ISFIFO(st.st_mode)) e(17);

	if (unlinkat(dfd, "f", 0) || unlinkat(dfd, "l", 0) ||
	    unlinkat(dfd, "fifo", 0) || unlinkat(dfd, "fifo2", 0)) e(18);
	close(dfd);
	if (rmdir("c") != 0) e(19);
}

/* The directory fd follows its directory: after a rename of it and a
 * chdir() elsewhere, relative names still resolve in it; fdopendir().
 * Names of 35 to 40 bytes cross the short-path limit of the message.
 */
static void
test_follow(void)
{
	char name[48], buf[64];
	struct dirent *de;
	DIR *dir;
	int dfd, len, found;

	subtest = 4;
	if (mkdir("old", 0755) != 0) e(1);
	if ((dfd = open("old", O_RDONLY | O_DIRECTORY)) < 0) e(2);
	if (rename("old", "new") != 0) e(3);
	put(dfd, "f", "moved");
	if (get(AT_FDCWD, "new/f", buf, sizeof(buf)) != 0) e(4);
	if (chdir("/") != 0) e(5);
	if (get(dfd, "f", buf, sizeof(buf)) != 0 || strcmp(buf, "moved"))
		e(6);
	if (fchdir(dfd) != 0 || chdir("..") != 0) e(7);	/* back */

	for (len = 34; len <= 41; len++) {
		memset(name, 'n', len);
		name[len] = '\0';
		put(dfd, name, "x");
		if (faccessat(dfd, name, R_OK, 0) != 0) e(8);
		if (unlinkat(dfd, name, 0) != 0) e(9);
		/* the plain calls, through the short path */
		snprintf(buf, sizeof(buf), "new/%s", name);
		buf[len] = '\0';
		put(AT_FDCWD, buf, "x");
		if (access(buf, R_OK) != 0) e(10);
		if (unlink(buf) != 0) e(11);
	}

	if ((dir = fdopendir(dfd)) == NULL) e(12);
	found = 0;
	while ((de = readdir(dir)) != NULL)
		if (strcmp(de->d_name, "f") == 0)
			found++;
	if (found != 1) e(13);
	closedir(dir);			/* closes dfd */
	if (unlink("new/f") != 0 || rmdir("new") != 0) e(14);
}

int
main(void)
{
	start(113);
	test_files();
	test_links();
	test_attrs();
	test_follow();
	quit();
	return 0;
}
