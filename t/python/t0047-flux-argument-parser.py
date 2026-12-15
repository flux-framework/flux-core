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

import argparse
import contextlib
import enum
import io
import pathlib
import unittest

import subflux  # noqa: F401 - To set up PYTHONPATH
from flux.cli.argparse import FluxArgumentParser
from pycotap import TAPTestRunner


class TestFluxArgumentParser(unittest.TestCase):
    def test_allow_abbrev_false(self):
        """Abbreviated options are rejected"""
        p = FluxArgumentParser(prog="test")
        p.add_argument("--foo-bar")
        with self.assertRaises(SystemExit):
            p.parse_args(["--foo"])

    def test_exact_option_still_works(self):
        """Full option names are accepted"""
        p = FluxArgumentParser(prog="test")
        p.add_argument("--foo-bar", default="x")
        args = p.parse_args(["--foo-bar=y"])
        self.assertEqual(args.foo_bar, "y")

    def test_default_formatter_is_flux(self):
        """Default formatter produces Flux-style help (=, wide columns)"""
        p = FluxArgumentParser(prog="test")
        p.add_argument("--my-option", metavar="VAL", help="test")
        buf = io.StringIO()
        p.print_help(buf)
        self.assertIn("--my-option=VAL", buf.getvalue())

    def test_raw_description(self):
        """raw_description=True preserves whitespace in description"""
        p = FluxArgumentParser(prog="test", raw_description=True, description="a\n  b")
        buf = io.StringIO()
        p.print_help(buf)
        self.assertIn("a\n  b", buf.getvalue())

    def test_subparsers_inherit_flux_parser(self):
        """Subparsers via add_subparsers() are also FluxArgumentParser"""
        p = FluxArgumentParser(prog="test")
        subs = p.add_subparsers()
        sub = subs.add_parser("cmd")
        self.assertIsInstance(sub, FluxArgumentParser)

    def test_subparser_allow_abbrev_false(self):
        """Subparsers also reject abbreviated options"""
        p = FluxArgumentParser(prog="test")
        subs = p.add_subparsers(dest="cmd")
        sub = subs.add_parser("run")
        sub.add_argument("--foo-bar")
        with self.assertRaises(SystemExit):
            p.parse_args(["run", "--foo"])


class TestAllowAbbrev(unittest.TestCase):
    """Tests for allow_abbrev=True"""

    def _make_parser(self, **kwargs):
        p = FluxArgumentParser(prog="test", **kwargs)
        p.add_argument("-v", "--verbose", action="count", default=0)
        p.add_argument("-n", "--ntasks", type=int, default=1)
        p.add_argument("--queues")
        p.add_argument("--quiet", action="store_true")
        return p

    def _assert_rejected(self, parser, args):
        with contextlib.redirect_stderr(io.StringIO()):
            with self.assertRaises(SystemExit) as cm:
                parser.parse_args(args)
        self.assertEqual(cm.exception.code, 2)

    def test_default_rejects_abbrev(self):
        """By default an abbreviated long option is rejected"""
        self._assert_rejected(self._make_parser(), ["--queue=x"])
        self._assert_rejected(self._make_parser(), ["--queue", "x"])

    def test_false_rejects_abbrev(self):
        """allow_abbrev=False rejects an abbreviated long option"""
        p = self._make_parser(allow_abbrev=False)
        self._assert_rejected(p, ["--queue=x"])

    def test_true_accepts_abbrev(self):
        """allow_abbrev=True accepts an abbreviated long option"""
        p = self._make_parser(allow_abbrev=True)
        self.assertEqual(p.parse_args(["--queue=x"]).queues, "x")
        self.assertEqual(p.parse_args(["--queue", "x"]).queues, "x")
        self.assertEqual(p.parse_args(["--queues", "x"]).queues, "x")
        self.assertTrue(p.parse_args(["--qui"]).quiet)

    def test_ambiguous_abbrev(self):
        """An ambiguous abbreviation is an error with allow_abbrev=True"""
        p = self._make_parser(allow_abbrev=True)
        self._assert_rejected(p, ["--qu", "x"])

    def test_short_concatenation(self):
        """-vvv and -n4 work with allow_abbrev=True and without"""
        for kwargs in ({}, {"allow_abbrev": True}, {"allow_abbrev": False}):
            args = self._make_parser(**kwargs).parse_args(["-vvv", "-n4"])
            self.assertEqual(args.verbose, 3, kwargs)
            self.assertEqual(args.ntasks, 4, kwargs)

    def _add_subcommand(self, subs, name, **kwargs):
        sub = subs.add_parser(name, **kwargs)
        sub.add_argument("--queues")
        return sub

    def test_subparser_inherits_true(self):
        """A subcommand parser inherits allow_abbrev=True"""
        p = FluxArgumentParser(prog="test", allow_abbrev=True)
        subs = p.add_subparsers(dest="cmd")
        self._add_subcommand(subs, "run", aliases=["r"], help="Run")
        self.assertEqual(p.parse_args(["run", "--queue=x"]).queues, "x")
        self.assertEqual(p.parse_args(["r", "--queue", "x"]).queues, "x")

    def test_subparser_override_false(self):
        """add_parser(allow_abbrev=False) under a True parent rejects"""
        p = FluxArgumentParser(prog="test", allow_abbrev=True)
        subs = p.add_subparsers(dest="cmd")
        self._add_subcommand(subs, "run", allow_abbrev=False)
        self._assert_rejected(p, ["run", "--queue=x"])

    def test_subparser_override_true(self):
        """add_parser(allow_abbrev=True) under a default parent accepts"""
        p = FluxArgumentParser(prog="test")
        subs = p.add_subparsers(dest="cmd")
        self._add_subcommand(subs, "run", allow_abbrev=True)
        self.assertEqual(p.parse_args(["run", "--queue=x"]).queues, "x")

    def test_subparser_default_rejects(self):
        """A subcommand of a default parent rejects an abbreviation"""
        p = FluxArgumentParser(prog="test")
        subs = p.add_subparsers(dest="cmd")
        self._add_subcommand(subs, "run")
        self._assert_rejected(p, ["run", "--queue=x"])

    def test_nested_subparser_inherits(self):
        """A subcommand of a subcommand inherits allow_abbrev=True"""
        p = FluxArgumentParser(prog="test", allow_abbrev=True)
        subs = p.add_subparsers(dest="cmd")
        sub = subs.add_parser("bank")
        subsubs = sub.add_subparsers(dest="subcmd")
        self._add_subcommand(subsubs, "add")
        args = p.parse_args(["bank", "add", "--queue=x"])
        self.assertEqual(args.queues, "x")

    def test_subparser_is_subparsers_action(self):
        """add_subparsers() still returns an argparse._SubParsersAction"""
        p = FluxArgumentParser(prog="test", allow_abbrev=True)
        subs = p.add_subparsers(dest="cmd")
        self.assertIsInstance(subs, argparse._SubParsersAction)

    def test_subparser_plain_parser_class(self):
        """A plain argparse parser_class works under either setting"""
        for allow_abbrev in (False, True):
            p = FluxArgumentParser(prog="test", allow_abbrev=allow_abbrev)
            subs = p.add_subparsers(dest="cmd", parser_class=argparse.ArgumentParser)
            sub = self._add_subcommand(subs, "run")
            self.assertNotIsInstance(sub, FluxArgumentParser)
            self.assertEqual(p.parse_args(["run", "--queues=x"]).queues, "x")

    def _list_options(self, parser, args):
        out = io.TextIOWrapper(io.BytesIO(), encoding="utf-8")
        with contextlib.redirect_stdout(out):
            with self.assertRaises(SystemExit) as cm:
                parser.parse_args(args + ["--_list_options"])
        self.assertEqual(cm.exception.code, 0)
        return out.buffer.getvalue().decode("utf-8")

    def test_list_options_unchanged(self):
        """--_list_options output is the same with allow_abbrev=True"""
        for args in ([], ["run"]):
            output = []
            for kwargs in ({}, {"allow_abbrev": True}):
                p = self._make_parser(**kwargs)
                subs = p.add_subparsers(dest="cmd")
                self._add_subcommand(subs, "run", help="Run")
                output.append(self._list_options(p, args))
            self.assertEqual(output[0], output[1], args)
            self.assertIn("opt\t--queues\targ\t", output[1])

    def test_posix(self):
        """posix=True with allow_abbrev=True stops at the first positional"""
        p = self._make_parser(posix=True, allow_abbrev=True)
        p.add_argument("command", nargs=argparse.REMAINDER)
        args = p.parse_args(["--queue", "x", "--nt=2", "cmd", "--queue", "y"])
        self.assertEqual(args.queues, "x")
        self.assertEqual(args.ntasks, 2)
        self.assertEqual(args.command, ["cmd", "--queue", "y"])
        args = p.parse_args(["--nt", "2", "-vv", "cmd", "-v"])
        self.assertEqual(args.ntasks, 2)
        self.assertEqual(args.verbose, 2)
        self.assertEqual(args.command, ["cmd", "-v"])


