/*	$NetBSD: sem.c,v 1.24 2012/03/10 18:01:10 joerg Exp $	*/

/*-
 * Copyright (c) 2003, 2006, 2007 The NetBSD Foundation, Inc.
 * All rights reserved.
 *
 * This code is derived from software contributed to The NetBSD Foundation
 * by Jason R. Thorpe of Wasabi Systems, Inc, and by Andrew Doran.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE NETBSD FOUNDATION, INC. AND CONTRIBUTORS
 * ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED
 * TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE FOUNDATION OR CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

/*
 * Copyright (C) 2000 Jason Evans <jasone@freebsd.org>.
 * All rights reserved.
 * 
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice(s), this list of conditions and the following disclaimer as
 *    the first lines of this file unmodified other than the possible
 *    addition of one or more copyright notices.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice(s), this list of conditions and the following disclaimer in
 *    the documentation and/or other materials provided with the
 *    distribution.
 * 
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDER(S) ``AS IS'' AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE COPYRIGHT HOLDER(S) BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR
 * BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY,
 * WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE
 * OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE,
 * EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#ifdef __minix
/*
 * MINIX has no kernel semaphores (_ksem_*): unnamed, process-private
 * semaphores in user space (Phase 13.4).  The count is changed with atomic
 * operations; a waiter registers its LWP id in one of the semaphore's
 * slots and sleeps in _lwp_park(), and sem_post() unparks every registered
 * waiter (each one retries; an unpark that comes before the park makes the
 * park return at once, so none is lost).  sem_post() takes no locks and
 * makes only _lwp_unpark() calls, so it is async-signal-safe, as POSIX
 * requires.  More waiters than slots poll.  Named (sem_open) and
 * process-shared semaphores are not supported (ENOSYS).
 */
#include <sys/cdefs.h>

#include "pthread.h"
#include "pthread_int.h"	/* first: libc-private atomic op names */

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <lwp.h>
#include <semaphore.h>
#include <stdlib.h>
#include <time.h>

#define	USEM_SLOTS	64

/*
 * libc (sigaction.c): is any signal handler installed with SA_RESTART?
 * The syscalls do not say which handler interrupted them, so, as select(2)
 * does, a wait interrupted while a restartable handler exists goes on
 * waiting, as sem_wait() does on NetBSD and Linux.  This matters because
 * libc's own timerfd and signalfd emulations catch signals (SIGALRM, with
 * SA_RESTART) behind the program's back: foot's renderer, waiting for its
 * worker threads in sem_wait(), went on before they were done.
 */
int __libc_select_may_restart(void);

struct _sem_st {
	unsigned int		usem_magic;
#define	USEM_MAGIC	0x90af0422U
	volatile unsigned int	usem_count;
	volatile unsigned int	usem_waiters;	/* in sem_take()'s slow path */
	volatile unsigned int	usem_slot[USEM_SLOTS];	/* LWP ids, 0 = free */
};

static int
sem_check(sem_t *sem)
{
	if (sem == NULL || *sem == NULL || (*sem)->usem_magic != USEM_MAGIC) {
		errno = EINVAL;
		return -1;
	}
	return 0;
}

/* Take one unit if there is one. */
static int
sem_trydec(struct _sem_st *s)
{
	unsigned int v;

	while ((v = s->usem_count) > 0)
		if (atomic_cas_uint(&s->usem_count, v, v - 1) == v)
			return 1;
	return 0;
}

int
sem_init(sem_t *sem, int pshared, unsigned int value)
{
	struct _sem_st *s;
	int i;

	if (pshared) {
		errno = ENOSYS;
		return -1;
	}
	if (value > (unsigned int)SEM_VALUE_MAX) {
		errno = EINVAL;
		return -1;
	}
	if ((s = malloc(sizeof(*s))) == NULL) {
		errno = ENOSPC;
		return -1;
	}
	s->usem_count = value;
	s->usem_waiters = 0;
	for (i = 0; i < USEM_SLOTS; i++)
		s->usem_slot[i] = 0;
	s->usem_magic = USEM_MAGIC;
	*sem = s;
	return 0;
}

int
sem_destroy(sem_t *sem)
{
	struct _sem_st *s;

	if (sem_check(sem) == -1)
		return -1;
	s = *sem;
	if (s->usem_waiters != 0) {
		errno = EBUSY;
		return -1;
	}
	*(volatile unsigned int *)&s->usem_magic = 0;
	free(s);
	*sem = NULL;		/* later uses fail with EINVAL */
	return 0;
}

/*ARGSUSED*/
sem_t *
sem_open(const char *name, int oflag, ...)
{
	errno = ENOSYS;
	return SEM_FAILED;
}

/*ARGSUSED*/
int
sem_close(sem_t *sem)
{
	errno = ENOSYS;
	return -1;
}

/*ARGSUSED*/
int
sem_unlink(const char *name)
{
	errno = ENOSYS;
	return -1;
}

