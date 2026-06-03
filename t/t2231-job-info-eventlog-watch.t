#!/bin/sh
#
# ci=asan

test_description='Test flux job info service eventlog watch'

. `dirname $0`/kvs/kvs-helper.sh

. $(dirname $0)/sharness.sh

test_under_flux 4 job

RPC=${FLUX_BUILD_DIR}/t/request/rpc
RPC_STREAM=${FLUX_BUILD_DIR}/t/request/rpc_stream
WATCHSENTINEL=${FLUX_BUILD_DIR}/t/job-info/eventlog_watch_initial_sentinel
waitfile="${SHARNESS_TEST_SRCDIR}/scripts/waitfile.lua"
WATCHERS="flux python ${SHARNESS_TEST_SRCDIR}/job-info/watchers.py"
WATCH_CANCEL="flux python ${SHARNESS_TEST_SRCDIR}/job-info/watch_cancel.py"

fj_wait_event() {
	flux job wait-event --timeout=20 "$@"
}

# Usage: submit_job
# To ensure robustness of tests despite future job manager changes,
# cancel the job, and wait for clean event.
submit_job() {
	local jobid=$(flux job submit sleeplong.json) &&
	fj_wait_event $jobid start >/dev/null &&
	flux cancel $jobid &&
	fj_wait_event $jobid clean >/dev/null &&
	echo $jobid
}

# Unlike above, do not cancel the job, the test will cancel the job
submit_job_live() {
	local jobspec=$1
	local jobid=$(flux job submit $jobspec) &&
	fj_wait_event $jobid start >/dev/null &&
	echo $jobid
}

# Test will cancel the job, is assumed won't run immediately
submit_job_wait() {
	local jobid=$(flux job submit sleeplong.json) &&
	fj_wait_event $jobid depend >/dev/null &&
	echo $jobid
}

wait_watchers_nonzero() {
	local str=$1
	test_wait_until "flux module stats --parse $str job-info \
		&& [ \$(flux module stats --parse $str job-info 2> /dev/null) -ne 0 ]"
}

get_timestamp_field() {
	local field=$1
	local file=$2
	grep $field $file | awk '{print $1}'
}

test_expect_success 'job-info: generate jobspec for simple test job' '
	flux run --dry-run -n1 -N1 sleep 300 > sleeplong.json
'

test_expect_success 'submit and cancel job for test use' '
	JOBID=$(submit_job)
'

test_expect_success 'flux job wait-event works' '
	fj_wait_event $JOBID submit > wait_event1.out &&
	grep submit wait_event1.out
'

test_expect_success NO_CHAIN_LINT 'flux job wait-event errors on non-event' '
	test_must_fail fj_wait_event $JOBID foobar 2> wait_event2.err &&
	grep "never received" wait_event2.err
'

test_expect_success NO_CHAIN_LINT 'flux job wait-event does not see event after clean' '
	kvsdir=$(flux job id --to=kvs $JOBID) &&
	flux kvs eventlog append ${kvsdir}.eventlog foobar &&
	test_must_fail fj_wait_event -v $JOBID foobar 2> wait_event3.err &&
	grep "never received" wait_event3.err
'

test_expect_success 'flux job wait-event fails on bad id' '
	test_must_fail fj_wait_event 12345 foobar
'

test_expect_success 'flux job wait-event --quiet works' '
	fj_wait_event --quiet $JOBID submit > wait_event4.out &&
	! test -s wait_event4.out
'

test_expect_success 'flux job wait-event --verbose works' '
	fj_wait_event --verbose $JOBID clean > wait_event5.out &&
	grep submit wait_event5.out &&
	grep start wait_event5.out &&
	grep clean wait_event5.out
'

test_expect_success 'flux job wait-event --verbose doesnt show events after wait event' '
	fj_wait_event --verbose $JOBID submit > wait_event6.out &&
	grep submit wait_event6.out &&
	! grep start wait_event6.out &&
	! grep clean wait_event6.out
'

test_expect_success 'flux job wait-event --timeout works' '
	jobid=$(submit_job_live sleeplong.json) &&
	test_must_fail flux job wait-event --timeout=0.2 $jobid clean 2> wait_event7.err &&
	flux cancel $jobid &&
	grep "wait-event timeout" wait_event7.err
'

test_expect_success 'flux job wait-event --format=json works' '
	fj_wait_event --format=json $JOBID submit > wait_event_format1.out &&
	grep -q "\"name\":\"submit\"" wait_event_format1.out &&
	grep -q "\"userid\":$(id -u)" wait_event_format1.out
'

test_expect_success 'flux job wait-event --format=text works' '
	fj_wait_event --format=text $JOBID submit > wait_event_format2.out &&
	grep -q "submit" wait_event_format2.out &&
	grep -q "userid=$(id -u)" wait_event_format2.out
'

test_expect_success 'flux job wait-event --format=invalid fails' '
	test_must_fail fj_wait_event --format=invalid $JOBID submit
'

test_expect_success 'flux job wait-event --time-format=raw works' '
	fj_wait_event --time-format=raw $JOBID submit > wait_event_time_format1.out &&
	get_timestamp_field submit wait_event_time_format1.out | grep "\."
'

test_expect_success 'flux job wait-event --time-format=iso works' '
	fj_wait_event --time-format=iso $JOBID submit > wait_event_time_format2.out &&
	get_timestamp_field submit wait_event_time_format2.out | grep T | grep Z
'

test_expect_success 'flux job wait-event --time-format=offset works' '
	fj_wait_event --time-format=offset $JOBID submit > wait_event_time_format3A.out &&
	get_timestamp_field submit wait_event_time_format3A.out | grep "0.000000" &&
	fj_wait_event --time-format=offset $JOBID exception > wait_event_time_format3B.out &&
	get_timestamp_field exception wait_event_time_format3B.out | grep -v "0.000000"
'

test_expect_success 'flux job wait-event --time-format=invalid fails works' '
	test_must_fail fj_wait_event --time-format=invalid $JOBID submit
'

test_expect_success 'flux job wait-event w/ match-context works (string w/ quotes)' '
	fj_wait_event --match-context="type=\"cancel\"" $JOBID exception > wait_event_context1.out &&
	grep -q "exception" wait_event_context1.out &&
	grep -q "type=\"cancel\"" wait_event_context1.out
'

test_expect_success 'flux job wait-event w/ match-context works (string w/o quotes)' '
	fj_wait_event --match-context=type=cancel $JOBID exception > wait_event_context2.out &&
	grep -q "exception" wait_event_context2.out &&
	grep -q "type=\"cancel\"" wait_event_context2.out
'

test_expect_success 'flux job wait-event w/ match-context works (int)' '
	fj_wait_event --match-context=flags=0 $JOBID submit > wait_event_context3.out &&
	grep -q "submit" wait_event_context3.out &&
	grep -q "flags=0" wait_event_context3.out
'

test_expect_success 'flux job wait-event w/ bad match-context fails (invalid key)' '
	test_must_fail fj_wait_event --match-context=foo=bar $JOBID exception
'

test_expect_success 'flux job wait-event w/ bad match-context fails (invalid value)' '
	test_must_fail fj_wait_event --match-context=type=foo $JOBID exception
'

