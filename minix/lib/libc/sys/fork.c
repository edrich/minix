#include <sys/cdefs.h>
#include "namespace.h"
#include <lib.h>

#include <string.h>
#include <unistd.h>

/* The fork system call.  fork() itself is in gen/pthread_atfork.c: it runs
 * the pthread_atfork() handlers and holds the malloc lock around this call,
 * so that a child of a threaded process does not inherit it locked by a
 * thread it does not have (Phase 13.4). */
pid_t __fork(void);

pid_t
__fork(void)
{
  message m;

  memset(&m, 0, sizeof(m));
  return(_syscall(PM_PROC_NR, PM_FORK, &m));
}

#ifdef _LIBMINC
/* libminc (system services) has no pthread_atfork.c and no threads. */
#undef fork
__strong_alias(_fork, __fork)
__weak_alias(fork, __fork)
#endif
