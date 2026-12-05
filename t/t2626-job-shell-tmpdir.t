#!/bin/sh
#
test_description='Test that flux-shell creates a safe job tmpdir

Guest jobs create the job tmpdir in ${TMPDIR:-/tmp}, which other users may
modify. Ensure the shell creates a new private directory with a unique
name, and that it ignores a TMPDIR that other users can modify.
'

. `dirname $0`/sharness.sh

test_under_flux 2 job

if test "$(id -u)" != 0; then
	test_set_prereq NO_ROOT
fi
#  In an unprivileged user namespace, root-owned files such as / appear
#  to be owned by the overflow uid.
if unshare --user --map-current-user \
	sh -c "test \$(stat -c %u /) = \$(cat /proc/sys/kernel/overflowuid)" \
	2>/dev/null; then
	test_set_prereq USERNS
fi

#  The job shell does not use a TMPDIR that other users can modify.
test_dir_is_private && test_set_prereq PRIVATE_TRASHDIR
test_have_private_group && test_set_prereq PRIVATE_GROUP
othergid=$(id -G | tr " " "\n" | grep -vx "$(id -g)" | head -1)
if test -n "$othergid"; then
	test_set_prereq OTHER_GROUP
fi

#  Run a job that prints FLUX_JOB_TMPDIR and its mode:uid.
#  Usage: run_job OUTPUT [OPTIONS]
#  Sets $id to the job ID.
run_job() {
	out=$1 &&
	shift &&
	id=$(flux submit "$@" \
		sh -c "echo \$FLUX_JOB_TMPDIR; stat -c %a:%u \$FLUX_JOB_TMPDIR") &&
	flux job attach $id >$out 2>$out.err &&
	test_debug "cat $out $out.err"
}
#  Check that the job tmpdir in OUTPUT is a private directory in DIR with
#  the expected name, jobtmp-0-JOBID-XXXXXX. The job shell may encode
#  JOBID in F58 with either a UTF-8 or an ASCII prefix, depending on its
#  locale, so compare decoded job IDs.
#  Usage: check_jobtmp OUTPUT DIR
check_jobtmp() {
	jobtmp=$(head -1 $1) &&
	test "$(dirname $jobtmp)" = "$(cd $2 && pwd -P)" &&
	name=$(basename $jobtmp) &&
	case $name in
	    jobtmp-0-*-??????) ;;
	    *) return 1 ;;
	esac &&
	jobid=${name#jobtmp-0-} &&
	jobid=${jobid%-??????} &&
	test "$(flux job id $jobid)" = "$(flux job id $id)" &&
	test "$(sed -n 2p $1)" = "700:$(id -u)"
}
#  Check that the shell reset an unsafe TMPDIR to /tmp.
#  Usage: check_tmpdir_reset OUTPUT
check_tmpdir_reset() {
	check_jobtmp $1 /tmp &&
	grep "resetting TMPDIR=/tmp" $1.err
}

test_expect_success 'job tmpdir is created in rundir' '
	run_job default.out &&
	check_jobtmp default.out $(flux getattr rundir)
'
#  Make the broker rundir unwritable to force the job shell to fall back
#  to TMPDIR, as it does for guest users in a system instance.
test_expect_success NO_ROOT 'make rundir unwritable on all ranks' '
	flux exec sh -c "chmod 500 \$(flux getattr rundir)"
'
test_expect_success NO_ROOT,PRIVATE_TRASHDIR 'job tmpdir is created in TMPDIR' '
	mkdir -m 0700 tmp1 &&
	TMPDIR=$(pwd)/tmp1 run_job tmpdir.out &&
	check_jobtmp tmpdir.out $(pwd)/tmp1
'
test_expect_success NO_ROOT 'TMPDIR writable by others is not used' '
	mkdir -m 0777 tmp2 &&
	TMPDIR=$(pwd)/tmp2 run_job insecure.out &&
	check_tmpdir_reset insecure.out
'
test_expect_success NO_ROOT 'TMPDIR in a writable directory is not used' '
	mkdir -m 0700 tmp2/sub &&
	TMPDIR=$(pwd)/tmp2/sub run_job insecure-parent.out &&
	check_tmpdir_reset insecure-parent.out
'
test_expect_success NO_ROOT 'TMPDIR via symlink in writable dir is not used' '
	ln -s $(pwd)/tmp1 tmp2/link &&
	TMPDIR=$(pwd)/tmp2/link run_job insecure-link.out &&
	check_tmpdir_reset insecure-link.out
