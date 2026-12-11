===========================
flux_shell_task_get_info(3)
===========================

.. default-domain:: c

SYNOPSIS
========

.. code-block:: c

   #include <flux/shell.h>

   int flux_shell_task_get_info (flux_shell_task_t *task,
                                 char **json_str);

   int flux_shell_task_info_unpack (flux_shell_task_t *task,
                                    const char *fmt,
                                    ...);

Link with :command:`-lflux-core`.

DESCRIPTION
===========

Returns task info either as a json string (specified below) or
using Jansson-style parameters. The structure of the former is:

::

   "localid":i,
   "rank":i,
   "state":s,
   "pid":I,
   "wait_status":i,
   "exitcode":i,
   "signaled":i,
   "slot":{
     "id":i,
     "label":s,
     "count":i,
     "ntasks":i,
     "task_index":i,
     "cores":s,
     "gpus":s
   }

The :var:`slot` key describes the task slot group to which the task is
assigned, from RFC 20 slots in :var:`R` or created by the shell:
:var:`id` is the index of the group in the :var:`slots` array of
the shell rank info (see :man3:`flux_shell_get_rank_info`), :var:`label`
is the slot label, :var:`count` is the number of slots in the group,
:var:`ntasks` is the number of tasks assigned to the group,
:var:`task_index` is the position of this task among those tasks (from
0), and :var:`cores` and :var:`gpus` are RFC 22 idsets of the resources of
the group. The resources of a group are shared by its tasks, which a
plugin may divide using :var:`task_index` and :var:`ntasks`, for example
with the node topology.


RETURN VALUE
============

Returns 0 on success and -1 on failure. A failure will not
necessarily set errno.


ERRORS
======

EINVAL
   If :var:`task` or :var:`json_str` is NULL.


RESOURCES
=========

.. include:: common/resources.rst
