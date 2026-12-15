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
import enum
import itertools
import pathlib
import re
import sys

from flux.util import help_formatter, visible_option_strings


def _add_with_hidden(container, *args, hidden_aliases=(), values=None, **kwargs):
    """Call container.add_argument with hidden_aliases and values support."""
    if isinstance(hidden_aliases, str):
        raise TypeError(
            "hidden_aliases must be a tuple or list, not a str. "
            "Did you mean hidden_aliases=(%r,)?" % hidden_aliases
        )
    action = container.add_argument(*args, *hidden_aliases, **kwargs)
    if hidden_aliases:
        action.hidden_option_strings = set(hidden_aliases)
    if values is not None:
        action.list_options_values = values
    return action


def _list_options_field(value):
    """Encode one field of a --_list_options record (RFC 54).

    An empty field is written as "-". Tab, carriage return and newline
    characters are each replaced by one space.
    """
    if value is None or value == "" or value is argparse.SUPPRESS:
        return "-"
    value = str(value)
    for char in "\t\r\n":
        value = value.replace(char, " ")
    return value


def _list_options_record(*fields):
    return "\t".join(_list_options_field(f) for f in fields) + "\n"


# A literal word of the RFC 54 type grammar
_LITERAL_WORD = re.compile(r"[a-z0-9][a-z0-9._-]*")

# A word that the RFC 54 type grammar can list in double quotes
_QUOTED_WORD = re.compile(r"[A-Za-z0-9][A-Za-z0-9._-]*")

# The most choices to list. A longer list, such as range(1, 65536), would
# make a description too large to complete from quickly.
_MAX_CHOICES = 1024


def _list_options_choice(choice, type_func):
    """Return choice as a user types it, as an alternative of the RFC 54
    type grammar: a literal word, or a word of another case in double
    quotes. Return None if RFC 54 cannot list it.

    A user types a string, even a member of an enum derived from str,
    as its string value, not its str(), and a member of another enum
    as its value, if type_func is the enum. Any other choice matches
    only a word that type_func converts, such as a number.
    """
    if isinstance(choice, str):
        word = str.__str__(choice)
    elif type_func is None or isinstance(choice, bool):
        return None
    elif isinstance(choice, enum.Enum) and type_func is type(choice):
        if not isinstance(choice.value, str):
            return None
        word = choice.value
    else:
        # int.__repr__, since str() of an IntEnum member is its name
        # before Python 3.11
        word = int.__repr__(choice) if isinstance(choice, int) else str(choice)
        return word if _LITERAL_WORD.fullmatch(word) else None
    if _LITERAL_WORD.fullmatch(word):
        return word
    if _QUOTED_WORD.fullmatch(word):
        return f'"{word}"'
    return None


def _list_options_choices(choices, type_func=None):
    """Return choices joined with "|", or None if a choice cannot be
    listed (see _list_options_choice) or there are too many. Return
    None also if there are fewer than two, since RFC 54 reads a lone
    lowercase word as a placeholder, not a literal.
    """
    try:
        # Take one more than the most, to see if there are too many
        choices = list(itertools.islice(choices, _MAX_CHOICES + 1))
    except TypeError:
        # A container that argparse can check, but not list
        return None
    if not 2 <= len(choices) <= _MAX_CHOICES:
        return None
    words = [_list_options_choice(c, type_func) for c in choices]
    if None in words:
        return None
    return "|".join(words)


def _is_file_type(type_func):
    """Return True if the argparse type function makes a file or path."""
    return isinstance(type_func, argparse.FileType) or (
        isinstance(type_func, type) and issubclass(type_func, pathlib.PurePath)
    )


def _list_options_type(action):
    """Return the TYPE field for an action: its values, else choices
    joined with "|" if they can be listed (see _list_options_choices),
    else the metavar (first element if a tuple), else FILE for a file
    type whose dest does not name a directory, else the uppercase dest,
    as in --help output.
    """
    values = getattr(action, "list_options_values", None)
    if values is not None:
        return values
    if action.choices:
        choices = _list_options_choices(action.choices, action.type)
        if choices is not None:
            return choices
    metavar = action.metavar
    if isinstance(metavar, tuple):
        metavar = metavar[0] if metavar else None
    if metavar is not None:
        return metavar
    dest = action.dest.upper()
    # A path named as a directory is still described as one
    if _is_file_type(action.type) and dest not in ("DIR", "DIRECTORY"):
        return "FILE"
    return dest


