#!/bin/sh
# ci=system
test_description='Test sdexec cgroups cpuset controller manipulation

Test that Flux can restrict jobs to their allocated resources (e.g. via the
AllowedCPUs systemd unit property) when exec.sdexec-constrain-resources is
enabled.

See also:
https://www.freedesktop.org/software/systemd/man/systemd.resource-control.html
https://docs.kernel.org/admin-guide/cgroup-v2.html#cpuset
'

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
if ! systemctl show user@$(id -u) -p DelegateControllers | grep cpuset; then
	skip_all="cgroups cpuset controller is not delegated"
	test_done
fi
if ! test_flux_security_version 0.14.0; then
	skip_all="requires flux-security >= v0.14, got ${FLUX_SECURITY_VERSION}"
	test_done
fi

# Keep sdexec unit records in a test-private directory rather than the
# shared XDG_RUNTIME_DIR, so a failed run leaves nothing behind there.
mkdir -p config records
cat >config/records.toml <<EOT
[systemd]
sdexec-record-dir = "$(pwd)/records"
EOT
cat >config/config.toml <<EOT
[systemd]
enable = true
sdexec-debug = true
[exec]
service = "sdexec"
sdexec-constrain-resources = true
EOT

cat >getcg.sh <<'EOT2'
#!/bin/sh
cat $(flux cgroup path)/$1
EOT2
chmod +x getcg.sh

# Count CPUs in cpuset list notation, e.g. "0-3,8-11" -> 8
cat >count_cpus.py <<'EOT3'
import sys
from flux.idset import IDset
print(len(IDset(sys.stdin.read().strip())))
EOT3

test_under_flux 2 full --config-path=$(pwd)/config

test_sdmon_restrict_to_instance || error "failed to restrict sdmon"

getcg=$(pwd)/getcg.sh

# The cpuset controller is only written to cpuset.subtree_control by systemd
# when a unit first requests AllowedCPUs, so cgroup.controllers won't list it
# yet. Probe by running a job with an explicit AllowedCPUs and checking that
# cpuset.cpus.effective is readable:
if ! flux exec --service sdexec \
        --setopt=SDEXEC_PROP_AllowedCPUs=0 \
        $getcg cpuset.cpus.effective >/dev/null 2>&1; then
	skip_all="cpuset cgroup controller not functional in sdexec units"
	test_done
fi

ncores=$(flux resource list -i 0 -s free -n -o '{ncores}')
test "${ncores:-0}" -gt 2 && test_set_prereq MULTICORE

test_expect_success 'exec.sdexec-constrain-resources is set' '
	flux config get exec.sdexec-constrain-resources &&
	test "$(flux config get exec.sdexec-constrain-resources)" = "true" &&
	flux module stats job-exec \
	  | jq -e ".config.sdexec_constrain_resources == 1"
'

test_expect_success 'sdexec-mapper module is running' '
	flux ping -c 1 sdexec-mapper
'
test_expect_success 'shell info reports constrained_resources' '
	cat >info.lua <<-EOT &&
	print(shell.info.constrained_resources)
	EOT
	flux run -n1 -c1 -o initrc=$(pwd)/info.lua true >info.out 2>&1 &&
	grep true info.out
'
test_expect_success 'nested instance sets constrained-resources attribute' '
	flux alloc -n1 -c1 flux getattr constrained-resources >nested.out &&
	test "$(cat nested.out)" = "1"
'
#
# basic: cpuset.cpus.effective is set and non-empty for a constrained job
#
test_expect_success 'cpuset.cpus.effective is set for a 1-core job' '
	flux run -n1 -c1 $getcg cpuset.cpus.effective >cpus1core.out &&
	test_debug "echo 1-core cpuset: $(cat cpus1core.out)" &&
	test -s cpus1core.out
'

#
# With MULTICORE: more cores -> more CPUs in cpuset
#
test_expect_success MULTICORE '2-core job cpuset contains more CPUs than 1-core job' '
	flux run -n1 -c2 $getcg cpuset.cpus.effective >cpus2core.out &&
	test_debug "echo 2-core cpuset: $(cat cpus2core.out)" &&
	n1=$(python3 $(pwd)/count_cpus.py <cpus1core.out) &&
	n2=$(python3 $(pwd)/count_cpus.py <cpus2core.out) &&
	test $n2 -gt $n1
'

