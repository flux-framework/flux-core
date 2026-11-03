#!/bin/sh
#
test_description='Test flux-shell default affinity implementation'

. `dirname $0`/sharness.sh

test_under_flux 2

if ! which hwloc-bind > /dev/null; then
	skip_all='skipping affinity tests since hwloc-bind not found'
	test_done
fi

FLUX_SHELL="${FLUX_BUILD_DIR}/src/shell/flux-shell"
CPUS_ALLOWED_COUNT="$(pwd)/cpus-allowed-count.sh"

cat >${CPUS_ALLOWED_COUNT} << EOF
#!/bin/sh
hwloc-bind --get | hwloc-calc --number-of core | tail -n 1
EOF
chmod +x ${CPUS_ALLOWED_COUNT}

test $(${CPUS_ALLOWED_COUNT}) = 1 || test_set_prereq MULTICORE

echo >&2 "# Running tests on $($CPUS_ALLOWED_COUNT) cores"

#  cpu-affinity=map:LIST uses physical PU ids. Get the first two PUs
#  available to this test, which may not be PUs 0 and 1.
PUS=$(hwloc-calc --physical-output --intersect pu $(hwloc-bind --get))
PU0=$(echo $PUS | cut -d, -f1)
PU1=$(echo $PUS | cut -d, -f2)
PU0MASK=$(hwloc-calc --physical-input --taskset pu:$PU0)
PU1MASK=$(hwloc-calc --physical-input --taskset pu:$PU1)

test_expect_success 'flux-shell: affinity hwloc-calc works' '
	hwloc-bind --get &&
	hwloc-bind --get | hwloc-calc --number-of core &&
	hwloc-bind --get | hwloc-calc --number-of pu
'
test_expect_success 'flux-shell: default affinity works (1 core)' '
	flux run -n1 -c1 $CPUS_ALLOWED_COUNT > result.n1 &&
	test_debug "cat result.n1" &&
	test "$(cat result.n1)" = "1"
'
test_expect_success MULTICORE 'flux-shell: default affinity works (2 cores)' '
	flux run -n1 -c2 $CPUS_ALLOWED_COUNT > result.n1 &&
	test_debug "cat result.n1" &&
	test "$(cat result.n1)" = "2"
'
test_expect_success MULTICORE 'flux-shell: per-task affinity works' '
	flux run --label-io -ocpu-affinity=per-task -n2 -c1 \
		hwloc-bind --get > per-task.out &&
	task0set=$(sed -n "s/^0: //p" per-task.out) &&
	task1set=$(sed -n "s/^1: //p" per-task.out) &&
	test_debug "echo checking ${task0set} not equal ${task1set}" &&
	test "$task0set" != "$task1set"
'
test_expect_success 'flux-shell: per-task affinity sanity check' '
	flux run --label-io -ocpu-affinity=per-task -n1 -c1 \
		hwloc-bind --get
'
test_expect_success MULTICORE 'flux-shell: map affinity works' '
	flux run --label-io -o cpu-affinity="map:$PU1;$PU0" -n 2 \
	hwloc-bind --get > map1.out &&
	task0set=$(sed -n "s/^0: //p" map1.out) &&
	task1set=$(sed -n "s/^1: //p" map1.out) &&
	test_debug "echo checking ${task0set}=$PU1MASK ${task1set}=$PU0MASK" &&
	test "$(hwloc-calc --taskset $task0set)" = "$PU1MASK" &&
	test "$(hwloc-calc --taskset $task1set)" = "$PU0MASK"
'
test_expect_success MULTICORE 'flux-shell: map affinity reuses underspecified sets' '
	flux run --label-io -o cpu-affinity=map:$PU1 -n 2 \
	hwloc-bind --get > map2.out &&
	task0set=$(sed -n "s/^0: //p" map2.out) &&
	task1set=$(sed -n "s/^1: //p" map2.out) &&
	test_debug "echo checking ${task0set}=$PU1MASK ${task1set}=$PU1MASK" &&
	test "$(hwloc-calc --taskset $task0set)" = "$PU1MASK" &&
	test "$(hwloc-calc --taskset $task1set)" = "$PU1MASK"
'
test_expect_success MULTICORE 'flux-shell: map affinity can use hex bitmasks' '
	flux run --label-io -o cpu-affinity="map:$PU0MASK;$PU1MASK" -n 2 \
	hwloc-bind --get > map3.out &&
	task0set=$(sed -n "s/^0: //p" map3.out) &&
	task1set=$(sed -n "s/^1: //p" map3.out) &&
	test_debug "echo checking ${task0set}=$PU0MASK ${task1set}=$PU1MASK" &&
	test "$(hwloc-calc --taskset $task0set)" = "$PU0MASK" &&
	test "$(hwloc-calc --taskset $task1set)" = "$PU1MASK"
'
test_expect_success 'flux-shell: map affinity can use a mix of inputs' '
	id=$(flux submit --label-io -o cpu-affinity="map:0xf,0xf;0-3" -n 2 \
	hwloc-bind --get) &&
	flux job attach $id >map4.out 2>&1 &&
	test_debug "cat map4.out"
'
test_expect_success 'flux-shell: invalid cpuset is detected' '
	test_must_fail flux run -o cpu-affinity="map:0x0;1" -n 2 \
	    hwloc-bind --get
