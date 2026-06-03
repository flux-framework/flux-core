#!/bin/bash
#
#  Test runner script meant to be executed inside of a docker container
#
#  Usage: checks_run.sh [OPTIONS...]
#
#  Where OPTIONS are passed directly to ./configure
#
#  The script is otherwise influenced by the following environment variables:
#
#  JOBS=N        Argument for make's -j option, default=2
#  PROJECT       Flux project, e.g. flux-core
#  COVERAGE      Run with --enable-code-coverage, `make check-code-coverage`
#  TEST_INSTALL  Run `make check` against installed flux-core
#  CPPCHECK      Run cppcheck if set to "t"
#  DISTCHECK     Run `make distcheck` if set
#  RECHECK       Run `make recheck` if `make check` fails the first time
#  ASAN_TEST_ONLY Only run `make check` under ./src and asan tests under ./t
#  QUICK_CHECK   Run only `make TESTS=` and a simple test
#  PRELOAD       Set as LD_PRELOAD for make and tests
#  POISON        Install poison libflux and flux(1) in image
#  INCEPTION     Run tests under a flux instance
#  chain_lint    Run sharness with --chain-lint if chain_lint=t
#  SYSTEM        Run only the system sharness tests
#  SHARD=I/N     Run only shard I of N of the tests (see shard-tests.sh)
#  CHECK_LEAKS   Fail if tests leave processes or files in TMPDIR
#                (see check-leaks.py)
#
#  And, obviously, some crucial variables that configure itself cares about:
#
#  CC, CXX, LDFLAGS, CFLAGS, etc.
#


#  With CHECK_LEAKS=t, re-execute this script under check-leaks.py, which
#   fails if the build and tests leave processes behind or files in TMPDIR.
#
if test "$CHECK_LEAKS" = "t" -a -z "$CHECK_LEAKS_ACTIVE"; then
  export CHECK_LEAKS_ACTIVE=t
  exec python3 src/test/check-leaks.py "$0" "$@"
fi

#  Ensure uname -m reports 32bit architecture if platform was specified
#   as 386:
#
case $PLATFORM in *386)
  unset PLATFORM
  echo "Rexecuting under linux32 personality"
  exec setarch i386 $0 "$@"
  ;;
esac

# if make is old, and scl is here, and devtoolset is available and not turned
# on, re-exec ourself with it active to get a newer make
if make --version | grep 'GNU Make 4' 2>&1 > /dev/null ; then
  MAKE="make --output-sync=target --no-print-directory"
else
  MAKE="make" #use this if all else fails
  if test "X$X_SCLS" = "X" ; then
    if scl -l | grep devtoolset-7 2>&1 >/dev/null ; then
      echo  bash "$0" "$@" | scl enable devtoolset-7 -
      exit
    fi
  fi
fi

# source check_group and check_time functions:
. src/test/checks-lib.sh

ARGS="$@"
JOBS=${JOBS:-2}
EXPECTED_TESTS=ci-expected-tests
rm -f ${EXPECTED_TESTS}
MAKECMDS="${MAKE} -j ${JOBS}"
CHECKCMDS="${MAKE} -j ${JOBS} ${DISTCHECK:+dist}check"

#  Print the tests under ./t this build will run, one per line.
#  Must be run from the top of the configured build tree.
t_tests() {
	if test "$COVERAGE" = "t" -a -n "$SYSTEM"; then
		printf "%s\n" $SYSTEM_TESTS
	elif test -n "$SHARD"; then
		make -s --no-print-directory -C t print-tests \
			| ${WORKDIR}/src/test/shard-tests.sh "$SHARD"
	else
		make -s --no-print-directory -C t print-tests
	fi
}

#  Record the tests this build is expected to run so that
#  src/test/checks-annotate.sh can report those that did not run.
#  Paths are relative to $WORKDIR, where checks-annotate.sh is run.
#  Skip builds that do not run the tests under ./t via make check.
write_expected_tests() {
	local prefix=${BUILD_DIR:+${BUILD_DIR%/}/}t/
	test -n "${UNIT_TEST_ONLY}${QUICK_CHECK}${INCEPTION}" && return 0
	test "$DISTCHECK" = "t" && return 0
	t_tests | sed "s|^|${prefix}|" > ${WORKDIR}/${EXPECTED_TESTS}
}

#  Run the src/ unit tests and shard $SHARD of the sharness tests.
#  The unit tests are fast, so they run only in shard 1.
sharded_check() {
	local tests
	${MAKE} -j ${JOBS} check TESTS= || return 1
	if test "${SHARD%/*}" -eq 1; then
		(cd src && ${MAKE} -j ${JOBS} check) || return 1
	fi
	tests=$(t_tests | tr '\n' ' ')
	test -n "$tests" || return 1
	(cd t && ${MAKE} -j ${JOBS} check TESTS="$tests")
}