# Note: in test below, foo=0 would match severity=0 in buggy version
test_expect_success 'flux job wait-event w/ bad match-context fails (issue #5845)' '
	test_must_fail fj_wait_event --match-context=foo=0 $JOBID exception
'

test_expect_success 'flux job wait-event w/ bad match-context fails (invalid input)' '
	test_must_fail fj_wait_event --match-context=foo $JOBID exception
'

test_expect_success 'flux job wait-event -p works (eventlog)' '
	fj_wait_event -p "eventlog" $JOBID submit > wait_event_path1.out &&
	grep submit wait_event_path1.out
'

test_expect_success 'flux job wait-event -p works (guest.exec.eventlog)' '
	fj_wait_event -p "guest.exec.eventlog" $JOBID done > wait_event_path2.out &&
	grep done wait_event_path2.out
'
test_expect_success 'flux job wait-event -p works (exec)' '
	fj_wait_event -p exec $JOBID done > wait_event_path2.1.out &&
	grep done wait_event_path2.1.out
'
test_expect_success 'flux job wait-event -p works (non-guest eventlog)' '
	kvsdir=$(flux job id --to=kvs $JOBID) &&
	flux kvs eventlog append ${kvsdir}.foobar.eventlog foobar &&
	fj_wait_event -p "foobar.eventlog" $JOBID foobar > wait_event_path3.out &&
	grep foobar wait_event_path3.out
'

test_expect_success 'flux job wait-event -p fails on invalid path' '
	test_must_fail fj_wait_event -p "foobar" $JOBID submit
'

test_expect_success 'flux job wait-event -p fails on invalid guest path' '
	test_must_fail fj_wait_event -p "guest.foobar" $JOBID submit
'

test_expect_success 'flux job wait-event -p fails on path "guest."' '
	test_must_fail fj_wait_event -p "guest." $JOBID submit
'

test_expect_success 'flux job wait-event -p and --waitcreate works (exec)' '
	fj_wait_event --waitcreate -p exec $JOBID done > wait_event_path4.out &&
	grep done wait_event_path4.out
'

test_expect_success 'flux job wait-event -p invalid and --waitcreate fails' '
	test_must_fail fj_wait_event --waitcreate -p "guest.invalid" $JOBID foobar 2> waitcreate1.err &&
	grep "not found" waitcreate1.err
'

test_expect_success 'flux job wait-event -p hangs on non-guest eventlog' '
	kvsdir=$(flux job id --to=kvs $JOBID) &&
	flux kvs eventlog append ${kvsdir}.foobar.eventlog foo &&
	test_expect_code 142 run_timeout -s ALRM 0.2 flux job wait-event -p "foobar.eventlog" $JOBID bar
'

test_expect_success NO_CHAIN_LINT 'flux job wait-event -p guest.exec.eventlog works (live job)' '
	jobid=$(submit_job_live sleeplong.json)
	fj_wait_event -p "guest.exec.eventlog" $jobid done > wait_event_path5.out &
	waitpid=$! &&
	wait_watchers_nonzero "watchers" &&
	wait_watchers_nonzero "guest_watchers" &&
	guestns=$(flux job namespace $jobid) &&
	wait_watcherscount_nonzero $guestns &&
	flux cancel $jobid &&
	wait $waitpid &&
	grep done wait_event_path5.out
'

test_expect_success NO_CHAIN_LINT 'flux job wait-event -p guest.foobar and --waitcreate works (live job)' '
	jobid=$(submit_job_live sleeplong.json)
	fj_wait_event --waitcreate -p "guest.foobar" $jobid foobar > wait_event_path6.out &
	waitpid=$! &&
	wait_watchers_nonzero "watchers" &&
	wait_watchers_nonzero "guest_watchers" &&
	guestns=$(flux job namespace $jobid) &&
	wait_watcherscount_nonzero $guestns &&
	flux kvs eventlog append --namespace=${guestns} foobar foobar &&
	flux cancel $jobid &&
	wait $waitpid &&
	grep foobar wait_event_path6.out
'

test_expect_success NO_CHAIN_LINT 'flux job wait-event -p invalid and --waitcreate fails (live job)' '
	jobid=$(submit_job_live sleeplong.json)
	fj_wait_event --waitcreate -p "guest.invalid" $jobid foobar \
		> wait_event_path6.out 2> wait_event_path6.err &
	waitpid=$! &&
	wait_watchers_nonzero "watchers" &&
	wait_watchers_nonzero "guest_watchers" &&
	guestns=$(flux job namespace $jobid) &&
	wait_watcherscount_nonzero $guestns &&
	flux cancel $jobid &&
	! wait $waitpid &&
	grep "not found" wait_event_path6.err
'

test_expect_success 'flux job wait-event -p times out on no event (live job)' '
	jobid=$(submit_job_live sleeplong.json) &&
	test_expect_code 142 run_timeout -s ALRM 0.2 \
	    flux job wait-event -p exec $jobid foobar &&
	flux cancel $jobid
'

test_expect_success 'flux job wait-event --count=0 errors' '
	test_must_fail fj_wait_event --count=0 1234 foobar 2> count.err &&
	grep "count must be" count.err
'

test_expect_success 'flux job wait-event --count=1 works' '
	fj_wait_event --count=1 ${JOBID} clean
'

test_expect_success 'flux job wait-event --count=2 works' '
	jobid=$(submit_job_wait) &&
	kvsdir=$(flux job id --to=kvs $jobid) &&
	flux kvs eventlog append ${kvsdir}.eventlog foobar &&
	test_must_fail flux job wait-event --timeout=0.2 --count=2 ${jobid} foobar &&
	flux kvs eventlog append ${kvsdir}.eventlog foobar &&
	fj_wait_event --count=2 ${jobid} foobar &&
	flux cancel $jobid
'

test_expect_success 'flux job wait-event --count=2 and context match works' '
	jobid=$(submit_job_wait) &&
	kvsdir=$(flux job id --to=kvs $jobid) &&
	flux kvs eventlog append ${kvsdir}.eventlog foobar "{\"foo\":\"bar\"}" &&
	test_must_fail flux job wait-event --timeout=0.2 --count=2 --match-context="foo=\"bar\"" ${jobid} foobar &&
	flux kvs eventlog append ${kvsdir}.eventlog foobar "{\"foo\":\"bar\"}" &&
	fj_wait_event --count=2 --match-context="foo=\"bar\"" ${jobid} foobar &&
	flux cancel $jobid
'

test_expect_success 'flux job wait-event --count=2 and invalid context match fails' '
	jobid=$(submit_job_wait) &&
	kvsdir=$(flux job id --to=kvs $jobid) &&
	flux kvs eventlog append ${kvsdir}.eventlog foobar "{\"foo\":\"bar\"}" &&
	test_must_fail flux job wait-event --timeout=0.2 --count=2 --match-context="foo=\"dar\"" ${jobid} foobar &&
	flux kvs eventlog append ${kvsdir}.eventlog foobar "{\"foo\":\"bar\"}" &&
	test_must_fail flux job wait-event --timeout=0.2 --count=2 --match-context="foo=\"dar\"" ${jobid} foobar &&
	flux cancel $jobid
'

# In order to test watching a guest event log that does not yet exist,
# we will start a job that will take up all resources.  Then start
# another job, which we will watch and know it hasn't started running
# yet. Then we cancel the initial job to get the new one running.