def _list_options_help(parser, action):
    """Return the help of an action with argparse % formatting expanded."""
    if action.help is None or action.help is argparse.SUPPRESS:
        return None
    try:
        return parser._get_formatter()._expand_help(action)
    except Exception:  # pylint: disable=broad-except
        return action.help


def _list_options_count(action):
    if action.nargs == "?":
        return "optional"
    if action.nargs in ("*", "+", argparse.REMAINDER):
        return "many"
    if isinstance(action.nargs, int) and action.nargs > 1:
        return "many"
    return "one"


def _first_line(text):
    """Return the first non-empty line of text, stripped, or None."""
    for line in (text or "").splitlines():
        if line.strip():
            return line.strip()
    return None


def _rfc54_option(name):
    """Return True if RFC 54 can describe option string name: -x or --name."""
    if len(name) == 2:
        return name[0] == "-" and name[1] != "-"
    return name.startswith("--")


def _short_first(option_strings):
    """Sort option strings so short ones (e.g. -x) come first."""
    return sorted(option_strings, key=lambda opt: len(opt) > 2)


class _ListOptionsAction(argparse.Action):
    """Hidden action that writes a description of the parser and exits.

    The description is in the format of RFC 54 and is used by shell
    tab completion.
    """

    def __init__(self, option_strings, dest, **kwargs):
        kwargs["nargs"] = 0
        kwargs["default"] = argparse.SUPPRESS
        kwargs["help"] = argparse.SUPPRESS
        super().__init__(option_strings, dest, **kwargs)

    @staticmethod
    def describe(parser):
        """Return the description of parser as a list of records."""
        out = [_list_options_record("version", "1")]
        if parser.usage:
            # Expand %(prog)s as argparse does for --help
            usage = parser.usage % dict(prog=parser.prog)
            out.append(_list_options_record("usage", usage))
        args = []
        subcmds = []
        undescribed = []
        # A posix parser stops reading options at the first positional
        # argument, and a REMAINDER argument takes all later words.
        stop = getattr(parser, "posix", False)
        for action in parser._actions:
            if isinstance(action, _ListOptionsAction):
                continue
            if isinstance(action, argparse._SubParsersAction):
                subcmds.append(action)
                continue
            helpstr = _list_options_help(parser, action)
            if not action.option_strings:
                if action.nargs == argparse.REMAINDER:
                    stop = True
                args.append(
                    _list_options_record(
                        "arg",
                        _list_options_type(action),
                        _list_options_count(action),
                        "stopopts" if stop else None,
                        helpstr,
                    )
                )
                stop = False
                continue
            if action.nargs == 0:
                kind = "noarg"
            elif action.nargs == "?":
                # argparse takes the next word as the value if it is
                # not an option
                kind = "optnext"
            elif action.nargs in (None, 1):
                kind = "arg"
            else:
                # The option takes more than one word, which no other
                # kind describes
                kind = "other"
            if kind == "noarg":
                argtype = None
            else:
                argtype = _list_options_type(action)
            hidden = action.help is argparse.SUPPRESS
            # RFC 54 describes only -x and --name option strings: leave
            # others, such as -foo, which still parse, out of the opt
            # record, and name each in an undescribed record.
            strings = [o for o in action.option_strings if _rfc54_option(o)]
            for option in action.option_strings:
                if option not in strings:
                    undescribed.append(_list_options_record("undescribed", option))
            shown = visible_option_strings(action)
            visible = [o for o in strings if o in shown]
            aliases = [o for o in strings if o not in shown]
            for names, flags in (
                (visible, "hidden" if hidden else None),
                (aliases, "hidden"),
            ):
                if names:
                    out.append(
                        _list_options_record(
                            "opt",
                            " ".join(_short_first(names)),
                            kind,
                            argtype,
                            flags,
                            helpstr,
                        )
                    )
        out.extend(undescribed)
        out.extend(args)
        for action in subcmds:
            # Subcommand help is held by "pseudo actions" keyed by name.
            # A subcommand added without help has no pseudo action.
            choices = {a.dest: a for a in action._choices_actions}
            seen = set()
            for name, subparser in action.choices.items():
                if id(subparser) in seen:
                    # An alias follows its subcommand in choices
                    out.append(_list_options_record("subcmd", name, "hidden", None))
                    continue
                seen.add(id(subparser))
                choice = choices.get(name)
                helpstr = None
                hidden = False
                if choice is not None:
                    helpstr = _list_options_help(parser, choice)
                    hidden = choice.help is argparse.SUPPRESS
                if not hidden and not helpstr:
                    helpstr = _first_line(subparser.description)
                out.append(
                    _list_options_record(
                        "subcmd", name, "hidden" if hidden else None, helpstr
                    )
                )
        return out

    def __call__(self, parser, namespace, values, option_string=None):
        data = "".join(self.describe(parser)).encode("utf-8", "replace")
        try:
            sys.stdout.flush()
            stdout = getattr(sys.stdout, "buffer", None)
            if stdout is not None:
                stdout.write(data)
                stdout.flush()
            else:
                sys.stdout.write(data.decode("utf-8"))
                sys.stdout.flush()
        except OSError:
            parser.exit(1)
        parser.exit(0)


