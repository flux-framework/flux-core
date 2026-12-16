#!/bin/sh
#

test_description='Test tcsh completion of flux commands'

. $(dirname $0)/sharness.sh

FLUX_COMPLETION=${FLUX_BUILD_DIR}/etc/completions/flux
FLUX_TCSH_IN=${SHARNESS_TEST_SRCDIR}/../etc/completions/flux.tcsh.in
FLUX_CSH_IN=${SHARNESS_TEST_SRCDIR}/../etc/completions/flux.csh.in
runpty=${SHARNESS_TEST_SRCDIR}/scripts/runpty.py

if ! test -f "$FLUX_COMPLETION"; then
    skip_all='skipping tcsh completion tests: completions/flux not built'
    test_done
fi

test_under_flux 1 job

command -v tcsh >/dev/null && test_set_prereq HAVE_TCSH

# candidates LINE: print what the tcsh rule gets for command line LINE
candidates() {
    COMMAND_LINE="$1" BASH_ENV= bash --norc --noprofile "$FLUX_COMPLETION"
}

# candidates_are LINE WORD...: succeed if the candidates are exactly WORD...
candidates_are() {
    line=$1
    shift
    candidates "$line" >candidates.out &&
    if test $# -eq 0; then
        test_must_be_empty candidates.out
    else
        printf "%s\n" "$@" >candidates.exp &&
        test_cmp candidates.exp candidates.out
    fi
}

test_expect_success 'create flux.tcsh for the build tree' '
    sed -e "s|@fluxbashcompletion@|$FLUX_COMPLETION|" \
        -e "s|@fluxtcshcompletion@|flux.tcsh|" "$FLUX_TCSH_IN" >flux.tcsh &&
    test_must_fail grep @ flux.tcsh
'
test_expect_success 'create files and a job' '
    mkdir testdir &&
    touch testfile &&
    jobid=$(flux submit --wait-event=start sleep inf) &&
    f58plain=$(flux job id --to=f58plain $jobid)
'
test_expect_success 'sourcing the script prints nothing' '
    COMMAND_LINE="flux upt" bash -c ". $FLUX_COMPLETION" >source.out &&
    test_must_be_empty source.out
'
test_expect_success 'script prints nothing without COMMAND_LINE' '
    (unset COMMAND_LINE && bash "$FLUX_COMPLETION" >nocl.out) &&
    test_must_be_empty nocl.out
'
test_expect_success 'subcommand is completed' '
    candidates_are "flux upt" uptime
'
test_expect_success 'leading white space is ignored' '
    candidates_are " flux upt" uptime
'
test_expect_success 'empty word lists subcommands and options' '
    candidates "flux " >top.out &&
    grep -x uptime top.out &&
    grep -x -- --help top.out
'
test_expect_success 'option is completed' '
    candidates_are "flux run --qui" --quiet
'
test_expect_success 'option that takes a value is printed twice (no space)' '
    candidates_are "flux run --setat" --setattr= --setattr=
'
test_expect_success 'value after = is printed with its option' '
    candidates_are "flux cancel --states=pe" --states=pending
'
test_expect_success 'comma-separated value is printed whole' '
    candidates_are "flux cancel --states=pending,ru" \
        --states=pending,run --states=pending,running
'
test_expect_success 'directory value gets a / and no space' '
    candidates_are "flux run --cwd=testd" --cwd=testdir/ --cwd=testdir/
'
test_expect_success 'file names are completed, directories with /' '
    candidates_are "flux dump test" testdir/ testfile
'
test_expect_success 'short option is completed' '
    candidates_are "flux run -q" -q
'
test_expect_success 'job IDs are completed' '
    candidates_are "flux cancel " $jobid &&
    candidates_are "flux cancel f" $f58plain
'
test_expect_success 'words in COMMAND_LINE are not glob patterns' '
    test_when_finished "rm -f upt" &&
    touch upt &&
    candidates_are "flux up?" &&
    candidates_are "flux run --cwd=*"
