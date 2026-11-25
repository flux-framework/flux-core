##############################################################
# Copyright 2026 Lawrence Livermore National Security, LLC
# (c.f. AUTHORS, NOTICE.LLNS, COPYING)
#
# This file is part of the Flux resource manager framework.
# For details, see https://github.com/flux-framework.
#
# SPDX-License-Identifier: LGPL-3.0
##############################################################

#  Fake command for automatic bash completion tests in t0800-completion.t

import argparse
import os

from flux.cli.argparse import FluxArgumentParser

parser = FluxArgumentParser(prog="flux autotest")
parser.add_argument("-v", "--verbose", action="count", default=0, help="verbose")
parser.add_argument("-q", "--queue", metavar="QUEUE,...", help="queues")
parser.add_argument("-o", "--format", metavar="FORMAT", help="output format")
parser.add_argument("--label", metavar="FORMAT", help="label format")
parser.add_argument("--widget", metavar="WIDGET", help="a widget")
parser.add_argument("-n", "--name", metavar="NAME", help="a name")
parser.add_argument("--mode", choices=["fast", "slow"], help="mode")
parser.add_argument(
    "--color", nargs="?", choices=["always", "never", "auto"], help="color"
)
parser.add_argument("-d", "--dir", metavar="DIR", help="a directory")
parser.add_argument("-f", "--file", metavar="FILE", help="a file")
parser.add_argument("--testing", action="store_true", help="testing")
parser.add_argument("--test-mode", metavar="QUEUE", help=argparse.SUPPRESS)

sub = parser.add_subparsers(metavar="COMMAND")

p = sub.add_parser("list", aliases=["ls"], help="list jobs")
p.add_argument("-u", "--user", metavar="USER", help="user")
p.add_argument("--count", nargs="?", metavar="N", help="count")
p.add_argument("--level", nargs="?", choices=["low", "high"], help="level")
p.add_argument("jobids", metavar="JOBID", nargs="*", help="jobs")

p = sub.add_parser("exec", help="run a command")
p.add_argument("-n", "--ntasks", metavar="N", help="tasks")
p.add_argument("cmd", metavar="COMMAND", nargs=argparse.REMAINDER, help="command")

p = sub.add_parser("show", help="show a thing")
p.add_argument("--name", metavar="NAME", help="name")
p.add_argument("thing", metavar="THING", help="thing")

p = sub.add_parser("secret", help=argparse.SUPPRESS)
p.add_argument("--key", metavar="QUEUE", help="key")

p = sub.add_parser("db", help="database")
dbsub = p.add_subparsers(metavar="COMMAND")
p = dbsub.add_parser("get", help="get a key")
p.add_argument("--state", choices=["on", "off"], help="state")
p.add_argument("key", metavar="WIDGET", help="key")

args = parser.parse_args()
if args.format == "help":
    if "FLUX_AUTOTEST_FORMAT_LOG" in os.environ:
        with open(os.environ["FLUX_AUTOTEST_FORMAT_LOG"], "a") as f:
            f.write("--format=help\n")
    print("\nConfigured flux-autotest output formats:\n")
    print("  default      Default format")
    print("  long         Long format")
