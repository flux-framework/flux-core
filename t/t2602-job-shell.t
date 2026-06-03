#!/bin/sh
#
# ci=asan

test_description='Test flux-shell'

. `dirname $0`/sharness.sh

test_under_flux 4 job -Slog-stderr-level=1

PMI_INFO=${FLUX_BUILD_DIR}/src/common/libpmi/test_pmi_info
KVSTEST=${FLUX_BUILD_DIR}/src/common/libpmi/test_kvstest
LPTEST="flux lptest"
waitfile=${SHARNESS_TEST_SRCDIR}/scripts/waitfile.lua

test_expect_success 'job-shell: errors on unknown argument' '
	id=$(flux submit hostname) &&
	test_expect_code 1 ${FLUX_BUILD_DIR}/src/shell/flux-shell --foo ${id}
'

# N.B. The FLUX_URI check runs before the jobid is used, so this test
# does not need a real job.
test_expect_success 'job-shell: requires a local:// FLUX_URI' '
	for uri in ssh://nohost.invalid/x loop:// interthread://x fd://3; do
		test_expect_code 1 env FLUX_URI=$uri \
			${FLUX_BUILD_DIR}/src/shell/flux-shell 1234 \
			2>shell-uri.err &&
		test_debug "cat shell-uri.err" &&
		grep "only local:// URIs are allowed" shell-uri.err || return 1
	done
'

test_expect_success 'job-shell: reads J not jobspec' '
	id=$(flux submit --wait-event=priority \
		-n1 --urgency=hold true) &&
	flux job info ${id} jobspec \
		| jq ".tasks[0].command[0] = \"false\"" >jobspec.new &&
	flux kvs put \
		$(flux job id --to=kvs ${id}).jobspec="$(cat jobspec.new)" &&
	flux job urgency ${id} default &&
	flux job attach -vEX ${id}
'
# Note: J.new sent on stdin to `flux kvs put` below to avoid overflowing
# maximum argument length.
test_expect_success 'job-shell: fails on modified J' '
	id=$(flux submit --wait-event=priority \
		-n1 --urgency=hold true) &&
	flux job info ${id} J | sed s/./%/85 > J.new &&
	cat J.new | flux kvs put --raw $(flux job id --to=kvs ${id}).J=- &&
	flux job urgency ${id} default &&
	test_must_fail flux job attach -vEX ${id}
'

test_expect_success 'job-shell: execute across all ranks' '
	id=$(flux submit -n4 -N4 bash -c \
		"flux kvs put test1.\$FLUX_TASK_RANK=\$FLUX_TASK_LOCAL_ID") &&
	flux job attach --show-events $id &&
	kvsdir=$(flux job id --to=kvs $id) &&
	sort >test1.exp <<-EOT &&
	${kvsdir}.guest.test1.0 = 0
	${kvsdir}.guest.test1.1 = 0
	${kvsdir}.guest.test1.2 = 0
	${kvsdir}.guest.test1.3 = 0
	EOT
	flux kvs dir ${kvsdir}.guest.test1 | sort >test1.out &&
	test_cmp test1.exp test1.out
'
test_expect_success 'job-shell: execute 2 tasks per rank' '
	id=$(flux submit -N4 -n8 bash -c \
		"flux kvs put test2.\$FLUX_TASK_RANK=\$FLUX_TASK_LOCAL_ID") &&
	flux job attach --show-events $id &&
	kvsdir=$(flux job id --to=kvs $id) &&
	sort >test2.exp <<-EOT &&
	${kvsdir}.guest.test2.0 = 0
	${kvsdir}.guest.test2.1 = 1
	${kvsdir}.guest.test2.2 = 0
	${kvsdir}.guest.test2.3 = 1
	${kvsdir}.guest.test2.4 = 0
	${kvsdir}.guest.test2.5 = 1
	${kvsdir}.guest.test2.6 = 0
	${kvsdir}.guest.test2.7 = 1
	EOT
	flux kvs dir ${kvsdir}.guest.test2 | sort >test2.out &&
	test_cmp test2.exp test2.out
