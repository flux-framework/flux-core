#!/bin/false
##############################################################
# Copyright 2026 Lawrence Livermore National Security, LLC
# (c.f. AUTHORS, NOTICE.LLNS, COPYING)
#
# This file is part of the Flux resource manager framework.
# For details, see https://github.com/flux-framework.
#
# SPDX-License-Identifier: LGPL-3.0
##############################################################

import argparse
import logging
import math
import os
import re
import subprocess
import sys
import time

import flux
import flux.util
from flux.cli.argparse import FluxArgumentParser

LOGGER = logging.getLogger("flux-cron")


def log(args, fmt, *fmtargs):
    print(f"{args.subcommand}: " + fmt % fmtargs)


def parse_time(arg):
    try:
        value = flux.util.parse_fsd(arg)
    except ValueError:
        value = math.inf
    if not math.isfinite(value):
        raise argparse.ArgumentTypeError(f"Invalid duration '{arg}'")
    return value


def parse_opts(arg):
    """Parse comma-separated key=value options with numeric values"""
    result = {}
    for opt in filter(None, arg.split(",")):
        key, sep, value = opt.partition("=")
        if not key or not sep:
            raise argparse.ArgumentTypeError(f"Invalid option '{opt}'")
        try:
            result[key] = int(value)
        except ValueError:
            try:
                result[key] = float(value)
            except ValueError:
                raise argparse.ArgumentTypeError(
                    f"Invalid value for option '{key}': '{value}'"
                )
    return result


def reladate(t):
    now = time.time()
    if t > now:
        return "in the future"
    diff = now - t
    if diff < 2:
        return "a second ago"
    if diff < 90:
        return "%d seconds ago" % int(diff + 0.5)

    diff = diff / 60
    if diff < 2:
        return "a minute ago"
    if diff < 90:
        return "%d minutes ago" % int(diff + 0.5)

    diff = diff / 60
    if diff < 36:
        return "%.1f hours ago" % diff

    diff = diff / 24
    if diff < 14:
        return "%.1f days ago" % diff

    d = int(diff)
    if d < 70:
        return "%d weeks ago" % int((d + 3) / 7)
    if d < 365:
        return "%d months ago" % int((d + 15) / 30)
    return "%.1f years ago" % (diff / 365)


def seconds_to_string(s):
    for seconds, unit in ((86400, "d"), (3600, "h"), (60, "m"), (1, "s")):
        if s > seconds:
            return "%.03f%s" % (s / seconds, unit)
    return "%.2fms" % (s * 1000)


def cron_create(handle, args, crontype, typeargs, command, name=None, repeat=None):
    if not name:
        words = command.split()
        name = words[0] if words else command
    req = {
        "type": crontype,
        "args": {k: v for k, v in typeargs.items() if v is not None},
        "command": command,
        "name": name,
    }
    if args.working_dir is not None:
        req["cwd"] = args.working_dir
    if repeat is not None:
        req["repeat"] = repeat
    if args.preserve_env:
        req["environ"] = dict(os.environ)
    if args.options:
        req.update(args.options)
    return handle.rpc("cron.create", req).get()


def log_scheduled(args, resp):
    next_wakeup = resp["typedata"]["next_wakeup"]
    log(
        args,
        "cron-%d created: scheduled in %.3fs at %s",
        resp["id"],
        next_wakeup - time.time(),
        time.strftime("%c", time.localtime(next_wakeup)),
    )


def interval(handle, args):
    typeargs = {"interval": args.interval, "after": args.after}
    resp = cron_create(
        handle,
        args,
        "interval",
        typeargs,
        " ".join(args.command),
        name=args.name,
        repeat=args.count,
    )
    log(args, "cron-%d created", resp["id"])


def event(handle, args):
    typeargs = {
        "topic": args.topic,
        "nth": args.nth,
        "after": args.after,
        "min_interval": args.min_interval,
    }
    resp = cron_create(
        handle,
        args,
        "event",
        typeargs,
        " ".join(args.command),
        name=args.name,
        repeat=args.count,
    )
    log(args, "cron-%d created", resp["id"])


def parse_crontab_line(line):
    """Return (typeargs, command), or None for a blank or comment line"""
    if not line.strip() or line.lstrip().startswith("#"):
        return None
    match = re.match(r"\s*(\S+)\s+(\S+)\s+(\S+)\s+(\S+)\s+(\S+)\s+(.+)", line)
    if not match:
        raise ValueError(f"Failed to process crontab line: {line}")
    minute, hour, mday, month, weekday, command = match.groups()
    typeargs = {
        "second": 0,
        "minute": minute,
        "hour": hour,
        "mday": mday,
        "month": month,
        "weekday": weekday,
    }
    return typeargs, command.rstrip()


def tab(handle, args):
    if args.file is None or args.file == "-":
        lines = sys.stdin.read().splitlines()
    else:
        with open(args.file) as infile:
            lines = infile.read().splitlines()
    for line in lines:
        entry = parse_crontab_line(line)
        if entry:
            resp = cron_create(handle, args, "datetime", *entry)
            log_scheduled(args, resp)


