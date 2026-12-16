#!/usr/bin/env python3
###############################################################
# Copyright 2026 Lawrence Livermore National Security, LLC
# (c.f. AUTHORS, NOTICE.LLNS, COPYING)
#
# This file is part of the Flux resource manager framework.
# For details, see https://github.com/flux-framework.
#
# SPDX-License-Identifier: LGPL-3.0
###############################################################
#
#  waitfile.py : Wait until a named file appears and contains a pattern
#
#  This script uses the Flux reactor via a loop:// handle, so it does not
#  require a Flux instance. It also serves as an example of driving a
#  StatWatcher and TimerWatcher from Python.
#
import argparse
import os
import re
import subprocess
import sys
import time

import flux


class FileWatcher:
    """Watch a file for COUNT lines matching a pattern.

    Each time the file changes, lines are read from the last read position,
    so each line is checked only once. A final line with no newline is also
    checked. If it matches, the match is not counted again when the rest of
    the line arrives. If the file is truncated, reading restarts from the
    beginning.
    """

    def __init__(self, handle, path, pattern, count=1, quiet=False, log=None):
        self.handle = handle
        self.path = path
        self.pattern = re.compile(pattern)
        self.count = count
        self.quiet = quiet
        self.log = log or (lambda msg, always=False: None)
        self.nmatch = 0
        self.position = 0
        self.partial_match = None  # offset of a matched partial line
        self.rc = None
        self.watcher = handle.stat_watcher_create(path, self.stat_cb, interval=0.25)

    def stop(self, rc):
        self.rc = rc
        self.handle.reactor_stop()

    def check_line(self, line):
        if not self.pattern.search(line):
            return False
        self.nmatch += 1
        self.log(f"Got match ({self.nmatch}/{self.count})")
        return True

    def check_lines(self, size):
        if size < self.position:
            self.log("truncated!", always=True)
            self.position = 0
            self.partial_match = None
        if size == 0:
            #  Check if empty file is a match
            return self.check_line("") and self.nmatch >= self.count

        with open(self.path, "rb") as fp:
            fp.seek(self.position)
            self.log(f"seek to {self.position}")
            for data in fp:
                line = data.decode("utf-8", errors="replace").rstrip("\n")
                offset = self.position
                complete = data.endswith(b"\n")
                if complete:
                    self.position += len(data)
                    if not self.quiet:
                        print(line, flush=True)
                if self.partial_match == offset:
                    #  This line already matched while incomplete
                    if complete:
                        self.partial_match = None
                    continue
                if self.check_line(line):
                    if not complete:
                        self.partial_match = offset
                    if self.nmatch >= self.count:
                        if not complete and not self.quiet:
                            print(line, flush=True)
                        return True
        self.log(f"position={self.position}")
        return False

    def check(self):
        try:
            size = os.stat(self.path).st_size
        except FileNotFoundError:
            self.log("No file yet")
            return
        self.log(f"File has size {size}")
        if self.check_lines(size):
            self.log("Exiting")
            self.stop(0)

    def stat_cb(self, handle, watcher, revents, args):
        self.log("wakeup")
        self.check()

    def start(self):
        self.watcher.start()
        #  Check the file *after* the stat watcher is started, so a change
        #  between this check and the start of the reactor is not missed.
        self.check()


def parse_args():
    parser = argparse.ArgumentParser(
        description="Wait for FILE to appear with optional pattern"
        + " and number of lines."
    )
    parser.add_argument(
        "-q", "--quiet", action="store_true", help="Do not print file lines"
    )
    parser.add_argument(
        "-v", "--verbose", action="store_true", help="Print extra information"
    )
    parser.add_argument(
        "-p",
        "--pattern",
        default="",
        help="Only match lines with Python regex PATTERN (default: match all)",
    )
    parser.add_argument(
        "-c",
        "--count",
        type=int,
        default=1,
        help="Wait until pattern has matched COUNT lines (default: 1)",
    )
    parser.add_argument(
        "-t",
        "--timeout",
        type=float,
        default=0,
        help="Exit with nonzero status after TIMEOUT seconds (default: none)",
    )
    parser.add_argument(
        "-P",
        "--plugin",
        metavar="FILE",
        help="Execute Python code from FILE, or stdin if FILE is '-'."
        + " The code can use the Flux handle 'f' to register watchers.",
    )
    parser.add_argument("file")
    return parser.parse_args()


def main():
    args = parse_args()
    t0 = time.monotonic()

    def printf(msg):
        elapsed = time.monotonic() - t0
        sys.stderr.write(f"waitfile: {args.file}: {elapsed:4.03f}s: {msg}\n")

    def log(msg, always=False):
        if args.verbose or always:
            printf(msg)

    #  A loop:// handle provides a reactor without a Flux instance
    f = flux.Flux("loop://")

    fw = FileWatcher(
        f, args.file, args.pattern, count=args.count, quiet=args.quiet, log=log
    )

    def timeout_cb(handle, watcher, revents, _args):
        printf(f"Timeout after {args.timeout:g}s")
        sys.stdout.flush()
        subprocess.run(["ls", "-l", args.file])
        fw.stop(1)

    if args.timeout > 0:
        f.timer_watcher_create(args.timeout, timeout_cb).start()

    if args.plugin:
        if args.plugin == "-":
            code = sys.stdin.read()
        else:
            with open(args.plugin) as fp:
                code = fp.read()
        exec(code, {"f": f, "printf": printf})

    fw.start()
    if fw.rc is None:
        f.reactor_run()
    if fw.rc is None:
        printf("Unexpectedly exited reactor")
        sys.exit(1)
    sys.exit(fw.rc)


if __name__ == "__main__":
    main()

# vi: ts=4 sw=4 expandtab
