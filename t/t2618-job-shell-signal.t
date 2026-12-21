#!/bin/sh
#
# ci=asan

test_description='Test flux-shell signal before timelimit support'

. `dirname $0`/sharness.sh

test_under_flux 2 job

check_signal()
{
	local spec=$1 &&
	local sig=${2:-10} &&
	local tleft=${3:-60} &&
	name=test.${spec} &&
	attr=.attributes.system.shell.options.signal &&
	flux run --dry-run --signal=$spec hostname >$name.json 2>$name.err &&
	test_debug "jq $attr < $name.json" &&
	jq -e "$attr | .signum == $sig and .timeleft == $tleft" < $name.json
}
check_timelimit_signal()
{
	local spec=$1 &&
	local sig=$2 &&
	name=test.tl.${spec} &&
	flux run --dry-run --signal=$spec hostname >$name.json 2>$name.err &&
	test_debug "jq .attributes.system < $name.json" &&
	jq -e ".attributes.system.exec.timelimit_signal == $sig" <$name.json &&
	jq -e ".attributes.system.shell.options.signal == null" <$name.json
}

test_expect_success 'cli: --signal=SIG@0 sets exec.timelimit_signal' '
	check_timelimit_signal TERM@0 15 &&
	check_timelimit_signal SIGUSR2@0 12 &&
	check_timelimit_signal 15@0s 15 &&
	check_timelimit_signal TERM@0.0 15
'
test_expect_success 'cli: --signal=@0 sets exec.timelimit_signal to SIGUSR1' '
	check_timelimit_signal @0 10
'
test_expect_success 'cli: --signal with TIME > 0 does not set timelimit_signal' '
	flux run --dry-run --signal=TERM@1s hostname >tl.nonzero.json &&
	jq -e ".attributes.system.exec.timelimit_signal == null" <tl.nonzero.json
'

# Assumptions:
# SIGUSR1 == 10
# SIGUSR2 == 12
test_expect_success 'cli: check_signal() test function works' '
	test_expect_code 1 check_signal SIGFOO &&
	test_expect_code 1 check_signal USR2 &&
	test_expect_code 1 check_signal @2m
'
test_expect_success 'cli: --signal option works' '
	check_signal @ 10 60 &&
	check_signal 15 15 60 &&
	check_signal USR2 12 60 &&
	check_signal SIGUSR2 12 60 &&
	check_signal @5s 10 5 &&
	check_signal @10m 10 600 &&
	check_signal USR2@10m 12 600
'
test_expect_success 'cli: --signal option handles invalid args' '
	test_expect_code 1 check_signal SIG &&
	grep "signal.*is invalid" test.SIG.err &&
	test_expect_code 1 check_signal @3y &&
	grep "invalid Flux standard duration" test.@3y.err &&
	test_expect_code 1 check_signal -1 &&
	grep "signal must be > 0" test.-1.err
'
test_fails_by_signal() {
	local signum=$1
	shift
	"$@"
	exit_code=$?
	if test $exit_code = $((128+signum)); then
		return 0
	elif test $exit_code = 0; then
		echo >&2 "test_fails_by_signal: command succeeded: $*"
	elif test $exit_code -gt 129 -a $exit_code -le 192; then
		sig=$((exit_code+signum))
		echo >&2 "test_fails_by_signal: got unexpected signal $sig: $*"
	elif test $exit_code = 127; then
		echo >&2 "test_fails_by_signal: command not found: $*"
	else
		echo >&2 "test_fails_by_signal: exited with code $exit_code: $*"
	fi
	return 1
}

test_expect_success 'shell: signal option works' '
	test_fails_by_signal 10 flux run -t 5s --signal=@4.5s sleep 15
'
test_expect_success 'shell: signal option works with alternate signal' '
	test_fails_by_signal 12 flux run -t 5s --signal=USR2@4.5s sleep 15
'
test_expect_success 'shell: signal shell option can be an integer' '
	test_fails_by_signal 10 flux run -t 5s -o signal -o verbose sleep 10 \
		2>sig.log &&
	grep "will expire in 60.0s" sig.log
'
test_expect_success 'shell: signal option is ignored when --time-limit not set' '
	flux run --signal=@60 -o verbose sleep 0.5 >no-time-limit.out 2>&1 &&
	test_debug "cat no-time-limit.out" &&
	test_must_fail grep "Will send SIGUSR1 to job" no-time-limit.out
