#!/bin/sh
# ci=system

test_description='Test flux systemd monitoring'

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

mkdir -p config
cat >config/config.toml <<EOT
[systemd]
enable = true
[exec]
service = "sdexec"
EOT

test_under_flux 1 full --config-path=$(pwd)/config -Slog-stderr-level=1

testname="t2413-$$"

groups="flux python ${SHARNESS_TEST_SRCDIR}/scripts/groups.py"

cleanup test_stop_systemd_units shell-${testname}

# Usage: start test unit NAME (without service suffix)
start_test_unit() {
        local sleep=$(which sleep)
        flux exec \
            --service sdexec \
            --setopt SDEXEC_NAME="$1.service" \
            $sleep 3600 &
}
# Usage: stop_test_unit NAME (without service suffix)
stop_test_unit() {
        systemctl --user stop $1
}
# Usage: wait_for_none MAXSEC
wait_for_none() {
        local retry=$(($1*10))
        while ! flux module stats sdmon | jq -e ".units == []"; do
            sleep 0.1
            retry=$(($retry-1))
            test $retry -gt 0 || exit 1
        done
}
# Usage: wait_for_some MAXSEC
wait_for_some() {
        local retry=$(($1*10))
        while flux module stats sdmon | jq -e ".units == []"; do
            sleep 0.1
            retry=$(($retry-1))
            test $retry -gt 0 || exit 1
        done
}

test_expect_success 'stop sdmon' '
        flux module remove sdmon
'
test_expect_success 'flux module load sdmon fails on unknown module option' '
        test_must_fail flux module load sdmon unknown
'
test_expect_success 'load sdmon with restrictive glob' '
        flux module load sdmon usr_glob="*shell-${testname}*"
'
test_expect_success 'wait for sdmon.online group' '
	run_timeout 30 $groups waitfor --count=1 sdmon.online
'
test_expect_success 'wait for online resource event' '
	run_timeout 30 flux resource eventlog --wait=online
'
test_expect_success 'start a test unit that looks like a job shell' '
	start_test_unit shell-${testname}
'
test_expect_success 'wait for module stats to show test unit' '
        wait_for_some 30
'
test_expect_success 'clear dmesg, then reload sdmon, resource, sched-simple' '
	flux dmesg -C &&
	flux module remove sched-simple &&
	flux module remove resource &&
	flux module reload sdmon usr_glob="*shell-${testname}*" &&
	flux module load resource &&
	flux module load sched-simple
'
test_expect_success 'flux resource status reports the node dirty' '
	test_wait_until -i 300 \
	    "test \"\$(flux resource status -s dirty -no {ranks})\" = 0"
'
test_expect_success 'a dirty node is not reported offline' '
	test -z "$(flux resource status -s offline -no {ranks})" &&
	flux resource status -s dirty -no "{state} {up.ascii}" >dirty-up.out &&
	test_debug "cat dirty-up.out" &&
	test "$(cat dirty-up.out)" = "dirty y"
'
test_expect_success 'stop test unit' '
	stop_test_unit shell-${testname}
'
test_expect_success 'wait for module stats to show nothing' '
        wait_for_none 30
'
test_expect_success 'wait for online resource event' '
	run_timeout 30 flux resource eventlog --wait=online
'
test_expect_success 'the node is no longer dirty' '
	test -z "$(flux resource status -s dirty -no {ranks})"
'
test_expect_success 'unloading sdmon makes the node dirty' '
	flux module remove sdmon &&
	test_wait_until -i 300 \
	    "test \"\$(flux resource status -s dirty -no {ranks})\" = 0"
'
test_expect_success 'reloading sdmon clears dirty' '
	flux module load sdmon usr_glob="*shell-${testname}*" &&
	test_wait_until -i 300 \
	    "test -z \"\$(flux resource status -s dirty -no {ranks})\""
'
test_expect_success 'unit cleanup was logged' '
	flux dmesg -H >dmesg.out &&
	grep "shell-${testname}.service needs cleanup" dmesg.out &&
	grep "cleanup complete" dmesg.out
'
test_done