test_expect_success 'job-info: generate jobspec to consume all resources' '
	flux run --dry-run -n4 -c2 sleep 300 > sleeplong-all-rsrc.json
'

test_expect_success NO_CHAIN_LINT 'flux job wait-event -p exec works (wait job)' '
	jobidall=$(submit_job_live sleeplong-all-rsrc.json)
	jobid=$(submit_job_wait)
	fj_wait_event -v -p exec ${jobid} done > wait_event_path7.out &
	waitpid=$! &&
	wait_watchers_nonzero "watchers" &&
	wait_watchers_nonzero "guest_watchers" &&
	flux cancel ${jobidall} &&
	fj_wait_event ${jobid} start &&
	guestns=$(flux job namespace ${jobid}) &&
	wait_watcherscount_nonzero $guestns &&
	flux cancel ${jobid} &&
	wait $waitpid &&
	grep done wait_event_path7.out
'

test_expect_success 'flux job wait-event -p times out on no event (wait job)' '
	jobidall=$(submit_job_live sleeplong-all-rsrc.json) &&
	jobid=$(submit_job_wait) &&
	test_expect_code 142 run_timeout -s ALRM 0.2 \
	    flux job wait-event -p exec $jobid foobar &&
	flux cancel $jobidall &&
	flux cancel $jobid
'

# In order to test watching a guest event log that will never exist,
# we will start a job that will take up all resources.  Then start
# another job, which we will watch and know it hasn't started running
# yet. Then we cancel the second job before we know it has started.

test_expect_success NO_CHAIN_LINT 'flux job wait-event -p guest.exec.eventlog works (never start job)' '
	jobidall=$(submit_job_live sleeplong-all-rsrc.json)
	jobid=$(submit_job_wait)
	fj_wait_event -v -p exec ${jobid} done > wait_event_path8.out &
	waitpid=$! &&
	wait_watchers_nonzero "watchers" &&
	wait_watchers_nonzero "guest_watchers" &&
	flux cancel ${jobid} &&
	! wait $waitpid &&
	flux cancel ${jobidall}
'

test_expect_success NO_CHAIN_LINT 'flux job wait-event -p and --waitcreate works (wait job)' '
	jobidall=$(submit_job_live sleeplong-all-rsrc.json)
	jobid=$(submit_job_wait)
	fj_wait_event -v --waitcreate -p "guest.foobar" ${jobid} foobar > wait_event_path8.out &
	waitpid=$! &&
	wait_watchers_nonzero "watchers" &&
	wait_watchers_nonzero "guest_watchers" &&
	flux cancel ${jobidall} &&
	fj_wait_event ${jobid} start &&
	guestns=$(flux job namespace ${jobid}) &&
	wait_watcherscount_nonzero $guestns &&
	flux kvs eventlog append --namespace=${guestns} foobar foobar &&
	flux cancel ${jobid} &&
	wait $waitpid &&
	grep foobar wait_event_path8.out
'

test_expect_success NO_CHAIN_LINT 'flux job wait-event -p invalid and --waitcreate fails (wait job)' '
	jobidall=$(submit_job_live sleeplong-all-rsrc.json)
	jobid=$(submit_job_wait)
	fj_wait_event -v --waitcreate -p "guest.invalid" ${jobid} invalid \
		> wait_event_path9.out 2> wait_event_path9.err &
	waitpid=$! &&
	wait_watchers_nonzero "watchers" &&
	wait_watchers_nonzero "guest_watchers" &&
	flux cancel ${jobidall} &&
	fj_wait_event ${jobid} start &&
	guestns=$(flux job namespace ${jobid}) &&
	wait_watcherscount_nonzero $guestns &&
	flux cancel ${jobid} &&
	! wait $waitpid &&
	grep "not found" wait_event_path9.err
'

test_expect_success NO_CHAIN_LINT 'flux job wait-event -p invalid and --waitcreate works (never start job)' '
	jobidall=$(submit_job_live sleeplong-all-rsrc.json)
	jobid=$(submit_job_wait)
	fj_wait_event -v --waitcreate -p "guest.invalid" ${jobid} invalid \
		> wait_event_path10.out 2> wait_event_path10.err &
	waitpid=$! &&
	wait_watchers_nonzero "watchers" &&
	wait_watchers_nonzero "guest_watchers" &&
	flux cancel ${jobid} &&
	! wait $waitpid &&
	grep "never received" wait_event_path10.err &&
	flux cancel ${jobidall}
'

#
# initial sentinel flag
#

# N.B. eventlog-watch-initial-sentinel outputs "sentinel" when the initial one
# is received
test_expect_success NO_CHAIN_LINT 'eventlog-watch-initial-sentinel works (main)' '
	jobid=$(submit_job_live sleeplong.json) &&
	flux job wait-event --timeout=20 $jobid start
	${WATCHSENTINEL} ${jobid} eventlog > sentinel1.out &
	pid=$! &&
	wait_watchers_nonzero "watchers" &&
	wait_watcherscount_nonzero primary &&
	$waitfile --count=1 --timeout=10 \
		  --pattern="start" sentinel1.out >/dev/null &&
	$waitfile --count=1 --timeout=10 \
		  --pattern="sentinel" sentinel1.out >/dev/null &&
	test_debug "cat sentinel1.out" &&
	tail -n 2 sentinel1.out | head -n 1 | grep start &&
	tail -n 1 sentinel1.out | grep sentinel &&
	flux cancel ${jobid} &&
	wait ${pid} &&
	tail -n 1 sentinel1.out | grep clean
'

test_expect_success NO_CHAIN_LINT 'eventlog-watch-initial-sentinel works (guestns)' '
	jobid=$(submit_job_live sleeplong.json) &&
	flux job wait-event --timeout=20 -p exec $jobid starting &&
	flux job wait-event --timeout=20 -p exec $jobid "shell.start"
	${WATCHSENTINEL} ${jobid} guest.exec.eventlog > sentinel2.out &
	pid=$! &&
	test_when_finished "flux cancel ${jobid}; kill ${pid}; wait ${pid}; true" &&
	wait_watchers_nonzero "watchers" &&
	wait_watchers_nonzero "guest_watchers" &&
	guestns=$(flux job namespace $jobid) &&
	wait_watcherscount_nonzero $guestns &&
	$waitfile --count=1 --timeout=10 \
		  --pattern="shell.start" sentinel2.out >/dev/null &&
	$waitfile --count=1 --timeout=10 \
		  --pattern="sentinel" sentinel2.out >/dev/null &&
	test_debug "cat sentinel2.out" &&
	sed -n "/sentinel/q;p" sentinel2.out | grep "shell.start" &&
	tail -n 1 sentinel2.out | grep sentinel &&
	flux cancel ${jobid} &&
	wait ${pid} &&
	tail -n 1 sentinel2.out | grep done
'

test_expect_success 'eventlog-watch-initial-sentinel works (completed main)' '
	jobid=$(submit_job sleeplong.json) &&
	${WATCHSENTINEL} ${jobid} eventlog > sentinel3.out &&
	test_debug "cat sentinel3.out" &&
	tail -n 2 sentinel3.out | head -n 1 | grep clean &&
	tail -n 1 sentinel3.out | grep sentinel
'