class TestHiddenAliases(unittest.TestCase):
    def _make_parser(self):
        p = FluxArgumentParser(prog="test")
        p.add_argument(
            "--states",
            hidden_aliases=("--state",),
            metavar="STATE,...",
            help="Output resources in given states",
        )
        return p

    def test_hidden_alias_recognized(self):
        """Hidden alias is accepted by the parser"""
        args = self._make_parser().parse_args(["--state=free"])
        self.assertEqual(args.states, "free")

    def test_primary_option_still_works(self):
        """Primary option name is unaffected"""
        args = self._make_parser().parse_args(["--states=free,down"])
        self.assertEqual(args.states, "free,down")

    def test_hidden_alias_absent_from_help(self):
        """Hidden alias does not appear in --help output"""
        buf = io.StringIO()
        self._make_parser().print_help(buf)
        help_text = buf.getvalue()
        self.assertIn("--states", help_text)
        # --state must not appear as a standalone option string
        self.assertNotIn("--state,", help_text)
        self.assertNotIn("--state=", help_text)

    def test_hidden_alias_on_append_action(self):
        """hidden_aliases works with action='append'"""
        p = FluxArgumentParser(prog="test")
        p.add_argument("--plugins", hidden_aliases=("--plugin",), action="append")
        args = p.parse_args(["--plugin=foo", "--plugins=bar"])
        self.assertEqual(args.plugins, ["foo", "bar"])

    def test_hidden_alias_on_argument_group(self):
        """hidden_aliases works when add_argument called on argument group"""
        p = FluxArgumentParser(prog="test")
        grp = p.add_argument_group("Options")
        grp.add_argument(
            "--plugins",
            hidden_aliases=("--plugin",),
            action="append",
            default=[],
        )
        args = p.parse_args(["--plugin=foo"])
        self.assertEqual(args.plugins, ["foo"])

    def test_hidden_alias_group_absent_from_help(self):
        """Hidden alias added via argument group is absent from --help"""
        p = FluxArgumentParser(prog="test")
        grp = p.add_argument_group("Options")
        grp.add_argument(
            "--plugins",
            hidden_aliases=("--plugin",),
            action="append",
            default=[],
        )
        buf = io.StringIO()
        p.print_help(buf)
        help_text = buf.getvalue()
        self.assertIn("--plugins", help_text)
        self.assertNotIn("--plugin,", help_text)
        self.assertNotIn("--plugin=", help_text)

    def test_multiple_hidden_aliases(self):
        """Multiple hidden aliases can be specified"""
        p = FluxArgumentParser(prog="test")
        p.add_argument("--states", hidden_aliases=("--state", "--st"), default=None)
        self.assertEqual(p.parse_args(["--state=x"]).states, "x")
        self.assertEqual(p.parse_args(["--st=x"]).states, "x")
        self.assertEqual(p.parse_args(["--states=x"]).states, "x")

    def test_subparser_hidden_alias(self):
        """hidden_aliases work in subparsers"""
        p = FluxArgumentParser(prog="test")
        subs = p.add_subparsers(dest="cmd")
        sub = subs.add_parser("list")
        sub.add_argument("--states", hidden_aliases=("--state",), default=None)
        args = p.parse_args(["list", "--state=free"])
        self.assertEqual(args.states, "free")

    def test_hidden_alias_on_mutually_exclusive_group(self):
        """hidden_aliases works in a mutually exclusive group"""
        p = FluxArgumentParser(prog="test")
        grp = p.add_mutually_exclusive_group()
        grp.add_argument(
            "--states",
            hidden_aliases=("--state",),
            default=None,
        )
        args = p.parse_args(["--state=free"])
        self.assertEqual(args.states, "free")

    def test_hidden_alias_mutex_group_absent_from_help(self):
        """Hidden alias in mutually exclusive group is absent from --help"""
        p = FluxArgumentParser(prog="test")
        grp = p.add_mutually_exclusive_group()
        grp.add_argument(
            "--states",
            hidden_aliases=("--state",),
            default=None,
        )
        buf = io.StringIO()
        p.print_help(buf)
        help_text = buf.getvalue()
        self.assertNotIn("--state,", help_text)
        self.assertNotIn("--state=", help_text)

    def test_hidden_aliases_str_raises_type_error(self):
        """Passing a bare string as hidden_aliases raises TypeError"""
        p = FluxArgumentParser(prog="test")
        with self.assertRaises(TypeError):
            p.add_argument("--states", hidden_aliases="--state")