'
# shell.kill plugin callback tests
#
# The test-kill plugin logs each callback.  With test-kill.trace, it forks
# a tracer that holds the tasks under ptrace, as a debugger does, and the
# callback detaches the tasks (or kills the tracer on SIGKILL) so that the
# signal can be delivered.  Traced tests are skipped where ptrace is
# unavailable, e.g. under a restrictive Yama ptrace_scope or seccomp.
#
test_expect_success 'shell.kill: create userrc' '
	cat >kill.lua <<-EOT
	plugin.searchpath = "${SHARNESS_TEST_DIRECTORY}/shell/plugins/.libs"
	plugin.load { file = "kill.so" }
	EOT
'
test_expect_success 'shell.kill: callback is called on a kill event' '
	jobid=$(flux submit -o userrc=kill.lua sleep 300) &&
	flux job wait-event -p exec $jobid shell.start &&
	flux job kill -s USR1 $jobid &&
	test_fails_by_signal 10 flux job attach $jobid 2>kill.err &&
	test_debug "cat kill.err" &&
	grep "shell.kill signum=10" kill.err
'
test_expect_success 'shell.kill: callback is called on a forwarded signal' '
	cat >fwd.sh <<-EOT &&
	#!/bin/sh
	kill -TERM \$PPID
	sleep 300
	EOT
	chmod +x fwd.sh &&
	jobid=$(flux submit -o userrc=kill.lua ./fwd.sh) &&
	test_fails_by_signal 15 flux job attach $jobid 2>fwd.err &&
	test_debug "cat fwd.err" &&
	grep "shell.kill signum=15" fwd.err
'
test_expect_success 'shell.kill: callback is called with SIGSTOP and SIGCONT' '
	jobid=$(flux submit -o userrc=kill.lua sleep 300) &&
	flux job wait-event -p exec $jobid shell.start &&
	flux job kill -s STOP $jobid &&
	flux job kill -s CONT $jobid &&
	flux job kill -s USR1 $jobid &&
	test_fails_by_signal 10 flux job attach $jobid 2>stop.err &&
	test_debug "cat stop.err" &&
	grep "shell.kill signum=19" stop.err &&
	grep "shell.kill signum=18" stop.err
'
test_expect_success 'shell.kill: callback is called when no tasks are running' '
	cat >kill-linger.lua <<-EOT &&
	plugin.searchpath = "${SHARNESS_TEST_DIRECTORY}/shell/plugins/.libs"
	plugin.load { file = "kill.so" }
	plugin.load { file = "linger.so", conf = { linger = 30.0 } }
	EOT
	jobid=$(flux submit -o userrc=kill-linger.lua true) &&
	flux job wait-event -t 30 -p exec $jobid shell.task-exit &&
	flux job kill -s USR1 $jobid &&
	flux job wait-event -t 30 -p guest.output \
	    -m message="shell.kill signum=10" $jobid log &&
	flux cancel $jobid
'
test_expect_success 'shell.kill: tasks are signaled when the callback fails' '
	jobid=$(flux submit -o userrc=kill.lua -o test-kill.fail=1 \
	    sleep 300) &&
	flux job wait-event -p exec $jobid shell.start &&
	flux job kill -s USR1 $jobid &&
	test_fails_by_signal 10 flux job attach $jobid 2>fail.err &&
	test_debug "cat fail.err" &&
	grep "shell.kill callback failed" fail.err
'
# The shell timestamps the log entry when the callback logs it and the
# task-exit entry when the task is reaped, so the two are at least the
# blocking time apart if the signal is sent after the callback returns.
test_expect_success 'shell.kill: signal is sent after the callback returns' '
	jobid=$(flux submit -o userrc=kill.lua -o test-kill.block=2 \
	    sleep 300) &&
	flux job wait-event -p exec $jobid shell.start &&
	flux job kill -s USR1 $jobid &&
	t0=$(flux job wait-event -t 30 -f json -p guest.output \
	    -m message="shell.kill signum=10" $jobid log \
	    | jq .timestamp) &&
	t1=$(flux job wait-event -t 30 -f json -p exec $jobid \
	    shell.task-exit | jq .timestamp) &&
	echo "$t0 $t1" &&
	jq -n "$t1 - $t0 >= 1.5"| grep true
'
# The shell exits as soon as it has sent SIGKILL on a fatal error, so no
# task-exit event is posted.  The plugin logs the task pids so that their
# death can be checked directly.  An orphaned task may linger briefly, or
# as a zombie until it is reaped, so wait for each to exit or be a zombie.
task_is_dead() {
	test -e /proc/$1/stat || return 0
	state=$(sed "s/.*) //" /proc/$1/stat 2>/dev/null | cut -d" " -f1)
	test -z "$state" || test "$state" = Z
}
tasks_are_dead() {
	for pid in $(sed -n "s/^pid=//p" $1); do
		i=0
		while ! task_is_dead $pid; do
			test $i -lt 100 || return 1
			sleep 0.1
			i=$((i+1))
		done
	done
}
test_expect_success 'shell.kill: callback is called on a fatal error' '
	jobid=$(flux submit -o userrc=kill.lua -o test-kill.fatal=1 \
	    -o test-kill.file=$(pwd)/fatal.log sleep 300) &&
	flux job wait-event -t 30 -m type=exec $jobid exception &&
	flux job wait-event -t 30 $jobid clean &&
	test_debug "cat fatal.log" &&
	grep "shell.kill signum=9" fatal.log &&
	test $(grep -c "^pid=" fatal.log) -eq 1 &&
	tasks_are_dead fatal.log
