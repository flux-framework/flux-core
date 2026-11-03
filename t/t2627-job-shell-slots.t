#!/bin/sh
#
test_description='Test job shell task placement with RFC 20 slots in R'

. `dirname $0`/sharness.sh

test_under_flux 4 job

# Usage: sierra_run COMMANDS
# Run COMMANDS in a new instance of size 2 that uses the sierra.xml
# topology and the alloc-bypass plugin, so that cpu-affinity=dry-run output
# does not depend on the host. sierra.xml has 4 PUs per core, so cores 0-1
# are cpus 0-7. Only use dry-run affinity here, since the host may not
# have the cpus of the topology.
sierra_run() {
	FLUX_HWLOC_XMLFILE=${SHARNESS_TEST_SRCDIR}/hwloc-data/sierra.xml \
	FLUX_HWLOC_XMLFILE_NOT_THISSYSTEM=1 \
	flux start -s2 sh -c "flux jobtap load alloc-bypass.so && $1"
}

# Print "<task rank>: <broker rank>" for each task sorted by task rank
cat <<'EOF' >map.sh
#!/bin/sh
echo $FLUX_TASK_RANK: $(flux getattr rank)
EOF
chmod +x map.sh

# Usage: make_R SLOTS0 SLOTS1
# Create R with 4 cores on rank 0 and 2 cores on rank 1, where SLOTSn is
# the RFC 20 slots array for rank n, or null to omit slots.
make_R() {
	flux R encode -r 0 -c 0-3 >r0.json &&
	flux R encode -r 1 -c 0-1 >r1.json &&
	cat r0.json r1.json | flux R append | \
	    jq -c --argjson s0 "$1" --argjson s1 "$2" '
		.execution.R_lite |= map(
		    if .rank == "0"
		    then (if $s0 then .slots = $s0 else . end)
		    else (if $s1 then .slots = $s1 else . end) end)'
}

# Usage: run_total NTASKS R
# Run map.sh with a total task count of NTASKS using alloc-bypass R
run_total() {
	flux run --dry-run -n$1 --setattr=system.alloc-bypass.R="$2" \
	    ./map.sh | \
	    jq ".tasks[0].count = {\"total\": $1}" >total.json &&
	id=$(flux job submit total.json) &&
	flux job attach $id | sort -n
}

test_expect_success 'load alloc-bypass plugin' '
	flux jobtap load alloc-bypass.so
'
test_expect_success 'tasks are distributed evenly when R has no slots' '
	make_R null null >R.noslots &&
	flux run -n4 --setattr=system.alloc-bypass.R="$(cat R.noslots)" \
	    ./map.sh | sort -n >noslots.out &&
	cat <<-EOF >noslots.expected &&
	0: 0
	1: 0
	2: 1
	3: 1
	EOF
	test_cmp noslots.expected noslots.out
'
test_expect_success 'tasks follow slots in R' '
	make_R "[{\"label\":\"task\",\"count\":3,\"core\":\"0-2\"}]" \
	    "[{\"label\":\"task\",\"count\":1,\"core\":\"0-1\"}]" >R.slots &&
	flux run -n4 --setattr=system.alloc-bypass.R="$(cat R.slots)" \
	    ./map.sh | sort -n >slots.out &&
	cat <<-EOF >slots.expected &&
	0: 0
	1: 0
	2: 0
	3: 1
	EOF
	test_cmp slots.expected slots.out
'
test_expect_success 'fewer tasks than slots are placed round-robin' '
	run_total 2 "$(cat R.slots)" >slots-n2.out &&
	cat <<-EOF >slots-n2.expected &&
	0: 0
	1: 1
	EOF
	test_cmp slots-n2.expected slots-n2.out
'
test_expect_success 'more tasks than slots oversubscribe slots' '
	run_total 8 "$(cat R.slots)" >slots-n8.out &&
	test $(grep -c ": 0$" slots-n8.out) -eq 6 &&
	test $(grep -c ": 1$" slots-n8.out) -eq 2
'
test_expect_success 'per-resource option overrides slots in R' '
	flux run -n4 -o per-resource.type=node \
	    --setattr=system.alloc-bypass.R="$(cat R.slots)" \
	    ./map.sh | sort -n >per-resource.out &&
	cat <<-EOF >per-resource.expected &&
	0: 0
	1: 1
	EOF
	test_cmp per-resource.expected per-resource.out