'
test_expect_success 'flux-shell: affinity can be disabled' '
	hwloc-bind --get > affinity-off.expected &&
	flux run -ocpu-affinity=off -n1 hwloc-bind --get >affinity-off.out &&
	test_cmp affinity-off.expected affinity-off.out
'
test_expect_success 'flux-shell: invalid option is ignored' '
	flux run -ocpu-affinity=1 -n1 hwloc-bind --get >invalid.out 2>&1 &&
	test_debug "cat invalid.out" &&
	grep "invalid option" invalid.out
'
#
# verbose, dry-run tests:
#
test_expect_success 'flux-shell: cpu-affinity=verbose prints cpuset' '
	flux run -n1 -c1 -ocpu-affinity=verbose hostname >verbose.out 2>&1 &&
	test_debug "cat verbose.out" &&
	grep "cpus:" verbose.out
'
test_expect_success MULTICORE 'flux-shell: cpu-affinity=verbose,per-task prints per-task cpusets' '
	flux run --label-io -n2 -c1 \
	    -ocpu-affinity=verbose,per-task \
	    hostname >verbose-per-task.out 2>&1 &&
	test_debug "cat verbose-per-task.out" &&
	grep "cpus:" verbose-per-task.out &&
	grep "task 0: cpus:" verbose-per-task.out &&
	grep "task 1: cpus:" verbose-per-task.out
'
test_expect_success 'flux-shell: cpu-affinity=dry-run prints but does not bind' '
	hwloc-bind --get > no-bind.expected &&
	flux run -n1 -c1 -ocpu-affinity=dry-run \
	    hwloc-bind --get >dry-run.out &&
	test_debug "cat dry-run.out" &&
	test_cmp no-bind.expected dry-run.out
'
test_expect_success MULTICORE 'flux-shell: cpu-affinity=dry-run,per-task prints without binding' '
	flux run --label-io -n2 -c1 \
	    -ocpu-affinity=dry-run,per-task \
	    hwloc-bind --get >dry-run-per-task.out 2>&1 &&
	test_debug "cat dry-run-per-task.out" &&
	grep "task 0: cpus:" dry-run-per-task.out &&
	grep "task 1: cpus:" dry-run-per-task.out &&
	grep "0: $(cat no-bind.expected)" dry-run-per-task.out &&
	grep "1: $(cat no-bind.expected)" dry-run-per-task.out
'
test_expect_success MULTICORE 'flux-shell: cpu-affinity=dry-run,verbose works' '
	flux run -n1 -c2 -ocpu-affinity=dry-run,verbose \
	    hostname >dry-run-verbose.out 2>&1 &&
	test_debug "cat dry-run-verbose.out" &&
	grep "cpus:" dry-run-verbose.out
'
test_expect_success MULTICORE 'flux-shell: cpu-affinity handles verbose and map option' '
	flux run -n1 -c1 -ocpu-affinity=verbose,map:0 \
	    hostname >verbose-map.out 2>&1 &&
	test_debug "cat verbose-map.out" &&
	grep "cpus: 0" verbose-map.out
'
#
# Issue #7174 (unequal distribution of tasks across nodes)
test_expect_success MULTICORE 'flux-shell: issue #7174 reproducer' '
	flux run -N2 -n3 -c1 -o cpu-affinity=verbose hostname \
	    >7174.out 2>&1 &&
	grep "adjusted cores from 0-1 to 0" 7174.out
'
test_expect_success MULTICORE 'flux-shell: #7174 adjusted cores are in rank info' '
	flux run -N2 -n3 -c1 --label-io echo "{{node.cores}} {{node.ncores}}" \
	    >7174-rankinfo.out 2>&1 &&
	test_debug "cat 7174-rankinfo.out" &&
	grep "^2: 0 1$" 7174-rankinfo.out
'
test_expect_success MULTICORE 'flux-shell: #7174 binding ignores rank info read early' '
	cat >7174-early.lua <<-EOF &&
	local cores = shell.rankinfo.resources.cores
	EOF
	flux run -N2 -n3 -c1 -o userrc=7174-early.lua \
	    -o cpu-affinity=verbose hostname >7174-early.out 2>&1 &&
	flux run -N2 -n3 -c1 -o cpu-affinity=verbose hostname \
	    >7174-early.expected 2>&1 &&
	test_debug "cat 7174-early.out 7174-early.expected" &&
	grep "adjusted cores from 0-1 to 0" 7174-early.out &&
	grep "flux-shell\[1\]: cpu-affinity: cpus:" 7174-early.expected \
	    | sed "s/.*cpus: //" >7174-early.cpus.expected &&
	grep "flux-shell\[1\]: cpu-affinity: cpus:" 7174-early.out \
	    | sed "s/.*cpus: //" >7174-early.cpus &&
	test_cmp 7174-early.cpus.expected 7174-early.cpus
'
test_expect_success MULTICORE 'flux-shell: no #7174 workaround with node exclusive' '
	flux run -xN2 -n3 -c1 -o cpu-affinity=verbose hostname \
	    >7174-exclusive.out 2>&1 &&
	test_must_fail grep "adjusted cores" 7174-exclusive.out