'
test_expect_success 'shell.kill: a callback that dies does not recurse' '
	jobid=$(flux submit -o userrc=kill.lua -o test-kill.die=1 \
	    -o test-kill.file=$(pwd)/die.log sleep 300) &&
	flux job wait-event -p exec $jobid shell.start &&
	flux job kill -s USR1 $jobid &&
	flux job wait-event -t 30 -m type=exec $jobid exception &&
	flux job wait-event -t 30 $jobid clean &&
	test_debug "cat die.log" &&
	grep "shell.kill signum=10" die.log &&
	test_must_fail grep "shell.kill signum=9" die.log &&
	test $(grep -c "^pid=" die.log) -eq 1 &&
	tasks_are_dead die.log
'
test_expect_success 'shell.kill: check whether ptrace is available' '
	jobid=$(flux submit -o userrc=kill.lua -o test-kill.trace=1 \
	    -n2 sleep 300) &&
	flux job wait-event -p exec $jobid shell.start &&
	flux cancel $jobid &&
	flux job wait-event -t 30 $jobid clean &&
	flux job eventlog -p guest.output $jobid >trace.out &&
	test_debug "cat trace.out" &&
	if grep -q "tracing 2 tasks" trace.out; then
		test_set_prereq PTRACE
	fi
'
# A task that is held under ptrace does not see the signal until it is
# detached, so if the callback did not detach, the task would ignore
# SIGUSR1 and the job would not end.  The tracer attaches only after each
# task has installed its trap.
test_expect_success PTRACE 'shell.kill: callback detaches traced tasks' '
	mkdir ready &&
	cat >trap.sh <<-EOT &&
	#!/bin/sh
	trap "echo caught USR1; exit 0" USR1
	touch $(pwd)/ready/\$FLUX_TASK_RANK
	while true; do sleep 0.1; done
	EOT
	chmod +x trap.sh &&
	jobid=$(flux submit -o userrc=kill.lua -o test-kill.trace=1 \
	    -o test-kill.ready=$(pwd)/ready -n2 ./trap.sh) &&
	test_when_finished "flux cancel $jobid 2>/dev/null || :" &&
	flux job wait-event -t 30 -p exec $jobid shell.init &&
	flux job wait-event -t 30 -p guest.output \
	    -m message="tracing 2 tasks" $jobid log &&
	flux job kill -s USR1 $jobid &&
	run_timeout 30 flux job attach $jobid >trap.out 2>trap.err &&
	test_debug "cat trap.err" &&
	grep "detached tasks" trap.err &&
	test $(grep -c "caught USR1" trap.out) -eq 2
'
# A task held under ptrace is not reaped until the tracer is gone.
test_expect_success PTRACE 'shell.kill: callback kills the tracer on SIGKILL' '
	jobid=$(flux submit -o userrc=kill.lua -o test-kill.trace=1 \
	    -n2 sleep 300) &&
	test_when_finished "flux cancel $jobid 2>/dev/null || :" &&
	flux job wait-event -t 30 -p exec $jobid shell.init &&
	flux job wait-event -t 30 -p guest.output \
	    -m message="tracing 2 tasks" $jobid log &&
	flux job kill -s KILL $jobid &&
	test_fails_by_signal 9 run_timeout 30 flux job attach $jobid \
	    2>tkill.err &&
	test_debug "cat tkill.err" &&
	grep "killed tracer" tkill.err
'
test_expect_success PTRACE 'shell.kill: traced tasks die on a fatal error' '
	jobid=$(flux submit -o userrc=kill.lua -o test-kill.trace=1 \
	    -o test-kill.fatal=1 -o test-kill.file=$(pwd)/tfatal.log \
	    -n2 sleep 300) &&
	test_when_finished "flux cancel $jobid 2>/dev/null || :" &&
	flux job wait-event -t 30 $jobid clean &&
	test_debug "cat tfatal.log" &&
	grep "killed tracer" tfatal.log &&
	test $(grep -c "^pid=" tfatal.log) -eq 2 &&
	tasks_are_dead tfatal.log
'
test_done
