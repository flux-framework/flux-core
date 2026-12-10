#!/bin/sh

test_description='Test flux logger'

. `dirname $0`/sharness.sh

test_under_flux 1 minimal

# Print the "appname.severity[rank]: message" part of the dmesg
# entry with message $1.
dmesg_entry() {
	flux dmesg | sed -n "s/^[^ ]* \(.*\[0\]: $1\)\$/\1/p"
}

test_expect_success 'flux logger logs message at default severity, appname' '
	flux logger defaults_test &&
	test "$(dmesg_entry defaults_test)" = "logger.notice[0]: defaults_test"
'
test_expect_success 'flux logger joins arguments with spaces' '
	flux logger args_test one  two "three four" &&
	test "$(dmesg_entry "args_test.*")" = \
	    "logger.notice[0]: args_test one two three four"
'
test_expect_success 'flux logger reads message from stdin' '
	echo stdin_test message | flux logger &&
	test "$(dmesg_entry "stdin_test.*")" = \
	    "logger.notice[0]: stdin_test message"
'
test_expect_success 'flux logger logs nothing for empty stdin' '
	flux dmesg -C &&
	flux logger </dev/null &&
	flux dmesg >empty.out &&
	test_must_fail grep "logger\." empty.out
'
test_expect_success 'flux logger --severity works' '
	flux logger --severity=err severity_test1 &&
	test "$(dmesg_entry severity_test1)" = "logger.err[0]: severity_test1" &&
	flux logger -s debug severity_test2 &&
	test "$(dmesg_entry severity_test2)" = "logger.debug[0]: severity_test2"
'
test_expect_success 'flux logger --appname works' '
	flux logger --appname=myapp appname_test1 &&
	test "$(dmesg_entry appname_test1)" = "myapp.notice[0]: appname_test1" &&
	flux logger -n app2 appname_test2 &&
	test "$(dmesg_entry appname_test2)" = "app2.notice[0]: appname_test2"
'
test_expect_success 'flux logger --severity and --appname work together' '
	flux logger --severity info --appname=both both_test &&
	test "$(dmesg_entry both_test)" = "both.info[0]: both_test"
'
test_expect_success 'flux logger accepts options after the message' '
	flux logger order_test --severity=err &&
	test "$(dmesg_entry order_test)" = "logger.err[0]: order_test"
'
test_expect_success 'flux logger -- stops option processing' '
	flux logger -- -x dashdash_test &&
	test "$(dmesg_entry "-x dashdash_test")" = \
	    "logger.notice[0]: -x dashdash_test" &&
	flux logger dashdash_test2 -- -s info &&
	test "$(dmesg_entry "dashdash_test2.*")" = \
	    "logger.notice[0]: dashdash_test2 -s info"
'
test_expect_success 'flux logger does not permute with POSIXLY_CORRECT set' '
	POSIXLY_CORRECT=1 flux logger posix_test --severity=err &&
	test "$(dmesg_entry "posix_test.*")" = \
	    "logger.notice[0]: posix_test --severity=err"
'
test_expect_success 'flux logger fails with invalid severity' '
	test_must_fail flux logger --severity=foo invalid_test 2>invalid.err &&
	test_debug "cat invalid.err" &&
	grep "invalid severity: Use emerg|alert|crit|err|warning|notice|info|debug" \
	    invalid.err &&
	test -z "$(dmesg_entry invalid_test)"
'
test_expect_success 'flux logger fails with invalid severity before a valid one' '
	test_must_fail flux logger -s foo -s err invalid_test2 2>invalid2.err &&
	grep "invalid severity" invalid2.err &&
	test -z "$(dmesg_entry invalid_test2)"
'
test_expect_success 'flux logger uses the last --severity and --appname' '
	flux logger -s err -s info -n a -n b last_test &&
	test "$(dmesg_entry last_test)" = "b.info[0]: last_test"
'
test_expect_success 'flux logger fails with unknown option' '
	test_must_fail flux logger --foo unknown_test &&
	test -z "$(dmesg_entry unknown_test)"
'
test_expect_success 'flux logger fails with missing option argument' '
	test_must_fail flux logger --severity
'
test_expect_success 'flux logger --help prints usage and exits with 0' '
	flux logger --help 2>help.err &&
	test_debug "cat help.err" &&
	grep "Usage: flux-logger \[OPTIONS\] \[message ...\]" help.err &&
	grep -e "--severity=LEVEL" help.err &&
	grep -e "--appname" help.err &&
	flux logger -h 2>h.err &&
	test_cmp help.err h.err
'
test_expect_success 'flux logger --_list_options works' '
	flux logger --_list_options >list.out &&
	test_debug "cat list.out" &&
	printf "version\t1\n" >version.expected &&
	head -n 1 list.out >version.out &&
	test_cmp version.expected version.out &&
	grep "^usage	\[OPTIONS\] \[message ...\]\$" list.out &&
	grep "^opt	-s --severity	arg	emerg|alert|crit|err|warning|notice|info|debug	" \
	    list.out &&
	grep "^opt	-n --appname	arg	NAME	" list.out &&
	grep "^arg	message	many	-	" list.out
'
test_done