'
test_expect_success 'job-shell: true exit code propagated' '
	id=$(flux submit true) &&
	flux job wait-event $id finish >true.finish.out &&
	grep status=0 true.finish.out
'
test_expect_success 'job-shell: false exit code propagated' '
	id=$(flux submit false) &&
	flux job wait-event $id finish >false.finish.out &&
	grep status=256 false.finish.out
'
test_expect_success 'job-shell: PMI works' '
	id=$(flux submit -n4 -N4 ${PMI_INFO}) &&
	flux job attach $id >pmi_info.out 2>pmi_info.err &&
	grep size=4 pmi_info.out
'
test_expect_success 'pmi-shell: PMI cliques are correct for 1 ppn' '
	flux run -N4 -n4 \
		${PMI_INFO} -c >pmi_clique1.raw &&
	sort -snk1 <pmi_clique1.raw >pmi_clique1.out &&
	sort >pmi_clique1.exp <<-EOT &&
	0: clique=0
	1: clique=1
	2: clique=2
	3: clique=3
	EOT
	test_cmp pmi_clique1.exp pmi_clique1.out
'
test_expect_success 'pmi-shell: PMI cliques are correct for 2 ppn' '
	flux run \
		-N2 -n4 ${PMI_INFO} -c >pmi_clique2.raw &&
	sort -snk1 <pmi_clique2.raw >pmi_clique2.out &&
	sort >pmi_clique2.exp <<-EOT &&
	0: clique=0,1
	1: clique=0,1
	2: clique=2,3
	3: clique=2,3
	EOT
	test_cmp pmi_clique2.exp pmi_clique2.out
'
test_expect_success 'pmi-shell: PMI cliques are correct for irregular ppn' '
	flux run -N4 -n5 \
		${PMI_INFO} -c >pmi_cliquex.raw &&
	sort -snk1 <pmi_cliquex.raw >pmi_cliquex.out &&
	sort >pmi_cliquex.exp <<-EOT &&
	0: clique=0,1
	1: clique=0,1
	2: clique=2
	3: clique=3
	4: clique=4
	EOT
	test_cmp pmi_cliquex.exp pmi_cliquex.out
'
test_expect_success 'job-shell: PMI KVS works' '
	id=$(flux submit -n4 -N4 ${KVSTEST}) &&
	flux job attach $id >kvstest.out &&
	grep "t phase" kvstest.out
'
test_expect_success 'job-exec: decrease kill timeout for tests' '
	flux module reload job-exec kill-timeout=0.1
'
#  Use `!` here instead of test_must_fail because flux-job attach
#   may exit with 143, killed by signal
#
test_expect_success 'job-shell: PMI_Abort works' '
	! flux run -N4 -n4 ${PMI_INFO} --abort=1 >abort.log 2>&1 &&
	test_debug "cat abort.log" &&
	grep "job.exception.*PMI_Abort: Test abort error." abort.log
'
test_expect_success 'job-shell: create expected I/O output' '
	${LPTEST} | sed -e "s/^/0: /" >lptest.exp &&
	(for i in $(seq 0 3); do \
		${LPTEST} | sed -e "s/^/$i: /"; \
	done) >lptest4.exp
'
test_expect_success 'job-shell: verify output of 1-task lptest job' '
	id=$(flux submit ${LPTEST}) &&
	flux job wait-event $id finish &&
	flux job attach -l $id >lptest.out &&
	test_cmp lptest.exp lptest.out
'
#
# Delete extraneous warning messages from stderr before checking lptest
# output for integrity.  One of these two strings should be present in
# 80 column output, regardless of where the line is wrapped.
#
delete_nonlptest() {
	sed -i -e '/?@ABCD\|_`abcde/!d' $1
}

