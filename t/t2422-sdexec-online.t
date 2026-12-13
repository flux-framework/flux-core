#!/bin/sh
# ci=system

test_description='Test that sdexec holds a node offline until it is clean'

. $(dirname $0)/sharness.sh

if ! flux version | grep systemd; then
	skip_all="flux was not built with systemd"
	test_done
fi
if ! systemctl --user show --property Version; then
	skip_all="user systemd is not running"
	test_done
fi
if ! busctl --user status >/dev/null; then
	skip_all="user dbus is not running"
	test_done
fi
if ! busctl status >/dev/null; then
	skip_all="system dbus is not running"
	test_done
fi
if ! command -v systemd-run >/dev/null; then
	skip_all="systemd-run is not available"
	test_done
fi
if ! test_flux_security_version 0.14.0; then
	skip_all="requires flux-security >= v0.14, got ${FLUX_SECURITY_VERSION}"
	test_done
fi

test_under_flux 1 minimal -Slog-stderr-level=1

sdexec="flux exec --service sdexec"
wait="flux sproc wait --service sdexec"
kill="flux sproc kill --service sdexec"
ps="flux sproc ps --service sdexec"
groups="flux python ${SHARNESS_TEST_SRCDIR}/scripts/groups.py"

sleep=$(which sleep)

# Every unit sdexec creates ends with this instance's suffix, so a unit
# seeded with it looks like one left behind by a previous incarnation.
# This broker does not share its node, so there is no rank in the suffix.
iname=$(flux getattr jobid-path | sed -e "s|^/||" -e "s|/|-|g")
orphan="t2422-orphan"
ounit="${orphan}:${iname}"

# System instance monitoring is restricted to a glob that matches nothing,
# so flux units on the host (or from other tests) cannot interfere.
sys_glob="sys_glob=flux-t2422-nomatch-*"

# To test system instance monitoring without privilege, sdexec is pointed
# at the user instance through sdbus, and a stand-in housekeeping unit is
# run there.  The PID keeps the name unique among parallel tests.
hkunit="flux-housekeeping@t2422-$$.service"
sys_user="sys_service=sdbus sys_glob=flux-housekeeping@t2422-$$*"

recdir=$(pwd)/records

cleanup "systemctl --user stop ${ounit}.service 2>/dev/null || :"
cleanup "systemctl --user stop ${hkunit} 2>/dev/null || :"

# Usage: online_stat
online_stat() {
	flux module stats sdexec | jq -e .online
}
# Usage: wait_for_sysunits COUNT
wait_for_sysunits() {
	retries=0
	while ! flux module stats sdexec | jq -e ".sysunits | length == $1"; do
		retries=$(($retries+1))
		test $retries -eq 300 && return 1 # max 300 * 0.1s = 30s
		sleep 0.1
	done
}
# Usage: wait_for_dmesg PATTERN
wait_for_dmesg() {
	retries=0
	while ! flux dmesg | grep -q "$1"; do
		retries=$(($retries+1))
		test $retries -eq 300 && return 1 # max 300 * 0.1s = 30s
		sleep 0.1
	done
}
# Usage: wait_for_ps_state LABEL STATE
wait_for_ps_state() {
	retries=0
	while ! $ps -no "{state} {label}" | grep -q "^$2 $1$"; do
		retries=$(($retries+1))
		test $retries -eq 300 && return 1 # max 300 * 0.1s = 30s
		sleep 0.1
	done
}

test_expect_success 'configure a private record directory' '
	mkdir -p $recdir &&
	cat >systemd.toml <<-EOF &&
	[systemd]
	sdexec-record-dir = "$recdir"
	EOF
	flux config load <systemd.toml
'
test_expect_success 'load sdbus modules' '
	flux module load sdbus &&
	flux module load --name sdbus-sys sdbus system
'
test_expect_success 'sdexec fails to load with an unknown option' '
	test_must_fail flux module load sdexec unknown
'
test_expect_success 'load sdexec on a clean node' '
	flux module load sdexec $sys_glob
'
test_expect_success 'sdexec joins sdexec.online' '
	run_timeout 30 $groups waitfor --count=1 sdexec.online &&
	online_stat
'
test_expect_success 'module stats lists no system units' '
	flux module stats sdexec | jq -e ".sysunits == []"
'
test_expect_success 'a unit started by this sdexec does not block online' '
	$sdexec --bg --waitable --label=fresh $sleep 300 &&
	wait_for_ps_state fresh R &&
	flux module reload sdexec $sys_glob &&
	wait_for_ps_state fresh R &&
	$kill 15 fresh &&
	test_expect_code 143 $wait fresh
