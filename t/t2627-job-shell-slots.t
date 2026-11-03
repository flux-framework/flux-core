#!/bin/sh
#
test_description='Test job shell task placement with RFC 20 slots in R'

. `dirname $0`/sharness.sh

test_under_flux 4 job

# Print "<task rank>: <broker rank>" for each task sorted by task rank
cat <<'EOF' >map.sh
#!/bin/sh
echo $FLUX_TASK_RANK: $(flux getattr rank)
EOF
chmod +x map.sh

# jq function to convert an object of LABEL: {count, core, ...} to an
# RFC 20 slots array with one group per label, for brevity in tests.
groups='def groups: if type == "object"
		then to_entries | map({label: .key} + .value) else . end;'

# Usage: make_R SLOTS0 SLOTS1
# Create R with 4 cores on rank 0 and 2 cores on rank 1, where SLOTSn is
# the slots for rank n, as an object of label: group, or null to omit slots.
make_R() {
	flux R encode -r 0 -c 0-3 >r0.json &&
	flux R encode -r 1 -c 0-1 >r1.json &&
	cat r0.json r1.json | flux R append | \
	    jq -c --argjson s0 "$1" --argjson s1 "$2" "$groups"'
		.execution.R_lite |= map(
		    if .rank == "0"
		    then (if $s0 then .slots = ($s0 | groups) else . end)
		    else (if $s1 then .slots = ($s1 | groups) else . end) end)'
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
	make_R "{\"task\":{\"count\":3,\"core\":\"0-2\"}}" \
	    "{\"task\":{\"count\":1,\"core\":\"0-1\"}}" >R.slots &&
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
	make_R "{\"cpu\":{\"count\":1,\"core\":\"0-1\"},\
\"other\":{\"count\":1,\"core\":\"2-3\"}}" \
	    "{\"cpu\":{\"count\":2,\"core\":\"0-1\"}}" >R.label &&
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
	make_R "{\"task\":{\"count\":3,\"core\":\"0-3\"}}" \
	    "{\"task\":{\"count\":1,\"core\":\"0-1\"}}" >R.bad &&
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
	    jq -c "$groups .execution.R_lite |= map(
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
test_expect_success 'unload alloc-bypass plugin' '
	flux jobtap remove alloc-bypass.so
'
test_done