'
for type in core node; do
	test_expect_success "per-resource $type with count > 1 matches R without slots" '
		flux run -n1 -o per-resource.type=$type -o per-resource.count=3 \
		    --setattr=system.alloc-bypass.R="$(cat R.noslots)" \
		    ./map.sh | sort -n >per-$type-noslots.out &&
		flux run -n1 -o per-resource.type=$type -o per-resource.count=3 \
		    --setattr=system.alloc-bypass.R="$(cat R.slots)" \
		    ./map.sh | sort -n >per-$type-slots.out &&
		test_cmp per-$type-noslots.out per-$type-slots.out
	'
done
test_expect_success 'per-resource core with count > 1 runs count tasks per core' '
	flux run -n1 -o per-resource.type=core -o per-resource.count=2 \
	    --setattr=system.alloc-bypass.R="$(cat R.slots)" \
	    ./map.sh | sort -n >per-core2.out &&
	test $(grep -c ": 0$" per-core2.out) -eq 8 &&
	test $(grep -c ": 1$" per-core2.out) -eq 4
'
test_expect_success 'per-resource node with count > 1 runs count tasks per node' '
	flux run -n1 -o per-resource.type=node -o per-resource.count=16 \
	    --setattr=system.alloc-bypass.R="$(cat R.slots)" \
	    ./map.sh | sort -n >per-node16.out &&
	test $(grep -c ": 0$" per-node16.out) -eq 16 &&
	test $(grep -c ": 1$" per-node16.out) -eq 16
