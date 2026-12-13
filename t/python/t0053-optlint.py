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

import contextlib
import io
import subprocess
import unittest
from unittest import mock

import subflux  # noqa: F401 - To set up PYTHONPATH
from flux.cli import optlint
from pycotap import TAPTestRunner

GOOD = (
    "version\t1\n"
    "usage\t[OPTIONS] SUBCMD\n"
    "opt\t-h --help\tnoarg\t-\t-\tDisplay this message.\n"
    "opt\t-q --queue\targ\tQUEUE,...\t-\tLimit to queues\n"
    "opt\t--test-mode\targ\t-\thidden\t-\n"
    "subcmd\tlist\t-\tList things\n"
    "subcmd\tls\thidden\t-\n"
    "subcmd\texec\tnoopts\tRun a command\n"
)


def description(*records):
    return "version\t1\n" + "".join(r + "\n" for r in records)


class TestCheck(unittest.TestCase):
    def assertClean(self, result):
        self.assertEqual(result.errors, [])
        self.assertEqual(result.warnings, [])

    def assertError(self, text, fragment):
        errors = optlint.check(text).errors
        self.assertTrue(
            any(fragment in e for e in errors), f"{fragment!r} not in {errors}"
        )

    def assertWarning(self, text, fragment, quiet=False):
        warnings = optlint.check(text, quiet=quiet).warnings
        self.assertTrue(
            any(fragment in w for w in warnings), f"{fragment!r} not in {warnings}"
        )

    def test_good(self):
        """A conforming description has no errors or warnings"""
        result = optlint.check(GOOD)
        self.assertClean(result)
        self.assertEqual(
            result.subcmds,
            [("list", []), ("ls", ["hidden"]), ("exec", ["noopts"])],
        )

    def test_version(self):
        """The first record must be version 1"""
        self.assertError("", "first record")
        self.assertError("version\t2\n", "first record")
        self.assertError("usage\tX\nversion\t1\n", "first record")
        self.assertError(description("version\t1"), "more than one version")

    def test_newline(self):
        """The description must end with a newline"""
        self.assertError("version\t1", "newline")

    def test_fields(self):
        """Each record kind has a fixed number of fields"""
        self.assertError(description("opt\t-a\tnoarg\t-\t-"), "has 5 fields")
        self.assertError(description("subcmd\tx"), "has 2 fields")

    def test_extra_fields(self):
        """Extra fields are a warning, as later revisions may add them"""
        text = description("arg\tX\tone\tnewflag\tA\tnew")
        result = optlint.check(text)
        self.assertEqual(result.errors, [])
        self.assertWarning(text, "has 6 fields, expected 5")
        self.assertWarning(text, "unknown flag 'newflag'")

    def test_field_errors(self):
        """Fields must not be empty or contain a carriage return"""
        self.assertError(description("opt\t-a\tnoarg\t\t-\tA"), "empty field")
        self.assertError(description("subcmd\tx\t-\tHelp\r"), "carriage return")

    def test_usage(self):
        """There is at most one usage record"""
        self.assertError(description("usage\tA", "usage\tB"), "more than one usage")

    def test_option_strings(self):
        """Option strings must be valid and unique"""
        self.assertError(description("opt\t-\tnoarg\t-\t-\tA"), "no option strings")
        self.assertError(description("opt\tfoo\tnoarg\t-\t-\tA"), "invalid option")
        self.assertError(description("opt\t--\tnoarg\t-\t-\tA"), "invalid option")
        self.assertError(description("opt\t-ab\tnoarg\t-\t-\tA"), "invalid option")
        self.assertError(
            description("opt\t-a --all\tnoarg\t-\t-\tA", "opt\t--all\tnoarg\t-\t-\tB"),
            "--all appears more than once",
        )
        self.assertError(
            description("opt\t--_list_options\tnoarg\t-\t-\tA"),
            "--_list_options has an option record",
        )

    def test_undescribed(self):
        """An undescribed record is a warning, of its own kind for -nodes"""
        result = optlint.check(
            description("opt\t--nodes\targ\tN\t-\tA", "undescribed\t-nodes")
        )
        self.assertEqual(result.errors, [])
        self.assertEqual(result.warnings, [])
        self.assertEqual(len(result.nonposix), 1)
        self.assertIn("-nodes", result.nonposix[0])
        # Another form of option string is an ordinary warning
        result = optlint.check(description("undescribed\t+x"))
        self.assertEqual((result.errors, result.nonposix), ([], []))
        self.assertWarning(description("undescribed\t+x"), "+x is undescribed")
        # It is reported with quiet=True also
        result = optlint.check(description("undescribed\t-ab"), quiet=True)
        self.assertEqual(len(result.nonposix), 1)
        # An option string that an opt record can hold is an error
        self.assertError(description("undescribed\t-a"), "can be in an option")
        self.assertError(description("undescribed\t--all"), "can be in an option")
        self.assertError(
            description("undescribed\t-ab", "undescribed\t-ab"),
            "-ab appears more than once",
        )
        self.assertError(description("undescribed"), "has 1 fields")

    def test_count(self):
        """An arg record must have a known count"""
        self.assertError(description("arg\tX\tsome\t-\tA"), "invalid count")

    def test_duplicate_subcommand(self):
        """A subcommand name appears at most once"""
        self.assertError(
            description("subcmd\ta\t-\tA", "subcmd\ta\t-\tA"),
            "subcommand a appears more than once",
        )

    def test_unknown_items(self):
        """Unknown kinds and flags are warnings, as later revisions may add them"""
        text = description(
            "future\tx",
            "opt\t-a\tnewkind\tX\t-\tA",
            "arg\tX\tone\tnewflag\tA",
        )
        result = optlint.check(text)
        self.assertEqual(result.errors, [])
        self.assertWarning(text, "unknown record kind")
        self.assertWarning(text, "unknown option kind 'newkind'")
        self.assertWarning(text, "unknown flag 'newflag'")

    def test_lint_warnings(self):
        """Missing help text and value descriptions are warnings"""
        self.assertWarning(description("opt\t-a\tnoarg\t-\t-\t-"), "-a: no help text")
        self.assertWarning(
            description("opt\t-a\targ\t-\t-\tA"), "takes a value, but has no value"
        )
        self.assertWarning(description("subcmd\tx\t-\t-"), "subcommand x: no help text")
        self.assertWarning(
            description("usage\tX", "arg\t-\tone\t-\t-"),
            "positional argument 1 has no value description",
        )
        self.assertWarning(description("arg\t-\tmany\t-\t-"), "set a usage string")

    def test_hidden_and_quiet(self):
        """Hidden items, and quiet checks, get no lint warnings"""
        self.assertClean(
            optlint.check(
                description("opt\t-a\targ\t-\thidden\t-", "subcmd\tx\thidden\t-")
            )
        )
        text = description("opt\t-a\targ\t-\t-\t-", "subcmd\tx\t-\t-")
        self.assertClean(optlint.check(text, quiet=True))
        self.assertError(description("usage\tA", "usage\tB"), "usage")


