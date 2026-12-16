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

TESTS = \
	test_pack.t \
	test_unpack.t \
	test_jext.t

check_PROGRAMS = $(TESTS)

TEST_EXTENSIONS = .t
T_LOG_DRIVER = env AM_TAP_AWK='$(AWK)' $(SHELL) \
	$(top_srcdir)/config/tap-driver.sh

test_cppflags = \
	$(AM_CPPFLAGS) \
	-I$(top_srcdir)/src/common/libccan \
	-include $(srcdir)/rename.h \
	-I$(srcdir)/test

test_ldadd = \
	$(builddir)/libjansson-pack.la \
	$(top_builddir)/src/common/libtap/libtap.la \
	$(JANSSON_LIBS)

EXTRA_DIST = \
	LICENSE \
	README.md \
	patches/0001-extension-hooks.patch \
	test/util.h

test_pack_t_SOURCES = test/test_pack.c test/util.h
test_pack_t_CPPFLAGS = $(test_cppflags)
test_pack_t_LDADD = $(test_ldadd)

test_unpack_t_SOURCES = test/test_unpack.c test/util.h
test_unpack_t_CPPFLAGS = $(test_cppflags)
test_unpack_t_LDADD = $(test_ldadd)

test_jext_t_SOURCES = test/test_jext.c
test_jext_t_CPPFLAGS = $(test_cppflags)
test_jext_t_LDADD = $(test_ldadd)
