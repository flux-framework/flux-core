#!/bin/sh
#

test_description='Test ssh:// connector and flux-relay'

. `dirname $0`/sharness.sh
SIZE=4
test_under_flux ${SIZE} minimal

export TEST_SOCKDIR=$(echo $FLUX_URI | sed -e "s!local://!!") &&

export TEST_SSH=${SHARNESS_TEST_SRCDIR}/scripts/tssh
RPC=${FLUX_BUILD_DIR}/t/request/rpc

extract_env_command() {
	grep cmd= \
	    | sed s/cmd=\"env\ // \
	    | sed s/\ flux\ relay.*// \
	    | xargs -n1
}

test_expect_success 'rundir/bin directory exists' '
	test -d $(dirname $TEST_SOCKDIR)/bin
'
test_expect_success 'rundir/bin/flux symlink exists' '
	test -h $(dirname $TEST_SOCKDIR)/bin/flux
'
test_expect_success 'rundir/bin/flux points to an executable' '
	test -x $(dirname $TEST_SOCKDIR)/bin/flux
'
test_expect_success 'load heartbeat module with fast rate' '
        flux module load heartbeat period=0.1s
'
test_expect_success 'ssh:// with local sockdir works' '
	FLUX_URI=ssh://localhost${TEST_SOCKDIR} FLUX_SSH=$TEST_SSH \
	  flux getattr size 2>basic.err &&
	  grep hostname=localhost basic.err &&
	  grep cmd= basic.err | grep "flux relay $TEST_SOCKDIR"
'
test_expect_success 'remote PATH is set' '
	extract_env_command <basic.err >basic.env &&
	grep -q "^PATH=" basic.env
'
test_expect_success 'remote PATH has rundir/bin first' '
	grep -q "^PATH=$(dirname $TEST_SOCKDIR)/bin:" basic.env
'
test_expect_success 'remote PATH includes local flux bindir' '
	fbindir=$(dirname $(which flux)) &&
	grep -q "^PATH=.*:$fbindir" basic.env
'
test_expect_success 'remote PATH includes system bindirs' '
	grep -q "^PATH=.*:/bin:/usr/bin" basic.env
'
# N.B. ensure LD_LIBRARY_PATH is set so env(1) is used when PATH is not set
# For in tree testing it is set by libtool wrappers
test_expect_success 'ssh:// with FLUX_SSH_RCMD does not set remote PATH' '
	env FLUX_URI=ssh://localhost$TEST_SOCKDIR \
	    FLUX_SSH=$TEST_SSH \
	    FLUX_SSH_RCMD=flux \
	    LD_LIBRARY_PATH=${LD_LIBRARY_PATH=-/foo/bar} \
	    flux getattr size 2>basic_rcmd.err &&
	extract_env_command <basic_rcmd.err >basic_rcmd.env &&
	test_must_fail grep "^PATH=" basic_rcmd.env
'
test -x /bin/tcsh && test_set_prereq HAVE_TCSH
test_expect_success HAVE_TCSH 'ssh:// with local sockdir and SHELL=tcsh works' '
	FLUX_URI=ssh://localhost${TEST_SOCKDIR} \
	FLUX_SSH=$TEST_SSH \
	SHELL=/bin/tcsh \
	  flux getattr size 2>basic_tcsh.err &&
	  grep hostname=localhost basic_tcsh.err &&
	  grep cmd= basic_tcsh.err | grep "flux relay $TEST_SOCKDIR"
'

test_expect_success 'ssh:// with local sockdir and port works' '
	FLUX_URI=ssh://localhost:42${TEST_SOCKDIR} FLUX_SSH=$TEST_SSH \
	  flux getattr size 2>basicp.err &&
	  grep hostname=localhost basicp.err &&
	  grep port=42 basicp.err &&
	  grep cmd= basicp.err | grep "flux relay $TEST_SOCKDIR"
'

test_expect_success 'ssh:// with local sockdir and user works' '
	FLUX_URI=ssh://fred@localhost${TEST_SOCKDIR} FLUX_SSH=$TEST_SSH \
	  flux getattr size 2>basicu.err &&
	  grep hostname=fred@localhost basicu.err &&
	  grep cmd= basicu.err | grep "flux relay $TEST_SOCKDIR"
'