'
test_expect_success MULTICORE 'flux-shell: issue #7174 reproducer with per-task' '
	flux run -N2 -n3 -c1 -o verbose -o cpu-affinity=verbose,per-task true \
	    >7174-per-task.out 2>&1 &&
	grep "adjusted cores from 0-1 to 0" 7174-per-task.out &&
	grep -E "task 2: cpus: $PU0([^0-9]|\$)" 7174-per-task.out
'
test_expect_success MULTICORE 'flux-shell: issue #7281: #7174 workaround disabled with per-resource' '
	flux alloc -N2 -n4 -o verbose -o cpu-affinity=verbose \
	    flux resource list -no {ncores}  \
	    > 7281.out 2>7281.err &&
	test_debug "cat 7281.err" &&
	test_debug "cat 7281.out" &&
	test_must_fail grep "adjusted cores" 7281.err &&
	cat <<-EOF >7281.expected &&
	4
	EOF
	test_cmp 7281.expected 7281.out
'
#
# GPU tests:
#
test "$(flux resource list -no {ngpus})" = 0 && test_set_prereq NO_GPUS
test_expect_success NO_GPUS 'flux-shell: gpu-env=auto selects nvidia without GPUs' '
	flux run sh -c "echo \${CUDA_VISIBLE_DEVICES-unset} \
		\${ROCR_VISIBLE_DEVICES-unset}" >gpu-env-auto.out &&
	test_debug "cat gpu-env-auto.out" &&
	test "$(cat gpu-env-auto.out)" = "-1 unset"
'
#  The tests below expect gpu-env=nvidia, but gpu-env=auto selects amd
#  on a test host with AMD GPUs. Set gpu-env=nvidia by default.
test_expect_success 'flux-shell: set gpu-env=nvidia default in initrc' '
	cat >gpu-env-initrc.lua <<-EOF &&
	source ("$(flux getattr conf.shell_initrc)")
	if not shell.options["gpu-env"] then
	    shell.options["gpu-env"] = "nvidia"
	end
	EOF
	flux exec flux setattr conf.shell_initrc $(pwd)/gpu-env-initrc.lua
'
test_expect_success 'flux-shell: CUDA_VISIBLE_DEVICES=-1 set by default' '
	flux run printenv CUDA_VISIBLE_DEVICES >default-gpubind.out 2>&1 &&
	test_debug "cat default-gpubind.out" &&
	grep "^-1" default-gpubind.out
'
test_expect_success 'flux-shell: CUDA_VISIBLE_DEVICES=-1 works with existing value' '
	CUDA_VISIBLE_DEVICES=0,1 \
	   flux run printenv CUDA_VISIBLE_DEVICES >override-gpubind.out 2>&1 &&
	test_debug "cat override-gpubind.out" &&
	grep "^-1" override-gpubind.out
'
#  GPU affinity tests use alloc-bypass shell since simple-sched doesnt
#   schedule GPUs.
#
test_expect_success 'flux-shell: load alloc-bypass jobtap plugin' '
	flux jobtap load alloc-bypass.so
'
test_expect_success 'flux-shell: create multi-gpu R' '
	cat >R.gpu <<-EOF
	{
	  "version": 1,
	  "execution": {
	    "R_lite": [
	      {
		"children": {
		  "core": "0-1",
		  "gpu": "0-3"
		},
		"rank": "0"
	      }
	    ],
	    "nodelist": [
	      "$(hostname)"
	    ]
	  }
	}
	EOF
'
test_expect_success 'flux-shell: gpu-affinity works by default' '
	name=gpu-basic &&
	flux run -N1 -n2 \
		--label-io \
		--setattr=alloc-bypass.R="$(cat R.gpu)" \
		printenv CUDA_VISIBLE_DEVICES >${name}.output 2>${name}.err &&
	cat >${name}.expected <<-EOF  &&
	0: 0,1,2,3
	1: 0,1,2,3
	EOF
	test_debug "cat ${name}.output ${name}.err" &&
	sort -k1,1n ${name}.output > ${name}.out &&
	test_cmp ${name}.expected ${name}.out
'
test_expect_success 'flux-shell: gpu-affinity=on' '
	name=gpu-on &&
	flux run -N1 -n2 \
		--label-io \
		--setattr=alloc-bypass.R="$(cat R.gpu)" \
		-o gpu-affinity=on \
		printenv CUDA_VISIBLE_DEVICES >${name}.output 2>${name}.err &&
	cat >${name}.expected <<-EOF  &&
	0: 0,1,2,3
	1: 0,1,2,3
	EOF
	test_debug "cat ${name}.output ${name}.err" &&
	sort -k1,1n ${name}.output > ${name}.out &&
	test_cmp ${name}.expected ${name}.out
'
test_expect_success 'flux-shell: gpu-affinity=per-task' '
	name=gpu-per-task &&
	flux run -N1 -n2 \
		--label-io \
		--setattr=alloc-bypass.R="$(cat R.gpu)" \
		-o gpu-affinity=per-task \
		printenv CUDA_VISIBLE_DEVICES >${name}.output 2>${name}.err &&
	cat >${name}.expected <<-EOF  &&
	0: 0,1
	1: 2,3
	EOF
	test_debug "cat ${name}.output ${name}.err" &&
	sort -k1,1n ${name}.output > ${name}.out &&
	test_cmp ${name}.expected ${name}.out
