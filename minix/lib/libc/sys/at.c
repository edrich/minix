/* The *at() calls: openat(2), faccessat(2), fstatat(2), ...
 *
 * A name relative to a directory fd goes to VFS as the plain call with
 * VFS_AT or'ed into the call number and the fd in the message's dirfd field
 * (see <minix/callnr.h>); with AT_FDCWD or an absolute name it is the plain
 * call.
 */
#include <sys/cdefs.h>
#include "namespace.h"
#include <lib.h>

#include <sys/stat.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>

/* Whether 'name' is looked up relative to the directory 'fd'. */
static int
rel(int fd, const char *name)
{
	return fd != AT_FDCWD && name[0] != '/';
}

/* A call of the mess_lc_vfs_path kind. */
static int
path_call(int call, int fd, const char *name, int flags, mode_t mode)
{
	message m;

	memset(&m, 0, sizeof(m));
	_loadname(name, &m);
	m.m_lc_vfs_path.flags = flags;
	m.m_lc_vfs_path.mode = mode;
	m.m_lc_vfs_path.dirfd = fd;
	if (rel(fd, name))
		call |= VFS_AT;
	return _syscall(VFS_PROC_NR, call, &m);
}

int
openat(int fd, const char *name, int flags, ...)
{
	message m;
	va_list ap;
	int call;

	memset(&m, 0, sizeof(m));
	if (flags & O_CREAT) {
		va_start(ap, flags);
		m.m_lc_vfs_creat.mode = va_arg(ap, mode_t);
		va_end(ap);
		m.m_lc_vfs_creat.len = strlen(name) + 1;
		m.m_lc_vfs_creat.flags = flags;
		m.m_lc_vfs_creat.name = (vir_bytes)name;
		m.m_lc_vfs_creat.dirfd = fd;
		call = VFS_CREAT;
	} else {
		_loadname(name, &m);
		m.m_lc_vfs_path.flags = flags;
		m.m_lc_vfs_path.dirfd = fd;
		call = VFS_OPEN;
	}
	if (rel(fd, name))
		call |= VFS_AT;
	return _syscall(VFS_PROC_NR, call, &m);
}

int
faccessat(int fd, const char *name, int mode, int flags)
{
	/* VFS checks the flags: AT_EACCESS, AT_SYMLINK_NOFOLLOW */
	return path_call(VFS_ACCESS, fd, name, flags, mode);
}

int
mkdirat(int fd, const char *name, mode_t mode)
{
	return path_call(VFS_MKDIR, fd, name, 0, mode);
}

int
unlinkat(int fd, const char *name, int flags)
{
	if (flags & ~AT_REMOVEDIR) {
		errno = EINVAL;
		return -1;
	}
	return path_call((flags & AT_REMOVEDIR) ? VFS_RMDIR : VFS_UNLINK, fd,
	    name, 0, 0);
}

int
fstatat(int fd, const char *name, struct stat *buf, int flags)
{
	message m;
	int call;

	if (flags & ~AT_SYMLINK_NOFOLLOW) {
		errno = EINVAL;
		return -1;
	}
	memset(&m, 0, sizeof(m));
	m.m_lc_vfs_stat.len = strlen(name) + 1;
	m.m_lc_vfs_stat.name = (vir_bytes)name;
	m.m_lc_vfs_stat.buf = (vir_bytes)buf;
	m.m_lc_vfs_stat.dirfd = fd;
	call = (flags & AT_SYMLINK_NOFOLLOW) ? VFS_LSTAT : VFS_STAT;
	if (rel(fd, name))
		call |= VFS_AT;
	return _syscall(VFS_PROC_NR, call, &m);
}

/* AT_SYMLINK_NOFOLLOW for fchmodat() and fchownat(): MINIX cannot change a
 * symbolic link's mode or owner.  As lchmod() and lchown(): give up on a
 * link (with 'link_errno', or quietly if it is 0), else do the call.
 * Returns 1 to go on with the plain call.
 */
static int
nofollow(int fd, const char *name, int flags, int link_errno, int *r)
{
	struct stat sb;

	if (flags & ~AT_SYMLINK_NOFOLLOW) {
		errno = EINVAL;
		*r = -1;
		return 0;
	}
	if (!(flags & AT_SYMLINK_NOFOLLOW))
		return 1;
	if (fstatat(fd, name, &sb, AT_SYMLINK_NOFOLLOW) == -1) {
		*r = -1;
		return 0;
	}
	if (!S_ISLNK(sb.st_mode))
		return 1;
	if (link_errno != 0) {
		errno = link_errno;
		*r = -1;
	} else
		*r = 0;
	return 0;
}

