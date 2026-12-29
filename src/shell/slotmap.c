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
 * Purpose:
 *
 * The slotmap decides how many tasks run on each rank of a job, and the
 * task slot group of each task. A slot group is a number of task slots
 * with the same label. The cores and gpus of a group are a pool that all
 * tasks of the group share (RFC 20). The slotmap does not divide a pool
 * among tasks. The cpu-affinity and gpu-affinity plugins do that with the
 * node topology.
 *
 * If R has RFC 20 slots, the slotmap uses them. If R has no slots, the
 * shell asks the slotmap to create slots from the jobspec. These slots
 * place tasks exactly as rcalc did. rcalc was the code that placed tasks
 * before slotmap, so task placement does not change for existing jobs.
 *
 * Data:
 *
 * Every shell of a job holds the slotmap of the whole job, so memory and
 * time must stay small for jobs with many ranks. R often has one R_lite
 * entry per rank, and most of them have the same children and slots. The
 * slotmap parses each distinct children and slots once into an entry,
 * and each rank refers to its entry:
 *
 *   slotmap
 *     entries[]          one per distinct children and slots in R_lite,
 *                        never changed after parsing
 *       cores, gpus      children of the ranks of the entry
 *       groups[]         slot groups from R, ordered by lowest core id
 *     ranks[]            one per rank, sorted by rank (index is nodeid)
 *       entry            the R_lite entry of the rank
 *       nslots           number of slots created by the shell
 *       ngroups          number of groups from R that the rank uses
 *       ntasks           number of tasks on the rank
 *       normalized       #7174 quirk: set by slotmap_normalize()
 *                        without slots in R
 *
 * The ranks of an entry share its idsets and groups, so memory grows with
 * the number of distinct entries, plus a few integers per rank.
 *
 * The slot groups of a rank are either the first `ngroups` groups of its
 * entry, if R has slots, or one group that the slotmap builds when asked.
 * That group has `nslots` slots and all cores and gpus of the rank. A
 * struct group_view describes one group of a rank in either case, so the
 * rest of the code does not need to know where the group came from.
 *
 * Each slot holds `per_slot` tasks before the slots of its group are
 * oversubscribed. per_slot is 1 unless slotmap_set_per_slot() changes it
 * for a label, so it is stored per label, not per rank.
 *
 * Steps:
 *
 * 1. slotmap_create() parses and validates R. It finds entries that were
 *    already parsed by the JSON encoding of their children and slots.
 *
 * 2. If R has no slots, or the jobspec uses per-resource, the shell
 *    creates slots:
 *    - slotmap_set_slots_even() creates slots of a fixed number of cores.
 *      It places one slot at a time, on the rank with the most free cores
 *      first, as rcalc did (see place_slots()).
 *    - slotmap_set_slots_per_resource() creates one slot per core or per
 *      rank.
 *    Created slots replace any slots from R.
 *
 * 3. slotmap_distribute() deals tasks to ranks round-robin. A rank takes
 *    up to `size` tasks in each pass, where size is the sum of count
 *    times per_slot over its groups. Ranks with the largest size go
 *    first. If tasks remain after all ranks are full, the slotmap deals
 *    them again in the same order (oversubscription). Only the number of
 *    tasks on each rank is stored.
 *
 * 4. slotmap_update_map() takes the number of tasks on each rank from the
 *    taskmap of the shell, since a taskmap plugin may change them. It
 *    keeps a copy of the taskmap to find the task ids of a group.
 *
 * 5. The task with local id k on a rank, i.e. its k-th task in task id
 *    order, is at position k % size. Positions are numbered through the
 *    groups of the rank in order, `count * per_slot` per group, so a
 *    position tells the group of the task. slotmap_task_slot_json() and
 *    slotmap_slots_json() report this to the shell.
 *
 * 6. slotmap_normalize() optionally reduces the resources of each rank to
 *    those its tasks use (see #7174). With slots in R, a rank keeps only
 *    its groups that have tasks, which are its first groups. Without
 *    slots in R, a rank keeps `cores_per_task` cores and `gpus_per_task`
 *    gpus per task with the lowest ids, as rcalc did. The slotmap stores
 *    only these numbers per rank, and computes the reduced resources when
 *    asked.
 */

#if HAVE_CONFIG_H
#include "config.h"
#endif

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <jansson.h>
#include <flux/taskmap.h>

#include "src/common/libczmqcontainers/czmq_containers.h"
#include "src/common/libidset/idset.h"
#include "src/common/libutil/errprintf.h"
#include "ccan/str/str.h"

#include "slotmap.h"

/* An RFC 20 slot group: `count` task slots with the same label whose
 * cores and gpus are a pool shared by the tasks of the group.
 */
struct slot_group {
    const char *label;          /* interned in slotmap labels */
    int count;                  /* number of slots */
    struct idset *cores;
    struct idset *gpus;
};

/* The resources and slot groups of the ranks of one or more R_lite
 * entries with the same children and slots. Shared, and not changed after
 * parsing.
 */
struct entry {
    struct idset *cores;        /* children of each rank */
    struct idset *gpus;
    struct slot_group *groups;  /* slot groups from R, if any */
    int ngroups;
    int nslots;                 /* sum of group counts */
};

struct rankinfo {
    int nodeid;
    int rank;
    struct entry *entry;
    int nslots;                 /* slots created by the shell, if any */
    int ngroups;                /* groups of entry used, if slots from R */
    int ntasks;
    /*  Only for the jobspec v1 #7174 quirk, see slotmap_normalize(). If
     *  set, without slots in R, the rank uses only the cores_per_task *
     *  ntasks cores and gpus_per_task * ntasks gpus with the lowest ids.
     */
    struct {
        bool set;
        int cores_per_task;
        int gpus_per_task;
    } normalized;
};

struct slotmap {
    struct taskmap *map;        /* copy of the slotmap_update_map() map */
    int nranks;
    int nentries;
    int ncores;
    int ngpus;
    int ntasks;
    int nslots_R;
    bool has_slots;             /* slots are from R, not created */
    const char *label;          /* label of created slots */
    json_t *labels;             /* interned labels */
    json_t *per_slot;           /* tasks per slot by label, if not 1 */
    struct entry *entries;
    struct rankinfo *ranks;
};

/* One slot group of a rank, from R or built for slots created by the
 * shell. The cores and gpus of a built group are those of the rank.
 */
struct group_view {
    const char *label;
    int count;
    int size;                   /* count * per_slot */
    const struct idset *cores;
    const struct idset *gpus;
    int ncores;                 /* if >= 0, use only this many lowest ids */
    int ngpus;
};

static void entry_clear (struct entry *e)
{
    for (int i = 0; i < e->ngroups; i++) {
        idset_destroy (e->groups[i].cores);
        idset_destroy (e->groups[i].gpus);
    }
    free (e->groups);
    idset_destroy (e->cores);
    idset_destroy (e->gpus);
}

static void slotmap_set_map (struct slotmap *sm, struct taskmap *map)
{
    taskmap_destroy (sm->map);
    sm->map = map;
}

void slotmap_destroy (struct slotmap *sm)
{
    if (sm) {
        int saved_errno = errno;
        for (int i = 0; i < sm->nentries; i++)
            entry_clear (&sm->entries[i]);
        free (sm->entries);
        free (sm->ranks);
        slotmap_set_map (sm, NULL);
        json_decref (sm->labels);
        json_decref (sm->per_slot);
        free (sm);
        errno = saved_errno;
    }
}

/* Return a copy of `label` owned by the slotmap.
 */
static const char *label_intern (struct slotmap *sm, const char *label)
{
    json_t *o;

    if (!label)
        label = SLOTMAP_DEFAULT_LABEL;
    if (!(o = json_object_get (sm->labels, label))) {
        if (!(o = json_string (label))
            || json_object_set_new (sm->labels, label, o) < 0) {
            errno = ENOMEM;
            return NULL;
        }
    }
    return json_string_value (o);
}

/* Return the number of tasks per slot of slots with `label`.
 */
static int label_per_slot (struct slotmap *sm, const char *label)
{
    json_t *o = json_object_get (sm->per_slot, label);
    return o ? json_integer_value (o) : 1;
}

/* #7174 quirk: if slotmap_normalize() reduced rank `ri`, which only
 * happens without slots in R, return the number of cores, or gpus if
 * `gpus`, that its tasks use. Otherwise, return -1.
 */
static int normalized_count (struct rankinfo *ri, bool gpus)
{
    if (!ri->normalized.set)
        return -1;
    return ri->ntasks * (gpus ? ri->normalized.gpus_per_task
                              : ri->normalized.cores_per_task);
}

/* Return the number of slot groups of rank `ri`.
 */
static int rank_ngroups (struct slotmap *sm, struct rankinfo *ri)
{
    if (sm->has_slots)
        return ri->ngroups;
    if (ri->nslots == 0 || (ri->normalized.set && ri->ntasks == 0))
        return 0;
    return 1;
}

/* Set `v` to slot group `j` of rank `ri`.
 */
static void rank_group (struct slotmap *sm,
                        struct rankinfo *ri,
                        int j,
                        struct group_view *v)
{
    memset (v, 0, sizeof (*v));
    v->ncores = v->ngpus = -1;
    if (sm->has_slots) {
        struct slot_group *g = &ri->entry->groups[j];
        v->label = g->label;
        v->count = g->count;
        v->cores = g->cores;
        v->gpus = g->gpus;
    }
    else {
        v->label = sm->label;
        v->count = ri->nslots;
        v->cores = ri->entry->cores;
        v->gpus = ri->entry->gpus;
        /*  #7174 quirk: one slot per task, with the reduced resources.
         */
        if (ri->normalized.set) {
            v->ncores = normalized_count (ri, false);
            v->ngpus = normalized_count (ri, true);
            if (v->count > ri->ntasks)
                v->count = ri->ntasks;
        }
    }
    v->size = v->count * label_per_slot (sm, v->label);
}

/* Return the number of cores that rank `ri` uses: the cores of its slot
 * groups with slots from R, or else its cores, reduced by normalize.
 */
static int rank_ncores (struct slotmap *sm, struct rankinfo *ri)
{
    int reduced;
    int n;

    if (sm->has_slots) {
        n = 0;
        for (int j = 0; j < rank_ngroups (sm, ri); j++) {
            struct group_view v;
            rank_group (sm, ri, j, &v);
            n += idset_count (v.cores);
        }
        return n;
    }
    n = idset_count (ri->entry->cores);
    if ((reduced = normalized_count (ri, false)) >= 0 && reduced < n)
        n = reduced; // #7174 quirk
    return n;
}

/* Return the number of tasks rank `ri` holds in one pass, the sum of
 * count * per_slot over its groups.
 */
static int rank_size (struct slotmap *sm, struct rankinfo *ri)
{
    int size = 0;
    for (int j = 0; j < rank_ngroups (sm, ri); j++) {
        struct group_view v;
        rank_group (sm, ri, j, &v);
        size += v.size;
    }
    return size;
}

static int cmp_rank (const void *a, const void *b)
{
    const struct rankinfo *ra = a;
    const struct rankinfo *rb = b;
    return ra->rank < rb->rank ? -1 : ra->rank > rb->rank ? 1 : 0;
}

static struct rankinfo *rankinfo_find (struct slotmap *sm, int rank)
{
    struct rankinfo key = { .rank = rank };
    return bsearch (&key, sm->ranks, sm->nranks, sizeof (key), cmp_rank);
}

/* Return the label of slot group `group` for error messages. The label
 * has been validated as a string by slots_validate().
 */
static const char *group_label (json_t *group)
{
    const char *label = json_string_value (json_object_get (group, "label"));
    return label ? label : "";
}

/* Check that the ids of `type` in `slots` are in children, given by
 * `val`, with no overlap between groups, and that the `count` slots of
 * each group divide them evenly, with at least one core per slot. Ids in
 * no group are not used (RFC 20).
 */
static int slots_check_type (json_t *slots,
                             const char *type,
                             json_t *val,
                             const char *ranks,
                             flux_error_t *errp)
{
    size_t index;
    json_t *entry;
    struct idset *all = NULL;
    struct idset *used = NULL;
    struct idset *ids = NULL;
    struct idset *diff = NULL;
    int rc = -1;

    if (!json_is_string (val)
        || !(all = idset_decode (json_string_value (val)))
        || !(used = idset_create (0, IDSET_FLAG_AUTOGROW))) {
        errprintf (errp,
                   "rank %s: invalid children.%s",
                   ranks,
                   type);
        goto out;
    }
    json_array_foreach (slots, index, entry) {
        json_t *o = json_object_get (entry, type);
        if (!o)
            continue;
        if (!json_is_string (o)
            || !(ids = idset_decode (json_string_value (o)))) {
            errprintf (errp,
                       "rank %s: invalid slots[%zu] (%s).%s",
                       ranks,
                       index,
                       group_label (entry),
                       type);
            goto out;
        }
        if (!(diff = idset_difference (ids, all))) {
            errprintf (errp, "out of memory");
            goto out;
        }
        if (!idset_empty (diff)) {
            errprintf (errp,
                       "rank %s: slots[%zu] (%s).%s not in children.%s",
                       ranks,
                       index,
                       group_label (entry),
                       type,
                       type);
            goto out;
        }
        if (idset_has_intersection (used, ids)) {
            errprintf (errp,
                       "rank %s: slots[%zu] (%s).%s overlaps another slot",
                       ranks,
                       index,
                       group_label (entry),
                       type);
            goto out;
        }
        if (streq (type, "core")
            && json_integer_value (json_object_get (entry, "count"))
               > idset_count (ids)) {
            errprintf (errp,
                       "rank %s: slots[%zu] (%s).count exceeds its cores",
                       ranks,
                       index,
                       group_label (entry));
            goto out;
        }
        if (idset_count (ids)
            % json_integer_value (json_object_get (entry, "count")) != 0) {
            errprintf (errp,
                       "rank %s: slots[%zu] (%s).%s not divisible by count",
                       ranks,
                       index,
                       group_label (entry),
                       type);
            goto out;
        }
        if (idset_add (used, ids) < 0) {
            errprintf (errp, "out of memory");
            goto out;
        }
        idset_destroy (ids);
        idset_destroy (diff);
        ids = diff = NULL;
    }
    rc = 0;
out:
    idset_destroy (all);
    idset_destroy (used);
    idset_destroy (ids);
    idset_destroy (diff);
    return rc;
}

/* Validate the slot groups of an R_lite entry with ranks `ranks` against
 * its children, and return the number of slots per rank.
 */
static int slots_validate (const char *ranks,
                           json_t *children,
                           json_t *slots,
                           flux_error_t *errp)
{
    const char *key;
    json_t *val;
    size_t index;
    int total = 0;

    if (!json_is_array (slots))
        return errprintf (errp, "rank %s: slots must be an array", ranks);
    json_array_foreach (slots, index, val) {
        const char *type;
        json_t *o;
        json_int_t count;

        if (!json_is_object (val)
            || !json_is_string (json_object_get (val, "label")))
            return errprintf (errp,
                              "rank %s: slots[%zu].label must be a string",
                              ranks,
                              index);
        if (!(o = json_object_get (val, "count"))
            || !json_is_integer (o)
            || (count = json_integer_value (o)) <= 0)
            return errprintf (errp,
                              "rank %s: slots[%zu] (%s).count must be > 0",
                              ranks,
                              index,
                              group_label (val));
        if (count > INT_MAX - total)
            return errprintf (errp,
                              "rank %s: slots[%zu] (%s): too many task slots",
                              ranks,
                              index,
                              group_label (val));
        /*  RFC 20 lets an execution system reject a group without cores,
         *  which the shell does, since a task needs a core to run. This is
         *  the only check: to support such groups, remove it, make
         *  cmp_group() order groups without cores, and give their tasks
         *  cores in affinity.c.
         */
        if (!(o = json_object_get (val, "core"))
            || (json_is_string (o) && strlen (json_string_value (o)) == 0))
            return errprintf (errp,
                              "rank %s: slots[%zu] (%s) has no cores",
                              ranks,
                              index,
                              group_label (val));
        json_object_foreach (val, type, o) {
            if (!streq (type, "label")
                && !streq (type, "count")
                && !json_object_get (children, type))
                return errprintf (errp,
                                  "rank %s: slots[%zu] (%s).%s not in children",
                                  ranks,
                                  index,
                                  group_label (val),
                                  type);
        }
        total += count;
    }
    json_object_foreach (children, key, val) {
        if (slots_check_type (slots, key, val, ranks, errp) < 0)
            return -1;
    }
    return total;
}

/* Order groups by lowest core id, since the order of groups in R has no
 * meaning. Every group has cores, and no core is in two groups, so this is
 * a total order.
 */
static int cmp_group (const void *a, const void *b)
{
    const struct slot_group *x = a;
    const struct slot_group *y = b;
    unsigned int xid = idset_first (x->cores);
    unsigned int yid = idset_first (y->cores);

    return xid < yid ? -1 : xid > yid ? 1 : 0;
}

/* Return the entry for `children` and `slots` of an R_lite entry with
 * ranks `ranks`, parsing and validating them if no earlier R_lite entry has
 * the same ones. Entries are found by their JSON encoding in `cache`, so R
 * with one R_lite entry per rank parses each distinct entry once.
 */
static struct entry *entry_get (struct slotmap *sm,
                                zhashx_t *cache,
                                const char *ranks,
                                json_t *children,
                                json_t *slots,
                                flux_error_t *errp)
{
    json_t *key_o;
    char *key;
    void *p;
    struct entry *e = NULL;
    const char *core = NULL;
    const char *gpu = NULL;
    json_error_t error;
    size_t index;
    json_t *val;

    if (!(key_o = json_pack ("[OO]", children, slots ? slots : json_null ()))
        || !(key = json_dumps (key_o, JSON_COMPACT | JSON_SORT_KEYS))) {
        json_decref (key_o);
        errprintf (errp, "out of memory");
        return NULL;
    }
    json_decref (key_o);
    if ((p = zhashx_lookup (cache, key))) {
        free (key);
        return &sm->entries[(uintptr_t) p - 1];
    }
    if (json_unpack_ex (children,
                        &error,
                        0,
                        "{s:s s?s}",
                        "core", &core,
                        "gpu", &gpu) < 0) {
        errprintf (errp, "rank %s: %s", ranks, error.text);
        goto out;
    }
    if (slots && slots_validate (ranks, children, slots, errp) < 0)
        goto out;
    e = &sm->entries[sm->nentries++];
    if (!(e->cores = idset_decode (core))
        || !(e->gpus = idset_decode (gpu ? gpu : ""))) {
        errprintf (errp, "rank %s: invalid core or gpu idset", ranks);
        e = NULL;
        goto out;
    }
    if (slots) {
        if (!(e->groups = calloc (json_array_size (slots),
                                  sizeof (*e->groups)))) {
            errprintf (errp, "out of memory");
            e = NULL;
            goto out;
        }
        json_array_foreach (slots, index, val) {
            struct slot_group *g = &e->groups[e->ngroups++];
            const char *label;
            const char *gcore = NULL;
            const char *ggpu = NULL;

            (void) json_unpack (val,
                                "{s:s s:i s?s s?s}",
                                "label", &label,
                                "count", &g->count,
                                "core", &gcore,
                                "gpu", &ggpu);
            e->nslots += g->count;
            if (!(g->label = label_intern (sm, label))
                || !(g->cores = idset_decode (gcore))
                || !(g->gpus = idset_decode (ggpu ? ggpu : ""))) {
                errprintf (errp, "out of memory");
                e = NULL;
                goto out;
            }
        }
        qsort (e->groups, e->ngroups, sizeof (*e->groups), cmp_group);
    }
    if (zhashx_insert (cache, key, (void *) (uintptr_t) sm->nentries) < 0) {
        errprintf (errp, "out of memory");
        e = NULL;
    }
out:
    free (key);
    return e;
}

/* Parse and validate the R_lite entries, and create the rankinfo array,
 * sorted by rank so that nodeid is the array index. Return the total
 * number of slots in R, or 0 if R has no slots. The ranks of an entry are
 * counted first, since an idset costs O(largest rank), and R may have an
 * entry per rank.
 */
static int ranks_create (struct slotmap *sm,
                         json_t *R_lite,
                         flux_error_t *errp)
{
    zhashx_t *cache;
    struct idset *ids = NULL;
    json_t *o;
    size_t index;
    int64_t nslots = 0;
    int nwith_slots = 0;
    int nranks = 0;
    int rc = -1;

    if (!(cache = zhashx_new ())
        || !(sm->entries = calloc (json_array_size (R_lite) + 1,
                                   sizeof (*sm->entries)))) {
        zhashx_destroy (&cache);
        return errprintf (errp, "out of memory");
    }
    json_array_foreach (R_lite, index, o) {
        json_error_t error;
        const char *ranks;
        size_t count;
        if (json_unpack_ex (o, &error, 0, "{s:s}", "rank", &ranks) < 0) {
            errprintf (errp, "%s", error.text);
            goto out;
        }
        if (idset_decode_info (ranks, -1, &count, NULL, NULL) < 0
            || count == 0
            || count > INT_MAX - nranks) {
            errprintf (errp, "invalid rank idset %s", ranks);
            goto out;
        }
        nranks += count;
    }
    /*  Decode the ranks of every entry into one idset that grows to the
     *  largest rank once, rather than a new idset per entry, which would
     *  cost O(largest rank) per entry.
     */
    if (!(sm->ranks = calloc (nranks + 1, sizeof (struct rankinfo)))
        || !(ids = idset_create (0, IDSET_FLAG_AUTOGROW))) {
        errprintf (errp, "out of memory");
        goto out;
    }
    json_array_foreach (R_lite, index, o) {
        json_error_t error;
        const char *ranks;
        json_t *children;
        json_t *slots = NULL;
        struct entry *e;
        int n;

        if (json_unpack_ex (o,
                            &error,
                            0,
                            "{s:s s:o s?o}",
                            "rank", &ranks,
                            "children", &children,
                            "slots", &slots) < 0) {
            errprintf (errp, "%s", error.text);
            goto out;
        }
        if (!(e = entry_get (sm, cache, ranks, children, slots, errp)))
            goto out;
        if (idset_decode_add (ids, ranks, -1, NULL) < 0) {
            errprintf (errp, "invalid rank idset %s", ranks);
            goto out;
        }
        n = idset_count (ids);
        for (unsigned int id = idset_first (ids);
             id != IDSET_INVALID_ID;
             id = idset_next (ids, id)) {
            struct rankinfo *ri = &sm->ranks[sm->nranks++];
            ri->rank = id;
            ri->entry = e;
            ri->ngroups = e->ngroups;
        }
        if (idset_clear_all (ids) < 0) {
            errprintf (errp, "out of memory");
            goto out;
        }
        if (slots) {
            nslots += (int64_t) e->nslots * n;
            if (nslots > INT_MAX) {
                errprintf (errp, "too many slots in R");
                goto out;
            }
            nwith_slots++;
        }
        if (e->ngroups == 0) {
            sm->ncores += n * idset_count (e->cores);
            sm->ngpus += n * idset_count (e->gpus);
        }
        for (int j = 0; j < e->ngroups; j++) {
            sm->ncores += n * idset_count (e->groups[j].cores);
            sm->ngpus += n * idset_count (e->groups[j].gpus);
        }
    }
    sm->has_slots = (nwith_slots > 0);
    if (nwith_slots > 0 && nwith_slots != json_array_size (R_lite)) {
        errprintf (errp,
                   "slots must be present in all R_lite entries or none");
        goto out;
    }
    qsort (sm->ranks, sm->nranks, sizeof (struct rankinfo), cmp_rank);
    for (int i = 0; i < sm->nranks; i++) {
        if (i > 0 && sm->ranks[i].rank == sm->ranks[i - 1].rank) {
            errprintf (errp,
                       "rank %d appears in multiple R_lite entries",
                       sm->ranks[i].rank);
            goto out;
        }
        sm->ranks[i].nodeid = i;
    }
    rc = nslots;
out:
    idset_destroy (ids);
    zhashx_destroy (&cache);
    return rc;
}

static int slotmap_load (struct slotmap *sm, json_t *R, flux_error_t *errp)
{
    json_error_t error;
    json_t *R_lite;
    int version;
    int nslots;

    if (json_unpack_ex (R,
                        &error,
                        0,
                        "{s:i s:{s:o s?i}}",
                        "version", &version,
                        "execution",
                          "R_lite", &R_lite,
                          "nslots", &sm->nslots_R) < 0)
        return errprintf (errp, "%s", error.text);
    if (version != 1)
        return errprintf (errp, "unsupported R version %d", version);
    if (!json_is_array (R_lite))
        return errprintf (errp, "R_lite is not an array");
    if ((nslots = ranks_create (sm, R_lite, errp)) < 0)
        return -1;
    if (sm->has_slots
        && sm->nslots_R > 0
        && nslots != sm->nslots_R)
        return errprintf (errp,
                          "sum of slot counts (%d) does not equal nslots (%d)",
                          nslots,
                          sm->nslots_R);
    return 0;
}

struct slotmap *slotmap_create (json_t *R, flux_error_t *errp)
{
    struct slotmap *sm;

    if (!R) {
        errprintf (errp, "Invalid argument");
        errno = EINVAL;
        return NULL;
    }
    if (!(sm = calloc (1, sizeof (*sm)))
        || !(sm->labels = json_object ())
        || !(sm->per_slot = json_object ())) {
        errprintf (errp, "out of memory");
        slotmap_destroy (sm);
        errno = ENOMEM;
        return NULL;
    }
    if (slotmap_load (sm, R, errp) < 0) {
        slotmap_destroy (sm);
        errno = EINVAL;
        return NULL;
    }
    return sm;
}

bool slotmap_has_slots (struct slotmap *sm)
{
    return sm ? sm->has_slots : false;
}

int slotmap_total_nodes (struct slotmap *sm)
{
    return sm ? sm->nranks : 0;
}

int slotmap_total_cores (struct slotmap *sm)
{
    return sm ? sm->ncores : 0;
}

int slotmap_total_gpus (struct slotmap *sm)
{
    return sm ? sm->ngpus : 0;
}

int slotmap_total_ntasks (struct slotmap *sm)
{
    return sm ? sm->ntasks : 0;
}

/* Return true if `label` is in the NULL terminated array `labels`.
 */
static bool label_in (const char **labels, const char *label)
{
    for (int i = 0; labels[i] != NULL; i++) {
        if (streq (labels[i], label))
            return true;
    }
    return false;
}

int slotmap_count_slots (struct slotmap *sm, const char *label)
{
    int count = 0;
    if (sm) {
        for (int i = 0; i < sm->nranks; i++) {
            struct rankinfo *ri = &sm->ranks[i];
            for (int j = 0; j < rank_ngroups (sm, ri); j++) {
                struct group_view v;
                rank_group (sm, ri, j, &v);
                if (!label || streq (v.label, label))
                    count += v.count;
            }
        }
    }
    return count;
}

int slotmap_count_rank_slots (struct slotmap *sm, int nodeid)
{
    struct rankinfo *ri;
    int count = 0;

    if (!sm || nodeid < 0 || nodeid >= sm->nranks)
        return 0;
    ri = &sm->ranks[nodeid];
    for (int j = 0; j < rank_ngroups (sm, ri); j++) {
        struct group_view v;
        rank_group (sm, ri, j, &v);
        count += v.count;
    }
    return count;
}

const char *slotmap_unknown_label (struct slotmap *sm, const char **labels)
{
    if (sm && labels && sm->has_slots) {
        for (int i = 0; i < sm->nentries; i++) {
            struct entry *e = &sm->entries[i];
            for (int j = 0; j < e->ngroups; j++) {
                if (!label_in (labels, e->groups[j].label))
                    return e->groups[j].label;
            }
        }
    }
    return NULL;
}

int slotmap_total_slots (struct slotmap *sm)
{
    if (!sm)
        return 0;
    if (sm->nslots_R > 0)
        return sm->nslots_R;
    return sm->has_slots ? slotmap_count_slots (sm, NULL) : 0;
}

int slotmap_nodeid (struct slotmap *sm, int rank)
{
    struct rankinfo *ri;
    if (!sm || !(ri = rankinfo_find (sm, rank))) {
        errno = ENOENT;
        return -1;
    }
    return ri->nodeid;
}

struct rr {
    int nodeid;
    int ncores;
    int count;
};

/* Sort by count, then by number of cores, largest first, then by nodeid.
 */
static int cmp_rr (const void *a, const void *b)
{
    const struct rr *x = a;
    const struct rr *y = b;
    if (x->count != y->count)
        return y->count - x->count;
    if (x->ncores != y->ncores)
        return y->ncores - x->ncores;
    return x->nodeid - y->nodeid;
}

/* Deal `total` items to ranks round-robin, where rank i accepts up to
 * cap[i] items per pass. Each pass deals one item per round to each rank
 * with room left, ranks with the largest cap (then most cores) first.
 * When all ranks are full, start a new pass. Return the number of items
 * dealt to each rank in result[].
 */
static int deal_round_robin (struct slotmap *sm,
                             const int *cap,
                             int total,
                             int *result)
{
    struct rr *rr;
    long sum = 0;
    int npass;
    int extra;

    for (int i = 0; i < sm->nranks; i++)
        sum += cap[i];
    if (sum == 0) {
        errno = ENOENT;
        return -1;
    }
    if (!(rr = calloc (sm->nranks, sizeof (*rr))))
        return -1;
    for (int i = 0; i < sm->nranks; i++) {
        rr[i].nodeid = i;
        rr[i].ncores = rank_ncores (sm, &sm->ranks[i]);
        rr[i].count = cap[i];
    }
    qsort (rr, sm->nranks, sizeof (*rr), cmp_rr);

    /* Full passes, then deal the remainder one round at a time. Since rr
     * is sorted by count, the ranks with room in a round are a prefix.
     */
    npass = total / sum;
    extra = total % sum;
    for (int i = 0; i < sm->nranks; i++)
        result[i] = npass * cap[i];
    for (int round = 0; extra > 0; round++) {
        for (int i = 0; i < sm->nranks && extra > 0; i++) {
            if (rr[i].count <= round)
                break;
            result[rr[i].nodeid]++;
            extra--;
        }
    }
    free (rr);
    return 0;
}

struct avail {
    int nodeid;
    int ncores_avail;
};

/* N.B. This comparison and the use of zlist_sort() below must not change,
 * since together they determine the order of ranks with an equal number of
 * available cores, and therefore the placement of tasks by the shell.
 */
static int cmp_avail (void *a, void *b)
{
    const struct avail *x = a;
    const struct avail *y = b;
    return x->ncores_avail < y->ncores_avail;
}

static zlist_t *avail_list_sorted (struct avail *avail, int n)
{
    zlist_t *l;

    if (!(l = zlist_new ()))
        return NULL;
    for (int i = 0; i < n; i++) {
        if (zlist_append (l, &avail[i]) < 0) {
            zlist_destroy (&l);
            return NULL;
        }
    }
    zlist_sort (l, (zlist_compare_fn *) cmp_avail);
    return l;
}

/* Place `nslots` slots of `size` cores on ranks, and return the number
 * of slots on each rank in `count`. Take ranks largest first, place one
 * slot on a rank and move it to the back of the list, and drop ranks that
 * cannot fit another slot. Once the list is empty, start over with all
 * cores available, i.e. oversubscribe.
 */
static int place_slots (struct slotmap *sm, int nslots, int size, int *count)
{
    struct avail *avail;
    zlist_t *l = NULL;
    struct avail *a;
    int placed = 0;
    int rc = -1;

    if (!(avail = calloc (sm->nranks + 1, sizeof (*avail))))
        return -1;
    while (placed < nslots) {
        if (!l || !(a = zlist_pop (l))) {
            zlist_destroy (&l);
            for (int i = 0; i < sm->nranks; i++) {
                avail[i].nodeid = i;
                avail[i].ncores_avail = idset_count (sm->ranks[i].entry->cores);
            }
            if (!(l = avail_list_sorted (avail, sm->nranks)))
                goto out;
            continue;
        }
        if (a->ncores_avail >= size) {
            a->ncores_avail -= size;
            count[a->nodeid]++;
            placed++;
            if (zlist_append (l, a) < 0)
                goto out;
        }
    }
    rc = 0;
out:
    zlist_destroy (&l);
    free (avail);
    return rc;
}

/* Replace all slots with count[i] slots with `label` on rank i. The
 * slots are created by the shell, not from R, and invalidate any task
 * assignment.
 */
static int set_slots (struct slotmap *sm,
                      const char *label,
                      int *count,
                      flux_error_t *errp)
{
    if (!(sm->label = label_intern (sm, label)))
        return errprintf (errp, "out of memory");
    for (int i = 0; i < sm->nranks; i++) {
        struct rankinfo *ri = &sm->ranks[i];
        ri->nslots = count[i];
        ri->ntasks = 0;
        ri->normalized.set = false;
    }
    sm->has_slots = false;
    sm->ntasks = 0;
    slotmap_set_map (sm, NULL);
    return 0;
}

int slotmap_set_slots_even (struct slotmap *sm,
                            const char *label,
                            int nslots,
                            int cores_per_slot,
                            flux_error_t *errp)
{
    int *count = NULL;
    int min_cores = INT_MAX;
    int rc = -1;

    if (!sm || nslots <= 0 || sm->nranks == 0) {
        errno = EINVAL;
        return errprintf (errp, "Invalid argument");
    }
    if (cores_per_slot <= 0
        && (cores_per_slot = sm->ncores / nslots) == 0) {
        errno = EINVAL;
        return errprintf (errp,
                          "unable to fit %d slots on %d cores",
                          nslots,
                          sm->ncores);
    }
    /* Ensure a slot fits on the smallest rank.
     */
    for (int i = 0; i < sm->nranks; i++) {
        int ncores = idset_count (sm->ranks[i].entry->cores);
        if (ncores < min_cores)
            min_cores = ncores;
    }
    if (min_cores < cores_per_slot)
        cores_per_slot = min_cores;

    if (!(count = calloc (sm->nranks + 1, sizeof (*count)))
        || place_slots (sm, nslots, cores_per_slot, count) < 0) {
        errprintf (errp, "out of memory");
        goto out;
    }
    rc = set_slots (sm, label, count, errp);
out:
    free (count);
    return rc;
}

int slotmap_set_slots_per_resource (struct slotmap *sm,
                                    const char *label,
                                    const char *type,
                                    flux_error_t *errp)
{
    int *count;
    bool by_core;
    int rc;

    if (!sm || !type) {
        errno = EINVAL;
        return errprintf (errp, "Invalid argument");
    }
    if (streq (type, "core"))
        by_core = true;
    else if (streq (type, "node"))
        by_core = false;
    else {
        errno = EINVAL;
        return errprintf (errp,
                          "invalid per-resource type %s",
                          type);
    }
    if (!(count = calloc (sm->nranks + 1, sizeof (*count))))
        return errprintf (errp, "out of memory");
    for (int i = 0; i < sm->nranks; i++)
        count[i] = by_core ? idset_count (sm->ranks[i].entry->cores) : 1;
    rc = set_slots (sm, label, count, errp);
    free (count);
    return rc;
}

int slotmap_set_per_slot (struct slotmap *sm, const char *label, int n)
{
    if (!sm || !label || n <= 0) {
        errno = EINVAL;
        return -1;
    }
    if (json_object_set_new (sm->per_slot, label, json_integer (n)) < 0) {
        errno = ENOMEM;
        return -1;
    }
    return 0;
}

int slotmap_distribute (struct slotmap *sm, int ntasks, flux_error_t *errp)
{
    int *cap = NULL;
    int *result = NULL;
    int rc = -1;

    if (!sm || ntasks < 0) {
        errno = EINVAL;
        return errprintf (errp, "Invalid argument");
    }
    if (!(cap = calloc (sm->nranks + 1, sizeof (*cap)))
        || !(result = calloc (sm->nranks + 1, sizeof (*result)))) {
        errprintf (errp, "out of memory");
        goto out;
    }
    for (int i = 0; i < sm->nranks; i++)
        cap[i] = rank_size (sm, &sm->ranks[i]);
    /* Assign tasks round-robin, ranks with room for the most tasks first.
     * If there are more tasks than room, oversubscribe in the same order.
     */
    if (deal_round_robin (sm, cap, ntasks, result) < 0) {
        if (errno == ENOENT)
            errprintf (errp, "no slots");
        else
            errprintf (errp, "out of memory");
        goto out;
    }
    for (int i = 0; i < sm->nranks; i++)
        sm->ranks[i].ntasks = result[i];
    sm->ntasks = ntasks;
    slotmap_set_map (sm, NULL);
    rc = 0;
out:
    free (cap);
    free (result);
    return rc;
}

/* Return a copy of `map`.
 */
static struct taskmap *taskmap_copy (const struct taskmap *map)
{
    struct taskmap *copy;
    char *s;

    if (!(s = taskmap_encode (map, 0)))
        return NULL;
    copy = taskmap_decode (s, NULL);
    free (s);
    return copy;
}

int slotmap_update_map (struct slotmap *sm, const struct taskmap *map)
{
    struct taskmap *copy;
    int *ntasks;

    if (!sm || !map) {
        errno = EINVAL;
        return -1;
    }
    if (taskmap_nnodes (map) > sm->nranks
        || taskmap_total_ntasks (map) < 0) {
        errno = EINVAL;
        return -1;
    }
    if (!(ntasks = calloc (sm->nranks + 1, sizeof (*ntasks))))
        return -1;
    for (int i = 0; i < sm->nranks; i++) {
        /* taskmap_ntasks() fails with ENOENT for a rank with no tasks
         */
        if ((ntasks[i] = taskmap_ntasks (map, i)) < 0) {
            if (errno != ENOENT) {
                free (ntasks);
                errno = EINVAL;
                return -1;
            }
            ntasks[i] = 0;
        }
    }
    if (!(copy = taskmap_copy (map))) {
        free (ntasks);
        return -1;
    }
    for (int i = 0; i < sm->nranks; i++)
        sm->ranks[i].ntasks = ntasks[i];
    sm->ntasks = taskmap_total_ntasks (map);
    free (ntasks);
    slotmap_set_map (sm, copy);
    return 0;
}

/* The jobspec v1 #7174 quirk is confined to this function and to the
 * rankinfo `normalized` state it sets, which normalized_count() reads.
 */
int slotmap_normalize (struct slotmap *sm,
                       int cores_per_task,
                       int gpus_per_task)
{
    if (!sm) {
        errno = EINVAL;
        return -1;
    }
    for (int i = 0; i < sm->nranks; i++) {
        struct rankinfo *ri = &sm->ranks[i];
        if (sm->has_slots) {
            /* Keep the first groups, which hold the tasks of the rank.
             * A group is a pool for its tasks, so keep all of a group if
             * any of its slots has a task. A group that holds more than
             * one slot is not reduced.
             */
            int remaining = ri->ntasks;
            int n = 0;
            while (n < ri->ngroups && remaining > 0) {
                struct group_view v;
                rank_group (sm, ri, n++, &v);
                remaining -= v.size;
            }
            ri->ngroups = n;
        }
        else {
            ri->normalized.set = true;
            ri->normalized.cores_per_task = cores_per_task;
            ri->normalized.gpus_per_task = gpus_per_task;
        }
    }
    return 0;
}

int slotmap_get_nth (struct slotmap *sm,
                     int nodeid,
                     struct slotmap_rankinfo *rli)
{
    struct rankinfo *ri;

    if (!sm || !rli || nodeid < 0 || nodeid >= sm->nranks) {
        errno = EINVAL;
        return -1;
    }
    ri = &sm->ranks[nodeid];
    rli->nodeid = ri->nodeid;
    rli->rank = ri->rank;
    rli->ntasks = ri->ntasks;
    return 0;
}

/* Keep only the first `n` ids of `ids`.
 */
static void idset_truncate (struct idset *ids, int n)
{
    unsigned int id = idset_first (ids);

    while (id != IDSET_INVALID_ID && n-- > 0)
        id = idset_next (ids, id);
    while (id != IDSET_INVALID_ID) {
        unsigned int next = idset_next (ids, id);
        (void) idset_clear (ids, id);
        id = next;
    }
}

/* Add the ids of `ids` to `result`, or only the first `n` if n >= 0.
 */
static int idset_add_first (struct idset *result,
                            const struct idset *ids,
                            int n)
{
    struct idset *copy;
    int rc;

    if (n < 0)
        return idset_add (result, ids);
    if (!(copy = idset_copy (ids)))
        return -1;
    idset_truncate (copy, n);
    rc = idset_add (result, copy);
    idset_destroy (copy);
    return rc;
}

/* Return the cores or gpus that rank `nodeid` uses as an RFC 22 idset
 * string: the union of its slot groups. If `children`, return all cores or
 * gpus of the rank in R instead.
 */
static char *encode (struct slotmap *sm,
                     int nodeid,
                     bool gpus,
                     bool children)
{
    struct rankinfo *ri;
    struct idset *ids;
    char *s = NULL;

    if (!sm || nodeid < 0 || nodeid >= sm->nranks) {
        errno = EINVAL;
        return NULL;
    }
    ri = &sm->ranks[nodeid];
    if (children || (!sm->has_slots && !ri->normalized.set)) // #7174
        return idset_encode (gpus ? ri->entry->gpus : ri->entry->cores,
                             IDSET_FLAG_RANGE);
    if (!(ids = idset_create (0, IDSET_FLAG_AUTOGROW)))
        return NULL;
    if (sm->has_slots) {
        for (int j = 0; j < rank_ngroups (sm, ri); j++) {
            struct group_view v;
            rank_group (sm, ri, j, &v);
            if (idset_add (ids, gpus ? v.gpus : v.cores) < 0)
                goto out;
        }
    }
    else if (idset_add_first (ids,
                              gpus ? ri->entry->gpus : ri->entry->cores,
                              normalized_count (ri, gpus)) < 0) // #7174
        goto out;
    s = idset_encode (ids, IDSET_FLAG_RANGE);
out:
    idset_destroy (ids);
    return s;
}

char *slotmap_cores (struct slotmap *sm, int nodeid)
{
    return encode (sm, nodeid, false, false);
}

char *slotmap_gpus (struct slotmap *sm, int nodeid)
{
    return encode (sm, nodeid, true, false);
}

char *slotmap_children_cores (struct slotmap *sm, int nodeid)
{
    return encode (sm, nodeid, false, true);
}

char *slotmap_children_gpus (struct slotmap *sm, int nodeid)
{
    return encode (sm, nodeid, true, true);
}

/* Return the number of the first `k` tasks of a rank of size `size`
 * that are at positions [first, first + count), since the k-th task of a
 * rank is at position k % size.
 */
static int tasks_in_range (int k, int size, int first, int count)
{
    int rem = k % size - first;

    if (rem < 0)
        rem = 0;
    else if (rem > count)
        rem = count;
    return (k / size) * count + rem;
}

/* Return the task ids of the tasks of a rank with task ids `taskids`
 * and size `size` that are at positions [first, first + count), as
 * an RFC 22 idset string.
 */
static char *group_taskids (const struct idset *taskids,
                            int size,
                            int first,
                            int count)
{
    struct idset *ids;
    unsigned int id;
    char *s;
    int k = 0;

    if (!(ids = idset_create (0, IDSET_FLAG_AUTOGROW)))
        return NULL;
    for (id = taskids ? idset_first (taskids) : IDSET_INVALID_ID;
         id != IDSET_INVALID_ID;
         id = idset_next (taskids, id)) {
        int p = k++ % size;
        if (p >= first && p < first + count && idset_set (ids, id) < 0) {
            idset_destroy (ids);
            return NULL;
        }
    }
    s = idset_encode (ids, IDSET_FLAG_RANGE);
    idset_destroy (ids);
    return s;
}

/* Return a slot object for group `v` with `ntasks` tasks, with keys
 * common to slotmap_slots_json() and slotmap_task_slot_json().
 */
static json_t *group_json (struct group_view *v, int ntasks)
{
    struct idset *cores = idset_create (0, IDSET_FLAG_AUTOGROW);
    struct idset *gpus = idset_create (0, IDSET_FLAG_AUTOGROW);
    char *c = NULL;
    char *u = NULL;
    json_t *o = NULL;

    if (cores
        && gpus
        && idset_add_first (cores, v->cores, v->ncores) == 0
        && idset_add_first (gpus, v->gpus, v->ngpus) == 0
        && (c = idset_encode (cores, IDSET_FLAG_RANGE))
        && (u = idset_encode (gpus, IDSET_FLAG_RANGE)))
        o = json_pack ("{s:s s:i s:i s:s s:s}",
                       "label", v->label,
                       "count", v->count,
                       "ntasks", ntasks,
                       "cores", c,
                       "gpus", u);
    idset_destroy (cores);
    idset_destroy (gpus);
    free (c);
    free (u);
    return o;
}

json_t *slotmap_slots_json (struct slotmap *sm, int nodeid)
{
    struct rankinfo *ri;
    const struct idset *taskids = NULL;
    json_t *a;
    int size;
    int first = 0;

    if (!sm || nodeid < 0 || nodeid >= sm->nranks) {
        errno = EINVAL;
        return NULL;
    }
    ri = &sm->ranks[nodeid];
    size = rank_size (sm, ri);
    if (ri->ntasks > 0 && sm->map)
        taskids = taskmap_taskids (sm->map, nodeid);
    if (!(a = json_array ()))
        goto nomem;
    for (int j = 0; j < rank_ngroups (sm, ri); j++) {
        struct group_view v;
        char *ids;
        json_t *o = NULL;

        rank_group (sm, ri, j, &v);
        if ((ids = group_taskids (taskids, size, first, v.size)))
            o = group_json (&v, tasks_in_range (ri->ntasks,
                                                size,
                                                first,
                                                v.size));
        first += v.size;
        if (!o
            || json_object_set_new (o, "taskids", json_string (ids)) < 0) {
            json_decref (o);
            free (ids);
            goto nomem;
        }
        free (ids);
        if (json_array_append_new (a, o) < 0)
            goto nomem;
    }
    return a;
nomem:
    json_decref (a);
    errno = ENOMEM;
    return NULL;
}

json_t *slotmap_task_slot_json (struct slotmap *sm, int nodeid, int k)
{
    struct rankinfo *ri;
    json_t *o;
    int size;
    int p;
    int first = 0;

    if (!sm || nodeid < 0 || nodeid >= sm->nranks || k < 0) {
        errno = EINVAL;
        return NULL;
    }
    ri = &sm->ranks[nodeid];
    if ((size = rank_size (sm, ri)) == 0 || k >= ri->ntasks) {
        errno = ENOENT;
        return NULL;
    }
    /* The task at position k among the tasks of its rank is at position
     * p = k % size, and thus in the group that holds that position. Its
     * index among the tasks of the group is the number of earlier tasks
     * of the rank in the group.
     */
    p = k % size;
    for (int j = 0; j < rank_ngroups (sm, ri); j++) {
        struct group_view v;

        rank_group (sm, ri, j, &v);
        if (p >= first + v.size) {
            first += v.size;
            continue;
        }
        if (!(o = group_json (&v, tasks_in_range (ri->ntasks,
                                                  size,
                                                  first,
                                                  v.size)))
            || json_object_set_new (o, "id", json_integer (j)) < 0
            || json_object_set_new (o,
                                    "task_index",
                                    json_integer (tasks_in_range (k,
                                                                  size,
                                                                  first,
                                                                  v.size))) < 0) {
            json_decref (o);
            errno = ENOMEM;
            return NULL;
        }
        return o;
    }
    errno = ENOENT;
    return NULL;
}

/*
 * vi:tabstop=4 shiftwidth=4 expandtab
 */