'
test_expect_success 'flux-shell: gpu-affinity=map: works' '
	name=gpu-map &&
	flux run -N1 -n2 \
		--label-io \
		--setattr=alloc-bypass.R="$(cat R.gpu)" \
		-o gpu-affinity="map:7;4-6" \
		printenv CUDA_VISIBLE_DEVICES >${name}.output 2>${name}.err &&
	cat >${name}.expected <<-EOF  &&
	0: 7
	1: 4,5,6
	EOF
	test_debug "cat ${name}.output ${name}.err" &&
	sort -k1,1n ${name}.output > ${name}.out &&
	test_cmp ${name}.expected ${name}.out

'
test_expect_success 'flux-shell: gpu-affinity=off' '
	name=gpu-off &&
	test_expect_code 1 flux run -N1 -n2 \
		--label-io \
		--setattr=alloc-bypass.R="$(cat R.gpu)" \
		-o gpu-affinity=off \
		--env=-CUDA_VISIBLE_DEVICES \
		printenv CUDA_VISIBLE_DEVICES >${name}.output 2>${name}.err &&
	cat >${name}.expected <<-EOF  &&
	EOF
	test_debug "cat ${name}.output ${name}.err" &&
	sort -k1,1n ${name}.output > ${name}.out &&
	test_cmp ${name}.expected ${name}.out
'
test_expect_success 'flux-shell: gpu-affinity bad arg is ignored' '
	name=gpu-bad-arg &&
	flux run -N1 -n2 \
		--label-io \
		--setattr=alloc-bypass.R="$(cat R.gpu)" \
		-o gpu-affinity="[1]" \
		printenv CUDA_VISIBLE_DEVICES >${name}.out 2>${name}.err &&
	test_debug "cat ${name}.out" &&
	test_debug "cat ${name}.err" >&2 &&
	grep "Failed to get gpu-affinity shell option" ${name}.err
'
test_expect_success 'flux-shell: create multi-gpu R with non-zero origin ids' '
	flux R encode --cores=0-1 --gpus=4-7 >R.gpu4-7
'
test_expect_success 'flux-shell: gpu-affinity uses absolute ids when unconstrained' '
	name=gpu-unconstrained &&
	flux run -N1 -n2 \
		--label-io \
		--setattr=alloc-bypass.R="$(cat R.gpu4-7)" \
		printenv CUDA_VISIBLE_DEVICES >${name}.output 2>${name}.err &&
	cat >${name}.expected <<-EOF  &&
	0: 4,5,6,7
	1: 4,5,6,7
	EOF
	test_debug "cat ${name}.output ${name}.err" &&
	sort -k1,1n ${name}.output > ${name}.out &&
	test_cmp ${name}.expected ${name}.out
'
test_expect_success 'flux-shell: gpu-affinity reindexes from 0 when constrained' '
	name=gpu-constrained &&
	flux run -N1 -n2 \
		--label-io \
		--setattr=alloc-bypass.R="$(cat R.gpu4-7)" \
		--setattr=exec.bulkexec.test-constrained-resources=1 \
		printenv CUDA_VISIBLE_DEVICES >${name}.output 2>${name}.err &&
	cat >${name}.expected <<-EOF  &&
	0: 0,1,2,3
	1: 0,1,2,3
	EOF
	test_debug "cat ${name}.output ${name}.err" &&
	sort -k1,1n ${name}.output > ${name}.out &&
	test_cmp ${name}.expected ${name}.out
'
test_expect_success 'flux-shell: constrained gpu-affinity is a no-op for zero-origin ids' '
	name=gpu-constrained-noop &&
	flux run -N1 -n2 \
		--label-io \
		--setattr=alloc-bypass.R="$(cat R.gpu)" \
		--setattr=exec.bulkexec.test-constrained-resources=1 \
		printenv CUDA_VISIBLE_DEVICES >${name}.output 2>${name}.err &&
	cat >${name}.expected <<-EOF  &&
	0: 0,1,2,3
	1: 0,1,2,3
	EOF
	test_debug "cat ${name}.output ${name}.err" &&
	sort -k1,1n ${name}.output > ${name}.out &&
	test_cmp ${name}.expected ${name}.out
'
test_expect_success 'flux-shell: constrained gpu-affinity=per-task' '
	name=gpu-constrained-per-task &&
	flux run -N1 -n2 \
		--label-io \
		--setattr=alloc-bypass.R="$(cat R.gpu4-7)" \
		--setattr=exec.bulkexec.test-constrained-resources=1 \
		-o gpu-affinity=per-task \
		printenv CUDA_VISIBLE_DEVICES >${name}.output 2>${name}.err &&
	cat >${name}.expected <<-EOF  &&
	0: 0,1
	1: 2,3
	EOF
	test_debug "cat ${name}.output ${name}.err" &&
	sort -k1,1n ${name}.output > ${name}.out &&
	test_cmp ${name}.expected ${name}.out