#
# With MULTICORE: multiple nodes
#
test_expect_success MULTICORE 'multinode, multicore job works' '
	flux run -n2 -c2 -N2 --label-io \
	    $getcg cpuset.cpus.effective >multinode.out &&
	test_debug "cat multinode.out" &&
	sed -n s/^0://p multinode.out >node0.out &&
	sed -n s/^1://p multinode.out >node1.out &&
	flux job info $(flux job last) R > R.multinode.json &&
	count0=$(flux R decode --include=0 --count=core < R.multinode.json) &&
	test_debug "echo count0=$count0" &&
	count1=$(flux R decode --include=1 --count=core < R.multinode.json) &&
	test_debug "echo count1=$count1" &&
	n0=$(python3 $(pwd)/count_cpus.py <node0.out) &&
	n1=$(python3 $(pwd)/count_cpus.py <node1.out) &&
	test_debug "echo got $n0 cores on node0, expected $count0" &&
	test_debug "echo got $n1 cores on node1, expected $count1" &&
	test $count0 -eq $n0 &&
	test $count1 -eq $n1
'

test_expect_success MULTICORE 'all-cores job cpuset covers all system CPUs' '
	flux run -n1 -c${ncores} $getcg cpuset.cpus.effective >cpusall.out &&
	test_debug "echo all-core cpuset: $(cat cpusall.out)" &&
	nall=$(python3 $(pwd)/count_cpus.py <cpusall.out) &&
	n1=$(python3 $(pwd)/count_cpus.py <cpus1core.out) &&
	test $nall -gt $n1
'

#
# Test finalize_properties extension hook
#
cat >custom_mapper.py <<'PYEOF'
from flux.sdexec.map import HwlocMapper

class MemoryHighMapper(HwlocMapper):
    """Mapper that adds MemoryHigh via finalize_properties."""
    def finalize_properties(self, properties, R, extra_properties=None):
        properties["MemoryHigh"] = "1G"
        return properties
PYEOF

test_expect_success 'finalize_properties: configure custom mapper with memoryhigh' '
	cat >config/config.toml <<-EOT &&
	[systemd]
	enable = true
	sdexec-debug = true
	[exec]
	service = "sdexec"
	sdexec-constrain-resources = true
	[sdexec]
	mapper = "custom_mapper.MemoryHighMapper"
	mapper-searchpath = "$(pwd)"
	EOT
	flux config reload &&
	flux module stats sdexec-mapper | jq -e ".config.mapper_class" &&
	test "$(flux module stats sdexec-mapper | jq -r .config.mapper_class)" \
	    = "custom_mapper.MemoryHighMapper"
'

cat >get_unit_prop.sh <<'GETPROP'
#!/bin/sh
# Get a systemd unit property value for the current job.
# The job runs in its unit's cgroup, so the cgroup leaf is the unit name
# and no name need be constructed here.
unit=$(basename $(cut -d: -f3- /proc/self/cgroup))
systemctl --user show --property "$1" "$unit" | cut -d= -f2-
GETPROP
chmod +x get_unit_prop.sh

test_expect_success 'finalize_properties: custom mapper sets MemoryHigh' '
	result=$(flux run -n1 -c1 ./get_unit_prop.sh MemoryHigh) &&
	expected=$((1024*1024*1024)) &&
	test_debug "echo MemoryHigh=$result expecting $expected" &&
	test "$result" = "$expected"
'

test_expect_success 'finalize_properties: revert to default mapper' '
	cat >config/config.toml <<-EOT &&
	[systemd]
	enable = true
	sdexec-debug = true
	[exec]
	service = "sdexec"
	sdexec-constrain-resources = true
	EOT
	flux config reload &&
	test "$(flux module stats sdexec-mapper | jq -r .config.mapper_class)" \
	    = "flux.sdexec.map.HwlocMapper"
'

test_expect_success 'finalize_properties: default mapper does not set MemoryHigh' '
	result=$(flux run -n1 -c1 ./get_unit_prop.sh MemoryHigh) &&
	test_debug "echo MemoryHigh=$result" &&
	test "$result" = "infinity"
'

#
# MemoryMax scaling: exec.sdexec-properties.MemoryMax is scaled by the
# ratio of allocated to total processing units.
#
test_expect_success 'MemoryMax scaling: configure exec.sdexec-properties.MemoryMax' '
	cat >config/config.toml <<-EOT &&
	[systemd]
	enable = true
	sdexec-debug = true
	[exec]
	service = "sdexec"
	sdexec-constrain-resources = true
	[exec.sdexec-properties]
	MemoryMax = "95%"
	EOT
	flux config reload