class _FluxArgumentGroup(argparse._ArgumentGroup):
    """ArgumentGroup that supports hidden_aliases and values in add_argument()."""

    def add_argument(self, *args, hidden_aliases=(), **kwargs):
        return _add_with_hidden(super(), *args, hidden_aliases=hidden_aliases, **kwargs)

    def add_mutually_exclusive_group(self, **kwargs):
        group = _FluxMutuallyExclusiveGroup(self, **kwargs)
        self._mutually_exclusive_groups.append(group)
        return group


class _FluxSubParsersAction(argparse._SubParsersAction):
    """SubParsersAction whose subcommand parsers accept abbreviated long
    options if the parent parser does, unless add_parser() is passed
    allow_abbrev.
    """

    # Set by FluxArgumentParser.add_subparsers()
    flux_allow_abbrev = False

    def add_parser(self, name, **kwargs):
        # Pass allow_abbrev only to turn abbreviations on, so that a
        # parser_class which is not a FluxArgumentParser is not given
        # allow_abbrev=False, which on Python < 3.8 breaks short option
        # concatenation.
        if self.flux_allow_abbrev:
            kwargs.setdefault("allow_abbrev", True)
        return super().add_parser(name, **kwargs)


class _FluxMutuallyExclusiveGroup(argparse._MutuallyExclusiveGroup):
    """MutuallyExclusiveGroup that supports hidden_aliases and values
    in add_argument().
    """

    def add_argument(self, *args, hidden_aliases=(), **kwargs):
        return _add_with_hidden(super(), *args, hidden_aliases=hidden_aliases, **kwargs)


