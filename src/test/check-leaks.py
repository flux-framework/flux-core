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
#  Usage: check-leaks.py COMMAND [ARGS...]
#
#  Run COMMAND (e.g. make check) and fail if it leaves processes or
#  temporary files behind.
#
#  - COMMAND is run with TMPDIR set to a new, empty directory. Anything
#    left in it afterwards is reported as a leak.
#  - This process is made a child subreaper, so processes orphaned by
#    COMMAND are reparented here instead of to init. Any that are still
#    running after a grace period are reported as leaks and killed.
#
#  Exit with the exit code of COMMAND, or 1 if COMMAND succeeded but
#  leaks were found.
#
import ctypes
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time

PR_SET_CHILD_SUBREAPER = 36
GRACE_PERIOD = 10.0


def set_child_subreaper():
    libc = ctypes.CDLL(None, use_errno=True)
    if libc.prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0) < 0:
        errno = ctypes.get_errno()
        sys.exit(f"check-leaks: prctl: {os.strerror(errno)}")


def children(pid):
    """Return the pids of the direct children of pid"""
    result = []
    for task in os.listdir(f"/proc/{pid}/task"):
        try:
            with open(f"/proc/{pid}/task/{task}/children") as fp:
                result.extend(int(x) for x in fp.read().split())
        except OSError:
            pass
    return result


def reap():
    """Reap any exited children without blocking"""
    while True:
        try:
            pid, _ = os.waitpid(-1, os.WNOHANG)
        except ChildProcessError:
            return
        if pid == 0:
            return


def describe(pid):
    try:
        with open(f"/proc/{pid}/cmdline", "rb") as fp:
            cmdline = fp.read().replace(b"\0", b" ").decode(errors="replace")
        cwd = os.readlink(f"/proc/{pid}/cwd")
    except OSError:
        return f"{pid} (exited)"
    return f"{pid} cwd={cwd}: {cmdline.strip()}"


def owned_by_me(pid):
    try:
        return os.stat(f"/proc/{pid}").st_uid == os.getuid()
    except OSError:
        return False


def leftover_processes():
    """Return orphaned processes of this user still running after a grace
    period. Processes of other users, e.g. munged started with sudo, are
    ignored.
    """
    deadline = time.time() + GRACE_PERIOD
    while True:
        reap()
        pids = [pid for pid in children(os.getpid()) if owned_by_me(pid)]
        if not pids or time.time() > deadline:
            return pids
        time.sleep(0.5)


def leftover_files(tmpdir):
    result = []
    for root, dirs, files in os.walk(tmpdir):
        for name in dirs + files:
            result.append(os.path.join(root, name))
        # Report only the top level of each leftover directory
        dirs.clear()
    return result


def main():
    if len(sys.argv) < 2:
        sys.exit("Usage: check-leaks.py COMMAND [ARGS...]")

    set_child_subreaper()
    tmpdir = tempfile.mkdtemp(prefix="check-leaks-")
    env = dict(os.environ, TMPDIR=tmpdir)

    rc = subprocess.call(sys.argv[1:], env=env)

    leaks = False
    pids = leftover_processes()
    if pids:
        leaks = True
        print(f"check-leaks: {len(pids)} leftover process(es):", file=sys.stderr)
        for pid in pids:
            print(f"  {describe(pid)}", file=sys.stderr)
            try:
                os.killpg(pid, signal.SIGKILL)
            except OSError:
                pass
            try:
                os.kill(pid, signal.SIGKILL)
            except OSError:
                pass
        reap()

    paths = leftover_files(tmpdir)
    if paths:
        leaks = True
        print(f"check-leaks: {len(paths)} leftover file(s) in TMPDIR:", file=sys.stderr)
        for path in paths:
            print(f"  {path}", file=sys.stderr)
    shutil.rmtree(tmpdir, ignore_errors=True)

    if rc != 0:
        return rc
    return 1 if leaks else 0


if __name__ == "__main__":
    sys.exit(main())
