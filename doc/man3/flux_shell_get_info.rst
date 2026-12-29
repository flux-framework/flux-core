======================
flux_shell_get_info(3)
======================

.. default-domain:: c

SYNOPSIS
========

.. code-block:: c

   #include <flux/shell.h>
   #include <errno.h>

   int flux_shell_get_info (flux_shell_t *shell,
                            char **json_str);

   int flux_shell_info_unpack (flux_shell_t *shell,
                               const char *fmt,
                               ...);

   int flux_shell_get_rank_info (flux_shell_t *shell,
                                 int shell_rank,
                                 char **json_str);

   int flux_shell_rank_info_unpack (flux_shell_t *shell,
                                    int shell_rank,
                                    const char *fmt,
                                    ...);

Link with :command:`-lflux-core`.

DESCRIPTION
===========

:func:`flux_shell_get_info` returns shell information as a json string
with the following layout:

::

   "jobid":I,
   "instance_owner":i,
   "rank":i,
   "size":i,
   "ntasks":i,
   "service":s,
   "options": { "verbose":b, "standalone":b },
   "constrained_resources":b,
   "jobspec":o,
   "R":o

where :var:`constrained_resources` indicates that the job's access to
resources has been constrained to its allocation, as configured by
``exec.sdexec-constrain-resources`` in :man5:`flux-config-exec`. The value
is always present.

Resource ids in :var:`R` and in the rank info object are not affected by
this setting: they are always the ids assigned by the enclosing instance.
When resources are constrained, however, tools and libraries that enumerate
devices see only the subset available to the job and index them from zero,
so those ids are not valid indices within the library. A plugin that
translates resource ids from :var:`R` into identifiers for use outside
Flux must account for this. For example, the builtin ``gpu-affinity``
plugin sets its GPU visibility variable to the position of each allocated
GPU within the rank's allocation rather than to its id from :var:`R`.

:func:`flux_shell_get_rank_info` returns shell rank information as a json
string with the following layout:

::

   "id":i,
   "name":s,
   "broker_rank":i,
   "ntasks":i,
   "taskids":s,
   "resources": { "ncores":i, "cores":s, ... },
   "slots": [ { "label":s, "count":i, "ntasks":i, "taskids":s,
                "cores":s, "gpus":s } ]

where :var:`id` is the shell rank, :var:`name` is the hostname of that shell
rank, :var:`broker_rank` is the broker rank on which the target shell rank
of the query is running, :var:`ntasks` is the number of tasks running under
that shell rank, :var:`taskids` is a list of task id assignments for those
tasks (an RFC 22 idset string), and :var:`resources` is a dictionary of
resource name to resource ids assigned to the shell rank.

:var:`slots` is a list of the task slot groups on the shell rank, each
with its :var:`label`, its number of slots (:var:`count`), the number and
ids of tasks assigned to it (:var:`ntasks` and :var:`taskids`), and RFC 22
idsets of its :var:`cores` and :var:`gpus`, which are shared by the tasks
of the group. A group with no tasks has an empty :var:`taskids`. The
groups are the RFC 20 task slots assigned by the scheduler in :var:`R`,
or if :var:`R` has none, one group created by the shell from the jobspec.
The shell uses only the resources of its groups, which may be fewer than
:var:`resources`.
With RFC 20 slots in :var:`R`, :var:`resources` lists all of the rank's
resources in :var:`R`, including any in no slot group. The slot groups
that tasks use are in :var:`slots`.

Rank info, and strings unpacked from it, are only valid from the
``shell.init`` plugin callback onward. Before that, e.g. when a plugin is
loaded by the initrc or in its :func:`flux_plugin_init` function, the
taskmap and the resources of each rank are not final, so values obtained
earlier may change or become invalid.

:func:`flux_shell_info_unpack` and :func:`flux_shell_rank_info_unpack`
accomplish the same thing with Jansson-style formatting arguments.

If :var:`shell_rank` is set to -1, the current shell rank is used.


RETURN VALUE
============

All functions return 0 on success and -1 on error.


ERRORS
======

EINVAL
   if :var:`shell` is NULL, or either :var:`json_str` or :var:`fmt` are NULL,
   or if :var:`shell_rank` is less than -1.


RESOURCES
=========

.. include:: common/resources.rst

Jansson: https://jansson.readthedocs.io/en/2.11/apiref.html