test_expect_success 'ssh:// with local sockdir, user, and port works' '
	FLUX_URI=ssh://fred@localhost:42${TEST_SOCKDIR} FLUX_SSH=$TEST_SSH \
	  flux getattr size 2>basicpu.err &&
	  grep port=42 basicpu.err &&
	  grep hostname=fred@localhost basicpu.err &&
	  grep cmd= basicpu.err | grep "flux relay $TEST_SOCKDIR"

'

test_expect_success 'ssh:// can handle nontrivial message load' '
	FLUX_URI=ssh://localhost$TEST_SOCKDIR FLUX_SSH=$TEST_SSH \
	  flux ping --count=100 -i 0.001 broker >/dev/null
'

test_expect_success 'ssh:// can work with events' '
	FLUX_URI=ssh://localhost$TEST_SOCKDIR FLUX_SSH=$TEST_SSH \
	  flux event sub --count=1 heartbeat.pulse
'

test_expect_success 'ssh:// can register a service' "
	FLUX_URI=ssh://localhost$TEST_SOCKDIR FLUX_SSH=$TEST_SSH \
	  echo '{\"service\":\"fubar\"}' >service.add.in &&
	  $RPC service.add 0 <service.add.in
"

test_expect_success 'ssh:// can re-register a service after disconnect' "
	FLUX_URI=ssh://localhost$TEST_SOCKDIR FLUX_SSH=$TEST_SSH \
	  echo '{\"service\":\"fubar\"}' >service2.add.in &&
	  $RPC service.add 0 <service2.add.in
"

test_expect_success 'ssh:// cannot register a service with method (EINVAL)' "
	FLUX_URI=ssh://localhost$TEST_SOCKDIR FLUX_SSH=$TEST_SSH \
	  echo '{\"service\":\"fubar.baz\"}' >service3.add.in &&
	  $RPC service.add 22 <service3.add.in
"

test_expect_success 'ssh:// cannot shadow a broker service (EEXIST)' "
	FLUX_URI=ssh://localhost$TEST_SOCKDIR FLUX_SSH=$TEST_SSH \
	  echo '{\"service\":\"broker\"}' >service4.add.in &&
	  $RPC service.add 17 <service4.add.in
"

test_expect_success 'ssh:// with bad query option fails in flux_open()' '
	test_must_fail env \
	    FLUX_URI=ssh://localhost$TEST_SOCKDIR?badarg=bar \
	    FLUX_SSH=$TEST_SSH \
	    flux getattr size 2>badarg.out &&
	grep -q "flux_open:" badarg.out
'

test_expect_success 'ssh:// with bad FLUX_SSH value fails in flux_open()' '
	test_must_fail env \
	    FLUX_URI=ssh://localhost$TEST_SOCKDIR \
	    FLUX_SSH=/noexist \
	    flux getattr size 2>noexist.out &&
	grep -q "flux_open:" noexist.out
'

test_expect_success 'ssh:// with bad FLUX_SSH_RCMD value fails in flux_open()' '
	test_must_fail env \
	    FLUX_URI=ssh://localhost$TEST_SOCKDIR \
	    FLUX_SSH=$TEST_SSH \
	    FLUX_SSH_RCMD=/nocmd \
	    flux getattr size 2>nocmd.out &&
	grep -q "flux_open:" nocmd.out
'

test_expect_success 'ssh:// with missing path component fails in flux_open()' '
	test_must_fail env \
	    FLUX_URI=ssh://localhost \
	    FLUX_SSH=$TEST_SSH \
	    flux getattr size 2>nopath.out &&
	grep -q "flux_open:" nopath.out
'

test_expect_success 'create test ssh that records if it was executed' '
	cat <<-EOF >ssh-marker.sh &&
	#!/bin/sh
	touch $(pwd)/ssh-was-run
	exit 1
	EOF
	chmod +x ssh-marker.sh
'
# Usage: test_ssh_uri_rejected URI
# Ensure that URI is rejected by the ssh connector before ssh is run
test_ssh_uri_rejected() {
	rm -f ssh-was-run &&
	test_must_fail env FLUX_URI="$1" FLUX_SSH=$(pwd)/ssh-marker.sh \
	    flux getattr size 2>rejected.err &&
	test_debug "cat rejected.err" &&
	grep "flux_open:" rejected.err &&
	test ! -e ssh-was-run
}
test_expect_success 'ssh-marker.sh is run for a valid URI' '
	rm -f ssh-was-run &&
	test_must_fail env FLUX_URI=ssh://localhost/foo/bar \
	    FLUX_SSH=$(pwd)/ssh-marker.sh \
	    flux getattr size &&
	test -f ssh-was-run