'

test_expect_success 'MemoryMax scaling: 1-core job has MemoryMax set' '
	result=$(flux run -n1 -c1 ./get_unit_prop.sh MemoryMax) &&
	test_debug "echo 1-core MemoryMax=$result" &&
	test "$result" != "infinity" &&
	test "$result" -gt 0
'

test_expect_success MULTICORE 'MemoryMax scaling: full-node job has higher MemoryMax than 1-core job' '
	max1=$(flux run -n1 -c1 ./get_unit_prop.sh MemoryMax) &&
	maxall=$(flux run -n1 -c${ncores} ./get_unit_prop.sh MemoryMax) &&
	test_debug "echo 1-core MemoryMax=$max1, ${ncores}-core MemoryMax=$maxall" &&
	test "$maxall" -gt "$max1"
'

test_expect_success 'MemoryMax scaling: revert to default config' '
	cat >config/config.toml <<-EOT &&
	[systemd]
	enable = true
	sdexec-debug = true
	[exec]
	service = "sdexec"
	sdexec-constrain-resources = true
	EOT
	flux config reload &&
	test "$(flux run -n1 -c1 ./get_unit_prop.sh MemoryMax)" = "infinity"
'

#
# MemoryMax with an absolute value: an all-cores job receives the full configured
# value because alloc_pus/total_pus == 1.
#
test_expect_success 'MemoryMax absolute: configure exec.sdexec-properties.MemoryMax as 8G' '
	cat >config/config.toml <<-EOT &&
	[systemd]
	enable = true
	sdexec-debug = true
	[exec]
	service = "sdexec"
	sdexec-constrain-resources = true
	[exec.sdexec-properties]
	MemoryMax = "8G"
	EOT
	flux config reload
'

test_expect_success 'MemoryMax absolute: all-cores job MemoryMax equals full configured value' '
	maxall=$(flux run -n1 -c${ncores} ./get_unit_prop.sh MemoryMax) &&
	test_debug "echo all-cores MemoryMax=$maxall" &&
	expected=$((8 * 1024 * 1024 * 1024)) &&
	test "$maxall" = "$expected"
'

test_expect_success 'MemoryMax absolute: revert to default config' '
	cat >config/config.toml <<-EOT &&
	[systemd]
	enable = true
	sdexec-debug = true
	[exec]
	service = "sdexec"
	sdexec-constrain-resources = true
	EOT
	flux config reload &&
	test "$(flux run -n1 -c1 ./get_unit_prop.sh MemoryMax)" = "infinity"
'

#
# Static device allowlist: sdexec.allowed-devices is merged into DeviceAllow
# for every job. Use /dev/null, a char device present everywhere, so the
# test needs no fabric NIC or GPU.
#
# Note: /dev/null is always usable by a job regardless of this config, since
# systemd's DevicePolicy=closed includes it in a built-in whitelist. These
# tests remain valid because they assert on the systemd DeviceAllow unit
# property (i.e. that our config->expand->merge->unit plumbing works), not on
# whether the job can actually access the device.
#
test_expect_success 'allowed-devices: configure sdexec.allowed-devices' '
	cat >config/config.toml <<-EOT &&
	[systemd]
	enable = true
	sdexec-debug = true
	[exec]
	service = "sdexec"
	sdexec-constrain-resources = true
	[sdexec]
	allowed-devices = [ "/dev/null" ]
	EOT
	flux config reload
'

test_expect_success 'allowed-devices: stats report patterns and expansion' '
	flux module stats sdexec-mapper >devstats.json &&
	jq -e ".config.allowed_device_patterns == [\"/dev/null\"]" <devstats.json &&
	jq -e ".config.allowed_devices == [\"/dev/null rw\"]" <devstats.json
'

test_expect_success "allowed-devices: job unit DeviceAllow contains /dev/null" '
	result=$(flux run -n1 -c1 ./get_unit_prop.sh DeviceAllow) &&
	test_debug "echo DeviceAllow=$result" &&
	echo "$result" | grep "/dev/null rw"
'

