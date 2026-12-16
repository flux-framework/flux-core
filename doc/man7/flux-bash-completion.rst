=======================
flux-bash-completion(7)
=======================

DESCRIPTION
===========

flux-core installs a bash completion for :man1:`flux` and its subcommands.
Most flux-core subcommands are completed automatically: completion runs the
subcommand with the hidden option ``--_list_options``, which prints a
description of its options and arguments as specified in RFC 54, and
completes from that description. Projects that add subcommands can opt in to
automatic completion, add values for new argument types, or write their own
completion, by installing drop-in files.

AUTOMATIC COMPLETION
====================

To complete a subcommand that has no completion function of its own,
:man1:`flux` completion probes it: it runs the subcommand with
``--_list_options`` and completes its options, subcommands, option values and
positional arguments from the description, as RFC 54 describes. In addition:

- Type names in value descriptions, such as ``JOBID``, are replaced by their
  values (see `TYPES`_). File names are offered only for a file type, or for a
  positional argument with no value description of a command that has no
  subcommands.

- A value already given as a positional argument is not offered again.

- After a ``COMMAND`` argument that ends the options, the rest of the line is
  completed as a command line for that command.

Programs outside of flux-core may block or have other side effects when run
with ``--_list_options``, so by default only flux-core subcommands are probed.
Projects that add subcommands must therefore opt in to automatic completion by
declaring them in drop-in files (see `DROP-IN FILES`_).

A ``flux`` typed as a path, such as ``/opt/flux/bin/flux start``, is
completed with its own subcommands and options, not those of the ``flux``
found on ``PATH``.

Each subcommand is probed at most once per shell for a given ``flux`` and
given values of the environment variables that :man1:`flux` uses to choose
the code it runs: :envvar:`FLUX_EXEC_PATH`,
:envvar:`FLUX_EXEC_PATH_PREPEND`, :envvar:`FLUX_PYTHONPATH_PREPEND`,
:envvar:`PYTHONPATH`, :envvar:`FLUX_CLI_PLUGINPATH` and
:envvar:`FLUX_CLI_PLUGINPATH_OVERRIDE`. A subcommand or CLI plugin
should therefore describe the same options whatever the values of other
environment variables, or completion may offer the options it described
when it was first probed. After changing the options of a subcommand in
place, run ``unset _flux_spec_cache`` to probe it again.

Automatic completion requires bash 4 or later.

WRITING A SUBCOMMAND
====================

A subcommand gets automatic completion, with no shell code, if it parses its
options with ``flux.cli.argparse.FluxArgumentParser`` in Python, or with the
flux-core option parsing library ``libflux-optparse`` (``<flux/optparse.h>``)
in C. A plain ``argparse.ArgumentParser`` does not support
``--_list_options``.

A subcommand outside of flux-core must also opt in. The simplest way is an
``auto`` file, named after the project, that lists the project's subcommands
one per line. For example, a project named flux-greetings that provides
:program:`flux hello` and :program:`flux goodbye` installs this file as
``auto/flux-greetings`` in the bash completion directory (see
`INSTALLATION`_):

.. code-block:: text

  # flux-greetings subcommands that support --_list_options
  hello
  goodbye

To get the best completion:

- Give each option a one-letter short option, such as ``-n``, a long option,
  such as ``--nodes``, or both. Avoid an option with one dash and several
  letters, such as ``-nodes``: by the POSIX Utility Syntax Guidelines, an
  option name should be one character, and ``-nodes`` means
  ``-n -o -d -e -s``. RFC 54 cannot describe such an option. Python's
  ``argparse`` accepts it, but it is not described with the option: it is
  named in an ``undescribed`` record instead, so completion does not offer
  it, and ``flux.cli.optlint`` warns of it.

- Completion always offers full option names. If a parser accepts an
  abbreviated long option, such as ``--queue`` for ``--queues`` with
  ``allow_abbrev=True`` in Python, completion does not recognize it on the
  command line. With its value in the same word, as in ``--queue=x``, this
  does no harm, but with its value in the next word, as in ``--queue x``,
  later words of the line may be completed wrongly.