static int
sem_take(sem_t *sem, const struct timespec *abstime)
{
	static const struct timespec poll_ts = { 0, 1000000 };	/* 1 ms */
	struct _sem_st *s;
	struct timespec now;
	unsigned int self;
	int slot, error, taken;

	if (sem_check(sem) == -1)
		return -1;
	s = *sem;
	if (sem_trydec(s))
		return 0;
	if (abstime != NULL &&
	    (abstime->tv_nsec < 0 || abstime->tv_nsec >= 1000000000L)) {
		errno = EINVAL;
		return -1;
	}

	self = (unsigned int)pthread__self()->pt_lid;
	atomic_inc_uint(&s->usem_waiters);
	for (;;) {
		for (slot = 0; slot < USEM_SLOTS; slot++)
			if (atomic_cas_uint(&s->usem_slot[slot], 0, self) == 0)
				break;
		/* Registered (or polling): a post from now on is seen. */
		taken = sem_trydec(s);
		if (taken) {
			error = 0;
		} else if (slot < USEM_SLOTS) {
			error = 0;
			if (_lwp_park(CLOCK_REALTIME, TIMER_ABSTIME, abstime,
			    0, s, NULL) == -1)
				error = errno;		/* EALREADY: unparked */
		} else {
			error = 0;
			if (abstime != NULL) {
				clock_gettime(CLOCK_REALTIME, &now);
				if (timespeccmp(&now, abstime, >=))
					error = ETIMEDOUT;
			}
			if (error == 0 && nanosleep(&poll_ts, NULL) == -1)
				error = errno;
		}
		if (error == EINTR && __libc_select_may_restart())
			error = 0;		/* SA_RESTART: wait on */
		if (slot < USEM_SLOTS)
			s->usem_slot[slot] = 0;
		/* A unit taken above is ours already: do not consume two. */
		if (taken || (error == 0 && sem_trydec(s)))
			break;
		if (error == ETIMEDOUT || error == EINTR) {
			/* A unit that came meanwhile is still taken. */
			if (sem_trydec(s))
				error = 0;
			break;
		}
		/* Woken for a unit another thread took, or spuriously. */
	}
	atomic_dec_uint(&s->usem_waiters);
	if (error != 0) {
		errno = error;
		return -1;
	}
	return 0;
}

int
sem_wait(sem_t *sem)
{
	return sem_take(sem, NULL);
}

int
sem_timedwait(sem_t *sem, const struct timespec * __restrict abstime)
{
	return sem_take(sem, abstime);
}

int
sem_trywait(sem_t *sem)
{
	if (sem_check(sem) == -1)
		return -1;
	if (!sem_trydec(*sem)) {
		errno = EAGAIN;
		return -1;
	}
	return 0;
}

int
sem_post(sem_t *sem)
{
	struct _sem_st *s;
	unsigned int v, lid;
	int i;

	if (sem_check(sem) == -1)
		return -1;
	s = *sem;
	do {
		if ((v = s->usem_count) == (unsigned int)SEM_VALUE_MAX) {
			errno = EOVERFLOW;
			return -1;
		}
	} while (atomic_cas_uint(&s->usem_count, v, v + 1) != v);
	if (s->usem_waiters != 0) {
		for (i = 0; i < USEM_SLOTS; i++)
			if ((lid = s->usem_slot[i]) != 0)
				(void)_lwp_unpark((lwpid_t)lid, s);
	}
	return 0;
}

int
sem_getvalue(sem_t * __restrict sem, int * __restrict sval)
{
	if (sem_check(sem) == -1)
		return -1;
	*sval = (int)(*sem)->usem_count;
	return 0;
}

#else /* !__minix */

#include <sys/cdefs.h>
__RCSID("$NetBSD: sem.c,v 1.24 2012/03/10 18:01:10 joerg Exp $");

#include <sys/types.h>
#include <sys/ksem.h>
#include <sys/queue.h>
#include <stdlib.h>
#include <errno.h>
#include <fcntl.h>
#include <semaphore.h>
#include <stdarg.h>

#include "pthread.h"

struct _sem_st {
	unsigned int	ksem_magic;
#define	KSEM_MAGIC	0x90af0421U

	LIST_ENTRY(_sem_st) ksem_list;
	intptr_t		ksem_semid;	/* 0 -> user (non-shared) */
	sem_t		*ksem_identity;
};

static int sem_alloc(unsigned int value, intptr_t semid, sem_t *semp);
static void sem_free(sem_t sem);

static LIST_HEAD(, _sem_st) named_sems = LIST_HEAD_INITIALIZER(&named_sems);
static pthread_mutex_t named_sems_mtx = PTHREAD_MUTEX_INITIALIZER;

static void
sem_free(sem_t sem)
{

	sem->ksem_magic = 0;
	free(sem);
}

static int
sem_alloc(unsigned int value, intptr_t semid, sem_t *semp)
{
	sem_t sem;

	if (value > SEM_VALUE_MAX)
		return (EINVAL);

	if ((sem = malloc(sizeof(struct _sem_st))) == NULL)
		return (ENOSPC);

	sem->ksem_magic = KSEM_MAGIC;
	sem->ksem_semid = semid;
 
	*semp = sem;
	return (0);
}