'
test_expect_success NO_ROOT 'TMPDIR is not created in a writable directory' '
	TMPDIR=$(pwd)/tmp2/new run_job insecure-new.out &&
	check_tmpdir_reset insecure-new.out &&
	test ! -e tmp2/new
'
test_expect_success NO_ROOT,PRIVATE_TRASHDIR 'relative TMPDIR is used' '
	mkdir -m 0700 reltmp &&
	TMPDIR=reltmp run_job reltmp.out &&
	check_jobtmp reltmp.out $(pwd)/reltmp
'
test_expect_success NO_ROOT,PRIVATE_TRASHDIR \
	'TMPDIR with sticky bit is used' '
	mkdir -m 1777 tmp3 &&
	TMPDIR=$(pwd)/tmp3 run_job sticky.out &&
	check_jobtmp sticky.out $(pwd)/tmp3
'
test_expect_success NO_ROOT,PRIVATE_GROUP,PRIVATE_TRASHDIR \
	'TMPDIR writable by own group is used' '
	mkdir -m 0770 grp1 &&
	chgrp $(id -g) grp1 &&
	TMPDIR=$(pwd)/grp1 run_job private-group.out &&
	check_jobtmp private-group.out $(pwd)/grp1
'
test_expect_success NO_ROOT,OTHER_GROUP \
	'TMPDIR writable by group is not used' '
	mkdir -m 0770 grp2 &&
	chgrp $othergid grp2 &&
	TMPDIR=$(pwd)/grp2 run_job other-group.out &&
	check_tmpdir_reset other-group.out
'
test_expect_success NO_ROOT 'TMPDIR=/tmp/ is not reset' '
	TMPDIR=/tmp/ run_job slash.out &&
	check_jobtmp slash.out /tmp &&
	test_must_fail grep "resetting TMPDIR" slash.out.err
'
test_expect_success NO_ROOT,PRIVATE_TRASHDIR \
	'job tmpdir is the same for all tasks on a node' '
	TMPDIR=$(pwd)/tmp1 flux run -N1 -n2 --label-io \
		printenv FLUX_JOB_TMPDIR >tasks.out &&
	test_debug "cat tasks.out" &&
	test $(cut -d" " -f2 tasks.out | sort -u | wc -l) -eq 1
'
test_expect_success NO_ROOT,PRIVATE_TRASHDIR '{{tmpdir}} is rendered per node' '
	TMPDIR=$(pwd)/tmp1 flux run -N2 -n2 --label-io \
		--env=T={{tmpdir}} \
		sh -c "test \$T = \$FLUX_JOB_TMPDIR && echo \$T" >tmpl.out &&
	test_debug "cat tmpl.out" &&
	test $(cut -d" " -f2 tmpl.out | sort -u | wc -l) -eq 2
'
test_expect_success NO_ROOT 'restore rundir writability on all ranks' '
	flux exec sh -c "chmod 700 \$(flux getattr rundir)"
'
test_expect_success 'batch script is written to the job tmpdir' '
	cat >batch.sh <<-EOT &&
	#!/bin/sh
	echo batch-ok
	EOT
	flux batch -n1 --output=batch.out --flags=waitable batch.sh &&
	flux job wait &&
	grep batch-ok batch.out
'
#  In a user namespace, e.g. an unprivileged container, root-owned
#  directories such as / and /tmp appear to be owned by the overflow uid,
#  as do directories of other users. The shell cannot tell them apart, so
#  it does not trust them. A job of the instance owner still uses the
#  rundir, whose parent directories are not checked.
test_expect_success USERNS \
	'job tmpdir is created in rundir in a user namespace' '
	unshare --user --map-current-user \
		flux start -s1 \
		sh -c "cd \$(flux getattr rundir) && pwd -P && \
		       flux run printenv FLUX_JOB_TMPDIR" \
		>userns.out 2>userns.err &&
	test_debug "cat userns.out userns.err" &&
	test "$(dirname $(sed -n 2p userns.out))" = "$(head -1 userns.out)"
'
test_expect_success USERNS 'TMPDIR is not trusted in a user namespace' '
	test_must_fail_or_be_terminated unshare --user --map-current-user \
		flux start -s1 \
		sh -c "rundir=\$(flux getattr rundir) && \
		       chmod 500 \$rundir && \
		       flux run printenv FLUX_JOB_TMPDIR; \
		       rc=\$?; \
		       chmod 700 \$rundir; \
		       exit \$rc" \
		>userns-tmpdir.out 2>userns-tmpdir.err &&
	test_debug "cat userns-tmpdir.out userns-tmpdir.err" &&
	grep "error creating FLUX_JOB_TMPDIR" userns-tmpdir.err
'
test_done
