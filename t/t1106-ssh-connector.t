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
test_expect_success 'remote PATH does not include rundir/bin by default' '
	test_must_fail grep "$(dirname $TEST_SOCKDIR)/bin" basic.env
'
test_expect_success 'remote PATH has local flux bindir first' '
	fbindir=$(dirname $(which flux)) &&
	grep -q "^PATH=$fbindir:" basic.env
'
test_expect_success 'ssh:// with FLUX_USE_SSH_RUNDIR_PATH puts rundir/bin first' '
	FLUX_URI=ssh://localhost${TEST_SOCKDIR} FLUX_SSH=$TEST_SSH \
	  FLUX_USE_SSH_RUNDIR_PATH=1 \
	  flux getattr size 2>rundir.err &&
	extract_env_command <rundir.err >rundir.env &&
	grep -q "^PATH=$(dirname $TEST_SOCKDIR)/bin:" rundir.env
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

test_expect_success 'ssh:// with empty FLUX_SSH_RCMD sets remote PATH' '
	env FLUX_URI=ssh://localhost$TEST_SOCKDIR \
	    FLUX_SSH=$TEST_SSH \
	    FLUX_SSH_RCMD= \
	    flux getattr size 2>empty_rcmd.err &&
	extract_env_command <empty_rcmd.err >empty_rcmd.env &&
	grep "^PATH=" empty_rcmd.env &&
	grep cmd= empty_rcmd.err | grep "flux relay $TEST_SOCKDIR"
'
test_expect_success 'ssh:// with missing path component fails in flux_open()' '
	test_must_fail env \
	    FLUX_URI=ssh://localhost \
	    FLUX_SSH=$TEST_SSH \
	    flux getattr size 2>nopath.out &&
	grep -q "flux_open:" nopath.out
'
test_expect_success 'ssh URI without :// fails in flux_open()' '
	test_must_fail flux python -c "import flux; flux.Flux(\"ssh\")" \
	    2>noslash.out &&
	test_debug "cat noslash.out" &&
	grep "ssh:// URI is missing a path" noslash.out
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
test_expect_success 'ssh-marker.sh is run for a URI with F58 job ID in path' '
	rm -f ssh-was-run &&
	test_must_fail env FLUX_URI=ssh://localhost/foo/jobtmp-0-ƒ8vbAMu/bar \
	    FLUX_SSH=$(pwd)/ssh-marker.sh \
	    flux getattr size &&
	test -f ssh-was-run
'
test_expect_success 'ssh:// with non-ASCII hostname or username is rejected' '
	test_ssh_uri_rejected "ssh://lƒcalhost/foo/bar" &&
	test_ssh_uri_rejected "ssh://ƒ@localhost/foo/bar"
'
test_expect_success 'ssh:// with other non-ASCII path is rejected' '
	test_ssh_uri_rejected "ssh://localhost/foo/é/bar" &&
	test_ssh_uri_rejected "ssh://localhost/foo/$(printf "\\343\\200\\200")bar" &&
	test_ssh_uri_rejected "ssh://localhost/foo/$(printf "\\306")bar"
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
test_expect_success 'ssh:// with out of range port is rejected' '
	test_ssh_uri_rejected "ssh://localhost:-22/foo/bar" &&
	test_ssh_uri_rejected "ssh://localhost:65536/foo/bar" &&
	test_ssh_uri_rejected "ssh://fred@localhost:-1/foo/bar"
'
test_expect_success 'ssh:// with port 65535 is accepted' '
	FLUX_URI=ssh://localhost:65535${TEST_SOCKDIR} FLUX_SSH=$TEST_SSH \
	  flux getattr size 2>maxport.err &&
	grep port=65535 maxport.err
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
	test_ssh_uri_rejected "ssh://localhost/ƒoo;touch pwned" &&
	test ! -e pwned