'
test_expect_success 'flux-shell: constrained gpu-affinity=map: is not reindexed' '
	name=gpu-constrained-map &&
	flux run -N1 -n2 \
		--label-io \
		--setattr=alloc-bypass.R="$(cat R.gpu4-7)" \
		--setattr=exec.bulkexec.test-constrained-resources=1 \
		-o gpu-affinity="map:7;4-6" \
		printenv CUDA_VISIBLE_DEVICES >${name}.output 2>${name}.err &&
	cat >${name}.expected <<-EOF  &&
	0: 7
	1: 4,5,6
	EOF
	test_debug "cat ${name}.output ${name}.err" &&
	sort -k1,1n ${name}.output > ${name}.out &&
	test_cmp ${name}.expected ${name}.out
'
test_expect_success 'flux-shell: constrained gpu-affinity=off sets nothing' '
	name=gpu-constrained-off &&
	test_expect_code 1 flux run -N1 -n2 \
		--label-io \
		--setattr=alloc-bypass.R="$(cat R.gpu4-7)" \
		--setattr=exec.bulkexec.test-constrained-resources=1 \
		-o gpu-affinity=off \
		--env=-CUDA_VISIBLE_DEVICES \
		printenv CUDA_VISIBLE_DEVICES >${name}.output 2>${name}.err &&
	cat >${name}.expected <<-EOF  &&
	EOF
	test_debug "cat ${name}.output ${name}.err" &&
	sort -k1,1n ${name}.output > ${name}.out &&
	test_cmp ${name}.expected ${name}.out
'
test_expect_success 'flux-shell: constrained job with no GPUs still gets -1' '
	name=gpu-constrained-none &&
	flux run \
		--setattr=exec.bulkexec.test-constrained-resources=1 \
		printenv CUDA_VISIBLE_DEVICES >${name}.out 2>&1 &&
	test_debug "cat ${name}.out" &&
	grep "^-1" ${name}.out
'
test_expect_success 'flux-shell: gpu-env=amd sets ROCR_VISIBLE_DEVICES' '
	name=gpu-env-amd &&
	flux run -N1 -n2 \
		--label-io \
		--setattr=alloc-bypass.R="$(cat R.gpu)" \
		-o gpu-env=amd \
		sh -c "echo \$ROCR_VISIBLE_DEVICES \${CUDA_VISIBLE_DEVICES-unset}" \
		>${name}.output 2>${name}.err &&
	cat >${name}.expected <<-EOF  &&
	0: 0,1,2,3 unset
	1: 0,1,2,3 unset
	EOF
	test_debug "cat ${name}.output ${name}.err" &&
	sort -k1,1n ${name}.output > ${name}.out &&
	test_cmp ${name}.expected ${name}.out
'
test_expect_success 'flux-shell: gpu-env=amd works with gpu-affinity=per-task' '
	name=gpu-env-amd-per-task &&
	flux run -N1 -n2 \
		--label-io \
		--setattr=alloc-bypass.R="$(cat R.gpu)" \
		-o gpu-env=amd \
		-o gpu-affinity=per-task \
		sh -c "echo \$ROCR_VISIBLE_DEVICES \${CUDA_VISIBLE_DEVICES-unset}" \
		>${name}.output 2>${name}.err &&
	cat >${name}.expected <<-EOF  &&
	0: 0,1 unset
	1: 2,3 unset
	EOF
	test_debug "cat ${name}.output ${name}.err" &&
	sort -k1,1n ${name}.output > ${name}.out &&
	test_cmp ${name}.expected ${name}.out
'
test_expect_success 'flux-shell: gpu-env=amd works with gpu-affinity=map' '
	name=gpu-env-amd-map &&
	flux run -N1 -n2 \
		--label-io \
		--setattr=alloc-bypass.R="$(cat R.gpu)" \
		-o gpu-env=amd \
		-o gpu-affinity="map:3;0-1" \
		printenv ROCR_VISIBLE_DEVICES >${name}.output 2>${name}.err &&
	cat >${name}.expected <<-EOF  &&
	0: 3
	1: 0,1
	EOF
	test_debug "cat ${name}.output ${name}.err" &&
	sort -k1,1n ${name}.output > ${name}.out &&
	test_cmp ${name}.expected ${name}.out
'
test_expect_success 'flux-shell: gpu-env=amd sets -1 when no GPUs assigned' '
	flux run -o gpu-env=amd \
		sh -c "echo \$ROCR_VISIBLE_DEVICES \${CUDA_VISIBLE_DEVICES-unset}" \
		>gpu-env-amd-none.out &&
	test_debug "cat gpu-env-amd-none.out" &&
	test "$(cat gpu-env-amd-none.out)" = "-1 unset"
'
test_expect_success 'flux-shell: gpu-env=amd unsets inherited CUDA_VISIBLE_DEVICES' '
	flux run \
		--setattr=alloc-bypass.R="$(cat R.gpu)" \
		--env=CUDA_VISIBLE_DEVICES=0 \
		-o gpu-env=amd \
		sh -c "echo \${CUDA_VISIBLE_DEVICES-unset}" >gpu-env-amd-unset.out &&
	test "$(cat gpu-env-amd-unset.out)" = "unset"
'
test_expect_success 'flux-shell: gpu-env=nvidia unsets inherited ROCR_VISIBLE_DEVICES' '
	flux run \
		--setattr=alloc-bypass.R="$(cat R.gpu)" \
		--env=ROCR_VISIBLE_DEVICES=0 \
		-o gpu-env=nvidia \
		sh -c "echo \${ROCR_VISIBLE_DEVICES-unset}" >gpu-env-nvidia-unset.out &&
	test "$(cat gpu-env-nvidia-unset.out)" = "unset"