- Give each option value and positional argument a value description that
  says what it is, such as a type name from `TYPES`_ or a list of choices. In
  Python, this is the ``choices``, or else the ``metavar``, which defaults to
  the destination name in uppercase. The ``choices`` are used only if there
  are at least two and at most 1024, and each is a word of letters, digits,
  ``.``, ``_`` and ``-`` that starts with a letter or digit, as a user types
  it. That is the string value of a string, even of a member of an enum
  derived from ``str``, the value of a member of another enum whose
  ``type`` is the enum, and, if the argument has a ``type``, the lowercase
  ``str()`` of any other choice, such as a number. Write the choices as
  usual: ``FluxArgumentParser`` puts each word with an uppercase letter in
  double quotes, as RFC 54 requires. In C, it is the ``arginfo`` of the
  option.
  RFC 54 defines the grammar of value descriptions.

- To describe a value for completion differently than in ``--help``, for
  example ``ACTIVE_USER`` for an option that ``--help`` shows as ``USER``,
  pass ``values=`` to ``add_argument()`` of ``FluxArgumentParser`` in Python,
  or call ``optparse_set_option_values()`` in C. A value description given
  this way is used as written, so put a literal word with an uppercase
  letter in double quotes, as in ``values='"CPX"|"TPX"|"SPX"'``. Without
  the quotes, RFC 54 reads ``CPX`` as a type name. In C, this is also the
  way to list such choices, since an ``arginfo`` is shown in ``--help``.

- Use ``FILE`` or ``PATH`` for a file path. Completion offers file names for
  no other value description. In Python, an argument with type
  ``argparse.FileType`` or ``pathlib.Path`` and no ``metavar`` is described
  as ``FILE``, or as ``DIR`` or ``DIRECTORY`` if that is its destination name
  in uppercase.

- If an argument holds a command line to run, give it the value description
  ``COMMAND`` and end the options there. In Python, use
  ``nargs=argparse.REMAINDER`` or ``posix=True``. In C, the options end at the
  first positional argument by default.

- In C, set a usage string on every parser, because completion reads the
  positional arguments from it. Use ``[OPTIONS]`` if the parser takes no
  positional arguments. Register nested subcommands when the parent is
  registered, not when it runs. A subcommand registered with
  ``OPTPARSE_SUBCMD_SKIP_OPTS`` has no description.

To see the description that completion uses, run the subcommand with
``--_list_options``.

To check the descriptions of a subcommand and all of its subcommands, run::

  flux python -m flux.cli.optlint [--strict] [--allow-non-posix] CMD...

It reports an error for each part of a description that does not conform to
RFC 54, and a warning for each item that completes poorly, such as an option
value with no value description, or an option with one dash and several
letters. It exits with status 1 if there are errors, or, with ``--strict``,
warnings. With ``--allow-non-posix``, an option with one dash and several
letters does not fail ``--strict``, for a project that must keep such options.
A project can run it in its testsuite.

TYPES
=====

Completion finds the values of type name ``NAME`` with the shell function
``_flux_type_NAME``. flux-core defines these type names:

.. list-table::
  :header-rows: 1
  :widths: 40 60

  * - Type names
    - Values
  * - ``JOBID``, ``JOBIDS``
    - Active jobs of the user
  * - ``INSTANCE``
    - Active jobs of the user that are Flux instances
  * - ``QUEUE``
    - Queue names
  * - ``USER``, ``USERNAME``
    - Users that the system lists, and users with active jobs
  * - ``ACTIVE_USER``
    - Users with active jobs
  * - ``FILE``, ``FILENAME``, ``INFILE``, ``OUTFILE``, ``PATH``
    - File names
  * - ``DIR``, ``DIRECTORY``
    - Directory names
  * - ``COMMAND``
    - Command names. The words after the command are completed for that
      command. Positional arguments only.
  * - ``SIG``, ``SIGNAL``
    - Signal names
  * - ``NAMESPACE``
    - KVS namespaces
  * - ``ATTR``
    - Broker attributes
  * - ``MODULE``
    - Loaded broker modules
  * - ``SUBCOMMAND``
    - Flux command names
  * - ``CRONID``
    - :man1:`flux-cron` entry IDs
  * - ``FORMAT``
    - Named output formats. Only for the ``--format`` option of flux-core
      subcommands, because completion runs the subcommand with
      ``--format=help`` to find them.