test_expect_success NO_CHAIN_LINT 'eventlog-watch-initial-sentinel works (completed guestns)' '
	jobid=$(submit_job sleeplong.json)
	${WATCHSENTINEL} ${jobid} guest.exec.eventlog > sentinel4.out
	test_debug "cat sentinel4.out" &&
	tail -n 2 sentinel4.out | head -n 1 | grep "done" &&
	tail -n 1 sentinel4.out | grep sentinel
'

test_expect_success NO_CHAIN_LINT 'eventlog-watch-initial-sentinel fails on bad job id' '
	test_must_fail ${WATCHSENTINEL} 123456789 eventlog
'

test_expect_success NO_CHAIN_LINT 'eventlog-watch-initial-sentinel works w/ WAITCREATE' '
	jobid=$(submit_job_live sleeplong.json)
	${WATCHSENTINEL} --waitcreate ${jobid} guest.foobar > sentinel5.out &
	pid=$! &&
	wait_watchers_nonzero "watchers" &&
	wait_watchers_nonzero "guest_watchers" &&
	guestns=$(flux job namespace $jobid) &&
	wait_watcherscount_nonzero $guestns &&
	flux kvs eventlog append --namespace=${guestns} foobar hello &&
	flux kvs eventlog append --namespace=${guestns} foobar goodbye &&
	$waitfile --count=1 --timeout=10 \
		  --pattern="goodbye" sentinel5.out >/dev/null &&
	test_debug "cat sentinel5.out" &&
	head -n 1 sentinel5.out | grep sentinel &&
	tail -n 2 sentinel5.out | head -n 1 | grep hello &&
	tail -n 1 sentinel5.out | grep goodbye &&
	flux cancel ${jobid} &&
	wait ${pid}
'

#
# disconnect handling
#

wait_watchers_eq() {
	local str=$1
	local count=$2
	test_wait_until "flux module stats --parse $str job-info \
		&& [ \$(flux module stats --parse $str job-info 2> /dev/null) -eq $count ]"
}

# Usage: guest_watchers.py MODE JOBID1 JOBID2
# MODE=concurrent: watch both jobs at the same time
# MODE=serial: watch JOBID2 only after the JOBID1 watch completes
test_expect_success 'create guest watchers script' '
	cat <<-EOT >guest_watchers.py &&
	import sys
	import flux
	from flux.job import JobID, event_watch_async

	h = flux.Flux()
	mode = sys.argv[1]
	id1 = JobID(sys.argv[2])
	id2 = JobID(sys.argv[3])
	f1 = event_watch_async(h, id1, "guest.exec.eventlog")
	if mode == "concurrent":
	    f2 = event_watch_async(h, id2, "guest.exec.eventlog")
	while f1.get_event() is not None:
	    pass
	print("watcher1 done", flush=True)
	if mode == "serial":
	    f2 = event_watch_async(h, id2, "guest.exec.eventlog")
	while f2.get_event() is not None:
	    pass
	EOT
	chmod +x guest_watchers.py
'

# One client creates two guest watchers.  After one completes
# normally, the remaining watcher must still be cleaned up when
# the client disconnects, i.e. the per-sender count was decremented
# exactly once.  Disconnects from unrelated clients (flux job info,
# flux module stats) occur in between and must not disturb it.
test_expect_success NO_CHAIN_LINT 'disconnect cleans up remaining guest watcher' '
	wait_watchers_eq "watchers" 0 &&
	wait_watchers_eq "guest_watchers" 0 &&
	jobid1=$(flux job submit --urgency=0 sleeplong.json) &&
	jobid2=$(flux job submit --urgency=0 sleeplong.json)
	flux python ./guest_watchers.py concurrent $jobid1 $jobid2 \
		> concurrent.out &
	pid=$! &&
	wait_watchers_eq "guest_watchers" 2 &&
	flux cancel $jobid1 &&
	$waitfile --count=1 --timeout=30 \
		  --pattern="watcher1 done" concurrent.out >/dev/null &&
	wait_watchers_eq "guest_watchers" 1 &&
	flux job info $jobid2 eventlog >/dev/null &&
	test $(flux module stats --parse guest_watchers job-info) -eq 1 &&
	kill -9 $pid &&
	! wait $pid &&
	wait_watchers_eq "guest_watchers" 0 &&
	wait_watchers_eq "watchers" 0 &&
	flux cancel $jobid2
'

# One client creates a guest watcher which completes, dropping its
# per-sender count to zero.  It then creates a new guest watcher,
# which must be cleaned up when the client disconnects.
test_expect_success NO_CHAIN_LINT 'disconnect cleans up guest watcher after count reached zero' '
	wait_watchers_eq "watchers" 0 &&
	wait_watchers_eq "guest_watchers" 0 &&
	jobid1=$(flux job submit --urgency=0 sleeplong.json) &&
	jobid2=$(flux job submit --urgency=0 sleeplong.json)
	flux python ./guest_watchers.py serial $jobid1 $jobid2 \
		> serial.out &
	pid=$! &&
	wait_watchers_eq "guest_watchers" 1 &&
	flux cancel $jobid1 &&
	$waitfile --count=1 --timeout=30 \
		  --pattern="watcher1 done" serial.out >/dev/null &&
	wait_watchers_eq "guest_watchers" 1 &&
	flux job info $jobid2 eventlog >/dev/null &&
	test $(flux module stats --parse guest_watchers job-info) -eq 1 &&
	kill -9 $pid &&
	! wait $pid &&
	wait_watchers_eq "guest_watchers" 0 &&
	wait_watchers_eq "watchers" 0 &&
	flux cancel $jobid2
'

#
# watcher & guest watcher disconnect & cancel handling
#
# ${WATCHERS} creates all watches from a single client (i.e. same
# sender uuid).  See t/job-info/watchers.py for details.
#
# N.B. held jobs and test exec jobs (no job shell) are used so that no
# other watchers are created or destroyed during the tests.  A guest
# watch is also counted in "watchers", since it internally watches the
# main or guest eventlog.
#

# Usage: wait_line FILE PATTERN [COUNT]
wait_line() {
	$waitfile --count=${3:-1} --timeout=30 --pattern="$2" $1 >/dev/null
}
get_stat() {
	flux module stats --parse $1 job-info
}
submit_held() {
	flux submit --urgency=hold true
}
submit_running() {
	flux submit --wait-event=start \
		--setattr=system.exec.test.run_duration=600s true
}
# Usage: main_event JOBID
# Generate an "urgency" event in the main eventlog of a held job
main_event() {
	flux job urgency $1 hold
}
# Usage: guest_event JOBID NAME
# Generate an event in the guest exec eventlog of a running job
guest_event() {
	flux kvs eventlog append --namespace=$(flux job namespace $1) \
		exec.eventlog $2
}

test_expect_success NO_CHAIN_LINT 'eventlog-watch: disconnect cleans up watcher' '
	jobid=$(submit_held) &&
	w=$(get_stat watchers)
	${WATCHERS} eventlog:$jobid > ewdisc1.out &
	pid=$! &&
	test_when_finished "kill -9 $pid 2>/dev/null || :" &&
	wait_watchers_eq watchers $((w+1)) &&
	wait_line ewdisc1.out "^0: priority" &&
	kill -9 $pid &&
	! wait $pid &&
	wait_watchers_eq watchers $w &&
	flux cancel $jobid
'