'
test_expect_success 'ssh:// with hostname starting with - is rejected' '
	test_ssh_uri_rejected "ssh://-oProxyCommand=touch%20pwned/foo/bar" &&
	test_ssh_uri_rejected "ssh://-oProxyCommand=touch pwned/foo/bar" &&
	test ! -e pwned
'
test_expect_success 'ssh:// with username starting with - is rejected' '
	test_ssh_uri_rejected "ssh://-oProxyCommand=touch%20pwned@localhost/foo" &&
	test ! -e pwned
'
test_expect_success 'ssh:// with hostname with invalid characters is rejected' '
	test_ssh_uri_rejected "ssh://local;host/foo/bar" &&
	test_ssh_uri_rejected "ssh://local\$host/foo/bar" &&
	test_ssh_uri_rejected "ssh://local host/foo/bar"
'
test_expect_success 'ssh:// with username with invalid characters is rejected' '
	test_ssh_uri_rejected "ssh://fr\`ed@localhost/foo/bar" &&
	test_ssh_uri_rejected "ssh://fr ed@localhost/foo/bar"
'
test_expect_success 'ssh:// with password is rejected' '
	test_ssh_uri_rejected "ssh://fred:secret@localhost/foo/bar"
'
test_expect_success 'ssh:// with shell metacharacters in path is rejected' '
	test_ssh_uri_rejected "ssh://localhost/foo;touch pwned" &&
	test_ssh_uri_rejected "ssh://localhost/foo\$(touch pwned)" &&
	test_ssh_uri_rejected "ssh://localhost/foo\`touch pwned\`" &&
	test_ssh_uri_rejected "ssh://localhost/foo|touch" &&
	test_ssh_uri_rejected "ssh://localhost/foo&touch" &&
	test_ssh_uri_rejected "ssh://localhost/foo>bar" &&
	test_ssh_uri_rejected "ssh://localhost/foo bar" &&
	test_ssh_uri_rejected "ssh://localhost/foo'\''bar" &&
	test_ssh_uri_rejected "ssh://localhost/foo\"bar" &&
	test_ssh_uri_rejected "ssh://localhost/foo\\bar" &&
	test_ssh_uri_rejected "ssh://localhost/~/foo" &&
	test_ssh_uri_rejected "ssh://localhost/foo*" &&
	test_ssh_uri_rejected "ssh://localhost/$(printf "foo\nbar")" &&
	test ! -e pwned
'
test_expect_success 'create test ssh that emits errors on stderr' '
	cat <<-EOF >ssh.sh &&
	#!/bin/sh
	printf "error from ssh\n" >&2
	exit 1
	EOF
	chmod +x ssh.sh
'

test_expect_success 'ssh:// stderr is redirected with Python flux.Flux()' '
	cat <<-EOF >open_ex.py &&
	import os
	import flux
	try:
	    flux.Flux()
	except OSError as err:
	    print (f"Exception: errno={err.errno} msg={err.strerror}")
	EOF
	cat <<-EOF2 >open_ex.expected &&
	Exception: errno=104 msg=Unable to connect to Flux: error from ssh
	EOF2
	FLUX_URI=ssh://localhost/foo/bar FLUX_SSH=$(pwd)/ssh.sh \
	  flux python open_ex.py >open_ex.out 2>open_ex.err &&
	test_must_be_empty open_ex.err &&
	test_cmp open_ex.expected open_ex.out
'
test_expect_success 'create test flux command that emits data on stdout' '
	cat <<-EOF >flux-bad.sh &&
	#!/bin/sh
	echo foo
	exec flux "$@"
	EOF
	chmod +x flux-bad.sh
'
test_expect_success 'flux_open_ex(ssh://...) fails without hang' '
	( export FLUX_URI=ssh://localhost$TEST_SOCKDIR &&
	  export FLUX_SSH_RCMD=$(pwd)/flux-bad.sh &&
	  export FLUX_SSH=$TEST_SSH &&
	  run_timeout 60 flux python open_ex.py >connbad.out 2>&1 ) &&
	test_debug "cat connbad.out" &&
	grep "Hint: Check that shell init files do not write to stdout" connbad.out
'
test_expect_success 'remove heartbeat module' '
        flux module remove heartbeat
'

test_done
