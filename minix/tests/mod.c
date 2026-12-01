
/* Code for module to be loaded by test63. */

#include <stdlib.h>
#include <stdio.h>
#include <dlfcn.h>
#include <unistd.h>

#include "magic.h"

long cookie = 0;
long modconstructed = 0;

/* The dynamic loader must run .init_array when the module is dlopen()ed.
 * Name the section explicitly: the in-tree clang otherwise uses .ctors.
 */
static void modconstructor(void) {
  /* Keep this call: otherwise clang folds the constructor into the initial
   * value of modconstructed and the loader path is not exercised. */
  modconstructed = (long)getpid();
}

__attribute__((section(".init_array"), used))
static void (*const modinit)(void) = modconstructor;

void exithandler(void);

long modfunction(long v1, long *argcookie, long v2) {
  if(v1 != MAGIC4 || v2 != MAGIC5) {
	fprintf(stderr, "wrong args to modfunction\n");
	exit(1);
  }
  *argcookie = MAGIC3;
  cookie = MAGIC2;
  return MAGIC1;
}

void exithandler(void) {
	/* OK */
}

/* atexit() from a dlopen()ed object: the handler must run when the
 * object is dlclose()d (it must not be left for exit(), which would call
 * into unmapped memory).
 */
static long *exitflag;

static void modexit(void) {
	if(exitflag != NULL) *exitflag = MAGIC6;
}

int modatexit(long *flag) {
	exitflag = flag;
	return atexit(modexit);
}
