#!/bin/sh

test_description='Test job constraints'

. $(dirname $0)/sharness.sh

test_under_flux 4 job -Slog-stderr-level=1

test_expect_success 'flux run: --requires option works' '
	flux run --dry-run \
		--env=-* \
		--requires=foo,bar \
		--requires=^baz \
		 true | \
		jq '.attributes.system.constraints' > constraints.json &&
	test_debug "jq -S . < constraints.json" &&
	jq -e ".properties[0] == \"foo\"" < constraints.json &&
	jq -e ".properties[1] == \"bar\"" < constraints.json &&
	jq -e ".properties[2] == \"^baz\"" < constraints.json
'
test_expect_success 'reload scheduler with properties set' '
	flux kvs put resource.R="$(flux kvs get resource.R | \
		flux R set-property xx:2-3 yy:0-2)" &&
	flux module unload sched-simple &&
	flux module reload resource noverify &&
	flux module load sched-simple
'
test_expect_success 'reload ingest with only feasibility validator' '
	flux module reload -f job-ingest validator-plugins=feasibility
'
test_expect_success 'scheduler rejects jobs with invalid requires' '
	test_must_fail flux submit --requires=x hostname &&
	test_must_fail flux submit --requires="&x" hostname
'
test_expect_success 'scheduler rejects jobs with invalid constraints' '
	test_must_fail flux submit --setattr=system.constraints.foo=[] \
		 hostname &&
	test_must_fail flux submit --setattr=system.constraints.and={} \
		 hostname
'
test_expect_success 'reload ingest with feasibility,jobspec validators' '
	flux module reload -f job-ingest validator-plugins=jobspec,feasibility
'
test_expect_success 'scheduler rejects jobs with unsatisfiable constraints' '
	test_must_fail flux submit -N4 --requires=yy hostname