/* ARGSUSED */
int
sem_init(sem_t *sem, int pshared, unsigned int value)
{
	intptr_t	semid;
	int error;

	if (_ksem_init(value, &semid) == -1)
		return (-1);

	if ((error = sem_alloc(value, semid, sem)) != 0) {
		_ksem_destroy(semid);
		errno = error;
		return (-1);
	}

	return (0);
}

int
sem_destroy(sem_t *sem)
{
	int error, save_errno;

#ifdef ERRORCHECK
	if (sem == NULL || *sem == NULL || (*sem)->ksem_magic != KSEM_MAGIC) {
		errno = EINVAL;
		return (-1);
	}
#endif

	error = _ksem_destroy((*sem)->ksem_semid);
	save_errno = errno;
	sem_free(*sem);
	errno = save_errno;

	return error;
}

sem_t *
sem_open(const char *name, int oflag, ...)
{
	sem_t *sem, s;
	intptr_t semid;
	mode_t mode;
	unsigned int value;
	int error;
	va_list ap;

	mode = 0;
	value = 0;

	if (oflag & O_CREAT) {
		va_start(ap, oflag);
		mode = va_arg(ap, int);
		value = va_arg(ap, unsigned int);
		va_end(ap);
	}

	/*
	 * We can be lazy and let the kernel handle the oflag,
	 * we'll just merge duplicate IDs into our list.
	 */
	if (_ksem_open(name, oflag, mode, value, &semid) == -1)
		return (SEM_FAILED);

	/*
	 * Search for a duplicate ID, we must return the same sem_t *
	 * if we locate one.
	 */
	pthread_mutex_lock(&named_sems_mtx);
	LIST_FOREACH(s, &named_sems, ksem_list) {
		if (s->ksem_semid == semid) {
			pthread_mutex_unlock(&named_sems_mtx);
			return (s->ksem_identity);
		}
	}

	if ((sem = malloc(sizeof(*sem))) == NULL) {
		error = ENOSPC;
		goto bad;
	}
	if ((error = sem_alloc(value, semid, sem)) != 0)
		goto bad;

	LIST_INSERT_HEAD(&named_sems, *sem, ksem_list);
	pthread_mutex_unlock(&named_sems_mtx);
	(*sem)->ksem_identity = sem;

	return (sem);

 bad:
	pthread_mutex_unlock(&named_sems_mtx);
	_ksem_close(semid);
	if (sem != NULL) {
		if (*sem != NULL)
			sem_free(*sem);
		free(sem);
	}
	errno = error;
	return (SEM_FAILED);
}

int
sem_close(sem_t *sem)
{
	int error, save_errno;

#ifdef ERRORCHECK
	if (sem == NULL || *sem == NULL || (*sem)->ksem_magic != KSEM_MAGIC) {
		errno = EINVAL;
		return (-1);
	}
#endif

	pthread_mutex_lock(&named_sems_mtx);
	error = _ksem_close((*sem)->ksem_semid);
	LIST_REMOVE((*sem), ksem_list);
	save_errno = errno;
	pthread_mutex_unlock(&named_sems_mtx);
	sem_free(*sem);
	free(sem);
	errno = save_errno;
	return error;
}

int
sem_unlink(const char *name)
{

	return (_ksem_unlink(name));
}

int
sem_wait(sem_t *sem)
{

#ifdef ERRORCHECK
	if (sem == NULL || *sem == NULL || (*sem)->ksem_magic != KSEM_MAGIC) {
		errno = EINVAL;
		return (-1);
	}
#endif

	return (_ksem_wait((*sem)->ksem_semid));
}

int
sem_timedwait(sem_t *sem, const struct timespec * __restrict abstime)
{

#ifdef ERRORCHECK
	if (sem == NULL || *sem == NULL || (*sem)->ksem_magic != KSEM_MAGIC) {
		errno = EINVAL;
		return (-1);
	}
#endif

	return (_ksem_timedwait((*sem)->ksem_semid, abstime));
}

int
sem_trywait(sem_t *sem)
{

#ifdef ERRORCHECK
	if (sem == NULL || *sem == NULL || (*sem)->ksem_magic != KSEM_MAGIC) {
		errno = EINVAL;
		return (-1);
	}
#endif

	return (_ksem_trywait((*sem)->ksem_semid));
}

int
sem_post(sem_t *sem)
{

#ifdef ERRORCHECK
	if (sem == NULL || *sem == NULL || (*sem)->ksem_magic != KSEM_MAGIC) {
		errno = EINVAL;
		return (-1);
	}
#endif

	return (_ksem_post((*sem)->ksem_semid));
}

int
sem_getvalue(sem_t * __restrict sem, int * __restrict sval)
{

#ifdef ERRORCHECK
	if (sem == NULL || *sem == NULL || (*sem)->ksem_magic != KSEM_MAGIC) {
		errno = EINVAL;
		return (-1);
	}
#endif
	return (_ksem_getvalue((*sem)->ksem_semid, sval));
}

#endif /* !__minix */