test_expect_success 'job-shell: verify output of 1-task lptest job on stderr' '
	flux run --dry-run bash -c "${LPTEST} >&2" \
		| jq ".attributes.system.shell.options.output.stderr.buffer.type = \"line\"" \
		> 1task_lptest.json &&
	id=$(cat 1task_lptest.json | flux job submit) &&
	flux job attach -l $id 2>lptest.err &&
	delete_nonlptest lptest.err &&
	test_cmp lptest.exp lptest.err
'
test_expect_success 'job-shell: verify output of 4-task lptest job' '
	id=$(flux submit -n4 -N4 ${LPTEST}) &&
	flux job attach -l $id >lptest4_raw.out &&
	sort -snk1 <lptest4_raw.out >lptest4.out &&
	test_cmp lptest4.exp lptest4.out
'
test_expect_success 'job-shell: verify output of 4-task lptest job on stderr' '
	flux run --dry-run -n4 -N4 bash -c "${LPTEST} 1>&2" \
		| jq ".attributes.system.shell.options.output.stderr.buffer.type = \"line\"" \
		> 4task_lptest.json &&
	id=$(cat 4task_lptest.json | flux job submit) &&
	flux job attach -l $id 2>lptest4_raw.err &&
	sort -snk1 <lptest4_raw.err >lptest4.err &&
	delete_nonlptest lptest4.err &&
	test_cmp lptest4.exp lptest4.err
'
test_expect_success LONGTEST 'job-shell: verify 10K line lptest output works' '
	${LPTEST} 79 10000 | sed -e "s/^/0: /" >lptestXXL.exp &&
	id=$(flux submit ${LPTEST} 79 10000) &&
	flux job attach -l $id >lptestXXL.out &&
	test_cmp lptestXXL.exp lptestXXL.out
'
# N.B. sleepinf.sh and wait-event on job data to workaround
# rare job startup race.  See #5210
test_expect_success 'create helper job submission script' '
	cat >sleepinf.sh <<-EOT &&
	#!/bin/sh
	echo "job started"
	sleep inf
	EOT
	chmod +x sleepinf.sh
'
test_expect_success 'job-shell: test shell kill event handling' '
	id=$(flux submit -n4 -N4 ./sleepinf.sh) &&
	flux job wait-event -p exec $id shell.init &&
	flux job wait-event -p output $id data &&
	flux job kill $id &&
	flux job wait-event $id finish >kill1.finish.out &&
	grep status=$((15+128<<8)) kill1.finish.out
'
test_expect_success 'job-shell: test shell kill event handling: SIGKILL' '
	id=$(flux submit -n4 -N4 ./sleepinf.sh) &&
	flux job wait-event -p exec $id shell.init &&
	flux job wait-event -p output $id data &&
	flux job kill -s SIGKILL $id &&
	flux job wait-event $id finish >kill2.finish.out &&
	grep status=$((9+128<<8)) kill2.finish.out
'
test_expect_success 'job-shell: test shell kill event handling: numeric signal' '
	id=$(flux submit -n4 -N4 ./sleepinf.sh) &&
	flux job wait-event -p exec $id shell.init &&
	flux job wait-event -p output $id data &&
	flux job kill -s 2 $id &&
	flux job wait-event $id finish >kill3.finish.out &&
	grep status=$((2+128<<8)) kill3.finish.out
'
test_expect_success 'job-shell: mangled shell kill event logged' '
	id=$(flux submit -n4 -N4 ./sleepinf.sh | flux job id) &&
	flux job wait-event -p exec $id shell.init &&
	flux job wait-event -p output $id data &&
	flux event pub shell-${id}.kill "{}" &&
	flux job kill ${id} &&
	flux job wait-event -vt 1 $id finish >kill4.finish.out &&
	test_debug "cat kill4.finish.out" &&
	test_expect_code 143 flux job attach ${id} >kill4.log 2>&1 &&
	grep "ignoring malformed event" kill4.log