class TestProbe(unittest.TestCase):
    def probe(self, returncode=0, stdout=b"version\t1\n", stderr=b"", exc=None):
        """Call optlint.probe with subprocess.run mocked"""
        proc = subprocess.CompletedProcess([], returncode, stdout, stderr)
        with mock.patch.object(subprocess, "run", return_value=proc) as run:
            run.side_effect = exc
            result = optlint.probe(["demo", "sub"], 5)
        return result, run.call_args

    def test_success(self):
        """A probe runs with no broker and no input"""
        result, call = self.probe()
        self.assertEqual(result, ("version\t1\n", None))
        args, kwargs = call
        self.assertEqual(args[0], ["flux", "demo", "sub", "--_list_options"])
        self.assertEqual(kwargs["stdin"], subprocess.DEVNULL)
        self.assertEqual(kwargs["env"]["FLUX_URI"], optlint.NO_BROKER_URI)
        self.assertEqual(kwargs["timeout"], 5)

    def test_timeout(self):
        """A probe that does not exit in time is an error"""
        exc = subprocess.TimeoutExpired("flux", 5)
        result, _ = self.probe(exc=exc)
        self.assertEqual(result, (None, "the probe did not exit within 5s"))

    def test_no_flux(self):
        """A probe that cannot run flux is an error"""
        exc = FileNotFoundError(2, "No such file or directory")
        result, _ = self.probe(exc=exc)
        self.assertEqual(
            result, (None, "the probe could not run flux: No such file or directory")
        )

    def test_status(self):
        """A probe that exits nonzero is an error, with stderr's first line"""
        result, _ = self.probe(returncode=2, stderr=b"oops\nmore\n")
        self.assertEqual(result, (None, "the probe exited with status 2: oops"))
        result, _ = self.probe(returncode=1)
        self.assertEqual(result, (None, "the probe exited with status 1"))

    def test_utf8(self):
        """A description that is not UTF-8 is an error"""
        result, _ = self.probe(stdout=b"version\t1\nusage\t\xe9\n")
        self.assertEqual(result, (None, "the description is not valid UTF-8"))