'
# Simulate a remote system where flux(1) is only available in rundir/bin.
# The fake ssh replaces each directory in the remote PATH other than
# rundir/bin with an empty directory, so flux(1) is not found even when
# it is installed in a system directory such as /usr/bin (and /bin is a
# symlink to /usr/bin). A fake flux in a user-controlled rundir/bin must
# not be run unless FLUX_USE_SSH_RUNDIR_PATH is set.
test_expect_success 'create fake ssh that hides flux in remote PATH' '
	mkdir -p emptybin &&
	cat <<-EOF >ssh-nopath.sh &&
	#!/bin/sh
	# Usage: ssh-nopath.sh HOST env PATH=DIR:... [VAR=VAL...] CMD...
	# Run CMD with PATH set to fakerundir/bin (if it was first in PATH)
	# followed by an empty directory, so flux(1) is otherwise not found.
	shift
	newpath=$(pwd)/emptybin
	case "\$2" in
	    PATH=*/fakerundir/bin:*)
	        newpath=$(pwd)/fakerundir/bin:\$newpath
	        ;;
	esac
	cmd=\$1
	shift 2
	exec sh -c "\$cmd PATH=\$newpath \$*"
	EOF
	chmod +x ssh-nopath.sh &&
	mkdir -p fakerundir/bin &&
	cat <<-EOF >fakerundir/bin/flux &&
	#!/bin/sh
	: >$(pwd)/fake-flux-was-run
	exit 1
	EOF
	chmod +x fakerundir/bin/flux
'
test_expect_success 'flux in URI rundir/bin is not run by default' '
	rm -f fake-flux-was-run &&
	test_must_fail env FLUX_URI=ssh://localhost$(pwd)/fakerundir/local-0 \
	    FLUX_SSH=$(pwd)/ssh-nopath.sh \
	    flux getattr size 2>notfound.err &&
	test_debug "cat notfound.err" &&
	test ! -e fake-flux-was-run
'
test_expect_success 'flux_open_ex() gives a hint when flux not found' '
	cat <<-EOF >notfound.py &&
	import flux
	try:
	    flux.Flux()
	except OSError as err:
	    print(err.strerror)
	EOF
	FLUX_URI=ssh://localhost$(pwd)/fakerundir/local-0 \
	    FLUX_SSH=$(pwd)/ssh-nopath.sh \
	    flux python notfound.py >notfound.out 2>/dev/null &&
	test_debug "cat notfound.out" &&
	grep "flux.*not found\\|No such file" notfound.out &&
	grep "see FLUX_SSH_RCMD in flux-environment(7)" notfound.out
'
test_expect_success 'flux_open_ex() shows multi-line remote error on exit 127' '
	cat <<-EOF >ssh-127.sh &&
	#!/bin/sh
	echo "Warning: Permanently added localhost to known hosts." >&2
	echo "flux: error while loading shared libraries: libfoo.so" >&2
	exit 127
	EOF
	chmod +x ssh-127.sh &&
	FLUX_URI=ssh://localhost/foo/bar FLUX_SSH=$(pwd)/ssh-127.sh \
	    flux python notfound.py >ssh127.out 2>/dev/null &&
	test_debug "cat ssh127.out" &&
	grep "Permanently added" ssh127.out &&
	grep "error while loading shared libraries" ssh127.out &&
	grep "FLUX_SSH_RCMD" ssh127.out
'
test_expect_success 'FLUX_USE_SSH_RUNDIR_PATH must be set to 1' '
	for val in "" 0 yes true 11; do
		rm -f fake-flux-was-run &&
		test_must_fail env \
		    FLUX_URI=ssh://localhost$(pwd)/fakerundir/local-0 \
		    FLUX_SSH=$(pwd)/ssh-nopath.sh \
		    FLUX_USE_SSH_RUNDIR_PATH="$val" \
		    flux getattr size 2>/dev/null &&
		test ! -e fake-flux-was-run || return 1
	done
'
test_expect_success 'flux in URI rundir/bin is run with FLUX_USE_SSH_RUNDIR_PATH' '
	rm -f fake-flux-was-run &&
	test_must_fail env FLUX_URI=ssh://localhost$(pwd)/fakerundir/local-0 \
	    FLUX_SSH=$(pwd)/ssh-nopath.sh \
	    FLUX_USE_SSH_RUNDIR_PATH=1 \
	    flux getattr size &&
	test -f fake-flux-was-run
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