'
test_expect_success 'job-shell: shell kill event: kill(2) failure logged' '
	id=$(flux submit -n4 -N4 ./sleepinf.sh | flux job id) &&
	flux job wait-event -p exec $id shell.init &&
	flux job wait-event -p output $id data &&
	flux event pub shell-${id}.kill "{\"signum\":199}" &&
	flux job kill ${id} &&
	flux job wait-event $id finish >kill5.finish.out &&
	test_debug "cat kill5.finish.out" &&
	test_expect_code 143 flux job attach ${id} >kill5.log 2>&1 &&
	grep "signal 199: Invalid argument" kill5.log &&
	grep status=$((15+128<<8)) kill5.finish.out
'
test_expect_success NO_CHAIN_LINT 'job-shell: cover stdout unbuffered output' '
	cat <<-EOF >stdout-unbuffered.sh &&
	#!/bin/sh
	printf abcd
	sleep 60
	EOF
	chmod +x stdout-unbuffered.sh &&
	id=$(flux submit --unbuffered ./stdout-unbuffered.sh)
	flux job attach $id > stdout-unbuffered.out &
	$waitfile --count=1 --timeout=10 --pattern=abcd stdout-unbuffered.out &&
	flux cancel $id
'
test_expect_success NO_CHAIN_LINT 'job-shell: cover stderr unbuffered output' '
	cat <<-EOF >stderr-unbuffered.sh &&
	#!/bin/sh
	printf efgh >&2
	sleep 60
	EOF
	chmod +x stderr-unbuffered.sh &&
	id=$(flux submit --unbuffered ./stderr-unbuffered.sh)
	flux job attach $id 1> stdout.out 2> stderr-unbuffered.out &
	$waitfile --count=1 --timeout=10 --pattern=efgh stderr-unbuffered.out &&
	flux cancel $id
'
test_expect_success NO_CHAIN_LINT 'job-shell: cover stdout line output' '
	cat <<-EOF >stdout-line.sh &&
	#!/bin/sh
	printf "ijkl\n"
	sleep 60
	EOF
	chmod +x stdout-line.sh &&
	id=$(flux submit \
		--setopt "output.stdout.buffer.type=\"line\"" \
		./stdout-line.sh)
	flux job attach $id > stdout-line.out &
	$waitfile --count=1 --timeout=10 --pattern=ijkl stdout-line.out &&
	flux cancel $id
'
test_expect_success NO_CHAIN_LINT 'job-shell: cover stderr line output' '
	cat <<-EOF >stderr-line.sh &&
	#!/bin/sh
	printf "mnop\n" >&2
	sleep 60
	EOF
	chmod +x stderr-line.sh &&
	id=$(flux submit \
		--setopt "output.stderr.buffer.type=\"line\"" \
		./stderr-line.sh)
	flux job attach $id 1> stdout.out 2> stderr-line.out &
	$waitfile --count=1 --timeout=10 --pattern=mnop stderr-line.out &&
	flux cancel $id
'
test_expect_success 'job-shell: cover invalid buffer type' '
	id=$(flux submit \
		--setopt "output.stderr.buffer.type=\"foobar\"" \
		hostname) &&
	flux job wait-event $id clean &&
	flux job attach $id 2> stderr-invalid-buffering.out &&
	grep "invalid buffer type" stderr-invalid-buffering.out
'
#  The job shell does not use a TMPDIR that other users can modify.
test_dir_is_private && test_set_prereq PRIVATE_TRASHDIR
test_expect_success PRIVATE_TRASHDIR \
	'job-shell: creates missing TMPDIR by default' '
	TMPDIR=$(pwd)/mytmpdir flux run true &&
	test -d mytmpdir
'
test_expect_success 'job-shell: uses /tmp if TMPDIR cannot be created' '
	TMPDIR=/baddir flux run printenv TMPDIR >badtmp.out 2>badtmp.err &&
	test_debug "cat badtmp.out badtmp.err" &&
	grep /tmp badtmp.out