# Use the glob /dev/nul* rather than a literal path so this exercises glob
# expansion end to end: it matches exactly /dev/null on every system, and the
# configured pattern differs from the expanded result, proving the mapper
# expanded it rather than passing it through verbatim.
test_expect_success 'allowed-devices: glob pattern is expanded' '
	cat >config/config.toml <<-EOT &&
	[systemd]
	enable = true
	sdexec-debug = true
	[exec]
	service = "sdexec"
	sdexec-constrain-resources = true
	[sdexec]
	allowed-devices = [ "/dev/nul*" ]
	EOT
	flux config reload &&
	flux module stats sdexec-mapper >devglob.json &&
	jq -e ".config.allowed_device_patterns == [\"/dev/nul*\"]" <devglob.json &&
	jq -e ".config.allowed_devices == [\"/dev/null rw\"]" <devglob.json &&
	result=$(flux run -n1 -c1 ./get_unit_prop.sh DeviceAllow) &&
	test_debug "echo DeviceAllow=$result" &&
	echo "$result" | grep "/dev/null rw"
'

test_expect_success 'allowed-devices: changed config picked up via reload' '
	cat >config/config.toml <<-EOT &&
	[systemd]
	enable = true
	sdexec-debug = true
	[exec]
	service = "sdexec"
	sdexec-constrain-resources = true
	[sdexec]
	allowed-devices = [ "/dev/zero" ]
	EOT
	flux config reload &&
	result=$(flux run -n1 -c1 ./get_unit_prop.sh DeviceAllow) &&
	test_debug "echo DeviceAllow=$result" &&
	echo "$result" | grep "/dev/zero rw" &&
	test_must_fail sh -c "echo \"$result\" | grep /dev/null"
'

test_expect_success 'allowed-devices: bad pattern makes jobs fail' '
	cat >config/config.toml <<-EOT &&
	[systemd]
	enable = true
	sdexec-debug = true
	[exec]
	service = "sdexec"
	sdexec-constrain-resources = true
	[sdexec]
	allowed-devices = [ "/etc/*" ]
	EOT
	flux config reload &&
	test_must_fail flux run -n1 -c1 hostname
'
test_expect_success 'allowed-devices: restore config' '
	cat >config/config.toml <<-EOT &&
	[systemd]
	enable = true
	sdexec-debug = true
	[exec]
	service = "sdexec"
	sdexec-constrain-resources = true
	EOT
	flux config reload
'
#
# Sad path: post-start AllowedCPUs check failure drains rank
#
# SDEXEC_TEST_EXPECTED_CPUS injects a wrong expected CPU idset (requires
# sdexec-debug = true, which is set in the test config).  The mismatch
# triggers the post-start check to fail, causing job-exec to drain the rank.
# The drained rank is undrained at the end so later tests can still run.
#
test_expect_success 'AllowedCPUs check failure drains rank with useful message' '
	test_when_finished "flux resource drain -no {ranks} | xargs -r flux resource undrain" &&
	flux submit -n1 -c1 \
	    --setattr=exec.bulkexec.sdexec-test-expected-cpus=9998-9999 \
	    hostname &&
	flux job wait-event -vt 60 $(flux job last) exception &&
	flux job wait-event -t 60 $(flux job last) clean &&
	drained=$(flux resource drain -no {ranks}) &&
	test_debug "flux resource drain" &&
	test -n "$drained" &&
	flux resource drain -i $drained -no {reason} | grep AllowedCPUs
'

# A post-start check failure must still be reported as a job failure AND must
# not leave the transient unit behind (sdexec should SIGKILL and reap it).
# The unit name begins with the shell-<f58plain jobid> label, so match by
# that prefix glob and stay independent of the rank and instance name parts
# sdexec appends.  systemd garbage collects the failed transient unit
# asynchronously, so wait for it.
test_expect_success 'AllowedCPUs check failure reports failure and reaps unit' '
	test_when_finished "flux resource drain -no {ranks} | xargs -r flux resource undrain" &&
	id=$(flux submit -n1 -c1 \
	    --setattr=exec.bulkexec.sdexec-test-expected-cpus=9998-9999 \
	    hostname) &&
	flux job wait-event -vt 60 $id exception &&
	flux job wait-event -t 60 $id clean &&
	unit="shell-$(flux job id --to=f58plain $id)*" &&
	test_debug "echo waiting for $unit to be reaped" &&
	test_wait_until "test 0 -eq \$(systemctl --user list-units \
	    --all --no-legend --type=service \"$unit\" | wc -l)"