The values that come from the Flux instance, such as job IDs and queues, come
from the instance that the subcommand will run in. If :option:`flux --parent`
or :option:`flux --root` comes before the subcommand, completion sets
:envvar:`FLUX_URI` to the URI of that instance while completion runs.

A project can add a type name ``NAME`` with a drop-in file ``types/NAME``. The
file defines ``_flux_type_NAME``, which appends the values that start with
``$_flux_cur`` to ``COMPREPLY``. Type files apply to all subcommands,
including those of flux-core, so a type name must mean the same thing
everywhere. For example, this ``types/LANG`` file completes every
``--lang=LANG`` option:

.. code-block:: bash

  _flux_type_LANG()
  {
      COMPREPLY+=( $(compgen -W "en fr" -- "$_flux_cur") )
  }

Likewise, a project that manages banks can install ``types/BANK``, so that the
``--bank=BANK`` option of :man1:`flux-submit` completes bank names.

The variables that are set for a hook (see `HOOKS`_) are also set when
``_flux_type_NAME`` is called, so the function can offer different values
depending on the subcommand in ``_flux_chain``, or on the option in
``_flux_opt``. For example, ``types/BANK`` could offer all banks to the
subcommand that manages banks, and to :man1:`flux-submit` only the banks of
the user.

DROP-IN FILES
=============

Completion searches for drop-in files in the directories in
:envvar:`FLUX_BASH_COMPLETION_PATH`, then in the flux-core bash completion
directory, and reads each file at most once per shell. There are three kinds:

``CMD``
  A file named after subcommand ``CMD``, for example ``hello`` for
  :program:`flux hello`. Completion sources the first one it finds, the first
  time it completes ``CMD``. The file may define a function ``_flux_ext_CMD``
  that replaces the completion of ``CMD``, or a hook (see `HOOKS`_). A file
  without ``_flux_ext_CMD``, even an empty one, opts ``CMD`` in to automatic
  completion.

``auto/PROJECT``
  A list of subcommands to opt in to automatic completion, one per line, so
  that a project need not install a file for each. Completion reads every
  ``auto`` file it finds, and ignores empty lines and lines that start with
  ``#``.

``types/NAME``
  The values of type name ``NAME`` (see `TYPES`_).

In ``_flux_ext_CMD``, ``CMD`` is the subcommand name with each ``-`` and ``.``
replaced by ``_``. For example, the function for :program:`flux my-cmd` is
``_flux_ext_my_cmd``. Like a function registered with :command:`complete -F`,
it is called with three arguments:

``$1``
  The :man1:`flux` subcommand name.

``$2``
  The word being completed.

``$3``
  The word before the word being completed.

The function sets ``COMPREPLY`` to the list of possible completions.  The
standard bash variables ``COMP_WORDS`` and ``COMP_CWORD`` are available
to find other words on the command line, such as sub-subcommands. Only
the function knows which of its options take a value, so it must parse
these words itself.

If the bash-completion package is installed, ``$2`` and ``$3`` are not
split on ``=``, so ``$2`` may be ``--option=value``. In contrast,
``COMP_WORDS`` is split on the characters in ``COMP_WORDBREAKS``, which
usually include ``=``. Use the bash-completion command
:command:`_get_comp_words_by_ref -n = words cword` to get words that are
split the same way as ``$2`` and ``$3``.

Drop-in files are subject to these rules:

- Completions provided by flux-core take precedence. Only ``types`` files are
  used for flux-core subcommands.

- Subcommand names must start with a letter or digit and contain only
  letters, digits, ``.``, ``_``, and ``-``. Other names are not searched.

- The file is sourced from inside a shell function, so variables created
  with :command:`declare` or :command:`local` at the top level of the file
  are local to that function. Use plain assignment for global variables.

- Other shell functions defined by the flux completion are internal and may
  change without notice, except those described in `SHELL API`_.

EXAMPLE
=======

This drop-in file completes :program:`flux hello`, which takes a
``--lang=LANG`` option followed by subcommand ``greet`` or ``wave``.
It requires the bash-completion package. If :program:`flux hello` supported
``--_list_options``, an empty drop-in file and the ``types/LANG`` file in
`TYPES`_ would be enough.

