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

# Usage: watchers.py [--serial] SPEC [SPEC ...]
#
# Create multiple job-info watches from a single client, i.e. all
# watches share the same sender uuid.  Each SPEC is one of:
#
#   eventlog:JOBID[:PATH]  - job-info.eventlog-watch on PATH (default
#                            "eventlog").  A PATH starting with "guest."
#                            creates a guest watcher.
#   update:JOBID:KEY       - job-info.update-watch on KEY (R or jobspec)
#
# By default all watches are started at once.  With --serial, watch N+1
# is started only after watch N has ended.
#
# Output, one line per event, prefixed with the watch index N:
#
#   N: started             - watch request sent
#   N: <data>              - event name (eventlog) or JSON value (update)
#   N: done                - stream ended with ENODATA
#   N: error <message>     - stream ended with another error
#
# Signals:
#
#   SIGUSR1                - cancel the watches listed in the file named
#                            by --cancel-file (default "cancel").  Each
#                            line is "IDX [TOPIC]".  A cancel is sent
#                            with watch IDX's matchtag to TOPIC (default
#                            the watch's own cancel topic).
#   SIGUSR2                - send a cancel with a matchtag not used by
#                            any watch
#
# The script never exits on its own, tests are expected to kill it,
# which disconnects all of its watches.

import argparse
import errno
import json
import signal
import sys

import flux
import flux.constants
from flux.core.inner import raw
from flux.job import JobID
from flux.job.event import EventLogEvent

STREAMING = flux.constants.FLUX_RPC_STREAMING
NORESPONSE = flux.constants.FLUX_RPC_NORESPONSE

parser = argparse.ArgumentParser()
parser.add_argument("--serial", action="store_true")
parser.add_argument("--cancel-file", default="cancel")
parser.add_argument("specs", nargs="+")
args = parser.parse_args()

h = flux.Flux()
watches = []


def output(idx, msg):
    print(f"{idx}: {msg}", flush=True)


class Watch:
    def __init__(self, idx, spec):
        self.idx = idx
        fields = spec.split(":")
        self.type = fields[0]
        if self.type == "eventlog":
            self.jobid = int(JobID(fields[1]))
            self.path = fields[2] if len(fields) > 2 else "eventlog"
            self.topic = "job-info.eventlog-watch"
            self.cancel_topic = "job-info.eventlog-watch-cancel"
            self.payload = {"id": self.jobid, "path": self.path, "flags": 0}
        elif self.type == "update":
            self.jobid = int(JobID(fields[1]))
            self.key = fields[2]
            self.topic = "job-info.update-watch"
            self.cancel_topic = "job-info.update-watch-cancel"
            self.payload = {"id": self.jobid, "key": self.key, "flags": 0}
        else:
            raise ValueError(f"invalid spec: {spec}")
        self.future = None

    def start(self):
        self.future = h.rpc(self.topic, self.payload, flags=STREAMING)
        self.future.then(self.cb)
        output(self.idx, "started")

    def matchtag(self):
        return raw.flux_rpc_get_matchtag(self.future.pimpl.handle)

    def cancel(self, topic=None):
        if topic is None:
            topic = self.cancel_topic
        h.rpc(topic, {"matchtag": self.matchtag()}, flags=NORESPONSE)

    def cb(self, future):
        try:
            resp = future.get()
        except OSError as exc:
            if exc.errno == errno.ENODATA:
                output(self.idx, "done")
            else:
                output(self.idx, f"error {exc.strerror}")
            if args.serial and self.idx + 1 < len(watches):
                watches[self.idx + 1].start()
            return
        if self.type == "eventlog":
            output(self.idx, EventLogEvent(resp["event"]).name)
        else:
            output(self.idx, json.dumps(resp[self.key]))
        future.reset()


def cancel_cb(handle, watcher, signum, arg):
    with open(args.cancel_file) as f:
        for line in f:
            fields = line.split()
            if not fields:
                continue
            topic = fields[1] if len(fields) > 1 else None
            watches[int(fields[0])].cancel(topic)


def bad_cancel_cb(handle, watcher, signum, arg):
    # send cancel for both watch types, the unused matchtag must not
    # match any watch
    for topic in ("job-info.eventlog-watch-cancel", "job-info.update-watch-cancel"):
        h.rpc(topic, {"matchtag": 999999}, flags=NORESPONSE)


watches = [Watch(i, spec) for i, spec in enumerate(args.specs)]

w1 = h.signal_watcher_create(signal.SIGUSR1, cancel_cb)
w1.start()
w2 = h.signal_watcher_create(signal.SIGUSR2, bad_cancel_cb)
w2.start()

if args.serial:
    watches[0].start()
else:
    for w in watches:
        w.start()

if h.reactor_run() < 0:
    sys.exit(1)

# vi: ts=4 sw=4 expandtab