test_expect_success NO_CHAIN_LINT 'eventlog-watch: disconnect from non-watcher does not affect watchers' '
	jobid=$(submit_held) &&
	w=$(get_stat watchers)
	${WATCHERS} eventlog:$jobid eventlog:$jobid > ewdisc2A.out &
	pidA=$! &&
	test_when_finished "kill -9 $pidA 2>/dev/null || :"
	${WATCHERS} eventlog:$jobid > ewdisc2B.out &
	pidB=$! &&
	test_when_finished "kill -9 $pidB 2>/dev/null || :" &&
	wait_watchers_eq watchers $((w+3)) &&
	wait_line ewdisc2A.out "^[01]: priority" 2 &&
	wait_line ewdisc2B.out "^0: priority" &&
	flux job info $jobid eventlog >/dev/null &&
	flux job eventlog $jobid >/dev/null &&
	flux module stats job-info >/dev/null &&
	test $(get_stat watchers) -eq $((w+3)) &&
	main_event $jobid &&
	wait_line ewdisc2A.out "^[01]: urgency" 2 &&
	wait_line ewdisc2B.out "^0: urgency" &&
	kill -9 $pidA &&
	! wait $pidA &&
	wait_watchers_eq watchers $((w+1)) &&
	main_event $jobid &&
	wait_line ewdisc2B.out "^0: urgency" 2 &&
	kill -9 $pidB &&
	! wait $pidB &&
	wait_watchers_eq watchers $w &&
	flux cancel $jobid
'

test_expect_success NO_CHAIN_LINT 'eventlog-watch: cancel from non-watcher does not affect watchers' '
	jobid=$(submit_held) &&
	w=$(get_stat watchers)
	${WATCHERS} eventlog:$jobid > ewcancel1.out &
	pid=$! &&
	test_when_finished "kill -9 $pid 2>/dev/null || :" &&
	wait_watchers_eq watchers $((w+1)) &&
	wait_line ewcancel1.out "^0: priority" &&
	${WATCH_CANCEL} job-info.eventlog-watch-cancel 1 2 3 4 5 &&
	test $(get_stat watchers) -eq $((w+1)) &&
	main_event $jobid &&
	wait_line ewcancel1.out "^0: urgency" &&
	kill -9 $pid &&
	! wait $pid &&
	wait_watchers_eq watchers $w &&
	flux cancel $jobid
'

test_expect_success NO_CHAIN_LINT 'eventlog-watch: cancel with unknown matchtag does not affect watchers' '
	jobid=$(submit_held) &&
	w=$(get_stat watchers)
	${WATCHERS} eventlog:$jobid > ewcancel2.out &
	pid=$! &&
	test_when_finished "kill -9 $pid 2>/dev/null || :" &&
	wait_watchers_eq watchers $((w+1)) &&
	wait_line ewcancel2.out "^0: priority" &&
	kill -s USR2 $pid &&
	main_event $jobid &&
	wait_line ewcancel2.out "^0: urgency" &&
	test $(get_stat watchers) -eq $((w+1)) &&
	kill -9 $pid &&
	! wait $pid &&
	wait_watchers_eq watchers $w &&
	flux cancel $jobid
'

test_expect_success NO_CHAIN_LINT 'eventlog-watch: update-watch-cancel does not cancel eventlog watch' '
	jobid=$(submit_held) &&
	w=$(get_stat watchers)
	${WATCHERS} eventlog:$jobid > ewcancel3.out &
	pid=$! &&
	test_when_finished "kill -9 $pid 2>/dev/null || :" &&
	wait_watchers_eq watchers $((w+1)) &&
	wait_line ewcancel3.out "^0: priority" &&
	echo "0 job-info.update-watch-cancel" > cancel &&
	kill -s USR1 $pid &&
	main_event $jobid &&
	wait_line ewcancel3.out "^0: urgency" &&
	test_must_fail grep "^0: done" ewcancel3.out &&
	kill -9 $pid &&
	! wait $pid &&
	wait_watchers_eq watchers $w &&
	flux cancel $jobid
'

test_expect_success NO_CHAIN_LINT 'eventlog-watch: cancel one of two watches from same client' '
	jobid=$(submit_held) &&
	w=$(get_stat watchers)
	${WATCHERS} eventlog:$jobid eventlog:$jobid > ewcancel4.out &
	pid=$! &&
	test_when_finished "kill -9 $pid 2>/dev/null || :" &&
	wait_watchers_eq watchers $((w+2)) &&
	wait_line ewcancel4.out "^[01]: priority" 2 &&
	echo 0 > cancel &&
	kill -s USR1 $pid &&
	wait_line ewcancel4.out "^0: done" &&
	wait_watchers_eq watchers $((w+1)) &&
	main_event $jobid &&
	wait_line ewcancel4.out "^1: urgency" &&
	test_must_fail grep "^0: urgency" ewcancel4.out &&
	kill -9 $pid &&
	! wait $pid &&
	wait_watchers_eq watchers $w &&
	flux cancel $jobid
'

test_expect_success NO_CHAIN_LINT 'eventlog-watch: cancel all watches from same client' '
	jobid1=$(submit_held) &&
	jobid2=$(submit_held) &&
	w=$(get_stat watchers)
	${WATCHERS} eventlog:$jobid1 eventlog:$jobid1 eventlog:$jobid2 \
		> ewcancel5.out &
	pid=$! &&
	test_when_finished "kill -9 $pid 2>/dev/null || :" &&
	wait_watchers_eq watchers $((w+3)) &&
	wait_line ewcancel5.out "^[012]: priority" 3 &&
	printf "0\n1\n2\n" > cancel &&
	kill -s USR1 $pid &&
	wait_line ewcancel5.out "^[012]: done" 3 &&
	wait_watchers_eq watchers $w &&
	kill -9 $pid &&
	! wait $pid &&
	flux cancel $jobid1 $jobid2
'

test_expect_success NO_CHAIN_LINT 'eventlog-watch: cancel immediately after watch' '
	jobid=$(submit_held) &&
	w=$(get_stat watchers) &&
	echo 0 > cancel
	${WATCHERS} eventlog:$jobid > ewcancel6.out &
	pid=$! &&
	test_when_finished "kill -9 $pid 2>/dev/null || :" &&
	wait_line ewcancel6.out "^0: started" &&
	kill -s USR1 $pid &&
	wait_line ewcancel6.out "^0: done" &&
	wait_watchers_eq watchers $w &&
	kill -9 $pid &&
	! wait $pid &&
	flux cancel $jobid
'

test_expect_success NO_CHAIN_LINT 'eventlog-watch: disconnect cleans up remaining watcher' '
	jobid1=$(submit_held) &&
	jobid2=$(submit_held) &&
	w=$(get_stat watchers)
	${WATCHERS} eventlog:$jobid1 eventlog:$jobid2 > ewdisc3.out &
	pid=$! &&
	test_when_finished "kill -9 $pid 2>/dev/null || :" &&
	wait_watchers_eq watchers $((w+2)) &&
	wait_line ewdisc3.out "^[01]: priority" 2 &&
	flux cancel $jobid1 &&
	wait_line ewdisc3.out "^0: done" &&
	wait_watchers_eq watchers $((w+1)) &&
	flux job info $jobid2 eventlog >/dev/null &&
	test $(get_stat watchers) -eq $((w+1)) &&
	kill -9 $pid &&
	! wait $pid &&
	wait_watchers_eq watchers $w &&
	flux cancel $jobid2