'
test_expect_success 'flux-shell: gpu-env does not modify HIP_VISIBLE_DEVICES' '
	flux run \
		--setattr=alloc-bypass.R="$(cat R.gpu)" \
		--env=HIP_VISIBLE_DEVICES=1 \
		-o gpu-env=amd \
		printenv HIP_VISIBLE_DEVICES >gpu-env-hip.out &&
	test "$(cat gpu-env-hip.out)" = "1"
'
test_expect_success NO_GPUS 'flux-shell: gpu-env=auto warns if GPU vendor unknown' '
	flux run \
		--setattr=alloc-bypass.R="$(cat R.gpu)" \
		-o gpu-env=auto \
		true 2>gpu-env-unknown.err &&
	test_debug "cat gpu-env-unknown.err" &&
	grep "GPU vendor unknown or mixed, using nvidia" gpu-env-unknown.err
'
test_expect_success 'flux-shell: gpu-env=auto does not warn with no GPUs' '
	flux run -o gpu-env=auto true 2>gpu-env-nogpu.err &&
	test_debug "cat gpu-env-nogpu.err" &&
	test_must_fail grep "GPU vendor unknown" gpu-env-nogpu.err
'
test_expect_success 'flux-shell: explicit gpu-env does not warn' '
	flux run \
		--setattr=alloc-bypass.R="$(cat R.gpu)" \
		-o gpu-env=amd \
		true 2>gpu-env-explicit.err &&
	test_debug "cat gpu-env-explicit.err" &&
	test_must_fail grep "GPU vendor unknown" gpu-env-explicit.err
'
test_expect_success 'flux-shell: gpu-affinity=off ignores gpu-env' '
	flux run \
		--setattr=alloc-bypass.R="$(cat R.gpu)" \
		-o gpu-affinity=off \
		-o gpu-env=amd \
		sh -c "echo \${ROCR_VISIBLE_DEVICES-unset}" >gpu-env-off.out &&
	test "$(cat gpu-env-off.out)" = "unset"
'
test_expect_success 'flux-shell: gpu-affinity=off ignores invalid gpu-env' '
	flux run -o gpu-affinity=off -o gpu-env=foo true
'
test_expect_success 'flux-shell: invalid gpu-env value fails job' '
	test_must_fail flux run -o gpu-env=foo true 2>gpu-env-bad.err &&
	test_debug "cat gpu-env-bad.err" &&
	grep "invalid gpu-env shell option: foo" gpu-env-bad.err
'
test_expect_success 'flux-shell: non-string gpu-env value fails job' '
	test_must_fail flux run -o gpu-env=1 true 2>gpu-env-int.err &&
	test_debug "cat gpu-env-int.err" &&
	grep "gpu-env shell option must be a string" gpu-env-int.err
'
test_expect_success 'flux-shell: create multi-node multi-gpu R' '
	cat >R2.gpu <<-EOF
	{
	  "version": 1,
	  "execution": {
	    "R_lite": [
	      {
		"children": {
		  "core": "0-1",
		  "gpu": "0-1"
		},
		"rank": "0-1"
	      }
	    ],
	    "nodelist": [
	      "$(hostname),$(hostname)"
	    ]
	  }
	}
	EOF
'
test_expect_success 'flux-shell: gpu-affinity per-task with uneven distribution' '
	name=gpu-per-task-xtra &&
	flux run -N2 -n3 \
		--label-io \
		--setattr=alloc-bypass.R="$(cat R2.gpu)" \
		-o gpu-affinity=per-task \
		printenv CUDA_VISIBLE_DEVICES >${name}.output &&
	cat >${name}.expected <<-EOF  &&
	0: 0
	1: 1
	2: 0
	EOF
	test_debug "cat ${name}.output" &&
	sort -k1,1n ${name}.output > ${name}.out &&
	test_cmp ${name}.expected ${name}.out
'
test_expect_success 'flux-shell: gpu-affinity uneven distribution node-exclusive' '
	name=gpu-per-task-exclusive &&
	flux run -xN2 -n3 \
		--label-io \
		--setattr=alloc-bypass.R="$(cat R2.gpu)" \
		-o gpu-affinity=per-task \
		printenv CUDA_VISIBLE_DEVICES >${name}.output &&
	cat >${name}.expected <<-EOF  &&
	0: 0
	1: 1
	2: 0,1
	EOF
	test_debug "cat ${name}.output" &&
	sort -k1,1n ${name}.output > ${name}.out &&
	test_cmp ${name}.expected ${name}.out