'
test_expect_success 'job-shell: unset TMPDIR stays unset' '
	flux run --env=-TMPDIR sh -c "test -z \$TMPDIR"
'
test_expect_success 'job-shell: FLUX_JOB_TMPDIR is set and is a directory' '
	flux run sh -c "test -d \$FLUX_JOB_TMPDIR"
'

test_expect_success 'job-shell: FLUX_JOB_TMPDIR is cleaned up after job' '
	jobtmp=$(flux run printenv FLUX_JOB_TMPDIR) &&
	test_must_fail test -d $jobtmp
'

test_expect_success 'job-shell: make rundir temporarily unwritable' '
	chmod 500 $(flux getattr rundir)
'

test_expect_success PRIVATE_TRASHDIR \
	'job-shell: FLUX_JOB_TMPDIR is created in TMPDIR' '
	TMPDIR=$(pwd)/mytmpdir \
		flux run printenv FLUX_JOB_TMPDIR >tmpdir.out &&
	grep $(pwd)/mytmpdir tmpdir.out
'

test_expect_success PRIVATE_TRASHDIR \
	'job-shell: job fails if FLUX_JOB_TMPDIR cannot be created' '
	chmod u-w mytmpdir &&
	! TMPDIR=$(pwd)/mytmpdir \
		flux run true 2>badjobtmp.err &&
	grep exception badjobtmp.err
'

test_expect_success 'job-shell: restore rundir writability' '
	chmod 700 $(flux getattr rundir)
'
test_expect_success 'job-shell: corrects HOSTNAME environment variable' '
	HOSTNAME=incorrect \
		flux run -n1 printenv HOSTNAME >hostname.out &&
	test_debug "cat hostname.out" &&
	test "$(hostname)" = "$(cat hostname.out)"
'
test_expect_success 'job-shell: leaves HOSTNAME unset if not set' '
	( unset HOSTNAME &&
	  test_expect_code 1 flux run -n1 printenv HOSTNAME >hostname.out2
	) &&
	test_must_be_empty hostname.out2
'
#  Note: in below tests, os.exit(True) returns with nonzero exit code,
#   so the sense of the tests is reversed so the tasks exit with zero exit
#   code for success.
#
test_expect_success 'job-shell: runs tasks in process group by default' '
	flux run -n2 \
	    flux python -c "import os,sys; sys.exit(os.getpid() != os.getpgrp())"
'

test_expect_success 'job-shell: -o nosetpgrp works' '
	flux run -n2 -o nosetpgrp \
	    flux python -c "import os,sys; sys.exit(os.getpid() == os.getpgrp())"
'

# Check that job shell inherits FLUX_F58_FORCE_ASCII.
# If not, then output filename will not match jobid returned by submit,
#  since one will be in UTF-8 and the other in ascii.
test_expect_success 'job-shell: shell inherits FLUX_F58_FORCE_ASCII from job' '
	FLUX_F58_FORCE_ASCII=t \
		id=$(flux submit --wait --output={{id}}.out hostname) &&
	test -f ${id}.out
'
test_expect_success 'job-shell: rexec-shutdown-timeout catches bad values' '
	test_must_fail flux run -o rexec-shutdown-timeout=1 true &&
	test_must_fail flux run -o rexec-shutdown-timeout=1.1f true
'
flux version | grep -q libflux-security && test_set_prereq FLUX_SECURITY
test_have_guest_signing && test_set_prereq GUEST_SIGNING
test_expect_success GUEST_SIGNING 'job-shell: signed-run runs a job' '
	signed-run -n1 echo hello >signed-run.out &&
	test "$(cat signed-run.out)" = "hello"
