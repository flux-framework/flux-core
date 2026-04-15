#!/bin/bash
#

test_description='Test bash completions for flux commands'

# test_under_flux re-executes this script via 'sh $0'.  Re-exec as bash
# immediately so the rest of the script can use bash-specific features.
[ -z "$BASH_VERSION" ] && exec bash "$0" "$@"
# Where sh is bash, as on el8, bash does not re-exec above, and runs this
# script in POSIX mode. Leave POSIX mode.
set +o posix

. "$(dirname $0)"/sharness.sh

FLUX_COMPLETION=${SHARNESS_TEST_SRCDIR}/../etc/completions/flux.pre

if ! test -f "$FLUX_COMPLETION"; then
    skip_all='skipping bash completion tests: flux.pre not found'
    test_done
fi

SIZE=2
test_under_flux ${SIZE} job

shopt -s extglob

# compopt is only valid inside a real readline completion context.
# Stub it out so completion functions don't error when called directly.
compopt() { :; }

#
# Stub out 'flux' so static completion tests don't need a live instance.
# This is overridden in the dynamic section below via 'unset -f flux'.
#
flux() {
    # Automatic completion reads the description of a command
    if [[ ${@: -1} == --_list_options ]]; then
        command flux "$@"
        return
    fi
    local subcmd="$1"; shift
    case "$subcmd" in
    jobs)
        echo "ƒ111111111"
        echo "ƒ222222222"
        ;;
    queue)
        # 'flux queue list -no {queue}' output format: one name per line
        echo "default"
        echo "batch"
        ;;
    *)
        return 1
        ;;
    esac
}
export -f flux

# shellcheck source=/dev/null
. "$FLUX_COMPLETION"

# The installed script also lists the flux-core commands that are not
# builtins. Only flux-core commands are completed automatically without a
# drop-in file.
eval $(bash "${SHARNESS_TEST_SRCDIR}/../etc/completions/get_core_commands.sh" \
    "${SHARNESS_TEST_SRCDIR}/../src/cmd/Makefile.am" \
    "${SHARNESS_TEST_SRCDIR}/../src/broker/Makefile.am")

# Save the real __get_flux_subcommands before the static stub overrides it
_orig_get_flux_subcommands=$(declare -f __get_flux_subcommands)

# Override __get_flux_subcommands so top-level completion works without
# a real FLUX_EXEC_PATH pointing to installed binaries.
__get_flux_subcommands() {
    echo "jobs submit run alloc batch bulksubmit cancel job resource queue \
          overlay config module jobtap pgrep pkill pstree watch top dmesg \
          ping exec kvs cron start broker shutdown archive housekeeping uri \
          modprobe sproc proxy update hostlist dump restore R keygen logger \
          post-job-event fsck startlog pmi uptime version env cgroup \
          heaptrace lptest relay python python3.13 getattr setattr lsattr \
          content admin debug help"
}

# Temp file used to capture COMPREPLY across function calls
COMP_OUT=$(mktemp)
test_at_end_hook_() { rm -f "$COMP_OUT"; }