class TestLinter(unittest.TestCase):
    def run_linter(self, descriptions, strict=False, **kwargs):
        """Lint 'flux demo' with probe results from descriptions"""

        def probe(words, timeout):
            return descriptions.get(" ".join(words), (None, "no such command"))

        linter = optlint.Linter(strict=strict, **kwargs)
        out = io.StringIO()
        with mock.patch.object(optlint, "probe", probe):
            with contextlib.redirect_stdout(out):
                linter.lint(["demo"])
        return linter, out.getvalue()

    def test_recursion(self):
        """Subcommands are checked, except noopts ones"""
        linter, out = self.run_linter(
            {
                "demo": (GOOD, None),
                "demo list": (description("opt\t-a\tnoarg\t-\t-\t-"), None),
                "demo ls": (description("opt\t-a\tnoarg\t-\t-\t-"), None),
            }
        )
        self.assertEqual(out, "flux demo list: warning: -a: no help text\n")
        self.assertFalse(linter.failed())
        self.assertEqual(linter.warnings, 1)

    def test_strict(self):
        """--strict fails on warnings"""
        linter, _ = self.run_linter(
            {"demo": (description("subcmd\tx\tnoopts\t-"), None)}, strict=True
        )
        self.assertTrue(linter.failed())

    def test_nonposix(self):
        """An option like -nodes fails --strict unless it is allowed"""
        descriptions = {"demo": (description("undescribed\t-nodes"), None)}
        linter, out = self.run_linter(descriptions)
        self.assertIn("flux demo: warning: option string -nodes has one dash", out)
        self.assertFalse(linter.failed())
        self.assertEqual((linter.warnings, linter.nonposix), (0, 1))
        linter, _ = self.run_linter(descriptions, strict=True)
        self.assertTrue(linter.failed())
        linter, _ = self.run_linter(descriptions, strict=True, allow_nonposix=True)
        self.assertFalse(linter.failed())
        # Other warnings still fail --strict
        descriptions = {"demo": (description("undescribed\t+x"), None)}
        linter, _ = self.run_linter(descriptions, strict=True, allow_nonposix=True)
        self.assertTrue(linter.failed())

    def test_probe_error(self):
        """A failed probe is an error"""
        linter, out = self.run_linter({"demo": (None, "the probe exited")})
        self.assertEqual(out, "flux demo: error: the probe exited\n")
        self.assertTrue(linter.failed())


if __name__ == "__main__":
    unittest.main(testRunner=TAPTestRunner())