.. code-block:: bash

  _flux_ext_hello()
  {
      local cmd=$1 cur=$2 prev=$3
      local words cword i subcmd=""

      _get_comp_words_by_ref -n = words cword

      # Find the first word after the subcommand name that is not
      # an option or the value of --lang
      for ((i = 1; i < cword; i++)); do
          [[ ${words[i]} == "$cmd" ]] && break
      done
      for ((i++; i < cword; i++)); do
          case ${words[i]} in
          --lang)
              ((i++))
              ;;
          -*)
              ;;
          *)
              subcmd=${words[i]}
              break
              ;;
          esac
      done

      # Complete the value of --lang VALUE or --lang=VALUE
      if [[ $cur == --lang=* ]]; then
          prev=--lang
          cur=${cur#*=}
      fi
      if [[ $prev == --lang ]]; then
          COMPREPLY=( $(compgen -W "en fr" -- "$cur") )
          return
      fi

      case $subcmd in
      greet)
          COMPREPLY=( $(compgen -W "--name --loud" -- "$cur") )
          ;;
      wave)
          COMPREPLY=( $(compgen -W "--hand" -- "$cur") )
          ;;
      *)
          COMPREPLY=( $(compgen -W "greet wave --lang --help" -- "$cur") )
          ;;
      esac
  }

HOOKS
=====

A hook adjusts the automatic completion of a subcommand where a value
description is not enough, for example when the values of an option depend on
the sub-subcommand. The hook of subcommand ``CMD`` is a shell function
``_flux_hook_CMD``, named like ``_flux_ext_CMD``. A project defines it in the
drop-in file of the subcommand.

Completion calls the hook with no arguments before it completes the value of
an option or a positional argument, with these variables set:

``_flux_chain``
  Array of the subcommand words after ``flux``, for example
  ``(hello greet)``.

``_flux_opt``
  The option whose value is completed: its long option string if it has one,
  otherwise its short option string. Empty for a positional argument.

``_flux_argn``
  The index of the positional argument that is completed, starting at 0. Empty
  for an option value.

``_flux_cur``
  The value typed so far, after any ``=`` and, for a comma-separated list,
  after the last comma.

If the hook completes the word, it sets ``COMPREPLY`` and returns 0.
Otherwise, it returns non-zero, and completion discards anything the hook
added to ``COMPREPLY`` and continues automatically.

For example, suppose that the ``--style`` option of the :program:`flux hello`
subcommands ``greet`` and ``wave`` takes different values in each one. This
hook completes it, and leaves everything else, including options added later,
to automatic completion:

.. code-block:: bash

  _flux_hook_hello()
  {
      [[ $_flux_opt == --style ]] || return 1
      case ${_flux_chain[1]} in
      greet)
          COMPREPLY=( $(compgen -W "plain bold" -- "$_flux_cur") )
          ;;
      wave)
          COMPREPLY=( $(compgen -W "left right both" -- "$_flux_cur") )
          ;;
      *)
          return 1
          ;;
      esac
  }

SHELL API
=========

Besides hooks and ``_flux_type_NAME``, drop-in files may use these functions:

``_flux_complete_type NAME``
  Append the values of type name ``NAME`` that start with ``$_flux_cur`` to
  ``COMPREPLY``. Return non-zero if the type name is not known. A hook may
  call it to reuse a type, and add to its values.

``_flux_complete_auto``
  Complete the current word automatically, as if the subcommand had no
  ``_flux_ext_CMD`` function. Return non-zero without changing ``COMPREPLY``
  if that is not possible. A ``_flux_ext_CMD`` function may call it to handle
  some words. New drop-in files should define a hook instead.

INSTALLATION
============

Install drop-in files, including those in the ``auto`` and ``types``
subdirectories, to the flux-core bash completion directory, which can be
queried using :linux:man1:`pkg-config`:

.. code-block:: console

  $ pkg-config --variable=fluxbashcompletiondir flux-core
  /usr/share/flux/bash-completion

With this directory, the ``auto`` file in `WRITING A SUBCOMMAND`_ is installed
as ``/usr/share/flux/bash-completion/auto/flux-greetings``.

To test a drop-in file before it is installed, add its directory to
:envvar:`FLUX_BASH_COMPLETION_PATH`.

RESOURCES
=========

.. include:: common/resources.rst

FLUX RFC
========

:doc:`rfc:spec_54`

SEE ALSO
========

:man1:`flux`, :man7:`flux-environment`, :man7:`flux-tcsh-completion`