'
test_expect_success 'R slot label of no jobspec task fails' '
	make_R "[{\"label\":\"cpu\",\"count\":1,\"core\":\"0-1\"},
	    {\"label\":\"other\",\"count\":1,\"core\":\"2-3\"}]" \
	    "[{\"label\":\"cpu\",\"count\":2,\"core\":\"0-1\"}]" >R.label &&
	flux run --dry-run -n3 \
	    --setattr=system.alloc-bypass.R="$(cat R.label)" ./map.sh | \
	    jq ".resources[0].label = \"cpu\" |
	        .tasks[0].slot = \"cpu\"" >label.json &&
	id=$(flux job submit label.json) &&
	test_must_fail flux job attach $id 2>label.err &&
	test_debug "cat label.err" &&
	grep "R slot label other is not the slot label of a jobspec task" \
	    label.err
'
test_expect_success 'R slot label of no jobspec task fails with default label' '
	test_must_fail flux run -n3 \
	    --setattr=system.alloc-bypass.R="$(cat R.label)" ./map.sh \
	    2>label-default.err &&
	test_debug "cat label-default.err" &&
	grep "R slot label cpu is not the slot label of a jobspec task" \
	    label-default.err
'
test_expect_success 'per_slot task count uses slots in R' '
	flux run -n1 --setattr=system.alloc-bypass.R="$(cat R.slots)" \
	    ./map.sh | sort -n >per-slot.out &&
	cat <<-EOF >per-slot.expected &&
	0: 0
	1: 0
	2: 0
	3: 1
	EOF
	test_cmp per-slot.expected per-slot.out
'
test_expect_success 'job with invalid slots in R fails' '
	make_R "[{\"label\":\"task\",\"count\":3,\"core\":\"0-3\"}]" \
	    "[{\"label\":\"task\",\"count\":1,\"core\":\"0-1\"}]" >R.bad &&
	test_must_fail flux run -n2 \
	    --setattr=system.alloc-bypass.R="$(cat R.bad)" \
	    ./map.sh 2>bad.err &&
	test_debug "cat bad.err" &&
	grep "slots\[0\] (task).core not divisible by count" bad.err
'
PLUGINPATH="${SHARNESS_TEST_DIRECTORY}/shell/plugins/.libs"
test_expect_success 'create initrc to load slot-info plugin' '
	cat <<-EOF >slot-info.lua
	plugin.searchpath = "${PLUGINPATH}"
	plugin.load { file = "slot-info.so" }
	EOF
'
# Usage: slot_info R ARGS...
# Run a job with alloc-bypass R and the slot-info plugin, print sorted
# slot-info output with log prefixes removed.
slot_info() {
	R="$1" &&
	shift &&
	flux run -o userrc=slot-info.lua \
	    --setattr=system.alloc-bypass.R="$R" "$@" true 2>&1 | \
	    sed -n "s/^.*slot-info: //p" | sort
}
test_expect_success 'a rank with an empty slots array has no task slots' '
	flux R encode -r 0 -c 0-3 >r0.json &&
	flux R encode -r 1 -c 0 >r1.json &&
	cat r0.json r1.json | flux R append | \
	    jq -c ".execution.R_lite |= map(
		if .rank == \"0\"
		then .slots = [{label:\"task\",count:2,core:\"0-3\"}]
		else .slots = [] end)" >R.empty &&
	test_must_fail flux run -N2 -n2 \
	    --setattr=system.alloc-bypass.R="$(cat R.empty)" true \
	    2>empty.err &&
	test_debug "cat empty.err" &&
	grep "rank 1 has no task slots in R" empty.err
'
test_expect_success 'plugin API reports slots created by the shell without slots in R' '
	slot_info "$(cat R.noslots)" -n4 >info-noslots.out &&
	test_debug "cat info-noslots.out" &&
	cat <<-EOF >info-noslots.expected &&
	resources: {"cores":"0-1","gpus":"","ncores":2}
	resources: {"cores":"0-3","gpus":"","ncores":4}
	slots: [{"cores":"0-1","count":2,"gpus":"","label":"task","ntasks":2,"taskids":"2-3"}]
	slots: [{"cores":"0-3","count":2,"gpus":"","label":"task","ntasks":2,"taskids":"0-1"}]
	task 0 slot: {"cores":"0-3","count":2,"gpus":"","id":0,"label":"task","ntasks":2,"task_index":0}
	task 1 slot: {"cores":"0-3","count":2,"gpus":"","id":0,"label":"task","ntasks":2,"task_index":1}
	task 2 slot: {"cores":"0-1","count":2,"gpus":"","id":0,"label":"task","ntasks":2,"task_index":0}
	task 3 slot: {"cores":"0-1","count":2,"gpus":"","id":0,"label":"task","ntasks":2,"task_index":1}
	EOF
	test_cmp info-noslots.expected info-noslots.out
'
test_expect_success 'plugin API reports slots from R' '
	slot_info "$(cat R.slots)" -n4 >info-slots.out &&
	test_debug "cat info-slots.out" &&
	cat <<-EOF >info-slots.expected &&
	resources: {"cores":"0-1","gpus":"","ncores":2}
	resources: {"cores":"0-3","gpus":"","ncores":4}
	slots: [{"cores":"0-1","count":1,"gpus":"","label":"task","ntasks":1,"taskids":"3"}]
	slots: [{"cores":"0-2","count":3,"gpus":"","label":"task","ntasks":3,"taskids":"0-2"}]
	task 0 slot: {"cores":"0-2","count":3,"gpus":"","id":0,"label":"task","ntasks":3,"task_index":0}
	task 1 slot: {"cores":"0-2","count":3,"gpus":"","id":0,"label":"task","ntasks":3,"task_index":1}
	task 2 slot: {"cores":"0-2","count":3,"gpus":"","id":0,"label":"task","ntasks":3,"task_index":2}
	task 3 slot: {"cores":"0-1","count":1,"gpus":"","id":0,"label":"task","ntasks":1,"task_index":0}
	EOF
	test_cmp info-slots.expected info-slots.out
'
test_expect_success 'cpu-affinity binds the shell to the cores of slot groups' '
	sierra_run "flux run -n4 -o cpu-affinity=dry-run \
	    --setattr=system.alloc-bypass.R=\"\$(cat R.slots)\" true" 2>&1 | \
	    grep -o "cpus: .*" | sort >slot-cpus.out &&
	test_debug "cat slot-cpus.out" &&
	cat <<-EOF >slot-cpus.expected &&
	cpus: 0-11
	cpus: 0-7
	EOF
	test_cmp slot-cpus.expected slot-cpus.out
'
test_expect_success 'job uses only the cores of slot groups, even if exclusive' '
	make_R "[{\"label\":\"task\",\"count\":1,\"core\":\"0\"}]" \
	    "[{\"label\":\"task\",\"count\":1,\"core\":\"0\"}]" >R.excl &&
	sierra_run "flux run -N2 -n2 -x -o cpu-affinity=dry-run \
	    --setattr=system.alloc-bypass.R=\"\$(cat R.excl)\" true" 2>&1 | \
	    grep -o "cpus: .*" | sort >excl.out &&
	test_debug "cat excl.out" &&
	test $(grep -c -x "cpus: 0-3" excl.out) -eq 2
'
test_expect_success 'plugin API reports shared slots when oversubscribed' '
	flux run --dry-run -n8 -o userrc=slot-info.lua \
	    --setattr=system.alloc-bypass.R="$(cat R.slots)" true | \
	    jq ".tasks[0].count = {\"total\": 8}" >over.json &&
	id=$(flux job submit over.json) &&
	flux job attach $id 2>&1 | sed -n "s/^.*slot-info: //p" | \
	    grep "^task" | sort -n -k2 >info-over.out &&
	test_debug "cat info-over.out" &&
	grep "task 0 slot:.*\"ntasks\":6,\"task_index\":0" info-over.out &&
	grep "task 5 slot:.*\"ntasks\":6,\"task_index\":5" info-over.out &&
	grep "task 6 slot:.*\"cores\":\"0-1\",.*\"ntasks\":2,\"task_index\":0" \
	    info-over.out
'
test_expect_success 'plugin API reports slot label and gpus' '
	flux R encode -r 0 -c 0-3 -g 0-1 | \
	    jq -c ".execution.R_lite[0].slots = [
		{\"label\": \"gpu\", \"count\": 2, \"core\": \"2-3\",
		 \"gpu\": \"0-1\"}]" \
	    >R.gpu &&
	flux run --dry-run -n2 -o userrc=slot-info.lua \
	    --setattr=system.alloc-bypass.R="$(cat R.gpu)" true | \
	    jq ".resources[0].label = \"gpu\" | .tasks[0].slot = \"gpu\"" \
	    >gpu.json &&
	id=$(flux job submit gpu.json) &&
	flux job attach $id 2>&1 | sed -n "s/^.*slot-info: //p" | \
	    grep -v "resources:" | sort >info-gpu.out &&
	test_debug "cat info-gpu.out" &&
	cat <<-EOF >info-gpu.expected &&
	slots: [{"cores":"2-3","count":2,"gpus":"0-1","label":"gpu","ntasks":2,"taskids":"0-1"}]
	task 0 slot: {"cores":"2-3","count":2,"gpus":"0-1","id":0,"label":"gpu","ntasks":2,"task_index":0}
	task 1 slot: {"cores":"2-3","count":2,"gpus":"0-1","id":0,"label":"gpu","ntasks":2,"task_index":1}
	EOF
	test_cmp info-gpu.expected info-gpu.out
'
test_expect_success 'plugin API task slots follow a cyclic taskmap' '
	slot_info "$(cat R.slots)" -n4 --taskmap=cyclic | \
	    grep -v "resources:" >info-cyclic.out &&
	test_debug "cat info-cyclic.out" &&
	cat <<-EOF >info-cyclic.expected &&
	slots: [{"cores":"0-1","count":1,"gpus":"","label":"task","ntasks":1,"taskids":"1"}]
	slots: [{"cores":"0-2","count":3,"gpus":"","label":"task","ntasks":3,"taskids":"0,2-3"}]
	task 0 slot: {"cores":"0-2","count":3,"gpus":"","id":0,"label":"task","ntasks":3,"task_index":0}
	task 1 slot: {"cores":"0-1","count":1,"gpus":"","id":0,"label":"task","ntasks":1,"task_index":0}
	task 2 slot: {"cores":"0-2","count":3,"gpus":"","id":0,"label":"task","ntasks":3,"task_index":1}
	task 3 slot: {"cores":"0-2","count":3,"gpus":"","id":0,"label":"task","ntasks":3,"task_index":2}
	EOF
	test_cmp info-cyclic.expected info-cyclic.out
'
# Usage: run_map R TASKMAP
# Run 4 tasks of map.sh with alloc-bypass R and taskmap TASKMAP, and
# print "<task>: <broker rank>" followed by the per-task cpusets.
run_map() {
	flux run -n4 --taskmap="$2" --setattr=system.alloc-bypass.R="$1" \
	    -o cpu-affinity=dry-run,per-task ./map.sh 2>$3.err | sort -n &&
	grep -o "task [0-9]*: cpus: .*" $3.err | sort -n -k2
}
test_expect_success 'create R with even slots matching an even split' '
	flux R encode -r 0-1 -c 0-3 | \
	    jq -c ".execution.R_lite[0].slots = [
		{\"label\": \"task\", \"count\": 2, \"core\": \"0-3\"}]" \
	    >R.even-slots &&
	flux R encode -r 0-1 -c 0-3 >R.even-noslots
'
for map in block cyclic cyclic:2 "manual:[[0,1,1,1],[1,1,1,1],[0,1,1,1],[1,1,1,1]]"
do
	test_expect_success "taskmap $map with slots matches R without slots" '
		run_map "$(cat R.even-noslots)" "$map" noslots >map-noslots.out &&
		run_map "$(cat R.even-slots)" "$map" slots >map-slots.out &&
		test_debug "cat map-noslots.out map-slots.out" &&
		test_cmp map-noslots.out map-slots.out
	'
done
test_expect_success 'uneven manual taskmap assigns tasks to slots of each rank' '
	slot_info "$(cat R.even-slots)" -n4 \
	    --taskmap="manual:[[1,1,3,1],[0,1,1,1]]" | \
	    grep "^task" | sort -n -k2 >map-uneven.out &&
	test_debug "cat map-uneven.out" &&
	cat <<-EOF >map-uneven.expected &&
	task 0 slot: {"cores":"0-3","count":2,"gpus":"","id":0,"label":"task","ntasks":3,"task_index":0}
	task 1 slot: {"cores":"0-3","count":2,"gpus":"","id":0,"label":"task","ntasks":3,"task_index":1}
	task 2 slot: {"cores":"0-3","count":2,"gpus":"","id":0,"label":"task","ntasks":3,"task_index":2}
	task 3 slot: {"cores":"0-3","count":2,"gpus":"","id":0,"label":"task","ntasks":1,"task_index":0}
	EOF
	test_cmp map-uneven.expected map-uneven.out
'
test_expect_success 'taskmap plugin with slots in R works' '
	cat <<-EOF >taskmap-initrc.lua &&
	plugin.searchpath = "${PLUGINPATH}"
	plugin.load { file = "taskmap-reverse.so" }
	EOF
	id=$(flux submit -n4 -o userrc=taskmap-initrc.lua --taskmap=reverse \
	    --setattr=system.alloc-bypass.R="$(cat R.even-slots)" ./map.sh) &&
	flux job attach $id | sort -n >map-reverse.out &&
	test "$(flux job taskmap $id)" = "[[1,1,2,1],[0,1,2,1]]" &&
	flux job taskmap --to=multiline $id >map-reverse.expected &&
	test_cmp map-reverse.expected map-reverse.out
'
#
# Multiple tasks bound to slot labels, as for RFC 14 "or" slots, where the
# scheduler chooses a label for each slot and the other labels are unused
#
test_expect_success 'create or slots test script' '
	cat <<-"EOF" >app.sh &&
	#!/bin/sh
	echo $FLUX_TASK_RANK: $1 $(flux getattr rank)
	EOF
	chmod +x app.sh
'
# Usage: or_jobspec R
# Create a jobspec with tasks app.sh alpha (slot alpha), app.sh beta (slot
# beta), and app.sh gamma (slot gamma), using alloc-bypass R.
or_jobspec() {
	flux run --dry-run -N2 --setattr=system.alloc-bypass.R="$1" \
	    ./app.sh alpha | \
	    jq ".resources[0].with[0].label = \"alpha\" |
	        .tasks = [
	          (.tasks[0] | .slot = \"alpha\"),
	          (.tasks[0] | .slot = \"beta\" | .command[1] = \"beta\"),
	          (.tasks[0] | .slot = \"gamma\" | .command[1] = \"gamma\")
	        ] |
	        .tasks[].count = {\"per_slot\": 1}"
}
# Usage: or_R SLOTS0 SLOTS1
# Create R with 4 cores on ranks 0 and 1 with the RFC 20 slots arrays
# SLOTS0 and SLOTS1
or_R() {
	flux R encode -r 0-1 -c 0-3 | \
	    jq -c --argjson s0 "$1" --argjson s1 "$2" "
		.execution.R_lite = [
		    (.execution.R_lite[0] | .rank = \"0\" | .slots = \$s0),
		    (.execution.R_lite[0] | .rank = \"1\" | .slots = \$s1)]"
}
test_expect_success 'or slots: each rank runs the task of its slot label' '
	or_R "[{\"label\":\"alpha\",\"count\":2,\"core\":\"0-3\"}]" \
	    "[{\"label\":\"beta\",\"count\":2,\"core\":\"0-3\"}]" >R.or &&
	or_jobspec "$(cat R.or)" >or.json &&
	id=$(flux job submit or.json) &&
	flux job attach $id | sort -n >or.out &&
	cat <<-EOF >or.expected &&
	0: alpha 0
	1: alpha 0
	2: beta 1
	3: beta 1
	EOF
	test_cmp or.expected or.out
'
test_expect_success 'or slots: tasks on one rank run the task of their slot' '
	or_R "[{\"label\":\"alpha\",\"count\":1,\"core\":\"0-1\"},
	    {\"label\":\"beta\",\"count\":1,\"core\":\"2-3\"}]" \
	    "[{\"label\":\"gamma\",\"count\":2,\"core\":\"0-3\"}]" >R.or-mixed &&
	or_jobspec "$(cat R.or-mixed)" >or-mixed.json &&
	id=$(flux job submit or-mixed.json) &&
	flux job attach $id | sort -n >or-mixed.out &&
	cat <<-EOF >or-mixed.expected &&
	0: alpha 0
	1: beta 0
	2: gamma 1
	3: gamma 1
	EOF
	test_cmp or-mixed.expected or-mixed.out
'
test_expect_success 'or slots: task slot info reports the slot label' '
	cat <<-EOF >or-info.lua &&
	plugin.searchpath = "${PLUGINPATH}"
	plugin.load { file = "slot-info.so" }
	EOF
	jq ".attributes.system.shell.options.userrc = \"or-info.lua\"" \
	    or-mixed.json >or-info.json &&
	id=$(flux job submit or-info.json) &&
	flux job attach $id 2>&1 | sed -n "s/^.*slot-info: //p" | \
	    grep "^task" | sort -n -k2 >or-info.out &&
	test_debug "cat or-info.out" &&
	grep "task 0 slot: .*\"label\":\"alpha\"" or-info.out &&
	grep "task 1 slot: .*\"label\":\"beta\"" or-info.out &&
	grep "task 2 slot: .*\"label\":\"gamma\"" or-info.out
'
test_expect_success 'or slots: cyclic taskmap runs the task of each slot' '
	jq ".attributes.system.shell.options.taskmap =
	    {\"scheme\": \"cyclic\", \"value\": \"\"}" \
	    or-mixed.json >or-cyclic.json &&
	id=$(flux job submit or-cyclic.json) &&
	flux job attach $id | sort -n >or-cyclic.out &&
	cat <<-EOF >or-cyclic.expected &&
	0: alpha 0
	1: gamma 1
	2: beta 0
	3: gamma 1
	EOF
	test_cmp or-cyclic.expected or-cyclic.out
'
test_expect_success 'or slots: without slots in R the job fails' '
	or_jobspec "$(cat R.noslots)" >or-noslots.json &&
	id=$(flux job submit or-noslots.json) &&
	test_must_fail flux job attach $id 2>or-noslots.err &&
	test_debug "cat or-noslots.err" &&
	grep "R has no slots, but jobspec uses multiple task slot labels" \
	    or-noslots.err
'
test_expect_success 'or slots: per-resource with multiple labels fails' '
	jq ".attributes.system.shell.options[\"per-resource\"] =
	    {\"type\": \"node\"}" or.json >or-per-resource.json &&
	id=$(flux job submit or-per-resource.json) &&
	test_must_fail flux job attach $id 2>or-per-resource.err &&
	test_debug "cat or-per-resource.err" &&
	grep "per-resource cannot be used with multiple task slot labels" \
	    or-per-resource.err
'
test_expect_success 'tasks sharing one slot label without slots in R fail' '
	jq ".tasks[1].slot = \"alpha\" | .tasks[2].slot = \"alpha\"" \
	    or-noslots.json >one-label.json &&
	id=$(flux job submit one-label.json) &&
	test_must_fail flux job attach $id 2>one-label.err &&
	test_debug "cat one-label.err" &&
	grep "multiple tasks bound to slot label alpha are not supported" \
	    one-label.err
'
test_expect_success 'or slots: slot label not in tasks fails with an error' '
	or_R "[{\"label\":\"alpha\",\"count\":2,\"core\":\"0-3\"}]" \
	    "[{\"label\":\"delta\",\"count\":2,\"core\":\"0-3\"}]" >R.or-bad &&
	or_jobspec "$(cat R.or-bad)" >or-bad.json &&
	id=$(flux job submit or-bad.json) &&
	test_must_fail flux job attach $id 2>or-bad.err &&
	test_debug "cat or-bad.err" &&
	grep "R slot label delta is not the slot label of a jobspec task" \
	    or-bad.err
'
test_expect_success 'or slots: single task with other R slot labels fails' '
	or_R "[{\"label\":\"small\",\"count\":2,\"core\":\"0-3\"}]" \
	    "[{\"label\":\"big\",\"count\":1,\"core\":\"0-3\"}]" >R.or-sched &&
	test_must_fail flux run -N2 -n3 \
	    --setattr=system.alloc-bypass.R="$(cat R.or-sched)" \
	    ./app.sh default 2>or-sched.err &&
	test_debug "cat or-sched.err" &&
	grep "R slot label .* is not the slot label of a jobspec task" \
	    or-sched.err
'
test_expect_success 'MPMD: each task runs per_slot tasks in its slots' '
	or_R "[{\"label\":\"alpha\",\"count\":2,\"core\":\"0-1\"},
	    {\"label\":\"beta\",\"count\":1,\"core\":\"2-3\"}]" \
	    "[{\"label\":\"alpha\",\"count\":2,\"core\":\"0-1\"}]" >R.mpmd &&
	or_jobspec "$(cat R.mpmd)" | \
	    jq ".tasks[1].count = {\"per_slot\": 3}" >mpmd.json &&
	id=$(flux job submit mpmd.json) &&
	flux job attach $id | sort -n >mpmd.out &&
	test_debug "cat mpmd.out" &&
	test $(grep -c ": alpha 0$" mpmd.out) -eq 2 &&
	test $(grep -c ": beta 0$" mpmd.out) -eq 3 &&
	test $(grep -c ": alpha 1$" mpmd.out) -eq 2 &&
	test $(wc -l <mpmd.out) -eq 7
'
test_expect_success 'MPMD: task slot info reports per_slot tasks' '
	cat <<-EOF >mpmd-info.lua &&
	plugin.searchpath = "${PLUGINPATH}"
	plugin.load { file = "slot-info.so" }
	EOF
	jq ".attributes.system.shell.options.userrc = \"mpmd-info.lua\"" \
	    mpmd.json >mpmd-info.json &&
	id=$(flux job submit mpmd-info.json) &&
	flux job attach $id 2>&1 | sed -n "s/^.*slot-info: //p" | \
	    grep "label\":\"beta" | grep "^task" >mpmd-info.out &&
	test_debug "cat mpmd-info.out" &&
	test $(grep -c "\"count\":1,.*\"ntasks\":3" mpmd-info.out) -eq 3
'
test_expect_success 'MPMD: cpu-affinity=on binds tasks to the shell slot groups' '
	or_jobspec "$(cat R.mpmd)" | \
	    jq ".tasks |= .[0:2] | .tasks[1].count = {\"per_slot\": 3}
		| .attributes.system.shell.options[\"cpu-affinity\"] =
		    \"dry-run\"" >mpmd-cpu.json &&
	sierra_run "flux job attach \$(flux job submit mpmd-cpu.json)" 2>&1 | \
	    grep -o "\(task [0-9]*: \)*cpus: .*" >mpmd-cpu.out &&
	test_debug "cat mpmd-cpu.out" &&
	sort mpmd-cpu.out >mpmd-cpu.sorted &&
	cat <<-EOF >mpmd-cpu.expected &&
	cpus: 0-15
	cpus: 0-7
	EOF
	test_cmp mpmd-cpu.expected mpmd-cpu.sorted
'
test_expect_success 'MPMD: cpu-affinity=per-task binds each task within its slot group' '
	jq ".attributes.system.shell.options[\"cpu-affinity\"] =
		\"dry-run,per-task\"" mpmd-cpu.json >mpmd-pertask.json &&
	jq ".attributes.system.shell.options.taskmap =
		{\"scheme\": \"cyclic\", \"value\": \"\"}" \
	    mpmd-pertask.json >mpmd-pertask-cyclic.json &&
	sierra_run "flux job attach \$(flux job submit mpmd-pertask.json) &&
	    flux job attach \$(flux job submit mpmd-pertask-cyclic.json)" \
	    2>&1 | grep -o "task [0-9]*: cpus: .*" >mpmd-pertask.out &&
	test_debug "cat mpmd-pertask.out" &&
	sort mpmd-pertask.out >mpmd-pertask.sorted &&
	cat <<-EOF >mpmd-pertask.expected &&
	task 0: cpus: 0-3
	task 0: cpus: 0-3
	task 1: cpus: 0-3
	task 1: cpus: 4-7
	task 2: cpus: 4-7
	task 2: cpus: 8-11
	task 3: cpus: 4-7
	task 3: cpus: 8-11
	task 4: cpus: 12-15
	task 4: cpus: 8-11
	task 5: cpus: 0-3
	task 5: cpus: 8-11
	task 6: cpus: 12-15
	task 6: cpus: 4-7
	EOF
	test_cmp mpmd-pertask.expected mpmd-pertask.sorted
'
test_expect_success 'MPMD: a total task count with multiple tasks fails' '
	jq ".tasks[1].count = {\"total\": 3}" mpmd.json >mpmd-total.json &&
	id=$(flux job submit mpmd-total.json) &&
	test_must_fail flux job attach $id 2>mpmd-total.err &&
	test_debug "cat mpmd-total.err" &&
	grep "count must be per_slot with multiple tasks" mpmd-total.err
'
test_expect_success 'a total task count of 0 fails' '
	flux run --dry-run -n1 true >total0-base.json &&
	jq ".tasks[0].count = {\"total\": 0}" total0-base.json >total0.json &&
	id=$(flux job submit --flags=novalidate total0.json) &&
	test_must_fail flux job attach $id 2>total0.err &&
	test_debug "cat total0.err" &&
	grep "count total must be > 0" total0.err
'
test_expect_success 'or slots: tasks sharing a slot label with slots fail' '
	jq ".tasks[1].slot = \"alpha\"" or.json >shared.json &&
	id=$(flux job submit shared.json) &&
	test_must_fail flux job attach $id 2>shared.err &&
	test_debug "cat shared.err" &&
	grep "multiple tasks bound to slot label alpha are not supported" \
	    shared.err
'
test_expect_success 'or slots: tasks sharing an unassigned slot label work' '
	jq ".tasks[2].slot = \"beta\"" or.json >shared-unused.json &&
	or_R "[{\"label\":\"alpha\",\"count\":2,\"core\":\"0-3\"}]" \
	    "[{\"label\":\"alpha\",\"count\":2,\"core\":\"0-3\"}]" >R.or-alpha &&
	jq ".attributes.system[\"alloc-bypass\"].R = $(cat R.or-alpha)" \
	    shared-unused.json >shared-unused2.json &&
	id=$(flux job submit shared-unused2.json) &&
	flux job attach $id | sort -n >shared-unused.out &&
	test_debug "cat shared-unused.out" &&
	test $(grep -c ": alpha " shared-unused.out) -eq 4
'
test_expect_success 'unload alloc-bypass plugin' '
	flux jobtap remove alloc-bypass.so
'
test_expect_success 'reload sched-simple with slots option' '
	flux module reload sched-simple slots
'
test_expect_success 'scheduler adds slots to R' '
	id=$(flux submit -N2 -n4 ./map.sh) &&
	flux job wait-event -vt 15 $id clean &&
	flux job info $id R | jq -e ".execution.R_lite[0].slots[0].count == 2"
'
test_expect_success 'scheduler slots use jobspec slot label' '
	flux run --dry-run -n2 ./map.sh | \
	    jq ".resources[0].label = \"foo\" | .tasks[0].slot = \"foo\"" \
	    >foo.json &&
	id=$(flux job submit foo.json) &&
	flux job wait-event -vt 15 $id clean &&
	flux job info $id R | jq -e ".execution.R_lite[0].slots[0].label == \"foo\""
'
test_expect_success 'uneven task distribution across nodes works with slots' '
	id=$(flux submit -N2 -n3 -o verbose ./map.sh) &&
	flux job attach $id >uneven.out 2>uneven.err &&
	test_debug "cat uneven.err" &&
	test "$(flux job taskmap $id)" = "[[0,1,2,1],[1,1,1,1]]"
'
# Without slots, the shell removes the cores of unused slots so that all
# tasks get the same number of cores (#7174). With slots in R, the cores of
# a slot group are a pool for its tasks, so the task on rank 1 uses both.
test_expect_success 'uneven task distribution keeps slot group cores' '
	test_must_fail grep "adjusted cores" uneven.err &&
	sierra_run "flux module reload sched-simple slots && \
	    flux run -N2 -n3 -o cpu-affinity=dry-run true" \
	    >uneven-cpus.out 2>&1 &&
	test_debug "cat uneven-cpus.out" &&
	grep "flux-shell\[1\]: cpu-affinity: cpus: 0-7$" uneven-cpus.out
'
test_expect_success 'flux job taskmap matches task placement with slots' '
	id=$(flux submit -N4 --tasks-per-node=2 ./map.sh) &&
	flux job attach $id | sort -n >$id.output &&
	flux job taskmap --to=multiline $id >$id.expected &&
	test_cmp $id.expected $id.output
'
test_expect_success 'reload sched-simple without slots option' '
	flux module reload sched-simple
'
test_done
