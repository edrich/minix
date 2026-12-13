/*
 * uselocale(3) for MINIX (NetBSD-8 has no per-thread locales).  The calling
 * thread's locale is thread-specific data that _current_locale() (in
 * setlocale_local.h) consults once any thread has called uselocale() with a
 * locale; NULL means the global locale.  Thread-specific data, not TLS: MINIX
 * libc has no static TLS for statically linked programs.
 *
 * Everything that takes the current locale follows it: printf/scanf, strtod
 * and the other number conversions, localeconv, nl_langinfo, the multibyte
 * and wide character functions, strftime and strcoll.  The <ctype.h> macros
 * and MB_CUR_MAX keep following the global locale (setlocale(3)).
 */
#include <sys/cdefs.h>

#include "namespace.h"
#include "reentrant.h"
#include <sys/types.h>
#include <sys/ctype_bits.h>
#include <sys/localedef.h>
#include <errno.h>
#include <langinfo.h>
#define __SETLOCALE_SOURCE__
#include <locale.h>
#include <stdlib.h>

#include "setlocale_local.h"

volatile int _lc_uselocale_used;

static thread_key_t lc_key;
static once_t lc_once = ONCE_INITIALIZER;
static volatile int lc_key_ok;

static void
lc_key_init(void)
{

	if (thr_keycreate(&lc_key, NULL) == 0)
		lc_key_ok = 1;
}

struct _locale *
_lc_thread_locale(void)
{
	struct _locale *l = NULL;

	if (lc_key_ok)
		l = thr_getspecific(lc_key);
	return l != NULL ? l : &_lc_global_locale;
}

locale_t
uselocale(locale_t newloc)
{
	struct _locale *old;

	thr_once(&lc_once, lc_key_init);
	if (!lc_key_ok) {
		errno = ENOMEM;
		return (locale_t)0;
	}
	old = thr_getspecific(lc_key);
	if (newloc == LC_GLOBAL_LOCALE) {
		thr_setspecific(lc_key, NULL);
	} else if (newloc != (locale_t)0) {
		_lc_uselocale_used = 1;
		thr_setspecific(lc_key, newloc);
	}
	return old != NULL ? old : LC_GLOBAL_LOCALE;
}