#  Return true if any tests under ./t were run
t_tests_ran() {
	local f
	for f in t/*.trs t/*/*.trs; do
		test -e "$f" && return 0
	done
	return 1
}

# Add non-standard path for libfaketime to LD_LIBRARY_PATH:
export LD_LIBRARY_PATH="/usr/lib/x86_64-linux-gnu/faketime"

# Force git to update the shallow clone and include tags so git-describe works
checks_group "git fetch tags" "git fetch --unshallow --tags" \
 git fetch --unshallow --tags || true

checks_group_start "build setup"
ulimit -c unlimited

# Manually update ccache symlinks (XXX: Is this really necessary?)
test -x /usr/sbin/update-ccache-symlinks && \
    sudo /usr/sbin/update-ccache-symlinks
export PATH=/usr/lib/ccache:$PATH

# Ensure ccache dir exists
mkdir -p $HOME/.ccache

# clang+ccache requires second cpp pass:
if echo "$CC" | grep -q "clang"; then
    CCACHE_CPP=1
fi

if test "$PROJECT" = "flux-core"; then
  # Ensure ci builds libev such that libfaketime will work:
  # (force libev to *not* use syscall interface for clock_gettime())
  export CPPFLAGS="$CPPFLAGS -DEV_USE_CLOCK_SYSCALL=0 -DEV_USE_MONOTONIC=1"

  # Ensure we always use internal <flux/core.h> by placing a dummy file
  #  in the same path as ZMQ_FLAGS:
  sudo sh -c "mkdir -p /usr/include/flux \
    && echo '#error Non-build-tree flux/core.h!' > /usr/include/flux/core.h"
fi