class TestPosixMode(unittest.TestCase):
    def _make_parser(self, **kwargs):
        p = FluxArgumentParser(prog="flux-run", posix=True, **kwargs)
        p.add_argument("-n", "--ntasks", type=int, default=1)
        p.add_argument("-t", "--time-limit", default=None)
        p.add_argument("command", nargs=argparse.REMAINDER)
        return p

    def test_option_before_command_parsed(self):
        """Flux option before command is consumed by Flux parser"""
        args = self._make_parser().parse_args(["--ntasks=4", "myjob"])
        self.assertEqual(args.ntasks, 4)
        self.assertIn("myjob", args.command)

    def test_option_after_command_not_consumed(self):
        """Option-like token after command NOT consumed by Flux parser"""
        args = self._make_parser().parse_args(["myjob", "--ntasks=8"])
        self.assertEqual(args.ntasks, 1)  # default; --ntasks=8 was not parsed
        self.assertIn("--ntasks=8", args.command)

    def test_flux_option_then_command_then_cmd_option(self):
        """Flux option + command + command option handled correctly"""
        args = self._make_parser().parse_args(["--ntasks=4", "myjob", "--ntasks=8"])
        self.assertEqual(args.ntasks, 4)
        self.assertIn("--ntasks=8", args.command)
        self.assertIn("myjob", args.command)

    def test_explicit_double_dash_preserved(self):
        """User-supplied '--' preserved in REMAINDER for downstream use"""
        args = self._make_parser().parse_args(
            ["--ntasks=4", "--", "myjob", "--ntasks=8"]
        )
        self.assertEqual(args.ntasks, 4)
        # '--' is preserved so commands that pass it to a subprocess
        # (e.g. flux alloc → flux broker) can do so; run/submit strip
        # it in init_jobspec
        self.assertIn("--", args.command)
        self.assertIn("myjob", args.command)
        self.assertIn("--ntasks=8", args.command)

    def test_posix_no_implicit_double_dash(self):
        """POSIX mode does not insert '--' into REMAINDER when none given"""
        args = self._make_parser().parse_args(["--ntasks=4", "myjob", "--ntasks=8"])
        self.assertNotIn("--", args.command)

    def test_short_option_separate_value_skipped(self):
        """Short option with separate value skipped, not positional"""
        args = self._make_parser().parse_args(["-n", "4", "myjob", "--ntasks=8"])
        self.assertEqual(args.ntasks, 4)
        # '4' was the value of -n, not positional
        self.assertNotIn("4", args.command)
        self.assertIn("myjob", args.command)

    def test_short_option_embedded_value_skipped(self):
        """Short option with embedded value (-n4) not positional"""
        args = self._make_parser().parse_args(["-n4", "myjob", "--ntasks=8"])
        self.assertEqual(args.ntasks, 4)
        self.assertNotIn("-n4", args.command)
        self.assertIn("myjob", args.command)

    def _make_bundle_parser(self):
        p = self._make_parser()
        p.add_argument("-v", "--verbose", action="count", default=0)
        p.add_argument("-x", "--exclusive", action="store_true")
        return p

    def test_bundle_last_option_separate_value(self):
        """Bundle ending in an option with a separate value (-vn 4)"""
        p = self._make_bundle_parser()
        args = p.parse_args(["-vn", "4", "myjob", "-vn", "8"])
        self.assertEqual(args.verbose, 1)
        self.assertEqual(args.ntasks, 4)
        self.assertEqual(args.command, ["myjob", "-vn", "8"])
        args = p.parse_args(["-xvn", "4", "myjob"])
        self.assertTrue(args.exclusive)
        self.assertEqual(args.verbose, 1)
        self.assertEqual(args.ntasks, 4)
        self.assertEqual(args.command, ["myjob"])

    def test_bundle_embedded_value(self):
        """Bundle with an embedded value (-vn4) consumes no next arg"""
        args = self._make_bundle_parser().parse_args(["-vn4", "myjob"])
        self.assertEqual(args.verbose, 1)
        self.assertEqual(args.ntasks, 4)
        self.assertEqual(args.command, ["myjob"])

    def test_bundle_separate_options(self):
        """Separate options (-v -n 4) are parsed as before"""
        args = self._make_bundle_parser().parse_args(["-v", "-n", "4", "myjob"])
        self.assertEqual(args.verbose, 1)
        self.assertEqual(args.ntasks, 4)
        self.assertEqual(args.command, ["myjob"])

    def test_bundle_value_option_not_last(self):
        """Value option not last in bundle takes the rest (-tv is -t v)"""
        args = self._make_bundle_parser().parse_args(["-tv", "myjob"])
        self.assertEqual(args.time_limit, "v")
        self.assertEqual(args.verbose, 0)
        self.assertEqual(args.command, ["myjob"])

    def test_bundle_flags_only(self):
        """Bundle of flags only (-vvx) consumes no next arg"""
        args = self._make_bundle_parser().parse_args(["-vvx", "myjob"])
        self.assertEqual(args.verbose, 2)
        self.assertTrue(args.exclusive)
        self.assertEqual(args.command, ["myjob"])

    def test_bundle_errors(self):
        """Unknown option in a bundle, or a missing value, is an error"""
        p = self._make_bundle_parser()
        for args in (["-vz", "myjob"], ["-vn"]):
            with self.assertRaises(SystemExit):
                p.parse_args(args)

    def test_bundle_then_long_options_and_double_dash(self):
        """Bundle mixed with long options and an explicit '--'"""
        p = self._make_bundle_parser()
        args = p.parse_args(
            ["-vn", "2", "--time-limit", "5m", "--ntasks=3", "--", "myjob", "-v"]
        )
        self.assertEqual(args.verbose, 1)
        self.assertEqual(args.ntasks, 3)
        self.assertEqual(args.time_limit, "5m")
        self.assertEqual(args.command, ["--", "myjob", "-v"])

    def test_empty_args(self):
        """Empty arg list returns empty command"""
        p = FluxArgumentParser(prog="test", posix=True)
        p.add_argument("command", nargs=argparse.REMAINDER)
        args = p.parse_args([])
        self.assertEqual(args.command, [])

    def test_posix_false_does_not_preprocess(self):
        """posix=False (default) leaves arg_strings untouched"""
        p = FluxArgumentParser(prog="test")  # posix=False by default
        p.add_argument("--ntasks", type=int, default=1)
        p.add_argument("command", nargs=argparse.REMAINDER)
        # Without posix mode, --ntasks after myjob is still consumed
        # by Flux parser (standard GNU argparse behavior with REMAINDER)
        args = p.parse_args(["myjob", "--ntasks=4"])
        # REMAINDER captures everything from first positional including
        # options
        self.assertIn("myjob", args.command)

    def test_negative_number_in_command(self):
        """Negative number in command position preserved in REMAINDER"""
        # Stock argparse treats -1 as a non-option (negative number),
        # so it lands in REMAINDER. posix mode must match that behavior.
        args = self._make_parser().parse_args(["-1", "myjob"])
        self.assertIn("-1", args.command)
        self.assertIn("myjob", args.command)

    def test_negative_number_terminates_option_processing(self):
        """Negative number terminates option processing in POSIX mode"""
        # In POSIX mode, a negative number acts as a non-option argument
        # that terminates option processing. Subsequent option-like
        # tokens should go into REMAINDER rather than being parsed.
        args = self._make_parser().parse_args(["-1", "--ntasks=8", "myjob"])
        self.assertEqual(args.ntasks, 1)  # default; not parsed
        self.assertIn("-1", args.command)
        self.assertIn("--ntasks=8", args.command)
        self.assertIn("myjob", args.command)

    def test_empty_string_terminates_option_processing(self):
        """Empty string terminates option processing in POSIX mode"""
        # In POSIX mode, an empty string acts as a non-option argument
        # that terminates option processing. Subsequent option-like
        # tokens should go into REMAINDER rather than being parsed.
        args = self._make_parser().parse_args(["", "--ntasks=8", "myjob"])
        self.assertEqual(args.ntasks, 1)  # default; not parsed
        self.assertIn("", args.command)
        self.assertIn("--ntasks=8", args.command)
        self.assertIn("myjob", args.command)

    def test_posix_no_remainder_stray_positionals_error(self):
        """posix parser with no REMAINDER errors on stray positionals"""
        p = FluxArgumentParser(prog="test", posix=True)
        p.add_argument("--foo", default=None)
        with self.assertRaises(SystemExit):
            p.parse_args(["--foo=1", "stray", "args"])

    def test_nargs_plus_posix(self):
        """nargs='+' in posix mode greedily consumes non-option tokens"""
        # With nargs='+', _count_option_args greedily consumes all
        # consecutive non-option tokens, matching stock argparse
        # behavior. Use '--' to delimit the command start explicitly.
        p = FluxArgumentParser(prog="test", posix=True)
        p.add_argument("--multi", nargs="+")
        p.add_argument("command", nargs=argparse.REMAINDER)
        args = p.parse_args(["--multi", "a", "b", "myjob"])
        self.assertEqual(args.multi, ["a", "b", "myjob"])
        self.assertEqual(args.command, [])

    def test_nargs_star_posix(self):
        """nargs='*' in posix mode greedily consumes non-option tokens"""
        p = FluxArgumentParser(prog="test", posix=True)
        p.add_argument("--multi", nargs="*")
        p.add_argument("command", nargs=argparse.REMAINDER)
        args = p.parse_args(["--multi", "a", "b", "myjob"])
        self.assertEqual(args.multi, ["a", "b", "myjob"])
        self.assertEqual(args.command, [])

    def test_nargs_question_posix(self):
        """nargs='?' in posix mode consumes next token if not option"""
        p = FluxArgumentParser(prog="test", posix=True)
        p.add_argument("--file", nargs="?", default=None)
        p.add_argument("--other", default=None)
        p.add_argument("command", nargs=argparse.REMAINDER)
        # When next token is not an option, it's consumed as the value
        args = p.parse_args(["--file", "myfile", "myjob"])
        self.assertEqual(args.file, "myfile")
        self.assertIn("myjob", args.command)
        # When next token looks like an option, it's not consumed
        args = p.parse_args(["--file", "--other=val", "myjob"])
        self.assertIsNone(args.file)
        self.assertEqual(args.other, "val")
        self.assertIn("myjob", args.command)

    def test_nargs_int_posix(self):
        """Integer nargs in posix mode consumes exact number of args"""
        p = FluxArgumentParser(prog="test", posix=True)
        p.add_argument("--coords", nargs=2)
        p.add_argument("command", nargs=argparse.REMAINDER)
        args = p.parse_args(["--coords", "1", "2", "myjob"])
        self.assertEqual(args.coords, ["1", "2"])
        self.assertIn("myjob", args.command)

    def test_long_option_with_equals_posix(self):
        """Long option with embedded = value doesn't consume next token"""
        p = FluxArgumentParser(prog="test", posix=True)
        p.add_argument("--file", default=None)
        p.add_argument("command", nargs=argparse.REMAINDER)
        args = p.parse_args(["--file=test.txt", "myjob"])
        self.assertEqual(args.file, "test.txt")
        self.assertIn("myjob", args.command)

    def test_single_dash_terminates_posix(self):
        """Single dash terminates option processing in POSIX mode"""
        p = FluxArgumentParser(prog="test", posix=True)
        p.add_argument("-n", "--ntasks", type=int, default=1)
        p.add_argument("command", nargs=argparse.REMAINDER)
        # A lone '-' is treated as a non-option argument
        args = p.parse_args(["-", "--ntasks=8", "myjob"])
        self.assertEqual(args.ntasks, 1)  # default; not parsed
        self.assertIn("-", args.command)
        self.assertIn("--ntasks=8", args.command)

    def test_argwidth_parameter(self):
        """argwidth parameter affects help formatting column width"""
        p = FluxArgumentParser(prog="test", argwidth=20)
        p.add_argument("--very-long-option-name", metavar="VALUE", help="test help")
        buf = io.StringIO()
        p.print_help(buf)
        # With narrow argwidth, help text should wrap/indent differently
        # Just verify it doesn't crash and produces output
        self.assertIn("--very-long-option-name", buf.getvalue())

    def test_explicit_formatter_class_overrides(self):
        """Explicit formatter_class overrides raw_description/argwidth"""
        # When formatter_class is explicitly passed, raw_description and
        # argwidth should be silently ignored (they're only used to
        # construct the default)
        p = FluxArgumentParser(
            prog="test",
            formatter_class=argparse.RawDescriptionHelpFormatter,
            raw_description=True,  # should be ignored
            argwidth=10,  # should be ignored
            description="test\n  description",
        )
        buf = io.StringIO()
        p.print_help(buf)
        # Should use RawDescriptionHelpFormatter, preserving whitespace
        self.assertIn("test\n  description", buf.getvalue())