int
fchmodat(int fd, const char *name, mode_t mode, int flags)
{
	int r;

	if (!nofollow(fd, name, flags, EOPNOTSUPP, &r))
		return r;
	return path_call(VFS_CHMOD, fd, name, 0, mode);
}

int
fchownat(int fd, const char *name, uid_t owner, gid_t group, int flags)
{
	message m;
	int r, call;

	if (!nofollow(fd, name, flags, 0, &r))
		return r;
	memset(&m, 0, sizeof(m));
	m.m_lc_vfs_chown.len = strlen(name) + 1;
	m.m_lc_vfs_chown.owner = owner;
	m.m_lc_vfs_chown.group = group;
	m.m_lc_vfs_chown.name = (vir_bytes)name;
	m.m_lc_vfs_chown.dirfd = fd;
	call = VFS_CHOWN;
	if (rel(fd, name))
		call |= VFS_AT;
	return _syscall(VFS_PROC_NR, call, &m);
}

int
mknodat(int fd, const char *name, mode_t mode, dev_t dev)
{
	message m;
	int call;

	memset(&m, 0, sizeof(m));
	m.m_lc_vfs_mknod.len = strlen(name) + 1;
	m.m_lc_vfs_mknod.mode = mode;
	m.m_lc_vfs_mknod.device = dev;
	m.m_lc_vfs_mknod.name = (vir_bytes)name;
	m.m_lc_vfs_mknod.dirfd = fd;
	call = VFS_MKNOD;
	if (rel(fd, name))
		call |= VFS_AT;
	return _syscall(VFS_PROC_NR, call, &m);
}

int
mkfifoat(int fd, const char *name, mode_t mode)
{
	return mknodat(fd, name, mode | S_IFIFO, (dev_t)0);
}

ssize_t
readlinkat(int fd, const char *name, char *buf, size_t bufsize)
{
	message m;
	int call;

	memset(&m, 0, sizeof(m));
	m.m_lc_vfs_readlink.namelen = strlen(name) + 1;
	m.m_lc_vfs_readlink.bufsize = bufsize;
	m.m_lc_vfs_readlink.name = (vir_bytes)name;
	m.m_lc_vfs_readlink.buf = (vir_bytes)buf;
	m.m_lc_vfs_readlink.dirfd = fd;
	call = VFS_READLINK;
	if (rel(fd, name))
		call |= VFS_AT;
	return _syscall(VFS_PROC_NR, call, &m);
}

/* VFS_LINK, VFS_RENAME, VFS_SYMLINK: name1 relative to fd1, name2 to fd2. */
static int
link_call(int call, int fd1, const char *name1, int fd2, const char *name2,
	int flags)
{
	message m;

	memset(&m, 0, sizeof(m));
	m.m_lc_vfs_link.len1 = strlen(name1) + 1;
	m.m_lc_vfs_link.len2 = strlen(name2) + 1;
	m.m_lc_vfs_link.name1 = (vir_bytes)name1;
	m.m_lc_vfs_link.name2 = (vir_bytes)name2;
	m.m_lc_vfs_link.dirfd = rel(fd1, name1) ? fd1 : AT_FDCWD;
	m.m_lc_vfs_link.dirfd2 = rel(fd2, name2) ? fd2 : AT_FDCWD;
	m.m_lc_vfs_link.flags = flags;
	if (m.m_lc_vfs_link.dirfd != AT_FDCWD ||
	    m.m_lc_vfs_link.dirfd2 != AT_FDCWD)
		call |= VFS_AT;
	return _syscall(VFS_PROC_NR, call, &m);
}

int
linkat(int fd1, const char *name1, int fd2, const char *name2, int flags)
{
	if (flags & ~AT_SYMLINK_FOLLOW) {
		errno = EINVAL;
		return -1;
	}
	/* link() follows a symbolic link name1; linkat() only if asked to */
	return link_call(VFS_LINK, fd1, name1, fd2, name2,
	    (flags & AT_SYMLINK_FOLLOW) ? 0 : AT_SYMLINK_NOFOLLOW);
}

int
renameat(int fd1, const char *name1, int fd2, const char *name2)
{
	return link_call(VFS_RENAME, fd1, name1, fd2, name2, 0);
}

int
symlinkat(const char *contents, int fd, const char *name)
{
	/* the contents are not looked up */
	return link_call(VFS_SYMLINK, AT_FDCWD, contents, fd, name, 0);
}
