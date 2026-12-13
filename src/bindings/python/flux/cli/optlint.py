###############################################################
# Copyright 2026 Lawrence Livermore National Security, LLC
# (c.f. AUTHORS, NOTICE.LLNS, COPYING)
#
# This file is part of the Flux resource manager framework.
# For details, see https://github.com/flux-framework.
#
# SPDX-License-Identifier: LGPL-3.0
###############################################################

"""Check the RFC 54 descriptions written by Flux commands.

Usage: flux python -m flux.cli.optlint [--strict] COMMAND...

Probe each COMMAND and all of its subcommands with --_list_options and
report errors, where a description does not conform to RFC 54, and
warnings, where it conforms but gives shell completion too little to
work with, such as an option with no help text.

An option string that RFC 54 cannot describe, which a producer names in
an undescribed record, is reported as a warning, since completion does
not offer it. The usual case is an option string with one dash and
several letters, such as -nodes, which the POSIX Utility Syntax
Guidelines discourage.
"""

import os
import subprocess
import sys

from flux.cli.argparse import FluxArgumentParser, _rfc54_option

FIELDS = {
    "version": 2,
    "usage": 2,
    "opt": 6,
    "arg": 5,
    "subcmd": 4,
    "undescribed": 2,
}
FLAGS = {"opt": ("hidden",), "arg": ("stopopts",), "subcmd": ("noopts", "hidden")}
KINDS = ("noarg", "arg", "optarg", "optnext", "other")
COUNTS = ("one", "optional", "many")

# A probe must not connect to a broker, so make any attempt fail
NO_BROKER_URI = "local:///nonexistent/optlint"


class Result:
    """Errors, warnings, and subcommands found in one description"""

    def __init__(self):
        self.errors = []
        self.warnings = []
        # Warnings for option strings like -nodes, kept apart so that
        # --allow-non-posix can let them pass --strict
        self.nonposix = []
        self.subcmds = []


def _nonposix_option(name):
    """Return True if name has one dash and several letters, like -nodes."""
    return len(name) > 2 and name[0] == "-" and name[1] != "-"


def _check_undescribed(name, seen, result):
    """Check the option string of an undescribed record."""
    if _rfc54_option(name):
        result.errors.append(
            f"option string {name} is undescribed, but can be in an option record"
        )
    elif _nonposix_option(name):
        result.nonposix.append(
            f"option string {name} has one dash and several letters:"
            " completion does not offer it"
        )
    else:
        result.warnings.append(
            f"option string {name} is undescribed: completion does not offer it"
        )
    if name in seen:
        result.errors.append(f"option string {name} appears more than once")
    seen.add(name)


def _check_option_names(names, seen, result):
    if names == ["-"]:
        result.errors.append("option record has no option strings")
        return
    for name in names:
        if name == "--_list_options":
            result.errors.append("--_list_options has an option record")
        elif not _rfc54_option(name):
            result.errors.append(f"invalid option string '{name}'")
        if name in seen:
            result.errors.append(f"option string {name} appears more than once")
        seen.add(name)


def check(text, quiet=False):
    """Check description text. Return a Result.

    If quiet is True, report errors only, and option strings that are
    not described. Use it for hidden subcommands, which shell completion
    does not offer.
    """
    result = Result()
    if not text.endswith("\n"):
        result.errors.append("the description does not end with a newline")
    records = [line.split("\t") for line in text.split("\n")[:-1]]
    if not records or records[0] != ["version", "1"]:
        result.errors.append("the first record is not 'version<TAB>1'")
        return result

    options = set()
    usage = False
    args = []
    for num, fields in enumerate(records[1:], 2):
        kind = fields[0]
        where = f"record {num} ({kind})"
        if kind not in FIELDS:
            result.warnings.append(f"{where}: unknown record kind")
            continue
        if any("\r" in field for field in fields):
            result.errors.append(f"{where}: contains a carriage return")
        if "" in fields:
            result.errors.append(f"{where}: empty field, write '-' instead")
        if len(fields) < FIELDS[kind]:
            result.errors.append(
                f"{where}: has {len(fields)} fields, expected {FIELDS[kind]}"
            )
            continue
        # A later revision of RFC 54 may add fields at the end
        if len(fields) > FIELDS[kind]:
            result.warnings.append(
                f"{where}: has {len(fields)} fields, expected {FIELDS[kind]}"
            )
            fields = fields[: FIELDS[kind]]
        flags = []
        if kind in FLAGS and fields[-2] != "-":
            flags = fields[-2].split(",")
        for flag in flags:
            if flag not in FLAGS.get(kind, ()):
                result.warnings.append(f"{where}: unknown flag '{flag}'")

        if kind == "version":
            result.errors.append(f"{where}: more than one version record")
        elif kind == "usage":
            if usage:
                result.errors.append(f"{where}: more than one usage record")
            usage = True
        elif kind == "opt":
            _, names, okind, otype, _, ohelp = fields
            _check_option_names(names.split(" "), options, result)
            if okind not in KINDS:
                result.warnings.append(f"{names}: unknown option kind '{okind}'")
            if quiet or "hidden" in flags:
                continue
            if ohelp == "-":
                result.warnings.append(f"{names}: no help text")
            if okind in ("arg", "optarg", "optnext") and otype == "-":
                result.warnings.append(
                    f"{names}: takes a value, but has no value description"
                )
        elif kind == "undescribed":
            _check_undescribed(fields[1], options, result)
        elif kind == "arg":
            if fields[2] not in COUNTS:
                result.errors.append(f"{where}: invalid count '{fields[2]}'")
            args.append(fields)
        elif kind == "subcmd":
            name = fields[1]
            if name in [sub[0] for sub in result.subcmds]:
                result.errors.append(f"subcommand {name} appears more than once")
                continue
            result.subcmds.append((name, flags))
            if not quiet and "hidden" not in flags and fields[3] == "-":
                result.warnings.append(f"subcommand {name}: no help text")

    if not quiet:
        for num, (_, atype, count, _, _) in enumerate(args, 1):
            if atype != "-":
                continue
            if not usage and count == "many":
                result.warnings.append(
                    "positional arguments are unknown, set a usage string"
                )
            else:
                result.warnings.append(
                    f"positional argument {num} has no value description"
                )
    return result