'
test_expect_success 'unloading sdexec leaves sdexec.online' '
	flux module remove sdexec &&
	run_timeout 30 $groups waitfor --count=0 sdexec.online
'
test_expect_success 'seed a leftover unit' '
	systemd-run --user --unit="${ounit}.service" \
	    --service-type=simple $sleep 300 &&
	systemctl --user is-active "${ounit}.service"
'
test_expect_success 'clear dmesg and load sdexec' '
	flux dmesg -C &&
	flux module load sdexec $sys_glob &&
	wait_for_ps_state $orphan R
'
test_expect_success 'the unclaimed leftover holds the node offline' '
	test_must_fail online_stat &&
	$groups get sdexec.online >members.out &&
	test_debug "cat members.out" &&
	test "$(cat members.out)" = ""
'
test_expect_success 'the leftover was logged' '
	flux dmesg -H >dmesg1.out &&
	grep "${ounit}.service needs cleanup" dmesg1.out &&
	grep "node is dirty until cleanup is complete" dmesg1.out
'
# A waiter on a recovered unit is taken to be a job reclaiming it, so the
# node may come online while the unit keeps running.
test_expect_success 'attaching a waiter to the leftover brings the node online' '
	$wait $orphan >wait.out 2>&1 &
	echo $! >wait.pid &&
	run_timeout 30 $groups waitfor --count=1 sdexec.online &&
	online_stat &&
	systemctl --user is-active "${ounit}.service"
'
test_expect_success 'the waiter collects the leftover status' '
	$kill 15 $orphan &&
	test_expect_code 143 wait $(cat wait.pid)
'
test_expect_success 'seed another leftover and reload sdexec' '
	systemd-run --user --unit="${ounit}.service" \
	    --service-type=simple $sleep 300 &&
	flux dmesg -C &&
	flux module reload sdexec $sys_glob &&
	wait_for_ps_state $orphan R &&
	test_must_fail online_stat
'
test_expect_success 'stopping the leftover brings the node online' '
	systemctl --user stop "${ounit}.service" &&
	run_timeout 30 $groups waitfor --count=1 sdexec.online &&
	online_stat &&
	flux dmesg -H >dmesg2.out &&
	grep "cleanup complete - node is online" dmesg2.out
'
test_expect_success 'sdexec fails to load if sys_service is not loaded' '
	flux module remove sdexec &&
	test_must_fail flux module load sdexec sys_service=nosuchservice
'
test_expect_success 'load sdexec monitoring "system" units on the user bus' '
	flux module load sdexec $sys_user &&
	run_timeout 30 $groups waitfor --count=1 sdexec.online &&
	flux module stats sdexec | jq -e ".sysunits == []"
'
test_expect_success 'a housekeeping unit that starts later is listed' '
	systemd-run --user --unit=${hkunit} --service-type=simple $sleep 300 &&
	wait_for_sysunits 1 &&
	flux module stats sdexec >stats1.json &&
	jq -e ".sysunits[0].name == \"${hkunit}\"" stats1.json &&
	jq -e ".sysunits[0].state == \"active.running\"" stats1.json
'
test_expect_success 'it does not take an online node offline' '
	online_stat &&
	jq -e ".strays == []" stats1.json
'
test_expect_success 'it is no longer listed once it stops' '
	systemctl --user stop ${hkunit} &&
	wait_for_sysunits 0
'
test_expect_success 'a housekeeping unit that is running holds the node' '
	systemd-run --user --unit=${hkunit} --service-type=simple $sleep 300 &&
	flux dmesg -C &&
	flux module reload sdexec $sys_user &&
	wait_for_sysunits 1 &&
	test_must_fail online_stat
'
test_expect_success 'it is listed as a stray and logged' '
	flux module stats sdexec | jq -e ".strays == [\"${hkunit}\"]" &&
	flux dmesg -H >dmesg3.out &&
	grep "${hkunit} needs cleanup" dmesg3.out
'
test_expect_success 'monitoring restarts when sdbus reconnects' '
	flux dmesg -C &&
	flux python -c "import flux; flux.Flux().rpc(\"sdbus.reconnect\").get()" &&
	wait_for_dmesg "restarting system unit monitor" &&
	wait_for_sysunits 1 &&
	test_must_fail online_stat
'
test_expect_success 'stopping it brings the node online' '
	systemctl --user stop ${hkunit} &&
	run_timeout 30 $groups waitfor --count=1 sdexec.online &&
	online_stat &&
	flux module stats sdexec | jq -e ".sysunits == [] and .strays == []"
'
test_expect_success 'remove modules' '
	flux module remove sdexec &&
	flux module remove sdbus-sys &&
	flux module remove sdbus
'
test_done