'

test_expect_success NO_CHAIN_LINT 'eventlog-watch: disconnect cleans up watcher after count reached zero' '
	jobid1=$(submit_held) &&
	jobid2=$(submit_held) &&
	w=$(get_stat watchers)
	${WATCHERS} --serial eventlog:$jobid1 eventlog:$jobid2 > ewdisc4.out &
	pid=$! &&
	test_when_finished "kill -9 $pid 2>/dev/null || :" &&
	wait_line ewdisc4.out "^0: priority" &&
	flux cancel $jobid1 &&
	wait_line ewdisc4.out "^0: done" &&
	wait_line ewdisc4.out "^1: priority" &&
	wait_watchers_eq watchers $((w+1)) &&
	kill -9 $pid &&
	! wait $pid &&
	wait_watchers_eq watchers $w &&
	flux cancel $jobid2
'

test_expect_success NO_CHAIN_LINT 'eventlog-watch: disconnect cleans up watcher after failed watch' '
	jobid=$(submit_held) &&
	w=$(get_stat watchers)
	${WATCHERS} eventlog:42 eventlog:$jobid > ewdisc5.out &
	pid=$! &&
	test_when_finished "kill -9 $pid 2>/dev/null || :" &&
	wait_line ewdisc5.out "^0: error" &&
	wait_line ewdisc5.out "^1: priority" &&
	wait_watchers_eq watchers $((w+1)) &&
	kill -9 $pid &&
	! wait $pid &&
	wait_watchers_eq watchers $w &&
	flux cancel $jobid
'

test_expect_success NO_CHAIN_LINT 'eventlog-watch: disconnect immediately after watch' '
	jobid=$(submit_held) &&
	w=$(get_stat watchers)
	${WATCHERS} eventlog:$jobid eventlog:$jobid > ewdisc6.out &
	pid=$! &&
	test_when_finished "kill -9 $pid 2>/dev/null || :" &&
	wait_line ewdisc6.out "^1: started" &&
	kill -9 $pid &&
	! wait $pid &&
	wait_watchers_eq watchers $w &&
	flux cancel $jobid
'

# guest watchers are tested both while waiting for the guest namespace
# to be created (held job) and while watching the guest namespace
# (running job).

test_expect_success NO_CHAIN_LINT 'guest-watch: disconnect cleans up guest watcher (running job)' '
	jobid=$(submit_running) &&
	w=$(get_stat watchers) &&
	g=$(get_stat guest_watchers)
	${WATCHERS} eventlog:$jobid:guest.exec.eventlog > gwdisc1.out &
	pid=$! &&
	test_when_finished "kill -9 $pid 2>/dev/null || :" &&
	wait_line gwdisc1.out "^0: init" &&
	wait_watchers_eq guest_watchers $((g+1)) &&
	kill -9 $pid &&
	! wait $pid &&
	wait_watchers_eq guest_watchers $g &&
	wait_watchers_eq watchers $w &&
	flux cancel $jobid
'

test_expect_success NO_CHAIN_LINT 'guest-watch: disconnect cleans up guest watcher (held job)' '
	jobid=$(submit_held) &&
	w=$(get_stat watchers) &&
	g=$(get_stat guest_watchers)
	${WATCHERS} eventlog:$jobid:guest.exec.eventlog > gwdisc2.out &
	pid=$! &&
	test_when_finished "kill -9 $pid 2>/dev/null || :" &&
	wait_watchers_eq guest_watchers $((g+1)) &&
	wait_watchers_eq watchers $((w+1)) &&
	kill -9 $pid &&
	! wait $pid &&
	wait_watchers_eq guest_watchers $g &&
	wait_watchers_eq watchers $w &&
	flux cancel $jobid
'

test_expect_success NO_CHAIN_LINT 'guest-watch: cancel guest watcher (running job)' '
	jobid=$(submit_running) &&
	w=$(get_stat watchers) &&
	g=$(get_stat guest_watchers)
	${WATCHERS} eventlog:$jobid:guest.exec.eventlog > gwcancel1.out &
	pid=$! &&
	test_when_finished "kill -9 $pid 2>/dev/null || :" &&
	wait_line gwcancel1.out "^0: init" &&
	echo 0 > cancel &&
	kill -s USR1 $pid &&
	wait_line gwcancel1.out "^0: done" &&
	wait_watchers_eq guest_watchers $g &&
	wait_watchers_eq watchers $w &&
	kill -9 $pid &&
	! wait $pid &&
	flux cancel $jobid
'

test_expect_success NO_CHAIN_LINT 'guest-watch: cancel guest watcher (held job)' '
	jobid=$(submit_held) &&
	w=$(get_stat watchers) &&
	g=$(get_stat guest_watchers)
	${WATCHERS} eventlog:$jobid:guest.exec.eventlog > gwcancel2.out &
	pid=$! &&
	test_when_finished "kill -9 $pid 2>/dev/null || :" &&
	wait_watchers_eq guest_watchers $((g+1)) &&
	echo 0 > cancel &&
	kill -s USR1 $pid &&
	wait_line gwcancel2.out "^0: done" &&
	wait_watchers_eq guest_watchers $g &&
	wait_watchers_eq watchers $w &&
	kill -9 $pid &&
	! wait $pid &&
	flux cancel $jobid
'

# The guest watch starts while the job is held, then follows the job
# into the guest namespace once it runs.
test_expect_success NO_CHAIN_LINT 'guest-watch: cancel guest watcher after job starts' '
	jobid=$(flux submit --urgency=hold \
		--setattr=system.exec.test.run_duration=600s true) &&
	w=$(get_stat watchers) &&
	g=$(get_stat guest_watchers)
	${WATCHERS} eventlog:$jobid:guest.exec.eventlog > gwcancel3.out &
	pid=$! &&
	test_when_finished "kill -9 $pid 2>/dev/null || :" &&
	wait_watchers_eq guest_watchers $((g+1)) &&
	flux job urgency $jobid default &&
	wait_line gwcancel3.out "^0: init" &&
	guest_event $jobid testev1 &&
	wait_line gwcancel3.out "^0: testev1" &&
	echo 0 > cancel &&
	kill -s USR1 $pid &&
	wait_line gwcancel3.out "^0: done" &&
	wait_watchers_eq guest_watchers $g &&
	wait_watchers_eq watchers $w &&
	kill -9 $pid &&
	! wait $pid &&
	flux cancel $jobid
'

test_expect_success NO_CHAIN_LINT 'guest-watch: cancel immediately after watch' '
	jobid=$(submit_running) &&
	w=$(get_stat watchers) &&
	g=$(get_stat guest_watchers) &&
	echo 0 > cancel
	${WATCHERS} eventlog:$jobid:guest.exec.eventlog > gwcancel4.out &
	pid=$! &&
	test_when_finished "kill -9 $pid 2>/dev/null || :" &&
	wait_line gwcancel4.out "^0: started" &&
	kill -s USR1 $pid &&
	wait_line gwcancel4.out "^0: done" &&
	wait_watchers_eq guest_watchers $g &&
	wait_watchers_eq watchers $w &&
	kill -9 $pid &&
	! wait $pid &&
	flux cancel $jobid
