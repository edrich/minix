/* madvise(2), posix_madvise(3): the advice is checked, nothing changes.
 * Not in mmap.c: that file defines _SYSTEM, which makes errno values
 * negative, and these return userland errno values.
 */
#include <sys/cdefs.h>
#include "namespace.h"

#include <sys/mman.h>
#include <errno.h>

int posix_madvise(void *addr, size_t len, int advice)
{

	(void)addr;
	(void)len;
	if (advice < POSIX_MADV_NORMAL || advice > POSIX_MADV_DONTNEED)
		return EINVAL;
	return 0;
}

int madvise(void *addr, size_t len, int advice)
{

	(void)addr;
	(void)len;
	if (advice < MADV_NORMAL || advice > MADV_FREE) {
		errno = EINVAL;
		return -1;
	}
	return 0;
}
