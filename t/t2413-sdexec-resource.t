#!/bin/sh
# ci=system

test_description='Test that resource holds back nodes sdexec has not cleared'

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

groups="flux python ${SHARNESS_TEST_SRCDIR}/scripts/groups.py"
sleep=$(which sleep)

# A unit carrying this instance's unit name suffix looks to sdexec like one
# left behind by a previous broker.
iname=$(flux getattr jobid-path | sed -e "s|^/||" -e "s|/|-|g")
ounit="t2413-orphan:${iname}"

cleanup "systemctl --user stop ${ounit}.service 2>/dev/null || :"

test_expect_success 'sdexec.online and broker.online are populated' '
	run_timeout 30 $groups waitfor --count=1 sdexec.online &&
	run_timeout 30 $groups waitfor --count=1 broker.online
'
test_expect_success 'wait for online resource event' '
	run_timeout 30 flux resource eventlog --wait=online
'
test_expect_success 'unloading sdexec takes the node offline' '
	flux module remove sdexec &&
	run_timeout 30 flux resource eventlog --wait=offline
'
test_expect_success 'a node without sdexec is reported dirty, not offline' '
	test "$(flux resource status -s dirty -no {ranks})" = "0" &&
	test -z "$(flux resource status -s offline -no {ranks})"
'
test_expect_success 'seed a unit that looks left over from a previous broker' '
	systemd-run --user --unit="${ounit}.service" \
	    --service-type=simple $sleep 300 &&
	systemctl --user is-active "${ounit}.service"
'
# Restrict system instance monitoring to a glob that matches nothing, so
# flux units on the host cannot affect the result.
test_expect_success 'clear dmesg and load sdexec' '
	flux dmesg -C &&
	flux module load sdexec sys_glob=flux-t2413-nomatch-*
'
test_expect_success 'the node is not available while the leftover runs' '
	test_wait_until -i 300 \
	    "flux module stats sdexec | jq -e \".procs | length > 0\"" &&
	test -z "$(flux resource status -s avail -no {ranks})"
'
test_expect_success 'flux resource status reports the node dirty' '
	flux resource status -s dirty -no {ranks} >dirty.out &&
	test_debug "cat dirty.out" &&
	test "$(cat dirty.out)" = "0"
'
test_expect_success 'module stats lists the leftover as a stray' '
	flux module stats sdexec | jq -r ".strays[]" >strays.out &&
	test_debug "cat strays.out" &&
	echo "${ounit}.service" >strays.expected &&
	test_cmp strays.expected strays.out
'
test_expect_success 'the leftover was logged' '
	flux dmesg -H >dmesg.out &&
	grep "${ounit}.service needs cleanup" dmesg.out
'
test_expect_success 'stop the leftover' '
	systemctl --user stop "${ounit}.service"
'
test_expect_success 'the node comes back online' '
	run_timeout 30 $groups waitfor --count=1 sdexec.online &&
	test_wait_until -i 300 \
	    "test \"\$(flux resource status -s avail -no {ranks})\" = 0" &&
	flux dmesg -H | grep "cleanup complete - node is online"
'
test_expect_success 'the node is no longer dirty and has no strays' '
	test -z "$(flux resource status -s dirty -no {ranks})" &&
	flux module stats sdexec | jq -e ".strays == []"
'
# A subinstance does not wait for flux units of the systemd system instance,
# which on a shared node may belong to other jobs.  To check this without
# privilege, its sdexec is pointed at a stand-in housekeeping unit on the
# user instance.  The PID keeps the name unique among parallel tests.
hkunit="flux-housekeeping@t2413-$$.service"
cleanup "systemctl --user stop ${hkunit} 2>/dev/null || :"

test_expect_success 'create subinstance test script' '
	cat >subinstance.sh <<-EOF &&
	#!/bin/sh -e
	if flux module list | grep sdbus-sys; then exit 1; fi
	flux module reload sdexec \
	    sys_service=sdbus sys_glob=flux-housekeeping@t2413-$$*
	timeout 30 $groups waitfor --count=1 sdexec.online
	flux module stats sdexec | jq -e ".sysunits == [] and .strays == []"
	EOF
	chmod +x subinstance.sh
'
test_expect_success 'start a stand-in housekeeping unit' '
	systemd-run --user --unit=${hkunit} --service-type=simple $sleep 300 &&
	systemctl --user is-active ${hkunit}
'
test_expect_success 'a subinstance does not load sdbus-sys or wait for it' '
	run_timeout 60 flux alloc -N1 --conf=systemd.enable=true \
	    ./subinstance.sh
'
test_expect_success 'stop the stand-in housekeeping unit' '
	systemctl --user stop ${hkunit}
'
test_done