'

test_expect_success NO_CHAIN_LINT 'guest-watch: disconnect immediately after watch' '
	jobid=$(submit_running) &&
	w=$(get_stat watchers) &&
	g=$(get_stat guest_watchers)
	${WATCHERS} eventlog:$jobid:guest.exec.eventlog \
		eventlog:$jobid:guest.exec.eventlog > gwdisc3.out &
	pid=$! &&
	test_when_finished "kill -9 $pid 2>/dev/null || :" &&
	wait_line gwdisc3.out "^1: started" &&
	kill -9 $pid &&
	! wait $pid &&
	wait_watchers_eq guest_watchers $g &&
	wait_watchers_eq watchers $w &&
	flux cancel $jobid
'

test_expect_success NO_CHAIN_LINT 'guest-watch: disconnect from non-watcher does not affect guest watchers' '
	jobid=$(submit_running) &&
	w=$(get_stat watchers) &&
	g=$(get_stat guest_watchers)
	${WATCHERS} eventlog:$jobid:guest.exec.eventlog > gwdisc4A.out &
	pidA=$! &&
	test_when_finished "kill -9 $pidA 2>/dev/null || :"
	${WATCHERS} eventlog:$jobid:guest.exec.eventlog > gwdisc4B.out &
	pidB=$! &&
	test_when_finished "kill -9 $pidB 2>/dev/null || :" &&
	wait_line gwdisc4A.out "^0: init" &&
	wait_line gwdisc4B.out "^0: init" &&
	wait_watchers_eq guest_watchers $((g+2)) &&
	flux job eventlog -p guest.exec.eventlog $jobid >/dev/null &&
	flux job info $jobid eventlog >/dev/null &&
	flux module stats job-info >/dev/null &&
	test $(get_stat guest_watchers) -eq $((g+2)) &&
	guest_event $jobid testev1 &&
	wait_line gwdisc4A.out "^0: testev1" &&
	wait_line gwdisc4B.out "^0: testev1" &&
	kill -9 $pidA &&
	! wait $pidA &&
	wait_watchers_eq guest_watchers $((g+1)) &&
	guest_event $jobid testev2 &&
	wait_line gwdisc4B.out "^0: testev2" &&
	kill -9 $pidB &&
	! wait $pidB &&
	wait_watchers_eq guest_watchers $g &&
	wait_watchers_eq watchers $w &&
	flux cancel $jobid
'

test_expect_success NO_CHAIN_LINT 'guest-watch: cancel from non-watcher does not affect guest watchers' '
	jobid=$(submit_running) &&
	g=$(get_stat guest_watchers)
	${WATCHERS} eventlog:$jobid:guest.exec.eventlog > gwcancel5.out &
	pid=$! &&
	test_when_finished "kill -9 $pid 2>/dev/null || :" &&
	wait_line gwcancel5.out "^0: init" &&
	${WATCH_CANCEL} job-info.eventlog-watch-cancel 1 2 3 4 5 &&
	kill -s USR2 $pid &&
	echo "0 job-info.update-watch-cancel" > cancel &&
	kill -s USR1 $pid &&
	guest_event $jobid testev1 &&
	wait_line gwcancel5.out "^0: testev1" &&
	test_must_fail grep "^0: done" gwcancel5.out &&
	test $(get_stat guest_watchers) -eq $((g+1)) &&
	kill -9 $pid &&
	! wait $pid &&
	wait_watchers_eq guest_watchers $g &&
	flux cancel $jobid
'

# One client has two guest watches on the same job.  Canceling one must
# leave the other running, and the remaining watch must still be
# cleaned up on disconnect, i.e. the per-sender count was decremented
# exactly once.
test_expect_success NO_CHAIN_LINT 'guest-watch: cancel one of two guest watches from same client' '
	jobid=$(submit_running) &&
	w=$(get_stat watchers) &&
	g=$(get_stat guest_watchers)
	${WATCHERS} eventlog:$jobid:guest.exec.eventlog \
		eventlog:$jobid:guest.exec.eventlog > gwcancel8.out &
	pid=$! &&
	test_when_finished "kill -9 $pid 2>/dev/null || :" &&
	wait_line gwcancel8.out "^[01]: init" 2 &&
	wait_watchers_eq guest_watchers $((g+2)) &&
	echo 0 > cancel &&
	kill -s USR1 $pid &&
	wait_line gwcancel8.out "^0: done" &&
	wait_watchers_eq guest_watchers $((g+1)) &&
	guest_event $jobid testev1 &&
	wait_line gwcancel8.out "^1: testev1" &&
	test_must_fail grep "^0: testev1" gwcancel8.out &&
	kill -9 $pid &&
	! wait $pid &&
	wait_watchers_eq guest_watchers $g &&
	wait_watchers_eq watchers $w &&
	flux cancel $jobid
'

# One client has two guest watches on different jobs.  After one is
# canceled, the remaining one must still be cleaned up on disconnect.
test_expect_success NO_CHAIN_LINT 'guest-watch: disconnect cleans up remaining guest watcher after cancel' '
	jobid1=$(submit_running) &&
	jobid2=$(submit_running) &&
	w=$(get_stat watchers) &&
	g=$(get_stat guest_watchers)
	${WATCHERS} eventlog:$jobid1:guest.exec.eventlog \
		eventlog:$jobid2:guest.exec.eventlog > gwdisc5.out &
	pid=$! &&
	test_when_finished "kill -9 $pid 2>/dev/null || :" &&
	wait_line gwdisc5.out "^[01]: init" 2 &&
	echo 0 > cancel &&
	kill -s USR1 $pid &&
	wait_line gwdisc5.out "^0: done" &&
	wait_watchers_eq guest_watchers $((g+1)) &&
	flux job info $jobid2 eventlog >/dev/null &&
	test $(get_stat guest_watchers) -eq $((g+1)) &&
	kill -9 $pid &&
	! wait $pid &&
	wait_watchers_eq guest_watchers $g &&
	wait_watchers_eq watchers $w &&
	flux cancel $jobid1 $jobid2
'

# A cancel is checked against both watchers and guest watchers.  With
# both watch types from one client, canceling one must not affect the
# other.
test_expect_success NO_CHAIN_LINT 'guest-watch: cancel watcher and guest watcher from same client' '
	heldid=$(submit_held) &&
	runid=$(submit_running) &&
	w=$(get_stat watchers) &&
	g=$(get_stat guest_watchers)
	${WATCHERS} eventlog:$heldid eventlog:$runid:guest.exec.eventlog \
		> gwcancel6.out &
	pid=$! &&
	test_when_finished "kill -9 $pid 2>/dev/null || :" &&
	wait_line gwcancel6.out "^0: priority" &&
	wait_line gwcancel6.out "^1: init" &&
	wait_watchers_eq guest_watchers $((g+1)) &&
	wait_watchers_eq watchers $((w+2)) &&
	echo 0 > cancel &&
	kill -s USR1 $pid &&
	wait_line gwcancel6.out "^0: done" &&
	wait_watchers_eq watchers $((w+1)) &&
	test $(get_stat guest_watchers) -eq $((g+1)) &&
	guest_event $runid testev1 &&
	wait_line gwcancel6.out "^1: testev1" &&
	echo 1 > cancel &&
	kill -s USR1 $pid &&
	wait_line gwcancel6.out "^1: done" &&
	wait_watchers_eq guest_watchers $g &&
	wait_watchers_eq watchers $w &&
	kill -9 $pid &&
	! wait $pid &&
	flux cancel $heldid $runid