'
test_expect_success 'jobspec validator rejects invalid hostlist/ranks' '
	test_must_fail flux submit -n1 --requires=host:f[ hostname &&
	test_must_fail flux submit -n1 --requires=ranks:1-0 hostname
'
test_expect_success 'jobspec validator rejects invalid constraint operation' '
	test_must_fail flux submit -n1 --requires=foo:bar hostname
'
# Comparison constraints, e.g. --requires=tdp_power:'<400'. Only the jobspec
# validator is loaded: sched-simple (feasibility) does not know comparisons.
# Jobs are submitted on hold so that nothing is scheduled.
test_expect_success 'reload ingest with only the jobspec validator' '
	flux module reload -f job-ingest validator-plugins=jobspec
'
test_expect_success 'jobspec validator accepts explicit comparison constraints' '
	id=$(flux submit --urgency=hold \
	  --setattr=system.constraints='\''{"lt": [{"property": "tdp_power", "value": 400}]}'\'' hostname) &&
	flux cancel $id
'
test_expect_success 'jobspec validator accepts explicit comparison range' '
	id=$(flux submit --urgency=hold \
	  --setattr=system.constraints='\''{"and": [{"ge": [{"property": "tdp_power", "value": 100}]}, {"lt": [{"property": "tdp_power", "value": 400}]}]}'\'' hostname) &&
	flux cancel $id
'
test_expect_success 'jobspec validator rejects non-numeric comparison value' '
	cat <<-EOF >bad-constraint.json &&
	{"version":1,"resources":[{"type":"slot","count":1,"with":[{"type":"core","count":1}]}],"tasks":[{"command":["hostname"],"slot":"task","count":{"per_slot":1}}],"attributes":{"system":{"duration":0,"constraints":{"lt": [{"property": "tdp_power", "value": "abc"}]}}}}
	EOF
	test_must_fail flux submit --urgency=hold \
	  --setattr=system.constraints='\''{"lt": [{"property": "tdp_power", "value": "abc"}]}'\'' hostname 2>notnum.err &&
	test_debug "cat notnum.err" &&
	grep "not a number" notnum.err
'
test_expect_success 'jobspec validator rejects non-finite comparison value' '
	cat <<-EOF >non-finite.json &&
	{"version":1,"resources":[{"type":"slot","count":1,"label":"task","with":[{"type":"core","count":1}]}],"tasks":[{"command":["hostname"],"slot":"task","count":{"per_slot":1}}],"attributes":{"system":{"duration":0,"constraints":{"lt":[{"property":"tdp_power","value":1e999}]}}}}
	EOF
	flux job-validator --jobspec-only --plugins=jobspec \
	    < non-finite.json | jq -e ".errnum != 0 and \
	    (.errstr | contains(\"not a number\"))"
'
test_expect_success 'jobspec validator rejects malformed comparison object' '
	test_must_fail flux submit --urgency=hold \
	  --setattr=system.constraints='\''{"lt": [{"property": "tdp_power"}]}'\'' hostname 2>badobj.err &&
	test_debug "cat badobj.err" &&
	grep -i "property.*value\|exactly" badobj.err
'
test_expect_success 'jobspec validator rejects multiple values in comparison' '
	test_must_fail flux submit --urgency=hold \
	  --setattr=system.constraints='\''{"lt": [{"property": "tdp_power", "value": 400}, {"property": "tdp_power", "value": 500}]}'\'' hostname 2>multi.err &&
	test_debug "cat multi.err" &&
	grep "exactly one" multi.err
'
test_expect_success 'flux submit: --setattr with explicit comparison sets constraints' '
	flux submit --dry-run \
	  --setattr=system.constraints='\''{"lt": [{"property": "tdp_power", "value": 400}]}'\'' hostname | \
		jq -e ".attributes.system.constraints == {lt: [{property: \"tdp_power\", value: 400}]}"
'
test_expect_success 'old shorthand comparison is rejected via submit' '
	test_must_fail flux submit --urgency=hold \
	  --setattr=system.constraints='\''{"tdp_power": ["<400"]}'\'' hostname 2>oldform.err &&
	test_debug "cat oldform.err" &&
	grep "unknown constraint operator" oldform.err
'
test_expect_success 'jobspec validator rejects invalid constraint operation' '
	test_must_fail flux submit -n1 --requires=foo:bar hostname
'
test_expect_success 'reload ingest with feasibility,jobspec validators again' '
	flux module reload -f job-ingest validator-plugins=jobspec,feasibility
'
test_expect_success 'flux bulksubmit: --requires works with scheduler' '
	flux bulksubmit --wait --log=job.{}.id -n1 --requires={} \
		flux getattr rank \
		::: xx yy xx,yy ^xx ^yy \
		    rank:1 rank:3 -rank:0-2 \
		    host:$(hostname) &&
	result=$(flux job attach $(cat job.xx.id)) &&
	test_debug "echo xx: $result" &&
	test $result -eq 2 -o $result -eq 3 &&
	result=$(flux job attach $(cat job.yy.id)) &&
	test_debug "echo yy: $result" &&
	test $result -eq 0 -o $result -eq 1 &&
	result=$(flux job attach $(cat job.xx,yy.id)) &&
	test_debug "echo xx,yy: $result" &&
	test $result -eq 2 &&
	result=$(flux job attach $(cat "job.^yy.id")) &&
	test_debug "echo ^yy: $result" &&
	test $result -eq 3 &&
	result=$(flux job attach $(cat "job.^xx.id")) &&
	test_debug "echo ^xx: $result" &&
	test $result -eq 0 -o $result -eq 1 &&
	result=$(flux job attach $(cat "job.rank:1.id")) &&
	test_debug "echo rank:1: $result" &&
	test $result -eq 1 &&
	result=$(flux job attach $(cat "job.rank:3.id")) &&
	test_debug "echo rank:3: $result" &&
	test $result -eq 3 &&
	result=$(flux job attach $(cat "job.-rank:0-2.id")) &&
	test_debug "echo -rank:0-2: $result" &&
	test $result -eq 3 &&
	result=$(flux job attach $(cat "job.host:$(hostname).id")) &&
	test_debug "echo host:hostname: $result"
'
test_expect_success 'scheduler does not schedule down nodes with constraints' '
	flux resource drain 2 &&
	id=$(flux submit -N1 --requires xx,yy flux getattr rank) &&
	flux job wait-event $id priority &&
	flux jobs &&
	test $(flux jobs -no {state} $id) = "SCHED" &&
	flux resource undrain 2 &&
	flux job wait-event -vt 5 $id clean
'
test_expect_success 'scheduler does not schedule down nodes with constraints' '
	flux resource drain 0 &&
	id=$(flux submit -N3 --requires yy flux getattr rank) &&
	flux job wait-event $id priority &&
	flux jobs &&
	test $(flux jobs -no {state} $id) = "SCHED" &&
	flux resource undrain 0 &&
	flux job wait-event -vt 5 $id clean
'
test_done
