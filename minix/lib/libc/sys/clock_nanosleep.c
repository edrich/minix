#include <sys/cdefs.h>
#include "namespace.h"

#include <errno.h>
#include <time.h>

/*
 * clock_nanosleep(2), on top of nanosleep(): CLOCK_REALTIME and
 * CLOCK_MONOTONIC, relative or absolute (TIMER_ABSTIME).  An absolute sleep
 * sleeps until the clock says the time has come, so it follows clock changes
 * only as far as each nanosleep() lets it notice them.  Returns an error
 * number rather than setting errno.
 */
int
clock_nanosleep(clockid_t clock_id, int flags, const struct timespec *rqtp,
	struct timespec *rmtp)
{
	struct timespec now, rel;
	int saved_errno, r;

	if (rqtp == NULL)
		return EFAULT;
	if (rqtp->tv_nsec < 0 || rqtp->tv_nsec >= 1000000000L)
		return EINVAL;
	switch (clock_id) {
	case CLOCK_REALTIME:
	case CLOCK_MONOTONIC:
		break;
	default:
		return EINVAL;
	}

	saved_errno = errno;
	r = 0;
	if (!(flags & TIMER_ABSTIME)) {
		if (nanosleep(rqtp, rmtp) == -1)
			r = errno;
	} else {
		for (;;) {
			if (clock_gettime(clock_id, &now) == -1) {
				r = errno;
				break;
			}
			if (now.tv_sec > rqtp->tv_sec ||
			    (now.tv_sec == rqtp->tv_sec &&
			    now.tv_nsec >= rqtp->tv_nsec))
				break;
			rel.tv_sec = rqtp->tv_sec - now.tv_sec;
			rel.tv_nsec = rqtp->tv_nsec - now.tv_nsec;
			if (rel.tv_nsec < 0) {
				rel.tv_sec--;
				rel.tv_nsec += 1000000000L;
			}
			if (nanosleep(&rel, NULL) == -1) {
				r = errno;	/* EINTR; rmtp unused */
				break;
			}
		}
	}
	errno = saved_errno;
	return r;
}