class TestListOptions(unittest.TestCase):
    """Tests for the hidden --_list_options option (RFC 54)"""

    def _list_options_bytes(self, parser, args=None):
        """Run --_list_options and return the raw bytes written to stdout"""
        # Use an ASCII text wrapper to show that the output is UTF-8
        # regardless of the encoding of sys.stdout.
        out = io.TextIOWrapper(io.BytesIO(), encoding="ascii")
        with contextlib.redirect_stdout(out):
            with self.assertRaises(SystemExit) as cm:
                parser.parse_args((args or []) + ["--_list_options"])
        self.assertEqual(cm.exception.code, 0)
        return out.buffer.getvalue()

    def _list_options(self, parser, args=None):
        """Run --_list_options and return the output lines"""
        data = self._list_options_bytes(parser, args).decode("utf-8")
        self.assertTrue(data.endswith("\n"))
        return data.splitlines()

    def _records(self, parser, kind, args=None):
        lines = self._list_options(parser, args)
        return [ln for ln in lines if ln.split("\t")[0] == kind]

    def _make_parser(self):
        p = FluxArgumentParser(prog="flux-demo", usage="[OPTIONS] JOBID")
        p.add_argument("-c", "--count", type=int, metavar="N", help="count")
        p.add_argument("-f", "--filter", metavar="STATE|RESULT", default=set())
        p.add_argument("--force", action="store_true")
        p.add_argument("--requires", hidden_aliases=("--require",), metavar="CONS")
        p.add_argument("--debug", action="store_true", help=argparse.SUPPRESS)
        p.add_argument("--color", nargs="?", choices=("always", "never", "auto"))
        p.add_argument("jobids", metavar="JOBID", nargs="*")
        return p

    def test_version_first(self):
        """First record is exactly version<TAB>1"""
        lines = self._list_options(self._make_parser())
        self.assertEqual(lines[0], "version\t1")

    def test_field_counts(self):
        """Every record has the fixed number of fields and no empty field"""
        nfields = {"version": 2, "usage": 2, "opt": 6, "arg": 5, "subcmd": 4}
        p = self._make_parser()
        subs = p.add_subparsers()
        subs.add_parser("list", help="List things")
        for line in self._list_options(p):
            fields = line.split("\t")
            self.assertEqual(len(fields), nfields[fields[0]], line)
            self.assertNotIn("", fields, line)

    def test_option_with_arg_and_type(self):
        """Option that takes a value is arg, with its metavar and help"""
        lines = self._list_options(self._make_parser())
        self.assertIn("opt\t-c --count\targ\tN\t-\tcount", lines)

    def test_noarg_actions(self):
        """store_true, store_const and count options are noarg"""
        p = FluxArgumentParser(prog="test", add_help=False)
        p.add_argument("--yes", action="store_true")
        p.add_argument("--const", action="store_const", const=1)
        p.add_argument("-v", "--verbose", action="count")
        lines = self._list_options(p)
        self.assertIn("opt\t--yes\tnoarg\t-\t-\t-", lines)
        self.assertIn("opt\t--const\tnoarg\t-\t-\t-", lines)
        self.assertIn("opt\t-v --verbose\tnoarg\t-\t-\t-", lines)

    def test_optional_arg_kind(self):
        """nargs='?' option is optnext, choices are joined with |"""
        lines = self._list_options(self._make_parser())
        self.assertIn("opt\t--color\toptnext\talways|never|auto\t-\t-", lines)

    def test_multiword_option_kind(self):
        """An option that takes more than one word has kind other"""
        p = FluxArgumentParser(prog="test", add_help=False)
        p.add_argument("--one", nargs=1, metavar="A")
        p.add_argument("--two", nargs=2, metavar="A")
        p.add_argument("--some", nargs="*", metavar="A")
        p.add_argument("--more", nargs="+", metavar="A")
        lines = self._list_options(p)
        self.assertIn("opt\t--one\targ\tA\t-\t-", lines)
        self.assertIn("opt\t--two\tother\tA\t-\t-", lines)
        self.assertIn("opt\t--some\tother\tA\t-\t-", lines)
        self.assertIn("opt\t--more\tother\tA\t-\t-", lines)

    def test_metavar_passed_through(self):
        """Metavar is passed through unmodified"""
        lines = self._list_options(self._make_parser())
        self.assertIn("opt\t-f --filter\targ\tSTATE|RESULT\t-\t-", lines)

    def test_choices_win_over_metavar(self):
        """When both choices and metavar are set, choices are used"""
        p = FluxArgumentParser(prog="test")
        p.add_argument("--mode", choices=["a", "b"], metavar="MODE")
        p.add_argument("mode2", choices=["x", "y"], metavar="MODE2")
        lines = self._list_options(p)
        self.assertIn("opt\t--mode\targ\ta|b\t-\t-", lines)
        self.assertIn("arg\tx|y\tone\t-\t-", lines)

    def test_choices_not_literal_words(self):
        """Choices that are not words, and choices that a user cannot
        type as their str() or value, are not listed"""

        class Color(enum.Enum):
            RED = "red"
            BLUE = "blue"

        class Level(enum.Enum):
            LOW = 1
            HIGH = 2

        class Size(enum.IntEnum):
            SMALL = 1
            LARGE = 2

        p = FluxArgumentParser(prog="test")
        p.add_argument("--sep", choices=["a b", "c|d", "a\n"], metavar="SEP")
        p.add_argument("--quote", choices=["A", '"B"'], metavar="Q")
        p.add_argument("--color", choices=list(Color))
        p.add_argument("--level", type=Level, choices=list(Level))
        p.add_argument("--size", type=Size, choices=list(Size))
        p.add_argument("--num", type=int, choices=range(1, 4))
        p.add_argument("--count", choices=[1, 2])
        lines = self._list_options(p)
        self.assertIn("opt\t--sep\targ\tSEP\t-\t-", lines)
        self.assertIn("opt\t--quote\targ\tQ\t-\t-", lines)
        self.assertIn("opt\t--color\targ\tCOLOR\t-\t-", lines)
        self.assertIn("opt\t--level\targ\tLEVEL\t-\t-", lines)
        self.assertIn("opt\t--size\targ\tSIZE\t-\t-", lines)
        self.assertIn("opt\t--num\targ\t1|2|3\t-\t-", lines)
        self.assertIn("opt\t--count\targ\tCOUNT\t-\t-", lines)

    def test_choices_quoted(self):
        """String choices of another case are listed in double quotes,
        and lowercase ones without"""
        p = FluxArgumentParser(prog="test")
        p.add_argument("--level", choices=["DEBUG", "INFO"])
        p.add_argument("--mode", choices=["Fast", "slow", "x_Y.1-z"])
        p.add_argument("part", choices=["CPX", "TPX", "SPX"])
        lines = self._list_options(p)
        self.assertIn('opt\t--level\targ\t"DEBUG"|"INFO"\t-\t-', lines)
        self.assertIn('opt\t--mode\targ\t"Fast"|slow|"x_Y.1-z"\t-\t-', lines)
        self.assertIn('arg\t"CPX"|"TPX"|"SPX"\tone\t-\t-', lines)

    def test_choices_enums(self):
        """Members of an enum are listed as what a user types for them,
        and argparse accepts each listed word"""

        class Part(str, enum.Enum):
            CPX = "CPX"
            TPX = "TPX"

        class Speed(str, enum.Enum):
            FAST = "fast"
            SLOW = "slow"

        class Color(enum.Enum):
            RED = "red"
            BLUE = "Blue"

        class Size(enum.IntEnum):
            # str() of a member is its name, as before Python 3.11
            __str__ = enum.Enum.__str__
            SMALL = 1
            LARGE = 2

        cases = [
            (Part, None, '"CPX"|"TPX"'),
            (Part, Part, '"CPX"|"TPX"'),
            (Speed, None, "fast|slow"),
            (Color, Color, 'red|"Blue"'),
            (Size, int, "1|2"),
        ]
        # enum.StrEnum is new in Python 3.11
        if hasattr(enum, "StrEnum"):
            Mode = enum.StrEnum("Mode", {"CPX": "CPX", "TPX": "TPX"})  # novermin
            cases.append((Mode, None, '"CPX"|"TPX"'))
        for cls, type_func, expected in cases:
            with self.subTest(cls=cls.__name__, type=type_func):
                p = FluxArgumentParser(prog="test")
                p.add_argument("--x", type=type_func, choices=list(cls))
                lines = self._list_options(p)
                self.assertIn(f"opt\t--x\targ\t{expected}\t-\t-", lines)
                for word, member in zip(expected.split("|"), cls):
                    args = p.parse_args(["--x", word.strip('"')])
                    self.assertEqual(args.x, member)

    def test_choices_fewer_than_two(self):
        """Fewer than two choices are not listed, since RFC 54 reads a
        lone lowercase word as a placeholder
        """
        p = FluxArgumentParser(prog="test")
        p.add_argument("--mode", choices=["fast"], metavar="MODE")
        p.add_argument("--speed", choices=["fast"])
        p.add_argument("--none", choices=[])
        p.add_argument("--two", choices=["fast", "slow"])
        p.add_argument("kind", choices=["one"])
        lines = self._list_options(p)
        self.assertIn("opt\t--mode\targ\tMODE\t-\t-", lines)
        self.assertIn("opt\t--speed\targ\tSPEED\t-\t-", lines)
        self.assertIn("opt\t--none\targ\tNONE\t-\t-", lines)
        self.assertIn("opt\t--two\targ\tfast|slow\t-\t-", lines)
        self.assertIn("arg\tKIND\tone\t-\t-", lines)

    def test_choices_too_many_or_unlisted(self):
        """Too many choices, or choices that cannot be listed, are not"""

        class Even:
            def __contains__(self, value):
                return value % 2 == 0

        p = FluxArgumentParser(prog="test")
        p.add_argument("--even", type=int, choices=Even(), metavar="N")
        p.add_argument("--small", type=int, choices=range(1024))
        p.add_argument("--over", type=int, choices=range(1025), metavar="N")
        p.add_argument("--huge", type=int, choices=range(10**20), metavar="N")
        lines = self._list_options(p)
        self.assertIn("opt\t--even\targ\tN\t-\t-", lines)
        small = "|".join(str(i) for i in range(1024))
        self.assertIn("opt\t--small\targ\t" + small + "\t-\t-", lines)
        self.assertIn("opt\t--over\targ\tN\t-\t-", lines)
        self.assertIn("opt\t--huge\targ\tN\t-\t-", lines)

    def test_file_type(self):
        """A file or path type without a metavar is FILE"""
        p = FluxArgumentParser(prog="test")
        p.add_argument("--out", type=argparse.FileType("w"))
        p.add_argument("--conf", type=pathlib.Path)
        p.add_argument("--log", type=pathlib.Path, metavar="LOGFILE")
        p.add_argument("--dir", type=pathlib.Path)
        p.add_argument("--one", type=pathlib.Path, choices=[pathlib.Path("a")])
        p.add_argument("script", type=pathlib.PurePosixPath)
        lines = self._list_options(p)
        self.assertIn("opt\t--out\targ\tFILE\t-\t-", lines)
        self.assertIn("opt\t--conf\targ\tFILE\t-\t-", lines)
        self.assertIn("opt\t--log\targ\tLOGFILE\t-\t-", lines)
        self.assertIn("opt\t--dir\targ\tDIR\t-\t-", lines)
        # A single choice is not listed, so the type decides
        self.assertIn("opt\t--one\targ\tFILE\t-\t-", lines)
        self.assertIn("arg\tFILE\tone\t-\t-", lines)

    def test_values_set_type(self):
        """values sets TYPE, and --help still shows the metavar"""
        p = FluxArgumentParser(prog="test")
        p.add_argument("--state", metavar="STATE,...", values="up|down,...")
        p.add_argument("--mode", choices=["a", "b"], values="a|b|c")
        p.add_argument("source", metavar="SOURCE", values="local|JOBID")
        group = p.add_argument_group("group")
        group.add_argument("--grouped", metavar="G", values="x|y")
        mutex = p.add_mutually_exclusive_group()
        mutex.add_argument("--either", metavar="E", values="PATH")
        mutex = group.add_mutually_exclusive_group()
        mutex.add_argument("--nested", metavar="N", values="DIR")
        lines = self._list_options(p)
        self.assertIn("opt\t--state\targ\tup|down,...\t-\t-", lines)
        self.assertIn("opt\t--mode\targ\ta|b|c\t-\t-", lines)
        self.assertIn("arg\tlocal|JOBID\tone\t-\t-", lines)
        self.assertIn("opt\t--grouped\targ\tx|y\t-\t-", lines)
        self.assertIn("opt\t--either\targ\tPATH\t-\t-", lines)
        self.assertIn("opt\t--nested\targ\tDIR\t-\t-", lines)
        buf = io.StringIO()
        p.print_help(buf)
        self.assertIn("--state=STATE,...", buf.getvalue())
        self.assertNotIn("up|down", buf.getvalue())

    def test_type_fallbacks(self):
        """Without metavar or choices, TYPE is DEST, as in --help output"""
        p = FluxArgumentParser(prog="test")
        p.add_argument("--foo")
        p.add_argument("-o", "--out-file", nargs="?")
        p.add_argument("bar_baz")
        p.add_argument("pair", nargs=2, metavar=("A", "B"))
        lines = self._list_options(p)
        self.assertIn("opt\t--foo\targ\tFOO\t-\t-", lines)
        self.assertIn("opt\t-o --out-file\toptnext\tOUT_FILE\t-\t-", lines)
        self.assertIn("arg\tBAR_BAZ\tone\t-\t-", lines)
        self.assertIn("arg\tA\tmany\t-\t-", lines)
        p = FluxArgumentParser(prog="test")
        p.add_argument("--foo")
        buf = io.StringIO()
        p.print_help(buf)
        self.assertIn("--foo=FOO", buf.getvalue())

    def test_noarg_type_is_empty(self):
        """TYPE of an option that takes no value is always -"""
        p = FluxArgumentParser(prog="test", add_help=False)
        p.add_argument("-v", "--verbose", action="count")
        p.add_argument("--mode", action="store_const", const="x", metavar="M")
        lines = self._list_options(p)
        self.assertEqual(
            lines[1:],
            ["opt\t-v --verbose\tnoarg\t-\t-\t-", "opt\t--mode\tnoarg\t-\t-\t-"],
        )

    def test_help_expanded(self):
        """argparse % formatting in help is expanded"""
        p = FluxArgumentParser(prog="test")
        p.add_argument("--n", default=4, help="Use N (default %(default)s)")
        p.add_argument("--pct", help="100% bogus")
        lines = self._list_options(p)
        self.assertIn("opt\t--n\targ\tN\t-\tUse N (default 4)", lines)
        self.assertIn("opt\t--pct\targ\tPCT\t-\t100% bogus", lines)

    def test_field_encoding(self):
        """Tab, CR and newline in a field become a space, empty is -"""
        p = FluxArgumentParser(prog="test", usage="a\tb\nc")
        p.add_argument("--x", metavar="", help="one\ttwo\r\nthree")
        lines = self._list_options(p)
        self.assertIn("usage\ta b c", lines)
        self.assertIn("opt\t--x\targ\t-\t-\tone two  three", lines)

    def test_utf8_output(self):
        """Output is UTF-8 even when stdout encoding is ASCII"""
        p = FluxArgumentParser(prog="test", add_help=False)
        p.add_argument("--café", action="store_true", help="✓ ok")
        data = self._list_options_bytes(p)
        self.assertEqual(data, "version\t1\nopt\t--café\tnoarg\t-\t-\t✓ ok\n".encode())

    def test_short_options_first(self):
        """Short option strings are written before long ones"""
        p = FluxArgumentParser(prog="test")
        p.add_argument("--all", "-a", action="store_true")
        lines = self._list_options(p)
        self.assertIn("opt\t-a --all\tnoarg\t-\t-\t-", lines)

    def test_suppressed_option_hidden(self):
        """Option with suppressed help is written with the hidden flag"""
        lines = self._list_options(self._make_parser())
        self.assertIn("opt\t--debug\tnoarg\t-\thidden\t-", lines)

    def test_hidden_alias(self):
        """Hidden alias is written in a separate record with hidden flag"""
        lines = self._list_options(self._make_parser())
        self.assertIn("opt\t--requires\targ\tCONS\t-\t-", lines)
        self.assertIn("opt\t--require\targ\tCONS\thidden\t-", lines)

    def test_non_rfc54_option_strings_omitted(self):
        """Option strings other than -x and --name are not written"""
        p = FluxArgumentParser(prog="flux-demo")
        p.add_argument("-msn", "--max-nodes", type=int, metavar="N")
        p.add_argument("-xyz", type=int, metavar="N")
        p.add_argument(
            "--cores", hidden_aliases=("-mc",), type=int, metavar="N", help="cores"
        )
        lines = self._records(p, "opt")
        self.assertIn("opt\t--max-nodes\targ\tN\t-\t-", lines)
        self.assertIn("opt\t--cores\targ\tN\t-\tcores", lines)
        self.assertFalse(any("-msn" in ln or "-xyz" in ln for ln in lines))
        self.assertFalse(any("-mc" in ln for ln in lines))
        # The omitted option strings still parse
        args = p.parse_args(["-msn", "2", "-xyz=3", "-mc", "4"])
        self.assertEqual((args.max_nodes, args.xyz, args.cores), (2, 3, 4))

    def test_non_rfc54_option_strings_undescribed(self):
        """Option strings that are not written have undescribed records"""
        p = FluxArgumentParser(prog="flux-demo")
        p.add_argument("-msn", "--max-nodes", type=int, metavar="N")
        p.add_argument("-xyz", type=int, metavar="N")
        p.add_argument("--cores", hidden_aliases=("-mc",), type=int)
        self.assertEqual(
            self._records(p, "undescribed"),
            ["undescribed\t-msn", "undescribed\t-xyz", "undescribed\t-mc"],
        )
        self.assertEqual(self._records(self._make_parser(), "undescribed"), [])

    def test_list_options_itself_omitted(self):
        """--_list_options is not written"""
        lines = self._list_options(self._make_parser())
        self.assertFalse(any("_list_options" in line for line in lines))

    def test_list_options_absent_from_help(self):
        """--_list_options does not appear in --help output"""
        buf = io.StringIO()
        self._make_parser().print_help(buf)
        self.assertNotIn("_list_options", buf.getvalue())
        buf = io.StringIO()
        self._make_parser().print_usage(buf)
        self.assertNotIn("_list_options", buf.getvalue())

    def test_positional_count(self):
        """nargs of a positional maps to COUNT"""
        p = FluxArgumentParser(prog="test")
        p.add_argument("one")
        p.add_argument("opt", nargs="?")
        p.add_argument("star", nargs="*")
        p.add_argument("plus", nargs="+")
        p.add_argument("two", nargs=2)
        p.add_argument("single", nargs=1)
        p.add_argument("rest", nargs=argparse.REMAINDER, help="the rest")
        self.assertEqual(
            self._records(p, "arg"),
            [
                "arg\tONE\tone\t-\t-",
                "arg\tOPT\toptional\t-\t-",
                "arg\tSTAR\tmany\t-\t-",
                "arg\tPLUS\tmany\t-\t-",
                "arg\tTWO\tmany\t-\t-",
                "arg\tSINGLE\tone\t-\t-",
                "arg\tREST\tmany\tstopopts\tthe rest",
            ],
        )

    def test_usage_record(self):
        """usage is written only when parser.usage is set"""
        lines = self._list_options(self._make_parser())
        self.assertEqual(lines[1], "usage\t[OPTIONS] JOBID")
        p = FluxArgumentParser(prog="test")
        self.assertEqual(self._records(p, "usage"), [])

    def test_usage_record_prog(self):
        """%(prog)s in usage is expanded, also in a subcommand"""
        p = FluxArgumentParser(prog="flux-demo", usage="%(prog)s [OPTIONS]")
        self.assertEqual(self._records(p, "usage"), ["usage\tflux-demo [OPTIONS]"])
        subs = p.add_subparsers()
        sub = subs.add_parser("list", usage="%(prog)s [JOBID...]")
        self.assertEqual(
            self._records(sub, "usage"), ["usage\t%s [JOBID...]" % sub.prog]
        )

    def test_subcommands(self):
        """Subcommands are listed, aliases as hidden, with no arg record"""
        p = FluxArgumentParser(prog="flux-demo")
        subs = p.add_subparsers(dest="cmd", metavar="COMMAND")
        subs.add_parser("list", aliases=("ls",), help="List %(prog)s things")
        subs.add_parser("status")
        subs.add_parser("selftest", help=argparse.SUPPRESS)
        lines = self._list_options(p)
        self.assertEqual(
            [ln for ln in lines if ln.startswith("subcmd\t")],
            [
                "subcmd\tlist\t-\tList flux-demo things",
                "subcmd\tls\thidden\t-",
                "subcmd\tstatus\t-\t-",
                "subcmd\tselftest\thidden\t-",
            ],
        )
        self.assertEqual([ln for ln in lines if ln.startswith("arg\t")], [])

    def test_subcommand_description_fallback(self):
        """Subcommand without help uses the first line of its description"""
        p = FluxArgumentParser(prog="flux-demo")
        subs = p.add_subparsers(dest="cmd")
        subs.add_parser("a", description="\n  First line.  \nSecond line.\n")
        subs.add_parser("b", help="Help wins", description="Description")
        subs.add_parser("c", help=None, description="Desc of c")
        subs.add_parser("d")
        subs.add_parser("e", description="   \n")
        subs.add_parser("f", help=argparse.SUPPRESS, description="Secret")
        self.assertEqual(
            self._records(p, "subcmd"),
            [
                "subcmd\ta\t-\tFirst line.",
                "subcmd\tb\t-\tHelp wins",
                "subcmd\tc\t-\tDesc of c",
                "subcmd\td\t-\t-",
                "subcmd\te\t-\t-",
                "subcmd\tf\thidden\t-",
            ],
        )

    def test_subparser_describes_itself(self):
        """CMD SUB --_list_options describes SUB"""
        p = FluxArgumentParser(prog="flux-demo")
        p.add_argument("--top", action="store_true")
        subs = p.add_subparsers(dest="cmd")
        sub = subs.add_parser("list")
        sub.add_argument("-a", "--all", action="store_true")
        lines = self._list_options(p, args=["list"])
        self.assertIn("opt\t-a --all\tnoarg\t-\t-\t-", lines)
        self.assertFalse(any("--top" in line for line in lines))
        lines = self._list_options(p, args=["--top", "list"])
        self.assertIn("opt\t-a --all\tnoarg\t-\t-\t-", lines)

    def test_fires_before_required_checks(self):
        """Output is written even if required arguments are missing"""
        p = FluxArgumentParser(prog="flux-demo")
        p.add_argument("--req", required=True)
        subs = p.add_subparsers(dest="cmd")
        subs.required = True
        sub = subs.add_parser("list")
        sub.add_argument("jobid")
        self.assertEqual(self._list_options(p)[0], "version\t1")
        self.assertEqual(self._list_options(p, args=["list"])[0], "version\t1")

    def test_stopopts(self):
        """The first positional of a posix parser and REMAINDER stop options"""
        p = FluxArgumentParser(prog="test", posix=True)
        p.add_argument("command", nargs=argparse.REMAINDER, metavar="COMMAND")
        self.assertEqual(self._records(p, "arg"), ["arg\tCOMMAND\tmany\tstopopts\t-"])
        p = FluxArgumentParser(prog="test")
        p.add_argument("key", metavar="KEY")
        p.add_argument("cmd", nargs=argparse.REMAINDER, metavar="COMMAND")
        self.assertEqual(
            self._records(p, "arg"),
            ["arg\tKEY\tone\t-\t-", "arg\tCOMMAND\tmany\tstopopts\t-"],
        )
        p = FluxArgumentParser(prog="test")
        p.add_argument("src", metavar="SRC")
        p.add_argument("dst", metavar="DST")
        self.assertEqual(
            self._records(p, "arg"),
            ["arg\tSRC\tone\t-\t-", "arg\tDST\tone\t-\t-"],
        )

    def test_posix_mode(self):
        """A posix=True parser writes its description"""
        p = FluxArgumentParser(prog="flux-run", posix=True)
        p.add_argument("-n", "--ntasks", type=int, metavar="N")
        p.add_argument("command", nargs=argparse.REMAINDER, metavar="COMMAND")
        lines = self._list_options(p, args=["-n4"])
        self.assertIn("opt\t-n --ntasks\targ\tN\t-\t-", lines)
        self.assertIn("arg\tCOMMAND\tmany\tstopopts\t-", lines)

    def test_posix_mode_after_command(self):
        """In posix mode, --_list_options after the command is an argument"""
        p = FluxArgumentParser(prog="flux-run", posix=True)
        p.add_argument("command", nargs=argparse.REMAINDER)
        args = p.parse_args(["hostname", "--_list_options"])
        self.assertEqual(args.command, ["hostname", "--_list_options"])

    def test_parents(self):
        """A FluxArgumentParser can be used in parents="""
        common = FluxArgumentParser(add_help=False)
        common.add_argument("--common", action="store_true")
        p = FluxArgumentParser(prog="test", parents=[common])
        p.add_argument("--own", action="store_true")
        lines = self._list_options(p)
        self.assertIn("opt\t--common\tnoarg\t-\t-\t-", lines)
        self.assertIn("opt\t--own\tnoarg\t-\t-\t-", lines)
        self.assertFalse(any("_list_options" in line for line in lines))
        # parents= also works with subparsers
        p = FluxArgumentParser(prog="test")
        subs = p.add_subparsers()
        subs.add_parser("sub", parents=[common])
        lines = self._list_options(p, args=["sub"])
        self.assertIn("opt\t--common\tnoarg\t-\t-\t-", lines)

    def _make_rfc_parser(self):
        """Build the imaginary "flux demo" command of RFC 54"""
        p = FluxArgumentParser(
            prog="flux-demo", usage="[OPTIONS] SUBCMD", add_help=False
        )
        p.add_argument("-h", "--help", action="help", help="Display this message.")
        p.add_argument("-q", "--queue", metavar="QUEUE,...", help="Limit to queues")
        p.add_argument(
            "--color",
            nargs="?",
            choices=("always", "never", "auto"),
            hidden_aliases=("--colour",),
            help="Colorize output",
        )
        p.add_argument("--test-mode", metavar="N", help=argparse.SUPPRESS)
        subs = p.add_subparsers(dest="cmd")
        sub = subs.add_parser(
            "list",
            aliases=["ls"],
            usage="[OPTIONS] [JOBID...]",
            help="List things",
            add_help=False,
        )
        sub.add_argument("-h", "--help", action="help", help="Display this message.")
        sub.add_argument("-a", "--all", action="store_true", help="List all")
        sub.add_argument("jobid", metavar="JOBID", nargs="*")
        subs.add_parser("exec", help="Run a command")
        subs.add_parser("selftest", help=argparse.SUPPRESS)
        return p

    # The RFC 54 examples come from liboptparse. Expected differences:
    # "exec" has no noopts flag, --color and its alias are optnext and
    # the alias keeps its help text, and JOBID has no stopopts flag.

    def test_rfc_example_demo(self):
        """RFC 54 example: flux demo"""
        rfc = (
            "version\t1\n"
            "usage\t[OPTIONS] SUBCMD\n"
            "opt\t-h --help\tnoarg\t-\t-\tDisplay this message.\n"
            "opt\t-q --queue\targ\tQUEUE,...\t-\tLimit to queues\n"
            "opt\t--color\toptarg\talways|never|auto\t-\tColorize output\n"
            "opt\t--colour\toptarg\talways|never|auto\thidden\t-\n"
            "opt\t--test-mode\targ\tN\thidden\t-\n"
            "subcmd\tlist\t-\tList things\n"
            "subcmd\tls\thidden\t-\n"
            "subcmd\texec\tnoopts\tRun a command\n"
            "subcmd\tselftest\thidden\t-\n"
        )
        expected = (
            rfc.replace("subcmd\texec\tnoopts\t", "subcmd\texec\t-\t")
            .replace("\toptarg\t", "\toptnext\t")
            .replace("\thidden\t-\n", "\thidden\tColorize output\n", 1)
        )
        data = self._list_options_bytes(self._make_rfc_parser())
        self.assertEqual(data, expected.encode("utf-8"))

    def test_rfc_example_demo_list(self):
        """RFC 54 example: flux demo list"""
        rfc = (
            "version\t1\n"
            "usage\t[OPTIONS] [JOBID...]\n"
            "opt\t-h --help\tnoarg\t-\t-\tDisplay this message.\n"
            "opt\t-a --all\tnoarg\t-\t-\tList all\n"
            "arg\tJOBID\tmany\tstopopts\t-\n"
        )
        expected = rfc.replace("\tstopopts\t", "\t-\t")
        data = self._list_options_bytes(self._make_rfc_parser(), args=["list"])
        self.assertEqual(data, expected.encode("utf-8"))


if __name__ == "__main__":
    unittest.main(testRunner=TAPTestRunner())