POSTCHECKCMDS=":"
# Enable coverage for $CC-coverage build
# We can't use distcheck here, it doesn't play well with coverage testing:
if test "$COVERAGE" = "t"; then
	export PATH=~/.local/bin/:$PATH

	# install coverage via pip if necessary
	coverage -h >/dev/null 2>&1 || python3 -m pip install coverage

	# usercustomize.py must go under USER_SITE, so determine that path:
	USER_SITE=$(python3 -c 'import site; print(site.USER_SITE)')
	mkdir -p ${USER_SITE}

	# Setup environment for Python coverage
	# This file will be loaded by all python scripts run by the
	# current user, but only activate coverage if COVERAGE_PROCESS_START
	# is set in the environment.
	#
	cat <<-EOF >${USER_SITE}/usercustomize.py
	try:
	    import coverage
	    coverage.process_startup()
	except ImportError:
	    pass
	EOF

	# Add Python coverage config:
	cat <<-EOF >coverage.rc
	[run]
	data_file = $(pwd)/.coverage
	include = $(pwd)/src/*
	parallel = True
	relative_files = True
	omit = src/bindings/python/flux/utils/*
	[report]
	omit = src/bindings/python/flux/utils/*
	EOF

	rm -f .coverage .coverage*

	#  Tests to run during system testing have "ci=system" in test file
	SYSTEM_TESTS=$(cd t && grep -l ci=system *.t)

	ARGS="$ARGS --enable-code-coverage"

	COVERAGE_ENV="\
	export ENABLE_USER_SITE=1 && \
	export COVERAGE_PROCESS_START=$(pwd)/coverage.rc"
	CHECKCMDS="${COVERAGE_ENV} && \
	${MAKE} -j $JOBS check TESTS= && \
	(cd src && ${MAKE} -j $JOBS check) && \
	(cd t && ${MAKE} -j $JOBS check ${SYSTEM:+TESTS=\"$SYSTEM_TESTS\"})"
	POSTCHECKCMDS="\
	${MAKE} code-coverage-capture &&
	lcov -l flux*-coverage.info && \
	rm -f coverage.xml && \
	coverage combine .coverage* && \
	coverage html && \
	coverage xml && \
	chmod 444 coverage.xml && \
	(coverage report || :)"

# Use make install for T_INSTALL:
elif test "$TEST_INSTALL" = "t"; then
    ARGS="$ARGS --prefix=/usr --sysconfdir=/etc"
    CHECKCMDS="sudo make install && \
              FLUX_TEST_INSTALLED_PATH=/usr/bin ${MAKE} -j $JOBS check"

# Run checks as Flux jobs:
elif test "$INCEPTION" = "t"; then
	CHECKCMDS="make -j ${JOBS} check TESTS= && \
	           cd t && ../src/cmd/flux start -s2 ./test-inception.sh && \
	           cd .."
fi

if test -n "$SHARD"; then
	for var in DISTCHECK TEST_INSTALL INCEPTION SYSTEM PRELOAD \
		   UNIT_TEST_ONLY QUICK_CHECK; do
		test -z "${!var}" || checks_die "SHARD is not supported with $var"
	done
	src/test/shard-tests.sh "$SHARD" </dev/null \
		|| checks_die "invalid SHARD=$SHARD"
	CHECKCMDS="${COVERAGE_ENV:+$COVERAGE_ENV && }sharded_check"
fi

if test -n "$PRELOAD" ; then
  CHECKCMDS="/usr/bin/env 'LD_PRELOAD=$PRELOAD' ${CHECKCMDS}"
fi

if test -n "$ASAN_TEST_ONLY"; then
  ASAN_TESTS=$(cd t && grep -l ci=asan *.t)
  CHECKCMDS="(make check TESTS= && \
              cd src && $CHECKCMDS && \
              cd ../t && make check TESTS=\"$ASAN_TESTS\")"
fi

if test -n "$QUICK_CHECK"; then
  CHECKCMDS="make -j ${JOBS} check TESTS= && \
	     src/cmd/flux start -s 2 flux submit --cc=1-5 --watch -vvv hostname"
fi

# CI has limited resources, even though number of processors might
#  might appear to be large. Limit session size for testing to 5 to avoid
#  spurious timeouts.
export FLUX_TEST_SIZE_MAX=5

# Invoke MPI tests
# CentOS 7: mpich only available via environment-module:
if test -f /usr/share/Modules/init/bash; then
    . /usr/share/Modules/init/bash && module load mpi
fi

# Do not test MPI on fedora40 -- tests are flaky
test -f /etc/os-release && . /etc/os-release
if ! { [ "$ID" = "fedora" ] && [ "$VERSION_ID" = "40" ]; }; then
  export FLUX_TEST_MPI=t
fi

# Generate logfiles from sharness tests for extra information:
export FLUX_TESTS_LOGFILE=t
export DISTCHECK_CONFIGURE_FLAGS="${ARGS}"

# distcheck makes the source tree read-only, so Python cannot cache
# bytecode for the in-tree bindings and every flux(1) Python command
# recompiles them.  Cache bytecode outside the tree instead.
if test "$DISTCHECK" = "t"; then
    export PYTHONPYCACHEPREFIX=/tmp/flux-pycache
fi

# Force enable valgrind test
export FLUX_ENABLE_VALGRIND_TEST=t

if test "$CPPCHECK" = "t"; then
    sh -x src/test/cppcheck.sh
fi

echo "Starting MUNGE"
sudo /sbin/runuser -u munge /usr/sbin/munged

checks_group_end # Setup

checks_group "autogen.sh" ./autogen.sh || checks_die "autogen failed"

WORKDIR=$(pwd)
if test -n "$BUILD_DIR" ; then
  mkdir -p "$BUILD_DIR"
  cd "$BUILD_DIR"
fi

checks_group "configure ${ARGS}"  ${WORKDIR}/configure ${ARGS} \
	|| checks_die "configure failed" cat config.log
checks_group "make clean..." make clean
write_expected_tests \
	|| checks_die "failed to determine list of tests to run"

if test "$POISON" = "t" -a "$PROJECT" = "flux-core"; then
  checks_group "Installing poison libflux and commands..." \
    sudo bash src/test/docker/poison-libflux.sh /tmp/poison-cmds
  export FLUX_EXEC_PATH=/tmp/poison-cmds
fi

if test "$DISTCHECK" != "t"; then
  checks_group "${MAKECMDS}" "${MAKECMDS}" \
	|| checks_die "${MAKECMDS} failed"
fi
checks_group "${CHECKCMDS}" "${CHECKCMDS}" && \
	checks_group "${POSTCHECKCMDS}" "${POSTCHECKCMDS}"
RC=$?

if test "$RECHECK" = "t" -a $RC -ne 0; then
  #
  # `make recheck` is not recursive, only perform it if at least some tests
  #   under ./t were run (and presumably failed)
  #
  if t_tests_ran; then
    printf "::warning::make check failed, trying recheck in ./t\n"
		(cd t ; checks_group "make recheck" ${MAKE} -j ${JOBS} recheck) && \
			checks_group "${POSTCHECKCMDS}" "${POSTCHECKCMDS}"
    RC=$?
   else
      printf "::warning::recheck requested but no tests in ./t were run\n"
   fi
fi

exit $RC
