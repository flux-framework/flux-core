=======================
flux-tcsh-completion(7)
=======================

DESCRIPTION
===========

flux-core installs a tcsh completion for :man1:`flux` and its subcommands,
which requires tcsh 6.16 or later, and bash. On each completion, tcsh runs
the bash completion script with bash, so the same candidates are offered as
in bash, including those of drop-in files (see :man7:`flux-bash-completion`).

ENABLING COMPLETION
===================

A flux-core package may enable completion in interactive tcsh by installing
``completions/flux.csh`` from the flux-core data directory, usually
``/usr/share/flux``, in the system csh startup files. Otherwise, add this line
to ``~/.tcshrc``:

.. code-block:: console

  source /usr/share/flux/completions/flux.tcsh

By default, tcsh rings the bell on an ambiguous completion and lists the
candidates on ``^D``. With ``set autolist=ambiguous`` in ``~/.tcshrc``, Tab
lists them when it cannot complete further, much like a second Tab in bash.

LIMITATIONS
===========

- Each completion starts bash and probes the subcommand again, so it is
  slower than in bash.

- Candidates are not described, and a candidate that contains white space
  is split.

- tcsh does not complete words that start with ``~`` or ``$`` with this rule.

- The rule applies to a command named ``flux``, not to a ``flux`` typed as a
  path.

- Sourcing ``flux.tcsh`` replaces any ``complete flux`` rule.

RESOURCES
=========

.. include:: common/resources.rst

SEE ALSO
========

:man1:`flux`, :man7:`flux-bash-completion`
