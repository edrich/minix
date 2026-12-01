#	$NetBSD: Makefile.inc,v 1.7 2005/06/04 16:17:17 lukem Exp $

SRCS+=		rtld_start.S mdreloc.c

# XXX Should not be in CPPFLAGS!
CPPFLAGS+=	-fPIC

CPPFLAGS+=	-DELFSIZE=64

# Support DT_INIT_ARRAY/DT_FINI_ARRAY walks in addition to the legacy
# .init/.ctors flow, as on i386 (needed by shared objects built with modern
# compilers).
CPPFLAGS+=	-DHAVE_INITFINI_ARRAY

LDFLAGS+=	-Wl,-e,.rtld_start
