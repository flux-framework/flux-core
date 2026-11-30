#!/bin/sh
#
#  Usage: sleep-until-orphaned.sh
#
#  Sleep until the parent process exits, e.g. a job shell that a test
#  kills, then exit. Use this as a long running job task in tests that
#  kill a broker or job shell, so the task does not outlive the test.
#
parent=$PPID
while kill -0 $parent 2>/dev/null; do
	sleep 1
done