'

test_expect_success NO_CHAIN_LINT 'guest-watch: cancel guest watcher, watcher from same client remains' '
	heldid=$(submit_held) &&
	runid=$(submit_running) &&
	w=$(get_stat watchers) &&
	g=$(get_stat guest_watchers)
	${WATCHERS} eventlog:$heldid eventlog:$runid:guest.exec.eventlog \
		> gwcancel7.out &
	pid=$! &&
	test_when_finished "kill -9 $pid 2>/dev/null || :" &&
	wait_line gwcancel7.out "^0: priority" &&
	wait_line gwcancel7.out "^1: init" &&
	echo 1 > cancel &&
	kill -s USR1 $pid &&
	wait_line gwcancel7.out "^1: done" &&
	wait_watchers_eq guest_watchers $g &&
	wait_watchers_eq watchers $((w+1)) &&
	main_event $heldid &&
	wait_line gwcancel7.out "^0: urgency" &&
	kill -9 $pid &&
	! wait $pid &&
	wait_watchers_eq watchers $w &&
	flux cancel $heldid $runid
'

# One client has watchers of all types.  On disconnect all must be
# cleaned up, while another client watches of all types are
# unaffected.
test_expect_success NO_CHAIN_LINT 'job-info: disconnect cleans up all watcher types' '
	heldid=$(submit_held) &&
	runid=$(submit_running) &&
	w=$(get_stat watchers) &&
	g=$(get_stat guest_watchers) &&
	u=$(get_stat update_watchers)
	${WATCHERS} eventlog:$heldid eventlog:$runid:guest.exec.eventlog \
		update:$heldid:jobspec > alldisc1A.out &
	pidA=$! &&
	test_when_finished "kill -9 $pidA 2>/dev/null || :"
	${WATCHERS} eventlog:$heldid eventlog:$runid:guest.exec.eventlog \
		update:$heldid:jobspec > alldisc1B.out &
	pidB=$! &&
	test_when_finished "kill -9 $pidB 2>/dev/null || :" &&
	for f in alldisc1A.out alldisc1B.out; do
		wait_line $f "^0: priority" &&
		wait_line $f "^1: init" &&
		wait_line $f "^2: .*duration" || return 1
	done &&
	wait_watchers_eq guest_watchers $((g+2)) &&
	wait_watchers_eq update_watchers $((u+2)) &&
	kill -9 $pidA &&
	! wait $pidA &&
	wait_watchers_eq guest_watchers $((g+1)) &&
	wait_watchers_eq update_watchers $((u+1)) &&
	main_event $heldid &&
	guest_event $runid testev1 &&
	flux update $heldid duration=100s &&
	wait_line alldisc1B.out "^0: urgency" &&
	wait_line alldisc1B.out "^1: testev1" &&
	wait_line alldisc1B.out "^2: .*100.0" &&
	kill -9 $pidB &&
	! wait $pidB &&
	wait_watchers_eq guest_watchers $g &&
	wait_watchers_eq update_watchers $u &&
	wait_watchers_eq watchers $w &&
	flux cancel $heldid $runid
'

#
# shell.init service name check
#

# Usage: shell_init_job SERVICE_JSON
# Run a test exec job (no job shell) and append a shell.init event with
# context SERVICE_JSON to its exec eventlog.  Print the jobid.
shell_init_job() {
	local id=$(flux submit --wait-event=start \
		--setattr=system.exec.test.run_duration=60s true) &&
	flux kvs eventlog append --namespace=$(flux job namespace $id) \
		exec.eventlog shell.init "$1" &&
	echo $id
}
test_expect_success 'job-info: append shell.init with invalid service name' '
	badid=$(shell_init_job "{\"service\":\"shutdown\"}")
'
test_expect_success 'job-info: watch fails on invalid shell.init (running)' '
	test_must_fail fj_wait_event -p exec $badid shell.init 2>badsvc1.err &&
	test_debug "cat badsvc1.err" &&
	grep "invalid service name" badsvc1.err
'
test_expect_success 'job-info: watch fails on invalid shell.init (inactive)' '
	flux cancel $badid &&
	fj_wait_event $badid clean &&
	test_must_fail fj_wait_event -p exec $badid shell.init 2>badsvc2.err &&
	test_debug "cat badsvc2.err" &&
	grep "invalid service name" badsvc2.err
'
test_expect_success 'job-info: watch fails on service with wrong userid' '
	id=$(shell_init_job "{\"service\":\"$(id -u)1-shell-x\"}") &&
	test_when_finished "flux cancel $id" &&
	test_must_fail fj_wait_event -p exec $id shell.init 2>badsvc3.err &&
	test_debug "cat badsvc3.err" &&
	grep "invalid service name" badsvc3.err
'
test_expect_success 'job-info: watch fails on shell.init without service' '
	id=$(shell_init_job "{\"leader-rank\":0}") &&
	test_when_finished "flux cancel $id" &&
	test_must_fail fj_wait_event -p exec $id shell.init 2>badsvc4.err &&
	test_debug "cat badsvc4.err" &&
	grep "invalid service name" badsvc4.err
'
test_expect_success 'job-info: watch works on service with job userid prefix' '
	id=$(shell_init_job "{\"service\":\"$(id -u)-shell-x\"}") &&
	test_when_finished "flux cancel $id" &&
	fj_wait_event -p exec $id shell.init
'
test_expect_success 'job-info: watch works on valid shell.init' '
	goodid=$(flux submit --wait-event=start true) &&
	fj_wait_event -p exec $goodid shell.init &&
	fj_wait_event $goodid clean &&
	fj_wait_event -p exec $goodid shell.init
'

#
# stats & corner cases
#

test_expect_success 'job-info stats works' '
	flux module stats --parse watchers job-info &&
	flux module stats --parse guest_watchers job-info
'

test_expect_success 'eventlog-watch request with empty payload fails with EPROTO(71)' '
	${RPC} job-info.eventlog-watch 71 </dev/null
'

test_expect_success 'eventlog-watch request with invalid flags fails with EPROTO(71)' '
	echo "{\"id\":42, \"path\":\"foobar\", \"flags\":499}" \
		| ${RPC_STREAM} job-info.eventlog-watch 71 "invalid flag"
'
test_expect_success 'eventlog-watch request non-streaming fails with EPROTO(71)' '
	echo "{\"id\":42, \"path\":\"foobar\", \"flags\":0}" \
		| ${RPC} job-info.eventlog-watch 71
'
# Simulate guest watcher racing guest namespace removal
# N.B. FLUX_JOB_EVENT_WATCH_WAITCREATE = 1
# N.B. This test uses internal-only `"guest": true` flag, which should not be
# used by public users of this interface.
test_expect_success 'guest eventlog-watch w/ WAITCREATE of removed namespace fails with ENOTSUP(95)' '
	jobid=$(submit_job) &&
	id=$(flux job id $jobid) &&
	echo "{\"id\":$id, \"path\":\"output\", \"guest\":true, \"flags\":1}" \
		| run_timeout 30 ${RPC_STREAM} job-info.eventlog-watch 95
'

test_done