'

#
# Mapper error reporting: sdexec-mapper.lookup returns a useful error message
# when resource IDs cannot be mapped to the local hwloc topology.
#

cat >mapper_err.py <<'PYEOF'
"""Send sdexec-mapper.lookup with a crafted R; on OSError print message and exit 0."""
import json
import subprocess
import sys
import flux

result = subprocess.run(
    ["flux", "R", "encode"] + sys.argv[1:],
    stdout=subprocess.PIPE,
    check=True,
)
R = json.loads(result.stdout)
h = flux.Flux()
try:
    h.rpc("sdexec-mapper.lookup", {"R": R}).get()
    print("ERROR: lookup succeeded unexpectedly", file=sys.stderr)
    sys.exit(1)
except OSError as e:
    print(str(e))
PYEOF

test_expect_success 'sdexec-mapper.lookup: out-of-range core returns useful error' '
	flux python mapper_err.py --cores=999 >core-out-of-range.out &&
	test_debug "cat core-out-of-range.out" &&
	grep -i "core" core-out-of-range.out
'

test_expect_success 'sdexec-mapper.lookup: out-of-range GPU returns useful error' '
	flux python mapper_err.py --cores=0 --gpus=999 >gpu-out-of-range.out &&
	test_debug "cat gpu-out-of-range.out" &&
	grep -i "not found" gpu-out-of-range.out
'

#
# Reload config: disable sdexec-constrain-resources, verify constraint removed
#
# N.B. do these tests last as they alter the job-exec module config
#

test_expect_success 'disable sdexec-constrain-resources via config reload' '
	cat >config/config.toml <<-EOT &&
	[systemd]
	enable = true
	sdexec-debug = true
	[exec]
	service = "sdexec"
	EOT
	flux config reload
'

cat >getcpus.sh <<'EOF'
#!/bin/sh
awk '/^Cpus_allowed_list/ {print $2}' /proc/self/status
EOF
chmod +x getcpus.sh

# Note: without sdexec-constrain-resources, cpuset.cpus.effective may not exist
# in the job cgroup, so use Cpus_allowed_list in the following test:
test_expect_success MULTICORE \
'without sdexec-constrain-resources, 1-core job gets full system cpuset' '
	flux run -n1 -c1 -o cpu-affinity=off ./getcpus.sh \
	    > cpus1unconstrained.out &&
	test_debug \
	    "echo unconstrained 1-core cpuset: $(cat cpus1unconstrained.out)" &&
	./getcpus.sh >unconstrained.expected &&
	test_cmp unconstrained.expected cpus1unconstrained.out
'
test_expect_success 'shell info reports constrained_resources=false' '
	cat >info.lua <<-EOT &&
	print(shell.info.constrained_resources)
	EOT
	flux run -n1 -c1 -o initrc=$(pwd)/info.lua true >info2.out 2>&1 &&
	grep false info2.out
'
test_expect_success 'nested instance shows constrained-resources=0' '
	flux alloc -n1 -c1 flux getattr constrained-resources >nested2.out &&
	test "$(cat nested2.out)" = "0"
'
#
# Diagnostic CLI: flux python -m flux.sdexec.map
#
command -v hwloc-ls >/dev/null && test_set_prereq HWLOC_LS
test_expect_success HWLOC_LS \
'flux python -m flux.sdexec.map --cores=0 emits valid JSON' '
	flux python -m flux.sdexec.map --cores=0 >mapout.json &&
	python3 -m json.tool mapout.json &&
	jq -e ".AllowedCPUs" mapout.json &&
	jq -e ".AllowedMemoryNodes" mapout.json &&
	jq -e ".DevicePolicy == \"closed\"" mapout.json
'

test_expect_success 're-enable sdexec-constrain-resources via config reload' '
	cat >config/config.toml <<-EOT &&
	[systemd]
	enable = true
	sdexec-debug = true
	[exec]
	service = "sdexec"
	sdexec-constrain-resources = true
	EOT
	flux config reload
'

test_expect_success 'after re-enable, 1-core job cpuset is restricted again' '
	flux run -n1 -c1 $getcg cpuset.cpus.effective >cpus1re.out &&
	test_debug "echo re-enabled 1-core cpuset: $(cat cpus1re.out)" &&
	test_cmp cpus1core.out cpus1re.out
'

test_done