class FluxArgumentParser(argparse.ArgumentParser):
    """ArgumentParser with Flux defaults: allow_abbrev=False, FluxHelpFormatter.

    Keyword arguments with a different meaning than in argparse:
        allow_abbrev (bool): accept abbreviated long options, e.g. --queue
            for --queues (default False). Short option concatenation
            (-vvv, -n4) works either way. Unlike in argparse, parsers
            made with add_subparsers().add_parser() inherit the setting
            unless add_parser() is passed allow_abbrev itself. As in
            argparse, an abbreviation that matches several option strings
            is an error, even if they are one option and its
            hidden_aliases, e.g. --que for --queue and --queues.

    Additional keyword arguments:
        raw_description (bool): preserve whitespace in description/epilog.
            Silently ignored if formatter_class is passed explicitly.
        argwidth (int): max column for help alignment (default 40).
            Silently ignored if formatter_class is passed explicitly.
        posix (bool): stop consuming options at the first non-option argument
            (POSIX getopt behavior). Intended for submission commands where
            tokens after the job command must not be consumed as Flux options.
            posix=True requires exactly one trailing positional with
            nargs=argparse.REMAINDER and supports no other positionals.

    add_argument() accepts extra keyword arguments:
        hidden_aliases (tuple): option strings recognized by the parser but
            suppressed from --help output (e.g. singular forms of plural flags).
            Must be a tuple or list; passing a bare string raises TypeError.
        values (str): the values that the argument accepts, for
            --_list_options output (RFC 54), e.g. "up|down,...". --help
            still shows the metavar, so a long list of values need not
            appear there. The values are not checked when arguments are
            parsed.
    """

    def __init__(
        self, *args, posix=False, raw_description=False, argwidth=40, **kwargs
    ):
        kwargs.setdefault(
            "formatter_class",
            help_formatter(argwidth=argwidth, raw_description=raw_description),
        )
        # Whether the caller asked for abbreviated long options. Parsers
        # made by add_subparsers().add_parser() inherit it.
        self._flux_allow_abbrev = bool(kwargs.get("allow_abbrev", False))
        if sys.version_info >= (3, 8):
            # allow_abbrev=False is safe on 3.8+: bpo-26967 moved the gate
            # inside _get_option_tuples so short-option concatenation (-vvv,
            # -n4) still works.
            kwargs["allow_abbrev"] = self._flux_allow_abbrev
        else:
            # Pass allow_abbrev=True to argparse even if the caller passed
            # False, so _parse_optional still reaches _get_option_tuples
            # (needed for short-option concatenation on 3.6/3.7). Long-option
            # abbreviations are disabled instead by the _get_option_tuples
            # override below (bpo-26967 backport) unless the caller asked
            # for them.
            kwargs["allow_abbrev"] = True
        super().__init__(*args, **kwargs)
        self.posix = posix
        self.register("action", "parsers", _FluxSubParsersAction)
        # Hidden option for shell completion (RFC 54). A parents= parser
        # may have added it already.
        if (
            "-" in self.prefix_chars
            and "--_list_options" not in self._option_string_actions
        ):
            self.add_argument("--_list_options", action=_ListOptionsAction)

    if sys.version_info < (3, 8):

        def _get_option_tuples(self, option_string):
            # bpo-26967 backport: reject long-option prefix matching while
            # preserving short-option concatenation handling.
            # On 3.6/3.7, allow_abbrev=False would have gated the entire
            # _get_option_tuples call in _parse_optional, breaking -vvv/-n4.
            # Instead we leave allow_abbrev=True and intercept here: for long
            # options (starting with two prefix chars) return [] to suppress
            # abbreviation matching, unless the caller passed
            # allow_abbrev=True; for short options fall through to super()
            # so concatenation works normally.
            # 3.6/3.7 are frozen/EOL so this private-method override cannot
            # drift. Verified against the real CPython 3.6 argparse.py.
            chars = self.prefix_chars
            if (
                not self._flux_allow_abbrev
                and option_string[0] in chars
                and option_string[1] in chars
            ):
                return []
            return super()._get_option_tuples(option_string)

    def add_subparsers(self, **kwargs):
        action = super().add_subparsers(**kwargs)
        # Subcommand parsers inherit allow_abbrev (see _FluxSubParsersAction).
        # An action class passed with action= may not be one.
        if isinstance(action, _FluxSubParsersAction):
            action.flux_allow_abbrev = self._flux_allow_abbrev
        return action

    def add_argument(self, *args, hidden_aliases=(), **kwargs):
        return _add_with_hidden(super(), *args, hidden_aliases=hidden_aliases, **kwargs)

    def add_argument_group(self, *args, **kwargs):
        group = _FluxArgumentGroup(self, *args, **kwargs)
        self._action_groups.append(group)
        return group

    def add_mutually_exclusive_group(self, **kwargs):
        group = _FluxMutuallyExclusiveGroup(self, **kwargs)
        self._mutually_exclusive_groups.append(group)
        return group

    def _count_option_args(self, action, remaining):
        """Return number of separate value args this option will consume."""
        nargs = action.nargs
        if nargs is None:
            return 1
        if isinstance(nargs, int):
            return min(nargs, len(remaining))
        if nargs == "?":
            if remaining and self._parse_optional(remaining[0]) is None:
                return 1
            return 0
        if nargs in ("+", "*"):
            # Greedily count consecutive non-option tokens.
            # _parse_optional is portable across 3.6-3.13 when tested via
            # "is None" (all versions return None for non-options, tuple or
            # list for options).
            count = 0
            for tok in remaining:
                if self._parse_optional(tok) is None:
                    count += 1
                else:
                    break
            return count
        return 0  # store_true/false, REMAINDER: no separate value args

    def _last_bundled_action(self, arg):
        """Return the action of the last option in a short option bundle
        (e.g. -N in -vN), or None if the bundle embeds a value (e.g. -vN2).
        arg must be a short option word at least two characters long; the
        caller checks this.
        """
        for pos, char in enumerate(arg[1:], 2):
            action = self._option_string_actions.get(arg[0] + char)
            if action is None or action.nargs != 0:
                break
        return action if pos == len(arg) else None

    def _abbrev_action(self, arg):
        """Return the action of the long option that arg abbreviates, or
        None if it abbreviates none or more than one. An ambiguous
        abbreviation is reported when the options are parsed.
        """
        actions = {
            id(action): action
            for option, action in self._option_string_actions.items()
            if option.startswith(arg)
        }
        if len(actions) == 1:
            return actions.popitem()[1]
        return None

    def _split_posix(self, arg_strings):
        """Split arg_strings at the first non-option into (options, positionals).

        Uses self.prefix_chars and self._option_string_actions to classify
        tokens. For nargs='?' options, calls self._parse_optional via
        _count_option_args to check whether the next token is a value or a
        new option; that call is portable across Python 3.6-3.13 because it
        only tests the result for "is None". For nargs='+'/'*', consecutive
        non-option tokens are consumed greedily.

        Negative-number-like tokens (e.g. '-1', '-3.14') are treated as
        non-options when the parser has no negative-number optionals, matching
        standard argparse behavior.

        A user-supplied '--' is preserved as the first element of positionals
        so commands that pass it through to a subprocess (e.g. flux alloc
        passing it to flux broker) work correctly.
        """
        i = 0
        while i < len(arg_strings):
            arg = arg_strings[i]
            if arg == "--":
                return arg_strings[:i], arg_strings[i:]
            if not arg or arg[0] not in self.prefix_chars or len(arg) == 1:
                return arg_strings[:i], arg_strings[i:]
            # Treat negative-number-like tokens as non-options when there are
            # no negative-number optionals, matching stock argparse behavior.
            if (
                self._negative_number_matcher.match(arg)
                and not self._has_negative_number_optionals
            ):
                return arg_strings[:i], arg_strings[i:]
            i += 1
            is_long = arg[1] in self.prefix_chars
            if is_long and "=" in arg:
                continue  # value embedded in this token, no next arg consumed
            action = self._option_string_actions.get(arg)
            if action is None and is_long and self._flux_allow_abbrev:
                action = self._abbrev_action(arg)
            if action is None and not is_long:
                action = self._last_bundled_action(arg)
            if action is not None:
                i += self._count_option_args(action, arg_strings[i:])
        return arg_strings, []

    def parse_args(self, args=None, namespace=None):
        if self.posix:
            all_args = list(args) if args is not None else sys.argv[1:]
            options, positionals = self._split_posix(all_args)
            result = super().parse_args(options, namespace)
            # Inject positionals into the REMAINDER dest. argparse sets it to []
            # when no positionals are present; we replace that with the real value,
            # prepending any value that super().parse_args() already put there
            # (e.g. negative numbers that argparse matched as non-options).
            remainder_found = False
            for action in self._actions:
                if action.nargs == argparse.REMAINDER:
                    existing = getattr(result, action.dest, [])
                    if existing:
                        positionals = existing + positionals
                    setattr(result, action.dest, positionals)
                    remainder_found = True
                    break
            if positionals and not remainder_found:
                self.error("unrecognized arguments: %s" % " ".join(positionals))
            return result
        return super().parse_args(args, namespace)
