# Makefile for libmthread

.include <bsd.own.mk>

LIB=	mthread

SRCS=	\
	allocate.c \
	attribute.c \
	c11threads.c \
	condition.c \
	event.c \
	key.c \
	misc.c \
	mutex.c \
	pthread_compat.c \
	queue.c \
	rwlock.c \
	scheduler.c \
	sem.c \
	timedwait.c \

WARNS?=	4

# libmthread is for system services; ordinary programs use libpthread
# (kernel threads).  Its pthread_* names stay for port binaries built
# before Phase 13.4, when <pthread.h> mapped onto libmthread.

CFLAGS+= -fno-builtin

# The old (mthread) <pthread.h> and <threads.h>, see compat/pthread.h;
# _MTHREADIFY_PTHREADS also keeps <sys/types.h> from declaring NetBSD's
# pthread types.
CPPFLAGS+= -I${.CURDIR}/compat
CPPFLAGS.c11threads.c+=	-D_MTHREADIFY_PTHREADS
CPPFLAGS.sem.c+=	-D_MTHREADIFY_PTHREADS

.include <bsd.lib.mk>