'
test_expect_success 'COMMAND_LINE is not evaluated' '
    candidates "flux \$(touch pwned1) " &&
    candidates "flux dump \`touch pwned2\`" &&
    candidates "flux run --cwd=\$(touch pwned3)" &&
    test ! -e pwned1 &&
    test ! -e pwned2 &&
    test ! -e pwned3
'
# Run the command of the rule in flux.tcsh, as tcsh would
test_expect_success 'rule command reads no bash startup file' '
    cmd=$(sed -n "s/^complete flux .p,\*,\`\(.*\)\`,.$/\1/p" flux.tcsh) &&
    test -n "$cmd" &&
    echo "touch bashenv-read" >bashenv &&
    BASH_ENV=$(pwd)/bashenv COMMAND_LINE="flux upt" sh -c "$cmd" >rule.out &&
    test ! -e bashenv-read &&
    echo uptime >rule.exp &&
    test_cmp rule.exp rule.out
'

#
# Tests that need tcsh
#
test_expect_success HAVE_TCSH 'tcsh: flux.tcsh defines the flux rule' '
    tcsh -f -c "source flux.tcsh; complete flux" >rule.tcsh &&
    test_debug "cat rule.tcsh" &&
    grep "^.p,\*,\`.*BASH_ENV= bash.*/etc/completions/flux\`," rule.tcsh
'
test_expect_success HAVE_TCSH 'tcsh: flux.csh enables the rule if interactive' '
    sed "s|@fluxtcshcompletion@|$(pwd)/flux.tcsh|g" \
        "$FLUX_CSH_IN" >flux.csh &&
    test_must_fail grep @ flux.csh &&
    tcsh -f -c "set prompt=\"> \"; source flux.csh; complete flux" \
        >rule-csh.tcsh &&
    test_cmp rule.tcsh rule-csh.tcsh &&
    tcsh -f -c "source flux.csh; complete flux" >rule-noprompt.tcsh &&
    test_must_be_empty rule-noprompt.tcsh
'

# tab KEYS LINE: type KEYS then Tab in interactive tcsh, and succeed if the
# command line is then LINE (Z marks the end of the line). Interactive
# tcsh ignores SIGTERM, so a timeout sends SIGKILL.
tab() {
    cat >tab.json <<-EOF &&
	[{"expect":"> ", "send":"set edit; source flux.tcsh; echo READY\\n",
	  "timeout":15},
	 {"expect":"\\nREADY", "send":"$1\\t\\u0005Z\\u0001echo LINE:\\n",
	  "timeout":15},
	 {"expect":"\\nLINE:${2}Z\\r", "send":"exit\\n", "timeout":15}]
	EOF
    $runpty -o tab.out --expect=tab.json --timeout=KILL@30 tcsh -f
    rc=$?
    test_debug "cat tab.out"
    return $rc
}

test_expect_success HAVE_TCSH 'tcsh: Tab completes a subcommand' '
    tab "flux upt" "flux uptime "
'
test_expect_success HAVE_TCSH 'tcsh: Tab completes an option' '
    tab "flux run --qui" "flux run --quiet "
'
test_expect_success HAVE_TCSH 'tcsh: Tab adds no space after --opt=' '
    tab "flux run --setat" "flux run --setattr="
'
test_expect_success HAVE_TCSH 'tcsh: Tab completes a value after =' '
    tab "flux cancel --states=pe" "flux cancel --states=pending "
'
test_expect_success HAVE_TCSH 'tcsh: Tab adds no space after a directory' '
    tab "flux dump testd" "flux dump testdir/"
'
test_expect_success HAVE_TCSH 'tcsh: Tab completes a job ID' '
    tab "flux cancel f" "flux cancel $f58plain "
'
test_expect_success 'cancel the job' '
    flux cancel $jobid
'
test_done
