AM_CFLAGS = \
	$(WARNING_CFLAGS) \
	$(CODE_COVERAGE_CFLAGS)

AM_LDFLAGS = \
	$(CODE_COVERAGE_LIBS)

AM_CPPFLAGS = \
	$(CODE_COVERAGE_CPPFLAGS) \
	-I$(top_srcdir) \
	-I$(srcdir) \
	$(JANSSON_CFLAGS)

# Vendored files are built with all jansson symbols renamed (rename.h)
# and with the shim jansson_private.h found first on the include path.
# Warnings from upstream code are not ours to fix.
vendor_cflags = \
	-include $(srcdir)/rename.h \
	-include $(srcdir)/compat.h \
	-Wno-unused-parameter \
	-Wno-sign-compare \
	-Wno-error

noinst_LTLIBRARIES = libjansson-pack.la

libjansson_pack_la_SOURCES = \
	pack_unpack.c \
	strbuffer.c \
	strbuffer.h \
	utf.c \
	utf.h \
	jansson_private.h \
	jansson_private_config.h \
	jext.h \
	jext.c \
	jext_hooks.h \
	compat.h \
	rename.h

libjansson_pack_la_CFLAGS = \
	$(AM_CFLAGS) \
	$(vendor_cflags)

EXTRA_DIST = \
	LICENSE \
	README.md \
	patches/0001-extension-hooks.patch
