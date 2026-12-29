/************************************************************\
 * Copyright 2023 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

#ifndef _SHELL_AFFINITY_H
#define _SHELL_AFFINITY_H

#include <stdbool.h>
#include <hwloc.h>
#include <flux/shell.h>

/*  Parse a list of hwloc bitmap strings from `setlist` in list, bitmask,
 *  or taskset form and return an allocated hwloc_cpuset_t array of size
 *  `ntasks` filled with the resulting bitmasks. If `ntasks` is greater
 *  than the number of provided cpusets, then cpusets are reused as
 *  necessary.
 */
hwloc_cpuset_t *parse_cpuset_list (const char *setlist, int ntasks);

/*  Create an empty hwloc_cpuset_t array of size elements
 */
hwloc_cpuset_t *cpuset_array_create (int size);

/*  Free memory for hwloc_cpuset_t array returned from cpuset_array_create()
 *  or parse_cpuset_list().
 */
void cpuset_array_destroy (hwloc_cpuset_t *set, int size);

/* Return the union of the `key` resources ("cores" or "gpus") of the slot
 * groups of this shell rank as an RFC 22 idset string. Caller must free
 * the result.
 */
char *shell_slots_ids (flux_shell_t *shell, const char *key);

/* Get the local id of `task`, which must be less
 * than `nlocal`, the `key` resources ("cores" or "gpus") of its slot
 * group as an RFC 22 idset string, and its index among the `ntasks` tasks
 * of the group. Log an error and return -1 on failure.
 */
int shell_task_slot (flux_shell_task_t *task,
                     int nlocal,
                     const char *key,
                     int *localid,
                     const char **ids,
                     int *ntasks,
                     int *task_index);

#endif /* !_SHELL_AFFINITY_H */

/* vi: ts=4 sw=4 expandtab
 */