def at(handle, args):
    try:
        output = subprocess.check_output(
            ["date", "+%s", f"--date={args.time}"], universal_newlines=True
        )
        tm = time.localtime(int(output))
    except (OSError, ValueError, subprocess.CalledProcessError):
        raise ValueError("Failed to parse datetime arg")
    typeargs = {
        "second": tm.tm_sec,
        "minute": tm.tm_min,
        "hour": tm.tm_hour,
        "mday": tm.tm_mday,
        "month": tm.tm_mon - 1,  # zero origin for months
        "year": tm.tm_year - 1900,
    }
    resp = cron_create(
        handle, args, "datetime", typeargs, " ".join(args.command), repeat=1
    )
    log_scheduled(args, resp)


def find_entry(handle, entry_id):
    for entry in handle.rpc("cron.list", {}).get()["entries"]:
        if entry["id"] == entry_id:
            return entry
    raise ValueError(f"cron-{entry_id}: No such cron entry found")


def tostring(value):
    if isinstance(value, bool):
        return "true" if value else "false"
    if value is None:
        return "null"
    if isinstance(value, float):
        return "%.14g" % value
    return str(value)


def dump(handle, args):
    entry = find_entry(handle, args.id)

    def output(key, value):
        if args.key is None:
            if isinstance(value, str):
                value = f'"{value}"'
            print(f"{key} = {tostring(value)}")
        elif args.key == key:
            print(tostring(value))

    for key, value in entry.items():
        if key == "tasks":
            for i, task in enumerate(value, 1):
                for taskkey, taskval in task.items():
                    output(f"task.{i}.{taskkey}", taskval)
        elif isinstance(value, dict):
            for subkey, subval in value.items():
                output(f"{key}.{subkey}", subval)
        else:
            output(key, value)


def task_status(task):
    state = task.get("state")
    if state == "Failed":
        code = task.get("code")
        if code == 127:
            return "Exec-Error"
        return f"{state}:rc={code}"
    if state == "Exited":
        return "Success"
    return state


def list_entries(handle, args):
    entries = handle.rpc("cron.list", {}).get()["entries"]
    fmt = "%6s %-15s %-8s %9s %18s  %-18s"
    print(fmt % ("ID", "CMD/NAME", "STATE", "#RUNS", "LASTRUN", "STATUS"))
    for entry in entries:
        lastrun = "None"
        status = "None"
        tasks = entry.get("tasks", [])
        if tasks:
            task = tasks[0]
            prev = tasks[1] if len(tasks) > 1 else {}
            t0 = task.get("start-time", prev.get("start-time"))
            if t0 is not None:
                lastrun = reladate(t0)
            status = task_status(task)
        state = "Stopped" if entry["stopped"] else "Active"
        count = entry["stats"]["count"]
        if entry["repeat"] > 0:
            count = f"{count}/{entry['repeat']}"
        print(fmt % (entry["id"], entry["name"], state, count, lastrun, status))


def delete(handle, args):
    for entry_id in args.ids:
        payload = {"id": entry_id, "kill": args.kill}
        resp = handle.rpc("cron.delete", payload).get()
        task = (resp.get("tasks") or [{}])[0]
        t0 = task.get("start-time")
        t1 = task.get("end-time")
        extra = ""
        if t0 is not None and t1 is not None:
            runtime = seconds_to_string(t1 - t0)
            extra = f" last ran {reladate(t1)} for {runtime}"
        elif t0 is not None:
            extra = f" still running. Started {reladate(t0)}"
        print(f"Removed cron-{entry_id}: {resp['name']}{extra}")


def stop_start(handle, args):
    for entry_id in args.ids:
        handle.rpc(f"cron.{args.subcommand}", {"id": entry_id}).get()
        print(f"{args.verb} cron-{entry_id}")


def sync(handle, args):
    req = {}
    if args.disable:
        req["disable"] = True
    elif args.topic:
        req["topic"] = args.topic
    if args.epsilon is not None:
        req["sync_epsilon"] = args.epsilon
    resp = handle.rpc("cron.sync", req).get()
    if resp.get("sync_disabled"):
        log(args, "sync disabled.")
    else:
        log(
            args,
            'sync to event "%s" epsilon=%.3fs.',
            resp["sync_event"],
            resp["sync_epsilon"],
        )


def add_common_options(parser):
    parser.add_argument(
        "-o",
        "--options",
        type=parse_opts,
        metavar="OPTS",
        help="Comma separated list of key=value options to set in request",
    )
    parser.add_argument(
        "-E",
        "--preserve-env",
        action="store_true",
        help="Use current environment for cron command",
    )
    parser.add_argument(
        "-d",
        "--working-dir",
        metavar="DIR",
        help="Set working directory for cron command",
    )


def add_repeat_options(parser):
    parser.add_argument(
        "-c",
        "--count",
        type=int,
        metavar="N",
        help="Repeat COMMAND at most N times",
    )
    parser.add_argument(
        "-N",
        "--name",
        metavar="S",
        help="Name cron job string S instead of default",
    )


