/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* slotmap - map job tasks to RFC 20 task slots
 *
 * A slotmap holds the resources of each execution target in Rv1 and
 * the task slots on each target. Slots are loaded from the optional
 * RFC 20 R_lite "slots" key if the scheduler provided it. Otherwise,
 * the caller creates slots with slotmap_set_slots_even() or
 * slotmap_set_slots_per_resource().
 *
 * Tasks are then assigned to slots with slotmap_distribute(). Thus R
 * with and without slots share the same task distribution code.
 */

#ifndef SHELL_SLOTMAP_H
#define SHELL_SLOTMAP_H

#include <stdbool.h>
#include <jansson.h>
#include <flux/core.h>
#include <flux/taskmap.h>

struct slotmap_rankinfo {
    int nodeid;               /* This rank's nodeid within the job       */
    int rank;                 /* The broker rank                         */
    int ntasks;               /* Number of tasks assigned to this rank   */
};

/* The slot label of a jobspec task or R slot group without one.
 */
#define SLOTMAP_DEFAULT_LABEL "task"

/* Create a slotmap from Rv1 object `R`. If R_lite entries contain
 * RFC 20 slots, validate and load them.
 */
struct slotmap *slotmap_create (json_t *R, flux_error_t *errp);

void slotmap_destroy (struct slotmap *sm);

/* Return true if the current slots were loaded from R.
 */
bool slotmap_has_slots (struct slotmap *sm);

int slotmap_total_nodes (struct slotmap *sm);
int slotmap_total_cores (struct slotmap *sm);
int slotmap_total_gpus (struct slotmap *sm);
int slotmap_total_ntasks (struct slotmap *sm);

/* Return R nslots if set, otherwise the number of slots in R.
 * Return 0 if neither is available.
 */
int slotmap_total_slots (struct slotmap *sm);

/* Return the current number of slots with `label`, or of all slots
 * if `label` is NULL.
 */
int slotmap_count_slots (struct slotmap *sm, const char *label);

/* Return the number of slots of `nodeid`.
 */
int slotmap_count_rank_slots (struct slotmap *sm, int nodeid);

/* Return the label of a slot group that is not in the NULL terminated
 * array `labels`, or NULL if all are.
 */
const char *slotmap_unknown_label (struct slotmap *sm, const char **labels);

/* Return the nodeid of broker rank `rank`, or -1 with errno set to
 * ENOENT if `rank` is not in R.
 */
int slotmap_nodeid (struct slotmap *sm, int rank);

/* Replace all slots with `nslots` slots of `cores_per_slot` cores with
 * `label`. If
 * cores_per_slot <= 0, use total cores divided by nslots. Place slots
 * round-robin, ranks with the most cores first. If the slots do not fit,
 * oversubscribe the ranks.
 */
int slotmap_set_slots_even (struct slotmap *sm,
                            const char *label,
                            int nslots,
                            int cores_per_slot,
                            flux_error_t *errp);

/* Replace all slots with one slot with `label` per resource of `type`,
 * where type is "node" or "core".
 */
int slotmap_set_slots_per_resource (struct slotmap *sm,
                                    const char *label,
                                    const char *type,
                                    flux_error_t *errp);

/* Set the number of tasks per slot of slots with `label` to `n`. The
 * default is 1.
 */
int slotmap_set_per_slot (struct slotmap *sm, const char *label, int n);

/* Assign `ntasks` tasks to slots round-robin, `per_slot` tasks per slot,
 * ranks with room for the most tasks first. If more tasks remain,
 * oversubscribe the slots in the same order.
 */
int slotmap_distribute (struct slotmap *sm, int ntasks, flux_error_t *errp);

/* Update task counts from `map` and assign task ids to the slots used
 * by the last slotmap_distribute(). The tasks of each rank are assigned
 * to its slots in task id order, round-robin if there are more tasks
 * than slots.
 */
int slotmap_update_map (struct slotmap *sm, const struct taskmap *map);

/* Remove unused resources from each rank. If slots were loaded from R,
 * keep the slot groups with tasks. Otherwise, keep `cores_per_task` cores
 * and `gpus_per_task` gpus per task, with the lowest ids, in the rank and
 * its slot group, and reduce the group to one slot per task.
 */
int slotmap_normalize (struct slotmap *sm,
                       int cores_per_task,
                       int gpus_per_task);

int slotmap_get_nth (struct slotmap *sm,
                     int nodeid,
                     struct slotmap_rankinfo *ri);

/* Return the cores or gpus of `nodeid` as an RFC 22 idset string.
 * Caller must free the result.
 */
char *slotmap_cores (struct slotmap *sm, int nodeid);
char *slotmap_gpus (struct slotmap *sm, int nodeid);

/* Return the cores or gpus of children in R for `nodeid` as an RFC 22
 * idset string. With slots in R, these may include resources that are in
 * no slot group, and thus not in slotmap_cores() or slotmap_gpus().
 * Without slots, the result is the same as slotmap_cores() or
 * slotmap_gpus(). Caller must free the result.
 */
char *slotmap_children_cores (struct slotmap *sm, int nodeid);
char *slotmap_children_gpus (struct slotmap *sm, int nodeid);

/* Return an array of slot objects for `nodeid`, each with keys "label",
 * "ntasks", "taskids", "cores", and "gpus". Caller must json_decref()
 * the result.
 */
json_t *slotmap_slots_json (struct slotmap *sm, int nodeid);

/* Return a slot object for the task with local id `index` on `nodeid`,
 * i.e. the task at position `index` among the tasks of the rank in task id
 * order, with keys "id", "label", "count", "ntasks", "task_index",
 * "cores", and "gpus", where "id" is the index of the slot group in the
 * slotmap_slots_json() array of the rank, and "task_index" is the position
 * of the task among the "ntasks" tasks assigned to the group. Caller must
 * json_decref() the result.
 */
json_t *slotmap_task_slot_json (struct slotmap *sm, int nodeid, int index);

#endif /* !SHELL_SLOTMAP_H */

/*
 * vi:tabstop=4 shiftwidth=4 expandtab
 */