'
test_expect_success GUEST_SIGNING,FLUX_SECURITY \
	'job-shell: signed-run does not sign J with mech=none' '
	signed-run -n1 true &&
	flux job info $(flux job last) J | cut -d. -f1 | base64 -d \
	    >signed-run.header &&
	test_debug "cat -v signed-run.header" &&
	grep -a mechanism signed-run.header &&
	test_must_fail grep -a "mechanism.none" signed-run.header
'
#  The shell takes the owner of the enclosing instance from
#  FLUX_IMP_EXEC_USERID when the IMP sets it, since an instance running
#  as another user cannot be trusted to report it.  Set the variable in
#  the environment of a test instance to stand in for the IMP.
#
#  When this differs from the shell userid, the job is a guest job, so
#  run it with signed-run so J is signed like a real guest job.
flux python -c "from flux.security import SecurityContext as S; \
    c = S(); c.sign_unwrap(c.sign_wrap(b'x', mech_type='none'))" 2>&1 \
    | grep -q "mechanism=none not allowed" && test_set_prereq NONE_DISALLOWED
test_expect_success 'job-shell: create instance_owner userrc' '
	cat <<-EOF >owner.lua
	plugin.register {
	  name = "ownertest",
	  handlers = {
	    {
	      topic = "shell.init",
	      fn = function ()
	        shell.log ("instance_owner=" .. shell.info.instance_owner)
	      end
	    }
	  }
	}
	EOF
'
test_expect_success 'job-shell: instance_owner is security.owner by default' '
	flux start flux run -o userrc=owner.lua true >owner.out 2>&1 &&
	test_debug "cat owner.out" &&
	grep "instance_owner=$(id -u)" owner.out
'
test_expect_success GUEST_SIGNING \
	'job-shell: FLUX_IMP_EXEC_USERID overrides security.owner' '
	FLUX_IMP_EXEC_USERID=4242 \
	    flux start signed-run -o userrc=owner.lua true \
	    >owner-imp.out 2>&1 &&
	test_debug "cat owner-imp.out" &&
	grep "instance_owner=4242" owner-imp.out
'
test_expect_success 'job-shell: malformed FLUX_IMP_EXEC_USERID is fatal' '
	test_must_fail env FLUX_IMP_EXEC_USERID=bogus \
	    flux start flux run -o userrc=owner.lua true >owner-bad.out 2>&1 &&
	test_debug "cat owner-bad.out" &&
	grep "error parsing FLUX_IMP_EXEC_USERID=bogus" owner-bad.out &&
	test_must_fail grep "instance_owner=" owner-bad.out
'
test_expect_success 'job-shell: empty FLUX_IMP_EXEC_USERID is fatal' '
	test_must_fail env FLUX_IMP_EXEC_USERID= \
	    flux start flux run -o userrc=owner.lua true >owner-empty.out 2>&1 &&
	test_debug "cat owner-empty.out" &&
	grep "error parsing FLUX_IMP_EXEC_USERID=" owner-empty.out &&
	test_must_fail grep "instance_owner=" owner-empty.out
'
test_expect_success FLUX_SECURITY,NONE_DISALLOWED \
	'job-shell: guest J signed with disallowed mechanism is rejected' '
	test_must_fail env FLUX_IMP_EXEC_USERID=$(($(id -u)+1)) \
	    flux start flux run true >mech-guest.out 2>&1 &&
	test_debug "cat mech-guest.out" &&
	grep "failed to unwrap J:.*mechanism=none not allowed" mech-guest.out
'
test_expect_success 'job-shell: request to a shell leaving its reactor is answered' '
	cat <<-EOF >svc-race.lua &&
	plugin.searchpath = "${SHARNESS_TEST_DIRECTORY}/shell/plugins/.libs"
	plugin.load { file = "svc-race.so" }
	EOF
	flux run -N2 -n2 -t 1m -o userrc=svc-race.lua true 2>svc-race.err &&
	test_debug "cat svc-race.err" &&
	grep "test-ping answered" svc-race.err
'
test_done