def add_command(parser, name, helpstr, **kwargs):
    """Add positional NAME, then COMMAND, which takes all later words"""
    parser.add_argument(name.lower(), metavar=name, help=helpstr, **kwargs)
    parser.add_argument(
        "command",
        metavar="COMMAND",
        nargs=argparse.REMAINDER,
        help="Command and arguments",
    )


def add_ids(parser):
    parser.add_argument(
        "ids", metavar="ID", values="CRONID", type=int, nargs="+", help="cron entry ID"
    )


def create_parser():
    parser = FluxArgumentParser(
        prog="flux-cron",
        description="Schedule and manage cron-like jobs in a flux session",
    )
    subparsers = parser.add_subparsers(
        title="subcommands", description="", dest="subcommand"
    )
    subparsers.required = True

    def add_parser(name, helpstr, func, **kwargs):
        subparser = subparsers.add_parser(
            name, help=helpstr, description=helpstr, **kwargs
        )
        subparser.set_defaults(func=func, parser=subparser)
        return subparser

    interval_parser = add_parser(
        "interval",
        "Run COMMAND once every INTERVAL",
        interval,
        usage="%(prog)s [OPTIONS] INTERVAL COMMAND...",
    )
    add_repeat_options(interval_parser)
    interval_parser.add_argument(
        "-a",
        "--after",
        type=parse_time,
        metavar="INTERVAL",
        help="Set INTERVAL for initial timer",
    )
    add_common_options(interval_parser)
    add_command(interval_parser, "INTERVAL", "Time between runs", type=parse_time)

    event_parser = add_parser(
        "event",
        "Run COMMAND on every event matching TOPIC",
        event,
        usage="%(prog)s [OPTIONS] TOPIC COMMAND...",
    )
    event_parser.add_argument(
        "-n",
        "--nth",
        type=int,
        metavar="N",
        help="Run command every Nth matching event",
    )
    event_parser.add_argument(
        "-a",
        "--after",
        type=int,
        metavar="N",
        help="Run command the first time only after N events",
    )
    event_parser.add_argument(
        "-i",
        "--min-interval",
        type=parse_time,
        metavar="T",
        help="Set minimum interval at which two cron jobs will execute",
    )
    add_repeat_options(event_parser)
    add_common_options(event_parser)
    add_command(event_parser, "TOPIC", "Event topic")

    tab_parser = add_parser("tab", "Schedule cron jobs using crontab(5) format", tab)
    add_common_options(tab_parser)
    tab_parser.add_argument(
        "file", metavar="FILE", nargs="?", help="crontab file (default: stdin)"
    )

    at_parser = add_parser(
        "at",
        "Schedule a cron job at a given date and time",
        at,
        usage="%(prog)s [OPTIONS] TIME COMMAND...",
    )
    add_common_options(at_parser)
    add_command(at_parser, "TIME", "Date and time, in any form date(1) accepts")

    add_parser("list", "List registered and stopped flux-cron jobs", list_entries)

    dump_parser = add_parser("dump", "Dump values from a cron entry", dump)
    dump_parser.add_argument(
        "-k", "--key", metavar="KEY", help="Print only KEY from the entry"
    )
    dump_parser.add_argument(
        "id", metavar="ID", values="CRONID", type=int, help="cron entry ID"
    )

    delete_parser = add_parser("delete", "Delete flux cron entries", delete)
    delete_parser.add_argument(
        "-k",
        "--kill",
        action="store_true",
        help="Also kill any currently running task associated with this entry",
    )
    add_ids(delete_parser)

    stop_parser = add_parser("stop", "Stop a flux cron job from executing", stop_start)
    stop_parser.set_defaults(verb="Stopped")
    add_ids(stop_parser)
    start_parser = add_parser("start", "Start a stopped flux cron job", stop_start)
    start_parser.set_defaults(verb="Started")
    add_ids(start_parser)

    sync_parser = add_parser(
        "sync", "Query and modify sync-on-event behavior for flux-cron", sync
    )
    sync_parser.add_argument(
        "-d", "--disable", action="store_true", help="Disable cron sync-event"
    )
    sync_parser.add_argument(
        "-e",
        "--epsilon",
        type=parse_time,
        metavar="TIME",
        help="Set amount of time after a sync-event that jobs are"
        + " still allowed to be run",
    )
    sync_parser.add_argument(
        "topic", metavar="TOPIC", nargs="?", help="sync event topic"
    )
    return parser


@flux.util.CLIMain(LOGGER)
def main():
    sys.stdout = open(
        sys.stdout.fileno(), "w", encoding="utf8", errors="surrogateescape"
    )
    sys.stderr = open(
        sys.stderr.fileno(), "w", encoding="utf8", errors="surrogateescape"
    )
    args = create_parser().parse_args()
    # Python < 3.13 keeps a "--" before COMMAND
    if "command" in args and args.command[:1] == ["--"]:
        del args.command[0]
    if "command" in args and not args.command:
        args.parser.error("COMMAND is required")
    args.func(flux.Flux(), args)


if __name__ == "__main__":
    main()

# vi: ts=4 sw=4 expandtab