'
#
# GPU affinity with RFC 20 slots in R
#
test_expect_success 'flux-shell: create R with cpu and gpu slots' '
	flux R encode -r 0 -c 0-7 -g 4-7 -H $(hostname) | \
	    jq -c ".execution.R_lite[0].slots = [
		{\"label\": \"task\", \"count\": 2, \"core\": \"0-3\"},
		{\"label\": \"task\", \"count\": 2, \"core\": \"4-7\",
		 \"gpu\": \"4-7\"}]" \
	    >R.slots
'
# Usage: gpu_slots_check NAME EXPECTED ARGS...
gpu_slots_check() {
	name=$1 &&
	expected="$2" &&
	shift 2 &&
	flux run --label-io --setattr=alloc-bypass.R="$(cat R.slots)" "$@" \
		printenv CUDA_VISIBLE_DEVICES >${name}.output 2>${name}.err &&
	echo "$expected" | tr ";" "\n" >${name}.expected &&
	test_debug "cat ${name}.output ${name}.err" &&
	sort -k1,1n ${name}.output > ${name}.out &&
	test_cmp ${name}.expected ${name}.out
}
test_expect_success 'flux-shell: gpu-affinity=per-task uses slot gpus' '
	gpu_slots_check gpu-slots "0: ;1: ;2: 4,5;3: 6,7" \
		-n4 -o gpu-affinity=per-task
'
test_expect_success 'flux-shell: gpu-affinity=per-task slot gpus are reindexed when constrained' '
	gpu_slots_check gpu-slots-constrained "0: ;1: ;2: 0,1;3: 2,3" \
		-n4 -o gpu-affinity=per-task \
		--setattr=exec.bulkexec.test-constrained-resources=1
'
test_expect_success 'flux-shell: create R with gpus in no slot group' '
	flux R encode -r 0 -c 0-7 -g 0-3 -H $(hostname) | \
	    jq -c ".execution.R_lite[0].slots = [
		{\"label\": \"task\", \"count\": 2, \"core\": \"0-3\"},
		{\"label\": \"task\", \"count\": 2, \"core\": \"4-7\",
		 \"gpu\": \"2-3\"}]" \
	    >R.slots-unused
'
# Usage: gpu_unused_check NAME EXPECTED ARGS...
gpu_unused_check() {
	name=$1 &&
	expected="$2" &&
	shift 2 &&
	flux run --label-io --setattr=alloc-bypass.R="$(cat R.slots-unused)" \
		"$@" printenv CUDA_VISIBLE_DEVICES \
		>${name}.output 2>${name}.err &&
	echo "$expected" | tr ";" "\n" >${name}.expected &&
	test_debug "cat ${name}.output ${name}.err" &&
	sort -k1,1n ${name}.output > ${name}.out &&
	test_cmp ${name}.expected ${name}.out
}
test_expect_success 'flux-shell: gpu-affinity=per-task with gpus in no slot group' '
	gpu_unused_check gpu-unused "0: ;1: ;2: 2;3: 3" \
		-n4 -o gpu-affinity=per-task
'
test_expect_success 'flux-shell: constrained gpu-affinity=per-task reindexes slot gpus among children' '
	gpu_unused_check gpu-unused-constrained "0: ;1: ;2: 2;3: 3" \
		-n4 -o gpu-affinity=per-task \
		--setattr=exec.bulkexec.test-constrained-resources=1
'
test_expect_success 'flux-shell: constrained gpu-affinity reindexes slot group gpus among children' '
	gpu_unused_check gpu-unused-constrained-on "0: 2,3;1: 2,3;2: 2,3;3: 2,3" \
		-n4 --setattr=exec.bulkexec.test-constrained-resources=1
'
test_expect_success 'flux-shell: gpu-affinity=on gives all tasks the gpus of all slot groups' '
	gpu_slots_check gpu-slots-on \
		"0: 4,5,6,7;1: 4,5,6,7;2: 4,5,6,7;3: 4,5,6,7" -n4
'
test_expect_success 'flux-shell: gpu-affinity=on with one slot group sets slot gpus' '
	flux R encode -r 0 -c 0-7 -g 0-3 -H $(hostname) | \
	    jq -c ".execution.R_lite[0].slots = [
		{\"label\": \"task\", \"count\": 2, \"core\": \"0-7\",
		 \"gpu\": \"2-3\"}]" \
	    >R.one-group &&
	flux run -n2 --label-io \
		--setattr=alloc-bypass.R="$(cat R.one-group)" \
		printenv CUDA_VISIBLE_DEVICES >gpu-one-group.output &&
	cat >gpu-one-group.expected <<-EOF &&
	0: 2,3
	1: 2,3
	EOF
	sort -k1,1n gpu-one-group.output >gpu-one-group.out &&
	test_cmp gpu-one-group.expected gpu-one-group.out
'
test_expect_success 'flux-shell: gpu-affinity=map: ignores slots' '
	gpu_slots_check gpu-slots-map "0: 0;1: 1;2: 2;3: 3" \
		-n4 -o "gpu-affinity=map:0;1;2;3"
'
test_expect_success 'flux-shell: gpu-affinity=per-task divides group gpus among tasks' '
	name=gpu-slots-shared &&
	flux run --dry-run -n8 --label-io \
		--setattr=alloc-bypass.R="$(cat R.slots)" \
		-o gpu-affinity=per-task \
		printenv CUDA_VISIBLE_DEVICES | \
		jq ".tasks[0].count = {\"total\": 8}" >${name}.json &&
	flux job attach --label-io $(flux job submit ${name}.json) \
		>${name}.output &&
	cat >${name}.expected <<-EOF &&
	0:
	1:
	2: 4
	3: 5
	4:
	5:
	6: 6
	7: 7
	EOF
	test_debug "cat ${name}.output" &&
	sort -k1,1n ${name}.output | sed "s/ *$//" >${name}.out &&
	test_cmp ${name}.expected ${name}.out
'
test_expect_success 'flux-shell: gpu-affinity=per-task with gpu slot label' '
	name=gpu-slots-label &&
	flux R encode -r 0 -c 0-7 -g 4-7 -H $(hostname) | \
	    jq -c ".execution.R_lite[0].slots = [
		{\"label\": \"gpu\", \"count\": 2, \"core\": \"4-7\",
		 \"gpu\": \"4-7\"}]" \
	    >R.gpu-label &&
	flux run --dry-run -n2 --label-io \
		--setattr=alloc-bypass.R="$(cat R.gpu-label)" \
		-o gpu-affinity=per-task \
		printenv CUDA_VISIBLE_DEVICES | \
		jq ".resources[0].label = \"gpu\" | .tasks[0].slot = \"gpu\"" \
		>${name}.json &&
	flux job attach --label-io $(flux job submit ${name}.json) \
		>${name}.output &&
	cat >${name}.expected <<-EOF &&
	0: 4,5
	1: 6,7
	EOF
	test_debug "cat ${name}.output" &&
	sort -k1,1n ${name}.output > ${name}.out &&
	test_cmp ${name}.expected ${name}.out
'
test_expect_success 'flux-shell: create R and jobspec for tasks in different slot groups' '
	flux R encode -r 0 -c 0-3 -g 2-3 -H $(hostname) | \
	    jq -c ".execution.R_lite[0].slots = [
		{\"label\": \"a\", \"count\": 1, \"core\": \"0-1\"},
		{\"label\": \"g\", \"count\": 1, \"core\": \"2-3\",
		 \"gpu\": \"3\"}]" \
	    >R.mpmd &&
	cat >mpmd-env.sh <<-"EOF" &&
	#!/bin/sh
	echo "$FLUX_TASK_RANK: ${CUDA_VISIBLE_DEVICES-unset}" \
	    "${ROCR_VISIBLE_DEVICES-unset}"
	EOF
	chmod +x mpmd-env.sh
'
# Usage: gpu_mpmd_check NAME EXPECTED ARGS...
# Run task 0 in slot group "a" (no gpus) and task 1 in slot group "g"
# (cores 2-3, gpu 3), and print CUDA and ROCR_VISIBLE_DEVICES of each task.
gpu_mpmd_check() {
	name=$1 &&
	expected="$2" &&
	shift 2 &&
	CUDA_VISIBLE_DEVICES=0 ROCR_VISIBLE_DEVICES=0 \
	flux run --dry-run -n2 --setattr=alloc-bypass.R="$(cat R.mpmd)" \
		"$@" ./mpmd-env.sh | \
	    jq ".resources[0].with[0].label = \"a\"
		| .tasks = [
		    (.tasks[0] | .slot = \"a\" | .count = {\"per_slot\": 1}),
		    (.tasks[0] | .slot = \"g\" | .count = {\"per_slot\": 1})]" \
	    >${name}.json &&
	flux job attach $(flux job submit ${name}.json) \
		>${name}.output 2>${name}.err &&
	echo "$expected" | tr ";" "\n" >${name}.expected &&
	test_debug "cat ${name}.output ${name}.err" &&
	sort -k1,1n ${name}.output >${name}.out &&
	test_cmp ${name}.expected ${name}.out
}
test_expect_success 'flux-shell: gpu-affinity=on shares slot group gpus among tasks' '
	gpu_mpmd_check gpu-mpmd-on "0: 3 unset;1: 3 unset" \
		-o gpu-env=nvidia
'
test_expect_success 'flux-shell: gpu-affinity=on uses slot group gpus with gpu-env=amd' '
	gpu_mpmd_check gpu-mpmd-amd "0: unset 3;1: unset 3" \
		-o gpu-env=amd
'
test_expect_success 'flux-shell: constrained gpu-affinity=on reindexes slot group gpus' '
	gpu_mpmd_check gpu-mpmd-constrained "0: 1 unset;1: 1 unset" \
		-o gpu-env=nvidia \
		--setattr=exec.bulkexec.test-constrained-resources=1
'
test_expect_success 'flux-shell: gpu-affinity=per-task with tasks in different slot groups' '
	gpu_mpmd_check gpu-mpmd-per-task "0:  unset;1: 3 unset" \
		-o gpu-env=nvidia -o gpu-affinity=per-task
'
test_expect_success 'flux-shell: gpu-affinity=map: ignores slot groups' '
	gpu_mpmd_check gpu-mpmd-map "0: 0 unset;1: 0 unset" \
		-o gpu-env=nvidia -o gpu-affinity=map:0
'
test_expect_success 'flux-shell: a slot group without cores is rejected' '
	flux R encode -r 0 -c 0-3 -g 2-3 -H $(hostname) | \
	    jq -c ".execution.R_lite[0].slots = [
		{\"label\": \"task\", \"count\": 1, \"core\": \"0-1\"},
		{\"label\": \"task\", \"count\": 1, \"gpu\": \"3\"}]" \
	    >R.nocores &&
	test_must_fail flux run -n2 --setattr=alloc-bypass.R="$(cat R.nocores)" \
		true 2>nocores.err &&
	test_debug "cat nocores.err" &&
	grep "slots\[1\] (task) has no cores" nocores.err
'
test_done