def probe(words, timeout):
    """Run 'flux WORDS --_list_options'. Return (text, error)."""
    env = dict(os.environ, FLUX_URI=NO_BROKER_URI)
    try:
        proc = subprocess.run(
            ["flux"] + words + ["--_list_options"],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            env=env,
            timeout=timeout,
        )
    except subprocess.TimeoutExpired:
        return None, f"the probe did not exit within {timeout}s"
    except OSError as exc:
        return None, f"the probe could not run flux: {exc.strerror}"
    if proc.returncode != 0:
        lines = proc.stderr.decode("utf-8", errors="replace").splitlines()
        reason = f": {lines[0]}" if lines else ""
        return None, f"the probe exited with status {proc.returncode}{reason}"
    try:
        return proc.stdout.decode("utf-8"), None
    except UnicodeDecodeError:
        return None, "the description is not valid UTF-8"


class Linter:
    def __init__(self, strict=False, timeout=10.0, allow_nonposix=False):
        self.strict = strict
        self.timeout = timeout
        self.allow_nonposix = allow_nonposix
        self.errors = 0
        self.warnings = 0
        self.nonposix = 0

    def report(self, words, level, message):
        label = "warning" if level == "nonposix" else level
        print(f"flux {' '.join(words)}: {label}: {message}")
        if level == "error":
            self.errors += 1
        elif level == "nonposix":
            self.nonposix += 1
        else:
            self.warnings += 1

    def lint(self, words, quiet=False):
        """Check 'flux WORDS' and its subcommands"""
        text, error = probe(words, self.timeout)
        if error:
            self.report(words, "error", error)
            return
        result = check(text, quiet=quiet)
        for message in result.errors:
            self.report(words, "error", message)
        for message in result.nonposix:
            self.report(words, "nonposix", message)
        for message in result.warnings:
            self.report(words, "warning", message)
        for name, flags in result.subcmds:
            if "noopts" not in flags:
                self.lint(words + [name], quiet=quiet or "hidden" in flags)

    def failed(self):
        if self.errors > 0:
            return True
        if not self.strict:
            return False
        return self.warnings > 0 or (self.nonposix > 0 and not self.allow_nonposix)


def main():
    parser = FluxArgumentParser(
        prog="flux python -m flux.cli.optlint",
        description="Check the RFC 54 descriptions of Flux commands",
    )
    parser.add_argument(
        "--strict", action="store_true", help="Fail on warnings as well as errors"
    )
    parser.add_argument(
        "--allow-non-posix",
        action="store_true",
        help="With --strict, do not fail on an option with one dash and"
        " several letters, such as -nodes",
    )
    parser.add_argument(
        "--timeout",
        type=float,
        default=10.0,
        metavar="SECONDS",
        help="Fail a probe that runs longer than SECONDS (default: 10)",
    )
    parser.add_argument(
        "commands",
        nargs="+",
        metavar="COMMAND",
        help="A command to check, such as 'jobs' or 'job list'",
    )
    args = parser.parse_args()
    linter = Linter(
        strict=args.strict,
        timeout=args.timeout,
        allow_nonposix=args.allow_non_posix,
    )
    for command in args.commands:
        linter.lint(command.split())
    sys.exit(1 if linter.failed() else 0)


if __name__ == "__main__":
    main()