#
# run_completion CMDLINE
#
# Sets COMP_WORDS/COMP_CWORD/cur/prev from CMDLINE (last word is $cur),
# calls _flux_core, writes one completion per line to $COMP_OUT.
#
run_completion() {
    local cmdline="$1"
    read -ra COMP_WORDS <<< "$cmdline"
    # If cmdline ends with a space, the current word is empty
    if [[ "$cmdline" == *" " ]]; then
        COMP_WORDS+=("")
    fi
    COMP_CWORD=$(( ${#COMP_WORDS[@]} - 1 ))
    cur="${COMP_WORDS[$COMP_CWORD]}"
    prev="${COMP_WORDS[$COMP_CWORD-1]}"
    COMPREPLY=()
    _flux_core
    printf '%s\n' "${COMPREPLY[@]}" > "$COMP_OUT"
}

# run_completion_at CMDLINE -- like run_completion, but '|' in CMDLINE
# marks the cursor, and the function registered for flux is called.
run_completion_at() {
    local before="${1%%|*}" after="${1#*|}"
    COMP_LINE="$before$after"
    COMP_POINT=${#before}
    # The cursor must be inside or at the end of a word
    read -ra COMP_WORDS <<< "$COMP_LINE"
    read -ra _words_before <<< "$before"
    COMP_CWORD=$(( ${#_words_before[@]} - 1 ))
    COMPREPLY=()
    _flux_complete
    printf '%s\n' "${COMPREPLY[@]}" > "$COMP_OUT"
    unset COMP_LINE COMP_POINT
}

# completion_is WORD... -- succeeds if the last result is exactly WORD...
completion_is() { test "$(cat "$COMP_OUT")" = "$(printf '%s\n' "$@")"; }

# completion_has WORD  -- succeeds if WORD appears in last completion result
completion_has() { grep -qxF -- "$1" "$COMP_OUT"; }

# completion_lacks WORD -- succeeds if WORD does NOT appear
completion_lacks() { ! grep -qxF -- "$1" "$COMP_OUT"; }

# completion_has_match PATTERN -- succeeds if any line matches ERE pattern
completion_has_match() { grep -qE -- "$1" "$COMP_OUT"; }

# completion_empty -- succeeds if COMPREPLY was empty (e.g. file completion
# was delegated to readline via compopt -o default).
# Note: COMPREPLY=( $(compgen ...) ) with no matches still produces a
# one-element empty-string array, so we check for any non-empty line content
# rather than file size.
completion_empty() { ! grep -q . "$COMP_OUT"; }

#
# Top-level command completion
#
test_expect_success 'top-level: completes known subcommands' '
    run_completion "flux " &&
    completion_has "jobs" &&
    completion_has "submit" &&
    completion_has "run" &&
    completion_has "cancel"
'
test_expect_success 'top-level: completes flux options' '
    run_completion "flux -" &&
    completion_has "--verbose" &&
    completion_has "--version"
'

test_expect_success 'command lookup finds the command by its position' '
    COMP_WORDS=(flux job job) &&
    COMP_CWORD=2 &&
    test "$(_flux_get_cmd)" = "job" &&
    COMP_WORDS=(flux -v jo) &&
    test -z "$(_flux_get_cmd)" &&
    COMP_WORDS=(flux queue "q*") &&
    test "$(_flux_get_cmd)" = "queue"
'
test_expect_success 'top-level: completes commands after a flux option' '
    run_completion "flux -v jo" &&
    completion_has "jobs"
'
test_expect_success 'top-level: no commands after an unknown command' '
    run_completion "flux nosuchcmd -x " &&
    completion_empty
'

#
# flux-pkill
#
test_expect_success 'pkill: completes --wait' '
    run_completion "flux pkill --" &&
    completion_has "--wait"
'
test_expect_success 'pkill: completes --queue' '
    run_completion "flux pkill --" &&
    completion_has "--queue="
'

#
# flux-watch
#
test_expect_success 'watch: completes -v short form' '
    run_completion "flux watch -" &&
    completion_has "-v"
'
test_expect_success 'watch: completes --verbose' '
    run_completion "flux watch --" &&
    completion_has "--verbose"
'

#
# flux-exec
#
test_expect_success 'exec: completes --with-imp' '
    run_completion "flux exec --" &&
    completion_has "--with-imp"
'
test_expect_success 'exec: completes --jobid' '
    run_completion "flux exec --" &&
    completion_has "--jobid="
'
test_expect_success 'exec: --jobid completes with active jobids' '
    run_completion "flux exec --jobid " &&
    completion_has "ƒ111111111"
'

#
# flux-queue
#
test_expect_success 'queue enable: completes --quiet and --verbose' '
    run_completion "flux queue enable --" &&
    completion_has "--quiet" &&
    completion_has "--verbose"
'
test_expect_success 'queue disable: completes --message' '
    run_completion "flux queue disable --" &&
    completion_has "--message="
'
test_expect_success 'queue start: completes --all' '
    run_completion "flux queue start --" &&
    completion_has "--all"
'
test_expect_success 'queue stop: completes --all and --message' '
    run_completion "flux queue stop --" &&
    completion_has "--all" &&
    completion_has "--message="
'
test_expect_success 'queue idle: completes --timeout and --quiet' '
    run_completion "flux queue idle --" &&
    completion_has "--timeout=" &&
    completion_has "--quiet"
'

#
# flux-submit/run/alloc/batch
#
test_expect_success 'submit: completes --quiet' '
    run_completion "flux submit --" &&
    completion_has "--quiet"
'
test_expect_success 'run: completes --quiet' '
    run_completion "flux run --" &&
    completion_has "--quiet"
'
test_expect_success 'batch: completes --broker-opts' '
    run_completion "flux batch --" &&
    completion_has "--broker-opts="
'
test_expect_success 'alloc: completes --broker-opts' '
    run_completion "flux alloc --" &&
    completion_has "--broker-opts="
'

#
# flux-R encode
#
test_expect_success 'R encode: completes --property' '
    run_completion "flux R encode --" &&
    completion_has "--property="
'

#
# flux-dump / flux-restore: file completion for positional arg
#
test_expect_success 'dump: completes options' '
    run_completion "flux dump --" &&
    completion_has "--verbose" &&
    completion_has "--quiet"
'
test_expect_success 'dump: non-option arg delegates to file completion' '
    run_completion "flux dump somefile" &&
    completion_empty
'
test_expect_success 'restore: completes options' '
    run_completion "flux restore --" &&
    completion_has "--verbose" &&
    completion_has "--quiet"
'
test_expect_success 'restore: non-option arg delegates to file completion' '
    run_completion "flux restore somefile" &&
    completion_empty
'

#
# flux-debug
#
test_expect_success 'debug: command name completes' '
    run_completion "flux deb" &&
    completion_has "debug"
'
test_expect_success 'debug: completes subcommands' '
    run_completion "flux debug " &&
    completion_has "alloc-check"
'
test_expect_success 'debug alloc-check: completes options' '
    run_completion "flux debug alloc-check --" &&
    completion_has "--outdir=" &&
    completion_has "--no-collect" &&
    completion_has "--verbose" &&
    completion_has "--color="
'
test_expect_success 'debug alloc-check: --outdir completes directories' '
    mkdir -p bundledir &&
    touch bundlefile &&
    run_completion "flux debug alloc-check --outdir bundle" &&
    completion_has "bundledir" &&
    completion_lacks "bundlefile"
'
test_expect_success 'debug alloc-check: --color= completes WHEN values' '
    run_completion "flux debug alloc-check --color=" &&
    completion_has "never" &&
    completion_has "always" &&
    completion_has "auto"
'

#
# flux-fsck
#
test_expect_success 'fsck: completes --verbose and --quiet' '
    run_completion "flux fsck --" &&
    completion_has "--verbose" &&
    completion_has "--quiet"
'
test_expect_success 'fsck: completes --repair and --job-aware' '
    run_completion "flux fsck --" &&
    completion_has "--repair" &&
    completion_has "--job-aware"
'
test_expect_success 'fsck: --rootref takes an argument (no completion)' '
    run_completion "flux fsck --rootref " &&
    completion_empty
'

#
# flux-startlog
#
test_expect_success 'startlog: completes --check and --quiet' '
    run_completion "flux startlog --" &&
    completion_has "--check" &&
    completion_has "--quiet"
'
test_expect_success 'startlog: completes --show-version' '
    run_completion "flux startlog --" &&
    completion_has "--show-version"
'

#
# flux-pmi
#
test_expect_success 'pmi: completes subcommands' '
    run_completion "flux pmi " &&
    completion_has "barrier" &&
    completion_has "get" &&
    completion_has "exchange"
'
test_expect_success 'pmi: completes --method and --verbose' '
    run_completion "flux pmi --" &&
    completion_has "--method=" &&
    completion_has "--verbose="
'
test_expect_success 'pmi barrier: completes --test-count and --test-timing' '
    run_completion "flux pmi barrier --" &&
    completion_has "--test-count=" &&
    completion_has "--test-timing"
'
test_expect_success 'pmi get: completes --ranks' '
    run_completion "flux pmi get --" &&
    completion_has "--ranks="
'
test_expect_success 'pmi exchange: completes --count' '
    run_completion "flux pmi exchange --" &&
    completion_has "--count="
'

#
# flux-pythonX.Y / flux-python-version: versioned python wrappers
#
test_expect_success 'python3: prefix completes to versioned pythonX.Y command' '
    run_completion "flux python3" &&
    completion_has_match "^python[0-9]+\.[0-9]" &&
    completion_lacks "python3"
'
test_expect_success 'python3.13: completes --get-path' '
    run_completion "flux python3.13 --" &&
    completion_has "--get-path"
'
test_expect_success 'python3.13: non-option arg delegates to file completion' '
    run_completion "flux python3.13 script.py" &&
    completion_empty
'
test_expect_success 'python: does not complete --get-path' '
    run_completion "flux python --" &&
    completion_lacks "--get-path"
'

#
# flux-batch: file completion for script arg
#
test_expect_success 'batch: non-option arg delegates to file completion' '
    run_completion "flux batch myscript" &&
    completion_empty
'

#
# flux-module load / flux-jobtap load: file completion for plugin path
#
test_expect_success 'module load: non-option arg delegates to file completion' '
    run_completion "flux module load /path/to/mod" &&
    completion_empty
'
test_expect_success 'jobtap load: non-option arg delegates to file completion' '
    run_completion "flux jobtap load /path/to/plugin" &&
    completion_empty
'

#
# flux-keygen (new)
#
test_expect_success 'keygen: completes --name and --meta' '
    run_completion "flux keygen --" &&
    completion_has "--name=" &&
    completion_has "--meta="
'

#
# flux-logger (new)
#
test_expect_success 'logger: completes --severity' '
    run_completion "flux logger --" &&
    completion_has "--severity="
'
test_expect_success 'logger: --severity completes log levels' '
    run_completion "flux logger --severity " &&
    completion_has "info" &&
    completion_has "debug" &&
    completion_has "err"
'

#
# flux-cancel: spot-check existing completion still works
#
test_expect_success 'cancel: completes --states' '
    run_completion "flux cancel --" &&
    completion_has "--states="
'
test_expect_success 'cancel: --states completes state names' '
    run_completion "flux cancel --states " &&
    completion_has "running" &&
    completion_has "pending"
'

#
# Dynamic jobid completion (stubbed)
#
test_expect_success 'cancel: non-option arg completes with jobids' '
    run_completion "flux cancel " &&
    completion_has "ƒ111111111"
'
test_expect_success 'job attach: completes with jobids' '
    run_completion "flux job attach " &&
    completion_has "ƒ111111111"
'
test_expect_success 'cancel: does not offer a jobid already given' '
    run_completion "flux cancel ƒ111111111 " &&
    completion_lacks "ƒ111111111" &&
    completion_has "ƒ222222222"
'
test_expect_success 'job kill: does not offer a jobid already given' '
    run_completion "flux job kill ƒ222222222 " &&
    completion_lacks "ƒ222222222" &&
    completion_has "ƒ111111111"
'
test_expect_success 'cancel: offers nothing when every jobid is given' '
    run_completion "flux cancel ƒ111111111 ƒ222222222 " &&
    completion_empty
'
test_expect_success 'cancel: a jobid given in f58plain form is not offered' '
    run_completion "flux cancel f111111111 " &&
    completion_lacks "ƒ111111111" &&
    completion_has "ƒ222222222"
'
test_expect_success 'flux is completed by _flux_complete' '
    complete -p flux | grep -w _flux_complete
'
test_expect_success 'cursor inside a complete jobid: jobid is kept' '
    run_completion_at "flux cancel ƒ1111|11111" &&
    completion_is "ƒ1111"
'
test_expect_success 'cursor inside a jobid: middle of the jobid is filled' '
    run_completion_at "flux cancel ƒ22|222222" &&
    completion_is "ƒ222"
'
test_expect_success 'cursor inside a word that matches nothing: nothing' '
    run_completion_at "flux cancel ƒ1|xyz" &&
    completion_empty
'
test_expect_success 'cursor at the end of a word: completes as before' '
    run_completion_at "flux cancel ƒ1|" &&
    completion_is "ƒ111111111"
'
test_expect_success 'cursor before a following word: completes as before' '
    run_completion_at "flux cancel ƒ2| ƒ111111111" &&
    completion_is "ƒ222222222"
'
test_expect_success 'cancel: a jobid being completed is still offered' '
    run_completion "flux cancel ƒ111111111 ƒ2" &&
    completion_has "ƒ222222222"
'

#
# Queue name completion (stubbed)
#
test_expect_success 'jobs: --queue completes queue names' '
    run_completion "flux jobs --queue " &&
    completion_has "default" &&
    completion_has "batch"
'
test_expect_success 'submit: --queue completes queue names' '
    run_completion "flux submit --queue " &&
    completion_has "default" &&
    completion_has "batch"
'

#
# Drop-in completions for commands not handled by flux-core
#
test_expect_success 'drop-in: create completion files' '
    mkdir -p dropin1 dropin2 &&
    cat >dropin2/ext-cmd <<-\EOF &&
	ext_cmd_loaded=$((ext_cmd_loaded+1))
	_flux_ext_ext_cmd() {
	    ext_cmd_args="$1|$2|$3"
	    COMPREPLY=( $(compgen -W "--alpha --beta" -- "$2") )
	}
	EOF
    cat >dropin1/first <<-\EOF &&
	_flux_ext_first() { COMPREPLY=(dropin1); }
	EOF
    cat >dropin2/first <<-\EOF &&
	_flux_ext_first() { COMPREPLY=(dropin2); }
	EOF
    cat >dropin1/jobs <<-\EOF &&
	_flux_ext_jobs() { COMPREPLY=(dropin1); }
	EOF
    cat >dropin1/nofunc <<-\EOF &&
	nofunc_loaded=1
	EOF
    cat >dropin1/jo <<-\EOF
	_flux_ext_jo() { COMPREPLY=(dropin1); }
	EOF
'
test_expect_success 'drop-in: completes from FLUX_BASH_COMPLETION_PATH' '
    FLUX_BASH_COMPLETION_PATH=$(pwd)/dropin1:$(pwd)/dropin2 &&
    run_completion "flux ext-cmd --" &&
    completion_has "--alpha" &&
    completion_has "--beta"
'
test_expect_success 'drop-in: function gets command, current, previous word' '
    run_completion "flux ext-cmd foo --b" &&
    test "$ext_cmd_args" = "ext-cmd|--b|foo" &&
    completion_has "--beta" &&
    completion_lacks "--alpha"
'
test_expect_success 'drop-in: file is sourced only once' '
    test "$ext_cmd_loaded" -eq 1
'
test_expect_success 'drop-in: first file found in path is used' '
    run_completion "flux first " &&
    completion_has "dropin1" &&
    completion_lacks "dropin2"
'
test_expect_success 'drop-in: command name being typed is still completed' '
    run_completion "flux jo" &&
    completion_has "jobs" &&
    completion_lacks "dropin1"
'
test_expect_success 'drop-in: not called while typing its own command name' '
    run_completion "flux first" &&
    completion_lacks "dropin1"
'
test_expect_success 'drop-in: built-in completion takes precedence' '
    run_completion "flux jobs --" &&
    completion_has "--filter=" &&
    completion_lacks "dropin1"
'
test_expect_success 'drop-in: file without completion function is ignored' '
    run_completion "flux nofunc " &&
    test "$nofunc_loaded" = 1 &&
    completion_empty
'
test_expect_success 'drop-in: unsafe command names are rejected' '
    run_completion "flux ../dropin1/first " &&
    completion_empty &&
    run_completion "flux .hidden " &&
    completion_empty
'
test_expect_success 'drop-in: unset search path' '
    unset FLUX_BASH_COMPLETION_PATH
'

# -----------------------------------------------------------------------
# Dynamic tests: use the real flux instance started by test_under_flux.
# Remove the stub so completion functions call the real flux binary.
# -----------------------------------------------------------------------
unset -f flux

test_expect_success 'setup: submit a regular sleep job' '
    JOBID_REGULAR=$(flux submit --wait-event=start sleep 300) &&
    test_debug "echo regular job: $JOBID_REGULAR"
'
test_expect_success 'setup: submit a batch instance' '
    JOBID_INSTANCE=$(flux batch -n1 --wrap sleep 300) &&
    flux uri --wait $JOBID_INSTANCE >/dev/null &&
    test_debug "echo instance job: $JOBID_INSTANCE"
'

#
# Jobid completion with real jobs
#
test_expect_success 'cancel: completes real active jobids' '
    run_completion "flux cancel " &&
    completion_has "$JOBID_REGULAR" &&
    completion_has "$JOBID_INSTANCE"
'
test_expect_success 'job attach: completes real active jobids' '
    run_completion "flux job attach " &&
    completion_has "$JOBID_REGULAR" &&
    completion_has "$JOBID_INSTANCE"
'
test_expect_success 'exec --jobid: completes real active jobids' '
    run_completion "flux exec --jobid " &&
    completion_has "$JOBID_REGULAR" &&
    completion_has "$JOBID_INSTANCE"
'
test_expect_success 'update: completes real active jobids' '
    run_completion "flux update " &&
    completion_has "$JOBID_REGULAR" &&
    completion_has "$JOBID_INSTANCE"
'

#
# Instance-only completion: proxy/shutdown only show jobs with a URI
#
test_expect_success 'proxy: completes instance jobids only' '
    run_completion "flux proxy " &&
    completion_has "$JOBID_INSTANCE" &&
    completion_lacks "$JOBID_REGULAR"
'
test_expect_success 'shutdown: completes instance jobids only' '
    run_completion "flux shutdown " &&
    completion_has "$JOBID_INSTANCE" &&
    completion_lacks "$JOBID_REGULAR"
'

# -----------------------------------------------------------------------
# Automatic completion from --_list_options (RFC 54)
#
# These tests run after the real __get_flux_subcommands is restored, so
# that the fake commands added here are in the command list.
# -----------------------------------------------------------------------

# Log compopt calls, which leave no trace in COMPREPLY
compopt() { echo "$*" >>compopt.log; }

# run_completion_words WORD...
#
# Like run_completion, but COMP_WORDS is set to the arguments, so that
# bash's split of --opt=val into --opt, = and val can be reproduced.
run_completion_words() {
    COMP_WORDS=("$@")
    COMP_CWORD=$(( ${#COMP_WORDS[@]} - 1 ))
    cur="${COMP_WORDS[$COMP_CWORD]}"
    prev="${COMP_WORDS[$COMP_CWORD-1]}"
    COMPREPLY=()
    _flux_core
    printf '%s\n' "${COMPREPLY[@]}" > "$COMP_OUT"
}

# type_result TYPE -- print the result of the RFC 54 type grammar
type_result() {
    local -a _flux_tnames _flux_tlits
    local _flux_tcomma
    _flux_type_parse "$1"
    echo "names=${_flux_tnames[*]} literals=${_flux_tlits[*]} comma=$_flux_tcomma"
}

# spec_parse FILE -- parse a description into this shell's variables
spec_parse() {
    _flux_spec=$(cat "$1")
    _flux_spec_parse
}

# census_walk ARGS... -- print TYPE<TAB>chain<TAB>option for each option
# and argument of 'flux ARGS...' and its subcommands whose type includes
# a type name with a function in the completion file.
census_walk() {
    local _flux_spec _flux_snames _flux_snoopts _flux_shidden _flux_tcomma
    local -a _flux_onames _flux_okind _flux_otype _flux_ohidden
    local -a _flux_atype _flux_anum _flux_tnames _flux_tlits names
    local i t sub
    _flux_spec_get "$@" || return 0
    _flux_spec_parse
    for ((i = 0; i < ${#_flux_onames[@]}; i++)); do
        [[ ${_flux_okind[i]} == noarg ]] && continue
        _flux_type_parse "${_flux_otype[i]}"
        read -ra names <<< "${_flux_onames[i]}"
        for t in "${_flux_tnames[@]}"; do
            declare -F "_flux_type_$t" >/dev/null || continue
            printf "%s\t%s\t%s\n" "$t" "$*" "${names[*]}"
        done
    done
    for ((i = 0; i < ${#_flux_atype[@]}; i++)); do
        _flux_type_parse "${_flux_atype[i]}"
        for t in "${_flux_tnames[@]}"; do
            declare -F "_flux_type_$t" >/dev/null || continue
            printf "%s\t%s\targ%d\n" "$t" "$*" "$i"
        done
    done
    for sub in $_flux_snames; do
        [[ $_flux_snoopts == *" $sub "* ]] && continue
        census_walk "$@" "$sub"
    done
}

# The automatic completion driver requires bash 4 or later
test "${BASH_VERSINFO[0]}" -ge 4 && test_set_prereq BASH4

test_expect_success 'auto: setup' '
    eval "$_orig_get_flux_subcommands" &&
    test -n "$_flux_core_commands" &&
    mkdir -p autodropin &&
    touch autodropin/autotest autodropin/noconform \
        autodropin/kindtest autodropin/untyped &&
    AUTO_DROPIN=$(pwd)/autodropin &&
    FLUX_BASH_COMPLETION_PATH=$AUTO_DROPIN &&
    ORIG_EXEC_PATH=$FLUX_EXEC_PATH &&
    mkdir -p autobin &&
    cp "${SHARNESS_TEST_SRCDIR}/completion/flux-autotest.py" autobin/ &&
    chmod +x autobin/flux-autotest.py &&
    export FLUX_EXEC_PATH=$(pwd)/autobin:$FLUX_EXEC_PATH &&
    flux config load <<-EOF &&
	[queues.batch]
	[queues.debug]
	EOF
    flux kvs namespace create autotest-ns
'

test_expect_success !BASH4 'auto: driver is disabled before bash 4' '
    COMP_WORDS=(flux uptime -) &&
    COMP_CWORD=2 &&
    test_must_fail _flux_complete_auto
'

#
# Description parsing and the type grammar, from fixtures
#
test_expect_success 'auto: description records are parsed' '
    printf "%s\n" \
        "version	1" \
        "usage	[OPTIONS] COMMAND" \
        "opt	-h --help	noarg	-	-	Display this message." \
        "opt	-q --queue	arg	QUEUE,...	-	Limit to queues" \
        "opt	--color	optarg	always|never|auto	-	Colorize" \
        "opt	--test-mode	arg	N	future,hidden	-	extra	fields" \
        "opt	--short	arg	X	-" \
        "future	record	kind" \
        "arg	-	one	-	-" \
        "arg	JOBID	many	stopopts,future	Job IDs	extra" \
        "arg	X	one	-" \
        "subcmd	list	-	List things" \
        "subcmd	exec	noopts	Run a command" \
        "subcmd	selftest	hidden,future	-" \
        "subcmd	bad	-" >spec.fixture &&
    spec_parse spec.fixture &&
    test ${#_flux_onames[@]} -eq 4 &&
    test "${_flux_onames[0]}" = " -h --help " &&
    test "${_flux_okind[0]}" = noarg &&
    test -z "${_flux_otype[0]}" &&
    test "${_flux_onames[1]}" = " -q --queue " &&
    test "${_flux_okind[1]}" = arg &&
    test "${_flux_otype[1]}" = "QUEUE,..." &&
    test -z "${_flux_ohidden[1]}" &&
    test "${_flux_okind[2]}" = optarg &&
    test "${_flux_otype[2]}" = "always|never|auto" &&
    test "${_flux_onames[3]}" = " --test-mode " &&
    test "${_flux_otype[3]}" = N &&
    test -n "${_flux_ohidden[3]}" &&
    test ${#_flux_atype[@]} -eq 2 &&
    test -z "${_flux_atype[0]}" &&
    test "${_flux_anum[0]}" = one &&
    test -z "${_flux_astop[0]}" &&
    test "${_flux_atype[1]}" = JOBID &&
    test "${_flux_anum[1]}" = many &&
    test -n "${_flux_astop[1]}" &&
    test "$_flux_snames" = " list exec selftest " &&
    test "$_flux_snoopts" = " exec " &&
    test "$_flux_shidden" = " selftest "
'
test_expect_success 'auto: type grammar: QUEUE,...' '
    test "$(type_result "QUEUE,...")" = "names=QUEUE literals= comma=1"
'
test_expect_success 'auto: type grammar: [LEVEL]' '
    test "$(type_result "[LEVEL]")" = "names=LEVEL literals= comma="
'
test_expect_success 'auto: type grammar: on|off' '
    test "$(type_result "on|off")" = "names= literals=on off comma="
'
test_expect_success 'auto: type grammar: STATE|RESULT' '
    test "$(type_result "STATE|RESULT")" = "names=STATE RESULT literals= comma="
'
test_expect_success 'auto: type grammar: PATH|system|security|imp' '
    test "$(type_result "PATH|system|security|imp")" = \
        "names=PATH literals=system security imp comma="
'
test_expect_success 'auto: type grammar: {IDSET|all}' '
    test "$(type_result "{IDSET|all}")" = "names=IDSET literals=all comma="
'
test_expect_success 'auto: type grammar: quoted words' '
    test "$(type_result "\"CPX\"|\"TPX\"|\"SPX\"")" = \
        "names= literals=CPX TPX SPX comma=" &&
    test "$(type_result "PATH|\"NONE\"|none")" = \
        "names=PATH literals=NONE none comma=" &&
    test "$(type_result "\"Fast\"")" = "names= literals=Fast comma=" &&
    test "$(type_result "[\"A.b_c-1\",...]")" = \
        "names= literals=A.b_c-1 comma=1"
'
test_expect_success 'auto: type grammar: other quoted strings are ignored' '
    test "$(type_result "\"\"|\"-x\"|\"a b\"|\"x|Y\"|\"Q")" = \
        "names= literals= comma=" &&
    test "$(type_result "\"x\"y\"|ON")" = "names=ON literals= comma="
'
test_expect_success 'auto: type grammar: [USERNAME|UID]' '
    test "$(type_result "[USERNAME|UID]")" = "names=USERNAME UID literals= comma="
'
test_expect_success 'auto: type grammar: ATTR=VAL, N[KMG], [SIG][@TIME]' '
    test "$(type_result "ATTR=VAL")" = "names= literals= comma=" &&
    test "$(type_result "N[KMG]")" = "names= literals= comma=" &&
    test "$(type_result "[SIG][@TIME]")" = "names= literals= comma="
'
test_expect_success 'auto: type grammar: pattern' '
    test "$(type_result "pattern")" = "names= literals= comma="
'
test_expect_success 'auto: type grammar: -, JOBID..., [JOBID...]' '
    test "$(type_result "-")" = "names= literals= comma=" &&
    test "$(type_result "JOBID...")" = "names=JOBID literals= comma=" &&
    test "$(type_result "[JOBID...]")" = "names=JOBID literals= comma="
'
test_expect_success 'auto: comma list completes the last element' '
    _flux_type_TESTQ() { _flux_add_words aa ab bb; } &&
    _flux_chain=() &&
    _flux_complete_value "TESTQ,..." "bb,a" &&
    test "${COMPREPLY[*]}" = "bb,aa bb,ab" &&
    _flux_complete_value "TESTQ,..." "a" &&
    test "${COMPREPLY[*]}" = "aa ab" &&
    _flux_complete_value "TESTQ" "bb,a" &&
    test ${#COMPREPLY[@]} -eq 0 &&
    unset -f _flux_type_TESTQ
'

#
# Real commands, completed automatically
#
test_expect_success BASH4 'auto: uptime: completes options' '
    run_completion "flux uptime --" &&
    completion_has "--help"
'
test_expect_success BASH4 'auto: help: completes flux commands' '
    run_completion "flux help ad" &&
    completion_is "admin"
'
test_expect_success BASH4 'auto: help: lists a command in two directories once' '
    mkdir -p dupbin &&
    printf "#!/bin/sh\nexit 1\n" >dupbin/flux-admin &&
    chmod +x dupbin/flux-admin &&
    (
        FLUX_EXEC_PATH=$(pwd)/dupbin:$FLUX_EXEC_PATH &&
        run_completion "flux help ad" &&
        completion_is "admin"
    )
'
test_expect_success BASH4 'auto: help: completes only one command' '
    run_completion "flux help admin " &&
    completion_empty
'
test_expect_success BASH4 'auto: cron: completes subcommands' '
    run_completion "flux cron in" &&
    completion_is "interval"
'
test_expect_success BASH4 'auto: cron: completes the command after INTERVAL' '
    run_completion "flux cron interval -c 2 1h flu" &&
    completion_has "flux"
'
test_expect_success BASH4 'auto: cron: completes cron entry IDs' '
    flux module load cron &&
    test_when_finished "flux module remove cron" &&
    flux cron interval 1h true >cron.out &&
    id=$(sed "s/^.*cron-\([0-9][0-9]*\).*/\1/" cron.out) &&
    run_completion "flux cron stop " &&
    completion_is "$id"
'
test_expect_success BASH4 'auto: module remove: completes loaded modules' '
    run_completion "flux module remove kv" &&
    completion_has "kvs"
'
test_expect_success BASH4 'auto: modprobe remove: completes all' '
    run_completion "flux modprobe remove a" &&
    completion_has "all"
'
test_expect_success BASH4 'auto: kvs namespace: completes subcommands' '
    run_completion "flux kvs namespace c" &&
    completion_is "create"
'
test_expect_success BASH4 'auto: job eventlog: completes --time-format values' '
    run_completion "flux job eventlog --time-format=h" &&
    completion_is "human"
'
test_expect_success BASH4 'auto: overlay status: completes --wait values' '
    run_completion "flux overlay status --wait=p" &&
    completion_is "partial"
'
test_expect_success BASH4 'auto: completes quoted choices of a CLI plugin' '
    test_when_finished "unset _flux_spec_cache" &&
    unset _flux_spec_cache &&
    FLUX_CLI_PLUGINPATH_OVERRIDE=$SHARNESS_TEST_SRCDIR/cli-plugins \
        run_completion "flux submit --amd-gpumode=" &&
    completion_is CPX TPX SPX &&
    FLUX_CLI_PLUGINPATH_OVERRIDE=$SHARNESS_TEST_SRCDIR/cli-plugins \
        run_completion "flux submit --amd-gpumode=T" &&
    completion_is TPX
'
test_expect_success BASH4 'auto: submit --add-file: completes paths' '
    mkdir -p addfile.d &&
    run_completion "flux submit --add-file addfile." &&
    completion_is "addfile.d"
'
test_expect_success BASH4 'auto: split words: --add-file NAME = PATH completes paths' '
    run_completion "flux submit --add-file name = addfile." &&
    completion_is "addfile.d"
'
test_expect_success BASH4 'auto: split words: --add-file NAME = completes paths' '
    run_completion "flux submit --add-file name =" &&
    completion_has "addfile.d"
'
test_expect_success BASH4 'auto: split words: a URI with : is one word' '
    run_completion "flux proxy local : ///tmp/x fl" &&
    completion_has "flux"
'
test_expect_success BASH4 'auto: split words: --add-file NAME = PATH : PERMS is one word' '
    run_completion "flux run --add-file a = b : rw fl" &&
    completion_has "flux"
'
test_expect_success BASH4 'auto: split words: no format names after :' '
    run_completion "flux jobs --format = {id} : lo" &&
    completion_empty
'
test_expect_success BASH4 'auto: event: completes subcommands' '
    run_completion "flux event " &&
    completion_has "pub" &&
    completion_has "sub"
'
test_expect_success BASH4 'auto: event pub: completes options' '
    run_completion "flux event pub --" &&
    completion_has "--raw" &&
    completion_has "--synchronous"
'
test_expect_success BASH4 'auto: terminus: completes subcommands' '
    run_completion "flux terminus " &&
    completion_has "start" &&
    completion_has "attach" &&
    completion_has "list"
'
test_expect_success BASH4 'auto: terminus attach: completes options' '
    run_completion "flux terminus attach --" &&
    completion_has "--rank=" &&
    completion_has "--pipe" &&
    completion_lacks "--help="
'
test_expect_success BASH4 'auto: env: COMMAND completes command names' '
    run_completion "flux env flu" &&
    completion_has "flux"
'
test_expect_success BASH4 'auto: env: COMMAND arguments complete file names' '
    rm -f compopt.log &&
    run_completion "flux env flux " &&
    completion_empty &&
    grep -- "-o default" compopt.log
'

#
# A fake command that uses FluxArgumentParser
#
test_expect_success BASH4 'auto: fake command completes options' '
    run_completion "flux autotest -" &&
    completion_has "-v" &&
    completion_has "--verbose" &&
    completion_has "-q" &&
    completion_has "--queue=" &&
    completion_has "--mode=" &&
    completion_has "--testing"
'
test_expect_success BASH4 'auto: option names ending in = get nospace' '
    rm -f compopt.log &&
    run_completion "flux autotest --qu" &&
    completion_has "--queue=" &&
    grep -x -- "-o nospace" compopt.log &&
    rm -f compopt.log &&
    run_completion "flux autotest --verb" &&
    completion_has "--verbose" &&
    test_must_fail grep nospace compopt.log
'
test_expect_success BASH4 'auto: fake command completes subcommands' '
    run_completion "flux autotest " &&
    completion_has "list" &&
    completion_has "show" &&
    completion_has "db"
'
test_expect_success BASH4 'auto: --queue= completes queue names' '
    run_completion "flux autotest --queue=" &&
    completion_has "batch" &&
    completion_has "debug" &&
    completion_lacks "--queue=batch" &&
    test $(grep -cx batch "$COMP_OUT") -eq 1
'
test_expect_success BASH4 'auto: --queue=PARTIAL completes queue names' '
    run_completion "flux autotest --queue=ba" &&
    completion_has "batch" &&
    completion_lacks "debug"
'
test_expect_success 'auto: --queue VALUE completes queue names' '
    run_completion "flux autotest --queue " &&
    completion_has "batch" &&
    completion_has "debug"
'
test_expect_success BASH4 'auto: QUEUE,... completes a comma-separated list' '
    run_completion "flux autotest --queue=batch,d" &&
    completion_has "batch,debug" &&
    completion_lacks "debug"
'
test_expect_success BASH4 'auto: split words: --queue = "" completes queue names' '
    run_completion_words flux autotest --queue = "" &&
    completion_has "batch" &&
    completion_has "debug"
'
test_expect_success BASH4 'auto: split words: --queue = completes queue names' '
    run_completion_words flux autotest --queue = &&
    completion_has "batch" &&
    completion_has "debug"
'
test_expect_success BASH4 'auto: split words: --queue = ba completes queue names' '
    run_completion_words flux autotest --queue = ba &&
    completion_has "batch" &&
    completion_lacks "debug"
'
test_expect_success BASH4 'auto: split words: --queue = VALUE is skipped by the walk' '
    run_completion_words flux autotest --queue = batch li &&
    completion_has "list"
'
test_expect_success 'auto: short option completes its value' '
    run_completion "flux autotest -q " &&
    completion_has "batch"
'
test_expect_success 'auto: short option cluster completes the value' '
    run_completion "flux autotest -vq " &&
    completion_has "batch" &&
    completion_has "debug"
'
test_expect_success BASH4 'auto: short option cluster with attached value' '
    run_completion "flux autotest -vqbatch " &&
    completion_lacks "batch" &&
    completion_has "list"
'
test_expect_success BASH4 'auto: choices option completes its values' '
    run_completion "flux autotest --mode " &&
    completion_has "fast" &&
    completion_has "slow" &&
    run_completion "flux autotest --mode=f" &&
    completion_has "fast" &&
    completion_lacks "slow"
'
test_expect_success BASH4 'auto: optional value completes after =' '
    run_completion "flux autotest --color=" &&
    completion_has "always" &&
    completion_has "never" &&
    completion_has "auto"
'
test_expect_success BASH4 'auto: optnext value may be the next word' '
    run_completion "flux autotest --color " &&
    completion_has "always" &&
    completion_lacks "list" &&
    run_completion "flux autotest --color always " &&
    completion_has "list" &&
    run_completion "flux autotest --color always list -" &&
    completion_has "--user=" &&
    run_completion "flux autotest --color -" &&
    completion_has "--queue="
'
test_expect_success BASH4 'auto: optnext with no values completes the positional' '
    run_completion "flux autotest list --count " &&
    completion_has "$JOBID_REGULAR" &&
    run_completion "flux autotest list --level " &&
    completion_has "high" &&
    completion_lacks "$JOBID_REGULAR" &&
    run_completion "flux autotest list --level high " &&
    completion_has "$JOBID_REGULAR"
'
test_expect_success BASH4 'auto: subcommand alias is hidden and completes' '
    run_completion "flux autotest " &&
    completion_lacks "ls" &&
    run_completion "flux autotest l" &&
    completion_has "list" &&
    completion_lacks "ls" &&
    run_completion "flux autotest ls " &&
    completion_has "$JOBID_REGULAR"
'
test_expect_success BASH4 'auto: stopopts: options before COMMAND complete' '
    run_completion "flux autotest exec -" &&
    completion_has "--ntasks=" &&
    run_completion "flux autotest exec -n 2 flu" &&
    completion_has "flux"
'
test_expect_success BASH4 'auto: stopopts: words after COMMAND complete for it' '
    (
        _comp_command_offset() {
            COMPREPLY=("offset=$1:${COMP_WORDS[$1]}")
        } &&
        run_completion "flux autotest exec -n 2 hostname -" &&
        completion_is "offset=5:hostname" &&
        run_completion "flux autotest exec hostname --ntasks " &&
        completion_is "offset=3:hostname"
    )
'
test_expect_success BASH4 'auto: stopopts: words after flux proxy URI COMMAND complete for it' '
    (
        _comp_command_offset() {
            COMPREPLY=("offset=$1:${COMP_WORDS[$1]}")
        } &&
        run_completion "flux proxy local : ///tmp/x hostname -" &&
        completion_is "offset=5:hostname"
    )
'
test_expect_success 'python: words after python complete for python' '
    py=python &&
    if type -P python3 >/dev/null; then py=python3; fi &&
    (
        _comp_command_offset() {
            COMPREPLY=("offset=$1:${COMP_WORDS[$1]}")
        } &&
        run_completion "flux python -" &&
        completion_is "offset=1:$py" &&
        run_completion "flux python -m json " &&
        completion_is "offset=1:$py"
    )
'
test_expect_success BASH4 'auto: stopopts: without bash-completion, files' '
    rm -f compopt.log &&
    run_completion "flux autotest exec hostname -" &&
    completion_empty &&
    grep -- "-o default" compopt.log
'
test_expect_success BASH4 'auto: options of the front end are skipped' '
    run_completion "flux -p autotest list -" &&
    completion_has "--user=" &&
    run_completion "flux --parent -v autotest l" &&
    completion_has "list"
'
test_expect_success BASH4 'auto: a front end option value is not the command' '
    printf "%s\n" \
        "version	1" \
        "opt	-p --parent	noarg	-	-	-" \
        "opt	-S --setattr	arg	ATTR=VAL	-	-" >frontend.fixture &&
    (
        flux() {
            if test "$1" = --_list_options; then
                cat frontend.fixture
            else
                command flux "$@"
            fi
        } &&
        unset _flux_spec_cache &&
        run_completion "flux -S x=1 autotest list -" &&
        completion_has "--user=" &&
        run_completion "flux --setattr x=1 -p autotest list -" &&
        completion_has "--user="
    )
'
test_expect_success BASH4 'auto: reading stops at an option of unknown kind' '
    printf "%s\n" \
        "version	1" \
        "opt	-a	noarg	-	-	-" \
        "opt	-m	optnext	-	-	-" \
        "opt	--future	future	-	-	-" \
        "opt	--multi	other	X	-	-" \
        "arg	a1|b1	one	-	-" \
        "arg	x2|y2	one	-	-" >kindtest.fixture &&
    (
        __get_flux_subcommands() { echo kindtest; } &&
        _flux_spec_get() { _flux_spec=$(cat kindtest.fixture); } &&
        run_completion "flux kindtest -" &&
        completion_has "--future" &&
        run_completion "flux kindtest --future x " &&
        completion_empty &&
        run_completion "flux kindtest --multi x " &&
        completion_empty &&
        run_completion "flux kindtest -am foo " &&
        completion_has "a1" &&
        run_completion "flux kindtest -am foo bar " &&
        completion_has "x2" &&
        run_completion "flux kindtest -am -a " &&
        completion_has "a1"
    )
'
test_expect_success BASH4 'auto: FORMAT completes named formats for --format' '
    rm -f autotest-format.log &&
    (
        _flux_core_commands="$_flux_core_commands autotest" &&
        FLUX_AUTOTEST_FORMAT_LOG=$(pwd)/autotest-format.log \
            run_completion "flux autotest --format=" &&
        test -s autotest-format.log &&
        completion_has "default" &&
        completion_has "long" &&
        run_completion "flux autotest -o l" &&
        completion_has "long" &&
        completion_lacks "default"
    )
'
test_expect_success BASH4 'auto: FORMAT does not run a command outside flux-core' '
    rm -f autotest-format.log &&
    FLUX_AUTOTEST_FORMAT_LOG=$(pwd)/autotest-format.log \
        run_completion "flux autotest --format=" &&
    completion_empty &&
    test_must_fail test -e autotest-format.log
'
test_expect_success 'auto: FORMAT completes nothing for other options' '
    run_completion "flux autotest --label=" &&
    completion_empty
'
test_expect_success BASH4 'auto: DIR completes directories' '
    mkdir -p autodir &&
    touch autofile &&
    run_completion "flux autotest --dir auto" &&
    completion_has "autodir" &&
    completion_lacks "autofile"
'
test_expect_success BASH4 'auto: FILE completes files' '
    run_completion "flux autotest --file=auto" &&
    completion_has "autodir" &&
    completion_has "autofile"
'
test_expect_success BASH4 'auto: positional JOBID completes active jobids' '
    run_completion "flux autotest list " &&
    completion_has "$JOBID_REGULAR" &&
    completion_has "$JOBID_INSTANCE"
'
test_expect_success BASH4 'auto: last positional with count many repeats' '
    run_completion "flux autotest list $JOBID_REGULAR " &&
    completion_has "$JOBID_INSTANCE"
'
test_expect_success BASH4 'auto: a value given as a positional is not offered' '
    run_completion "flux autotest list $JOBID_REGULAR " &&
    completion_lacks "$JOBID_REGULAR" &&
    run_completion "flux autotest list $JOBID_REGULAR $JOBID_INSTANCE " &&
    completion_lacks "$JOBID_REGULAR" &&
    completion_lacks "$JOBID_INSTANCE"
'
test_expect_success BASH4 'auto: cursor inside a jobid fills it in' '
    run_completion_at "flux autotest list ${JOBID_REGULAR:0:3}|${JOBID_REGULAR:4}" &&
    completion_is "${JOBID_REGULAR:0:4}"
'
test_expect_success BASH4 'auto: a value given to an option is still offered' '
    run_completion "flux autotest list -u $JOBID_REGULAR " &&
    completion_has "$JOBID_REGULAR"
'
test_expect_success BASH4 'auto: USER completes listed and active users' '
    run_completion "flux autotest list --user=" &&
    completion_has "$(id -un)" &&
    completion_has root &&
    test $(grep -cxF "$(id -un)" "$COMP_OUT") -eq 1
'
test_expect_success BASH4 'auto: USER completes active users that are not listed' '
    (
        # Simulate a system that does not list its users
        compgen() { [[ $1 == -u ]] || builtin compgen "$@"; } &&
        run_completion "flux autotest list --user="
    ) &&
    completion_is "$(id -un)"
'
test_expect_success BASH4 'auto: ACTIVE_USER completes only users with active jobs' '
    run_completion "flux cancel --user=" &&
    completion_has "$(id -un)" &&
    completion_has all &&
    if test "$(id -un)" != root; then
        completion_lacks root
    fi
'
test_expect_success BASH4 'auto: nested subcommand completes options and values' '
    run_completion "flux autotest db get --" &&
    completion_has "--state=" &&
    completion_lacks "--queue=" &&
    run_completion "flux autotest db get --state=" &&
    completion_has "on" &&
    completion_has "off"
'
test_expect_success 'auto: arguments after -- are positional' '
    run_completion "flux autotest list -- -" &&
    completion_lacks "--user="
'
test_expect_success 'auto: unknown option value gets no candidates' '
    run_completion "flux autotest --nosuch=" &&
    completion_empty
'

for f in /usr/share/bash-completion/bash_completion /etc/bash_completion; do
    if test -f $f; then
        BASH_COMPLETION_SCRIPT=$f
        test_set_prereq BASH_COMPLETION
        break
    fi
done
# NO_ASAN, contents in BASH_COMPLETION_SCRIPT highly variable
test_expect_success BASH4,BASH_COMPLETION,NO_ASAN 'auto: works with bash-completion loaded' '
    (
        . "$BASH_COMPLETION_SCRIPT" &&
        type _get_comp_words_by_ref >/dev/null &&
        run_completion_words flux autotest --queue = ba &&
        completion_has "batch" &&
        run_completion_words flux autotest --queue = &&
        completion_has "debug" &&
        run_completion "flux autotest --queue=batch,d" &&
        completion_has "batch,debug" &&
        run_completion "flux autotest list --" &&
        completion_has "--user="
    )
'

#
# Hidden options and subcommands
#
test_expect_success BASH4 'auto: hidden option is not listed' '
    run_completion "flux autotest --" &&
    completion_lacks "--test-mode=" &&
    completion_has "--testing"
'
test_expect_success BASH4 'auto: hidden option completes when only it matches' '
    run_completion "flux autotest --test-m" &&
    completion_has "--test-mode="
'
test_expect_success BASH4 'auto: hidden option is held back if a visible one matches' '
    run_completion "flux autotest --test" &&
    completion_has "--testing" &&
    completion_lacks "--test-mode="
'
test_expect_success BASH4 'auto: hidden option value completes by type' '
    run_completion "flux autotest --test-mode " &&
    completion_has "batch" &&
    run_completion "flux autotest --test-mode=d" &&
    completion_has "debug"
'
test_expect_success BASH4 'auto: walk skips a hidden option and its value' '
    run_completion "flux autotest --test-mode batch list --" &&
    completion_has "--user="
'
test_expect_success BASH4 'auto: hidden subcommand is not listed' '
    run_completion "flux autotest " &&
    completion_lacks "secret" &&
    completion_lacks "ls" &&
    run_completion "flux autotest s" &&
    completion_has "show" &&
    completion_lacks "secret"
'
test_expect_success BASH4 'auto: hidden subcommand completes when only it matches' '
    run_completion "flux autotest se" &&
    completion_has "secret"
'
test_expect_success BASH4 'auto: walk recognizes a hidden subcommand' '
    run_completion "flux autotest secret --" &&
    completion_has "--key=" &&
    run_completion "flux autotest secret --key " &&
    completion_has "batch"
'

#
# File name fallback for positional arguments
#
test_expect_success BASH4 'auto: untyped positional falls back to file names' '
    printf "%s\n" \
        "version	1" \
        "opt	-h --help	noarg	-	-	-" \
        "arg	-	many	-	-" >untyped.fixture &&
    (
        __get_flux_subcommands() { echo untyped; } &&
        _flux_spec_get() {
            _flux_spec=""
            test $# -gt 0 && _flux_spec=$(cat untyped.fixture)
            test -n "$_flux_spec"
        } &&
        rm -f compopt.log &&
        run_completion "flux untyped " &&
        grep -- "-o default" compopt.log
    )
'
test_expect_success BASH4 'auto: positional of unknown type does not fall back' '
    rm -f compopt.log &&
    run_completion "flux autotest show " &&
    completion_empty &&
    test_must_fail grep -- "-o default" compopt.log
'
test_expect_success BASH4 'auto: empty word lists options at a level with no arguments' '
    rm -f compopt.log &&
    run_completion "flux autotest secret " &&
    completion_has "--key=" &&
    completion_has "--help" &&
    test_must_fail grep -- "-o default" compopt.log &&
    rm -f compopt.log &&
    run_completion "flux uptime " &&
    completion_has "--help" &&
    test_must_fail grep -- "-o default" compopt.log
'
test_expect_success BASH4 'auto: other words do not fall back to file names there' '
    rm -f compopt.log &&
    run_completion "flux autotest secret x" &&
    completion_empty &&
    test_must_fail grep -- "-o default" compopt.log
'
test_expect_success BASH4 'auto: empty word does not list options before a positional' '
    run_completion "flux autotest show " &&
    completion_lacks "--name=" &&
    completion_lacks "--help" &&
    run_completion "flux autotest list " &&
    completion_lacks "--user=" &&
    completion_lacks "--help"
'
test_expect_success BASH4 'auto: empty word does not list options before a subcommand' '
    run_completion "flux autotest " &&
    completion_has "list" &&
    completion_lacks "--verbose" &&
    run_completion "flux autotest db " &&
    completion_has "get" &&
    completion_lacks "--help"
'
test_expect_success BASH4 'auto: untyped option value does not fall back' '
    rm -f compopt.log &&
    run_completion "flux autotest show --name " &&
    completion_empty &&
    test_must_fail grep -- "-o default" compopt.log
'
test_expect_success 'auto: level with subcommands does not fall back' '
    rm -f compopt.log &&
    run_completion "flux autotest x" &&
    completion_empty &&
    test_must_fail grep -- "-o default" compopt.log
'

#
# Type functions with a real instance
#
test_expect_success 'auto: INSTANCE type completes instances only' '
    _flux_cur= &&
    COMPREPLY=() &&
    _flux_complete_type INSTANCE &&
    printf "%s\n" "${COMPREPLY[@]}" >instance.out &&
    grep -x "$JOBID_INSTANCE" instance.out &&
    test_must_fail grep -x "$JOBID_REGULAR" instance.out
'
test_expect_success 'auto: SIG type completes signal names' '
    _flux_cur=SIGUS &&
    COMPREPLY=() &&
    _flux_complete_type SIG &&
    test "${COMPREPLY[*]}" = "SIGUSR1 SIGUSR2"
'
test_expect_success 'auto: NAMESPACE type completes KVS namespaces' '
    _flux_cur=auto &&
    COMPREPLY=() &&
    _flux_complete_type NAMESPACE &&
    test "${COMPREPLY[*]}" = "autotest-ns"
'
test_expect_success 'auto: ATTR type completes broker attributes' '
    _flux_cur=ran &&
    COMPREPLY=() &&
    _flux_complete_type ATTR &&
    printf "%s\n" "${COMPREPLY[@]}" | grep -x rank
'
test_expect_success 'auto: unknown or invalid type name returns failure' '
    COMPREPLY=() &&
    test_must_fail _flux_complete_type NOSUCHTYPE &&
    test_must_fail _flux_complete_type "../FOO" &&
    test_must_fail _flux_complete_type lower &&
    test ${#COMPREPLY[@]} -eq 0
'

#
# Commands that do not answer, and commands that are never run
#
test_expect_success 'auto: non-conforming command yields nothing' '
    mkdir -p noconform &&
    cat >noconform/flux-noconform <<-EOF &&
	#!/bin/sh
	echo "this is not a description"
	EOF
    chmod +x noconform/flux-noconform &&
    FLUX_EXEC_PATH=$(pwd)/noconform:$FLUX_EXEC_PATH \
        run_completion "flux noconform -" >noconform.out 2>&1 &&
    completion_empty &&
    test_must_be_empty noconform.out &&
    FLUX_EXEC_PATH=$(pwd)/noconform:$FLUX_EXEC_PATH \
        run_completion "flux noconform " >noconform.out 2>&1 &&
    completion_empty &&
    test_must_be_empty noconform.out
'
test_expect_success 'auto: never-probe commands are never run' '
    mkdir -p noprobe &&
    for name in $_flux_noprobe_cmds python3.99; do
        printf "#!/bin/sh\ntouch %s/probed.%s\n" "$(pwd)" $name \
            >noprobe/flux-$name &&
        chmod +x noprobe/flux-$name || return 1
    done &&
    for name in $_flux_noprobe_cmds python3.99; do
        FLUX_EXEC_PATH=$(pwd)/noprobe:$FLUX_EXEC_PATH \
            run_completion "flux $name -" &&
        FLUX_EXEC_PATH=$(pwd)/noprobe:$FLUX_EXEC_PATH \
            run_completion "flux $name x " || return 1
    done &&
    test_must_fail ls probed.*
'
test_expect_success 'auto: a command without a drop-in file is not run' '
    mkdir -p gated &&
    printf "#!/bin/sh\ntouch %s/probed.gated\n" "$(pwd)" >gated/flux-gated &&
    chmod +x gated/flux-gated &&
    FLUX_EXEC_PATH=$(pwd)/gated:$FLUX_EXEC_PATH \
        run_completion "flux gated -" &&
    FLUX_EXEC_PATH=$(pwd)/gated:$FLUX_EXEC_PATH \
        run_completion "flux gated x " &&
    test ! -e probed.gated
'
test_expect_success BASH4 'auto: an empty drop-in file lets a command be run' '
    mkdir -p dropin-gated &&
    touch dropin-gated/gated &&
    FLUX_BASH_COMPLETION_PATH=$(pwd)/dropin-gated:$AUTO_DROPIN &&
    FLUX_EXEC_PATH=$(pwd)/gated:$FLUX_EXEC_PATH \
        run_completion "flux gated -" &&
    test -f probed.gated &&
    FLUX_BASH_COMPLETION_PATH=$AUTO_DROPIN
'
test_expect_success BASH4 'auto: a command listed in an auto file is run' '
    mkdir -p optlist dropin-auto/auto &&
    printf "#!/bin/sh\ntouch %s/probed.optlist\n" "$(pwd)" \
        >optlist/flux-optlist &&
    chmod +x optlist/flux-optlist &&
    printf "# Commands of a project\n\noptlist\n" \
        >dropin-auto/auto/project &&
    FLUX_BASH_COMPLETION_PATH=$(pwd)/dropin-auto:$AUTO_DROPIN &&
    FLUX_EXEC_PATH=$(pwd)/optlist:$FLUX_EXEC_PATH \
        run_completion "flux optlist -" &&
    test -f probed.optlist &&
    FLUX_BASH_COMPLETION_PATH=$AUTO_DROPIN
'
test_expect_success BASH4 'auto: builtins come from the front end description' '
    run_completion "flux upti" &&
    completion_has "uptime"
'
test_expect_success 'auto: commands not in the command list are not run' '
    (
        __get_flux_subcommands() { echo uptime; } &&
        FLUX_EXEC_PATH=$(pwd)/noconform:$FLUX_EXEC_PATH &&
        COMP_WORDS=(flux noconform -) &&
        COMP_CWORD=2 &&
        test_must_fail _flux_complete_auto
    )
'

#
# Drop-in files
#
test_expect_success BASH4 'auto: types/ drop-in file completes a new type' '
    mkdir -p dropin-types/types &&
    cat >dropin-types/types/WIDGET <<-\EOF &&
	widget_loaded=$((widget_loaded+1))
	_flux_type_WIDGET() { _flux_add_words gizmo gadget; }
	EOF
    FLUX_BASH_COMPLETION_PATH=$(pwd)/dropin-types:$AUTO_DROPIN &&
    run_completion "flux autotest --widget " &&
    completion_has "gizmo" &&
    completion_has "gadget" &&
    run_completion "flux autotest db get g" &&
    completion_has "gizmo" &&
    test "$widget_loaded" -eq 1
'
test_expect_success BASH4 'auto: a type function sees the variables of a hook' '
    (
        _flux_type_WIDGET() {
            local IFS=/
            COMPREPLY+=("chain=${_flux_chain[*]}" "opt=$_flux_opt" \
                        "argn=$_flux_argn")
        } &&
        run_completion "flux autotest --widget " &&
        completion_is "chain=autotest" "opt=--widget" "argn=" &&
        run_completion "flux autotest db get " &&
        completion_is "chain=autotest/db/get" "opt=" "argn=0"
    )
'
test_expect_success BASH4 'auto: missing types/ file is searched for once' '
    mkdir -p dropin-types/types &&
    run_completion "flux autotest --name " &&
    cat >dropin-types/types/NAME <<-\EOF &&
	_flux_type_NAME() { COMPREPLY+=(late); }
	EOF
    run_completion "flux autotest --name " &&
    completion_empty &&
    rm dropin-types/types/NAME &&
    FLUX_BASH_COMPLETION_PATH=$AUTO_DROPIN &&
    unset -f _flux_type_WIDGET
'
test_expect_success 'auto: drop-in _flux_ext_<cmd> wins over automatic' '
    mkdir -p dropin-ext &&
    cat >dropin-ext/autotest <<-\EOF &&
	_flux_ext_autotest() { COMPREPLY=(from-ext); }
	EOF
    FLUX_BASH_COMPLETION_PATH=$(pwd)/dropin-ext:$AUTO_DROPIN &&
    run_completion "flux autotest -" &&
    completion_has "from-ext" &&
    completion_lacks "--queue="
'
test_expect_success BASH4 'auto: drop-in may call _flux_complete_auto' '
    _flux_ext_autotest() { _flux_complete_auto; } &&
    run_completion "flux autotest --mo" &&
    completion_has "--mode=" &&
    run_completion "flux autotest db get --state=" &&
    completion_has "on" &&
    unset -f _flux_ext_autotest &&
    FLUX_BASH_COMPLETION_PATH=$AUTO_DROPIN
'
test_expect_success BASH4 'auto: drop-in files are ignored for flux-core commands' '
    mkdir -p dropin-core &&
    cat >dropin-core/uptime <<-\EOF &&
	core_dropin_loaded=1
	_flux_ext_uptime() { COMPREPLY=(from-ext); }
	_flux_hook_uptime() { COMPREPLY=(from-hook); }
	EOF
    FLUX_BASH_COMPLETION_PATH=$(pwd)/dropin-core:$AUTO_DROPIN &&
    run_completion "flux uptime -" &&
    completion_has "--help" &&
    completion_lacks "from-ext" &&
    run_completion "flux uptime " &&
    completion_lacks "from-hook" &&
    test -z "$core_dropin_loaded" &&
    FLUX_BASH_COMPLETION_PATH=$AUTO_DROPIN
'
test_expect_success 'auto: command list includes every flux-core command' '
    missing="" &&
    for cmd in $(FLUX_EXEC_PATH=$ORIG_EXEC_PATH __get_flux_subcommands); do
        [[ $cmd == python[0-9]* ]] && continue
        _flux_is_core_cmd $cmd || missing="$missing $cmd"
    done &&
    test_debug "echo missing from _flux_core_commands:${missing:- none}" &&
    test -z "$missing"
'

#
# Hooks
#
test_expect_success BASH4 'auto: hook replaces the values of one option' '
    _flux_hook_autotest() {
        echo "chain=${_flux_chain[*]} opt=$_flux_opt" \
             "argn=$_flux_argn cur=$_flux_cur" >>hook.log
        case $_flux_opt in
        --name)
            COMPREPLY=(alpha beta)
            return 0
            ;;
        --widget)
            COMPREPLY=()
            return 0
            ;;
        esac
        return 1
    } &&
    run_completion "flux autotest --name " &&
    completion_has "alpha" &&
    completion_has "beta" &&
    run_completion "flux autotest -n " &&
    completion_has "alpha"
'
test_expect_success BASH4 'auto: hook leaves other completions automatic' '
    run_completion "flux autotest --mode " &&
    completion_has "fast" &&
    run_completion "flux autotest --queue=" &&
    completion_has "batch" &&
    run_completion "flux autotest -" &&
    completion_has "--queue=" &&
    run_completion "flux autotest " &&
    completion_has "list" &&
    run_completion "flux autotest list " &&
    completion_has "$JOBID_REGULAR"
'
test_expect_success BASH4 'auto: hook sees the context of an option value' '
    rm -f hook.log &&
    run_completion "flux autotest -v --name=al" &&
    test "$(cat hook.log)" = "chain=autotest opt=--name argn= cur=al"
'
test_expect_success BASH4 'auto: hook sees the context of a positional argument' '
    rm -f hook.log &&
    run_completion "flux autotest list -u bob 123 4" &&
    test "$(cat hook.log)" = "chain=autotest list opt= argn=1 cur=4"
'
test_expect_success BASH4 'auto: hook sees the context in a nested subcommand' '
    rm -f hook.log &&
    run_completion "flux autotest db get --state o" &&
    test "$(cat hook.log)" = "chain=autotest db get opt=--state argn= cur=o"
'
test_expect_success BASH4 'auto: hook sees the last element of a comma list' '
    rm -f hook.log &&
    run_completion "flux autotest -q batch,de" &&
    test "$(cat hook.log)" = "chain=autotest opt=--queue argn= cur=de" &&
    completion_has "batch,debug"
'
test_expect_success BASH4 'auto: hook returning 0 with no candidates offers nothing' '
    FLUX_BASH_COMPLETION_PATH=$(pwd)/dropin-types:$AUTO_DROPIN &&
    rm -f compopt.log &&
    run_completion "flux autotest --widget " &&
    completion_empty &&
    test_must_fail grep -- "-o default" compopt.log &&
    FLUX_BASH_COMPLETION_PATH=$AUTO_DROPIN
'
test_expect_success 'auto: hook is not called for option or subcommand names' '
    rm -f hook.log &&
    run_completion "flux autotest -" &&
    run_completion "flux autotest --na" &&
    run_completion "flux autotest list --" &&
    run_completion "flux autotest d" &&
    test ! -e hook.log
'
test_expect_success BASH4 'auto: new option completes with no change to the hook' '
    sed -i "s/^args = parser.parse_args()/parser.add_argument(\"--extra\", metavar=\"QUEUE\")\n&/" \
        autobin/flux-autotest.py &&
    unset _flux_spec_cache &&
    run_completion "flux autotest --ex" &&
    completion_has "--extra=" &&
    run_completion "flux autotest --extra=" &&
    completion_has "batch" &&
    run_completion "flux autotest --name " &&
    completion_has "alpha"
'
test_expect_success BASH4 'auto: hook defined in a drop-in file is found' '
    unset -f _flux_hook_autotest &&
    mkdir -p dropin-hook &&
    cat >dropin-hook/autotest <<-\EOF &&
	_flux_hook_autotest() {
	    [[ $_flux_opt == --name ]] || return 1
	    COMPREPLY=(from-dropin-hook)
	}
	EOF
    FLUX_BASH_COMPLETION_PATH=$(pwd)/dropin-hook:$AUTO_DROPIN &&
    run_completion "flux autotest --name " &&
    completion_has "from-dropin-hook" &&
    run_completion "flux autotest --mode " &&
    completion_has "fast" &&
    unset -f _flux_hook_autotest &&
    FLUX_BASH_COMPLETION_PATH=$AUTO_DROPIN
'

#
# Cost: descriptions are cached for the life of the shell
#
test_expect_success BASH4 'auto: cold cache runs one probe per level' '
    test_when_finished "unset -f flux" &&
    flux() { echo "$*" >>flux-calls.log; command flux "$@"; } &&
    unset _flux_spec_cache &&
    rm -f flux-calls.log &&
    run_completion "flux autotest db get --" &&
    test_debug "cat flux-calls.log" &&
    test $(wc -l <flux-calls.log) -eq 4 &&
    grep -x -- "--_list_options" flux-calls.log &&
    grep -x "autotest --_list_options" flux-calls.log &&
    grep -x "autotest db --_list_options" flux-calls.log &&
    grep -x "autotest db get --_list_options" flux-calls.log
'
test_expect_success BASH4 'auto: warm cache runs no command for names' '
    test_when_finished "unset -f flux" &&
    flux() { echo "$*" >>flux-calls.log; command flux "$@"; } &&
    rm -f flux-calls.log &&
    run_completion "flux autotest db get --" &&
    completion_has "--state=" &&
    run_completion "flux autotest db " &&
    completion_has "get" &&
    run_completion "flux autotest --" &&
    completion_has "--queue=" &&
    test ! -e flux-calls.log
'
test_expect_success BASH4 'auto: a missing description is cached too' '
    test_when_finished "unset -f flux" &&
    flux() { echo "$*" >>flux-calls.log; command flux "$@"; } &&
    rm -f flux-calls.log &&
    FLUX_EXEC_PATH=$(pwd)/noconform:$FLUX_EXEC_PATH \
        run_completion "flux noconform -" &&
    FLUX_EXEC_PATH=$(pwd)/noconform:$FLUX_EXEC_PATH \
        run_completion "flux noconform -" &&
    test $(grep -c "^noconform " flux-calls.log) -eq 1
'
test_expect_success BASH4 'auto: an unset FLUX_EXEC_PATH is found once' '
    test_when_finished "unset -f flux" &&
    flux() { echo "$*" >>flux-calls.log; command flux "$@"; } &&
    rm -f flux-calls.log &&
    (
        export FLUX_EXEC_PATH_PREPEND=$FLUX_EXEC_PATH &&
        unset FLUX_EXEC_PATH _flux_spec_cache _flux_xpath_key &&
        run_completion "flux autotest --" &&
        completion_has "--queue=" &&
        run_completion "flux autotest --" &&
        completion_has "--queue="
    ) &&
    test_debug "cat flux-calls.log" &&
    test $(grep -c "^env printenv FLUX_EXEC_PATH" flux-calls.log) -eq 1 &&
    test $(grep -cx -- "--_list_options" flux-calls.log) -eq 1
'
test_expect_success BASH4 'auto: create a command in a prepended exec path' '
    mkdir -p prepbin dropin-prepend &&
    cat >prepbin/flux-prepcmd <<-\EOF &&
	#!/bin/sh
	printf "version\t1\nusage\t[OPTIONS]\n"
	printf "opt\t--prepended\tnoarg\t-\t-\tAn option\n"
	EOF
    chmod +x prepbin/flux-prepcmd &&
    touch dropin-prepend/prepcmd
'
test_expect_success BASH4 'auto: FLUX_EXEC_PATH_PREPEND is searched with FLUX_EXEC_PATH' '
    (
        test -n "$FLUX_EXEC_PATH" &&
        export FLUX_EXEC_PATH_PREPEND=$(pwd)/prepbin &&
        FLUX_BASH_COMPLETION_PATH=$(pwd)/dropin-prepend:$AUTO_DROPIN &&
        run_completion "flux prepc" &&
        completion_is prepcmd &&
        run_completion "flux prepcmd --" &&
        completion_is --prepended
    )
'
test_expect_success BASH4 'auto: FLUX_EXEC_PATH_PREPEND is searched without flux' '
    (
        export FLUX_EXEC_PATH_PREPEND=$(pwd)/prepbin &&
        FLUX_BASH_COMPLETION_PATH=$(pwd)/dropin-prepend:$AUTO_DROPIN &&
        PATH=$(pwd)/nosuchdir run_completion "flux prepc" &&
        completion_is prepcmd
    )
'
test_expect_success BASH4 'auto: the command directories of flux are searched' '
    (
        export FLUX_EXEC_PATH=$(pwd)/nosuchdir &&
        unset FLUX_EXEC_PATH_PREPEND &&
        FLUX_BASH_COMPLETION_PATH=$(pwd)/dropin-prepend:$AUTO_DROPIN &&
        run_completion "flux jobs --st" &&
        completion_has --stats &&
        run_completion "flux prepc" &&
        completion_empty
    )
'
test_expect_success BASH4 'auto: a description is kept for each python path' '
    mkdir -p pybin pyA pyB dropin-extra &&
    cat >pybin/flux-pyprep.py <<-\EOF &&
	from flux.cli.argparse import FluxArgumentParser
	import pyprepopts
	parser = FluxArgumentParser(prog="flux pyprep")
	parser.add_argument(pyprepopts.OPTION, action="store_true", help="opt")
	parser.parse_args()
	EOF
    chmod +x pybin/flux-pyprep.py &&
    echo "OPTION = \"--alpha\"" >pyA/pyprepopts.py &&
    echo "OPTION = \"--beta\"" >pyB/pyprepopts.py &&
    touch dropin-extra/pyprep &&
    (
        export FLUX_EXEC_PATH=$(pwd)/pybin:$FLUX_EXEC_PATH &&
        FLUX_BASH_COMPLETION_PATH=$(pwd)/dropin-extra:$AUTO_DROPIN &&
        export FLUX_PYTHONPATH_PREPEND=$(pwd)/pyA &&
        run_completion "flux pyprep --" &&
        completion_has --alpha &&
        export FLUX_PYTHONPATH_PREPEND=$(pwd)/pyB &&
        run_completion "flux pyprep --" &&
        completion_has --beta &&
        completion_lacks --alpha &&
        unset FLUX_PYTHONPATH_PREPEND &&
        export PYTHONPATH=$(pwd)/pyA${PYTHONPATH:+:$PYTHONPATH} &&
        run_completion "flux pyprep --" &&
        completion_has --alpha &&
        export PYTHONPATH=$(pwd)/pyB${PYTHONPATH#$(pwd)/pyA} &&
        run_completion "flux pyprep --" &&
        completion_has --beta &&
        completion_lacks --alpha
    )
'
test_expect_success BASH4 'auto: a description is kept for each CLI plugin path' '
    (
        # The test suite turns off all plugins with an empty override
        test "${FLUX_CLI_PLUGINPATH_OVERRIDE-unset}" = "" &&
        export FLUX_CLI_PLUGINPATH=$SHARNESS_TEST_SRCDIR/cli-plugins &&
        run_completion "flux submit --ex-f" &&
        completion_empty &&
        unset FLUX_CLI_PLUGINPATH_OVERRIDE &&
        run_completion "flux submit --ex-f" &&
        completion_is --ex-feasibility &&
        unset FLUX_CLI_PLUGINPATH &&
        run_completion "flux submit --ex-f" &&
        completion_empty &&
        export FLUX_CLI_PLUGINPATH_OVERRIDE=$SHARNESS_TEST_SRCDIR/cli-plugins &&
        run_completion "flux submit --ex-f" &&
        completion_is --ex-feasibility
    )
'
test_expect_success BASH4 'auto: options of CLI plugins complete' '
    (
        export FLUX_CLI_PLUGINPATH_OVERRIDE=$SHARNESS_TEST_SRCDIR/cli-plugins &&
        for cmd in submit run batch alloc; do
            run_completion "flux $cmd --ex-" &&
            completion_has --ex-feasibility &&
            completion_has --ex-match-policy= || return 1
        done
    )
'
test_expect_success 'auto: commands with CLI plugins pass optlint' '
    FLUX_CLI_PLUGINPATH_OVERRIDE=$SHARNESS_TEST_SRCDIR/cli-plugins \
        flux python -m flux.cli.optlint --strict submit run batch alloc
'
test_expect_success BASH4 'auto: flux is found once it is on PATH' '
    mkdir -p laterbin &&
    (
        # Without flux, completion lists the commands of the exec path,
        # which may have a flux-uptime, as in CI. Give it an empty one.
        export FLUX_EXEC_PATH=$(pwd)/nosuchdir &&
        unset FLUX_EXEC_PATH_PREPEND &&
        export LATER_PATH=$PATH &&
        PATH=$(pwd)/laterbin run_completion "flux upt" &&
        completion_empty &&
        cat >laterbin/flux <<-\EOF &&
	#!/bin/sh
	PATH=$LATER_PATH exec flux "$@"
	EOF
        chmod +x laterbin/flux &&
        PATH=$(pwd)/laterbin run_completion "flux upt" &&
        completion_is uptime
    )
'
test_expect_success BASH4 'auto: a flux typed as a path is completed for' '
    mkdir -p typedbin otherbin &&
    fluxbin=$(command -v flux) &&
    ln -sf "$fluxbin" typedbin/flux &&
    cat >otherbin/flux <<-\EOF &&
	#!/bin/sh
	exit 1
	EOF
    chmod +x otherbin/flux &&
    (
        # Give an empty exec path, so that only flux can list uptime
        export FLUX_EXEC_PATH=$(pwd)/nosuchdir &&
        unset FLUX_EXEC_PATH_PREPEND &&
        # The flux on PATH fails: only a flux typed as a path completes
        export PATH=$(pwd)/otherbin:/usr/bin:/bin &&
        run_completion "flux upt" &&
        completion_empty &&
        run_completion "flux start --test-s" &&
        completion_empty &&
        run_completion "$fluxbin upt" &&
        completion_is uptime &&
        run_completion "$fluxbin start --test-s" &&
        completion_is --test-size= --test-start-mode= &&
        run_completion "./typedbin/flux start --test-s" &&
        completion_is --test-size= --test-start-mode=
    )
'
test_expect_success BASH4 'auto: completion works with set -u' '
    (
        export FLUX_EXEC_PATH_PREPEND=$FLUX_EXEC_PATH &&
        unset FLUX_EXEC_PATH FLUX_BASH_COMPLETION_PATH &&
        unset _flux_spec_cache &&
        set -u &&
        run_completion "flux jobs --st" &&
        completion_has "--stats" &&
        run_completion "flux nosuchcmd -" &&
        completion_empty
    )
'
test_expect_success BASH4 'auto: completion works with IFS set to :' '
    (
        IFS=: &&
        run_completion_words flux upt &&
        completion_is uptime &&
        run_completion_words flux --he &&
        completion_is --help &&
        run_completion_words flux jobs --st &&
        completion_has --stats
    )
'
test_expect_success BASH4 'auto: flux commands do not retry a connection' '
    test_when_finished "unset -f flux" &&
    flux() {
        echo "${FLUX_LOCAL_CONNECTOR_RETRY_COUNT-unset} $*" >>flux-calls.log
        command flux "$@"
    } &&
    rm -f flux-calls.log &&
    run_completion "flux autotest --queue=" &&
    test_debug "cat flux-calls.log" &&
    grep "^0 queue list" flux-calls.log &&
    test -z "${FLUX_LOCAL_CONNECTOR_RETRY_COUNT+set}"
'
test_expect_success BASH4 'auto: queries go to the instance of -p or -r' '
    test_when_finished "unset -f flux" &&
    flux() {
        if [[ "$*" == "-"[pr]*" env printenv FLUX_URI" ]]; then
            echo "$1" >>flux-calls.log
            echo "${lookup_out-local:///nosuch/$1}"
            return
        fi
        echo "$(printenv FLUX_URI) $*" >>flux-calls.log
        command flux "$@"
    } &&
    cur_uri=$FLUX_URI &&
    rm -f flux-calls.log &&
    run_completion "flux -v --parent -p autotest --queue=" &&
    run_completion "flux -vr autotest --queue=" &&
    run_completion "flux -pr autotest --queue=" &&
    run_completion "flux --par autotest --queue=" &&
    run_completion "flux --ro autotest --queue=" &&
    (lookup_out= && run_completion "flux -p autotest --queue=") &&
    (unset FLUX_URI && run_completion "flux -p autotest --queue=") &&
    run_completion "flux -p autot" &&
    run_completion "flux autotest --queue=" &&
    test_debug "cat flux-calls.log" &&
    cat >calls.expected <<-EOF &&
	-pp
	local:///nosuch/-pp queue list -no {queue}
	-r
	local:///nosuch/-r queue list -no {queue}
	-r
	local:///nosuch/-r queue list -no {queue}
	-p
	local:///nosuch/-p queue list -no {queue}
	-r
	local:///nosuch/-r queue list -no {queue}
	-p
	$cur_uri queue list -no {queue}
	-p
	local:///nosuch/-p queue list -no {queue}
	$cur_uri queue list -no {queue}
	EOF
    test_cmp calls.expected flux-calls.log &&
    test "$FLUX_URI" = "$cur_uri"
'

#
# Census of registered type names. If this fails, check that each new
# line uses the type name with the meaning that its type function
# offers, then update completion/type-census.expected.
#
test_expect_success 'auto: type census matches the reviewed list' '
    builtins=$(flux --_list_options | awk -F"\t" "\$1 == \"subcmd\" {print \$2}") &&
    for cmd in $_flux_core_commands $builtins; do
        _flux_is_noprobe_cmd $cmd && continue
        census_walk $cmd || return 1
    done | LC_ALL=C sort >type-census.out &&
    test_cmp "${SHARNESS_TEST_SRCDIR}/completion/type-census.expected" \
        type-census.out
'

#
# Conformance: every command that completion may probe has an RFC 54
# description at every level, with no broker available
#
test_expect_success 'auto: every command passes optlint' '
    cmds= &&
    for cmd in $(FLUX_EXEC_PATH=$ORIG_EXEC_PATH __get_flux_subcommands); do
        _flux_is_noprobe_cmd $cmd || cmds="$cmds $cmd"
    done &&
    FLUX_EXEC_PATH=$ORIG_EXEC_PATH \
        flux python -m flux.cli.optlint --strict $cmds
'
test_expect_success 'auto: cleanup' '
    export FLUX_EXEC_PATH=$ORIG_EXEC_PATH
'

test_expect_success 'cleanup: cancel test jobs' '
    flux cancel $JOBID_REGULAR $JOBID_INSTANCE
'

test_done
