/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

#if HAVE_CONFIG_H
#include "config.h"
#endif
#include <string.h>
#include <errno.h>
#include <jansson.h>
#include <flux/taskmap.h>
#include <flux/idset.h>

#include "ccan/str/str.h"

#include "slotmap.h"

#include "src/common/libtap/tap.h"

/* RFC 20 example 2
 */
static const char *R_example2 =
"{\"version\": 1, \"execution\": {"
"  \"R_lite\": ["
"    {\"rank\": \"0-1\","
"     \"children\": {\"core\": \"0-7\", \"gpu\": \"0\"},"
"     \"slots\": ["
"       {\"label\": \"cpu\", \"count\": 1, \"core\": \"0-3\"},"
"       {\"label\": \"gpu\","
"        \"count\": 1, \"core\": \"4-7\", \"gpu\": \"0\"}]},"
"    {\"rank\": \"2-3\","
"     \"children\": {\"core\": \"0-3\"},"
"     \"slots\": [{\"label\": \"cpu\", \"count\": 1, \"core\": \"0-3\"}]}"
"  ],"
"  \"nodelist\": [\"host[0-3]\"],"
"  \"nslots\": 6, \"starttime\": 0, \"expiration\": 0}}";

/* Uneven slots: 3 slots on rank 0, 1 slot on rank 1
 */
static const char *R_uneven =
"{\"version\": 1, \"execution\": {"
"  \"R_lite\": ["
"    {\"rank\": \"0\","
"     \"children\": {\"core\": \"0-5\"},"
"     \"slots\": [{\"label\": \"task\", \"count\": 3, \"core\": \"0-5\"}]},"
"    {\"rank\": \"1\","
"     \"children\": {\"core\": \"0-1\"},"
"     \"slots\": [{\"label\": \"task\", \"count\": 1, \"core\": \"0-1\"}]}"
"  ]}}";

static const char *R_noslots =
"{\"version\": 1, \"execution\": {"
"  \"R_lite\": ["
"    {\"rank\": \"0-3\", \"children\": {\"core\": \"0-3\"}},"
"    {\"rank\": \"4-7\", \"children\": {\"core\": \"0\"}}"
"  ]}}";

struct bad_input {
    const char *desc;
    const char *R;
    const char *errmsg;
};

static struct bad_input bad_inputs[] = {
    {
        "slots not in all entries",
        "{\"version\": 1, \"execution\": {\"R_lite\": ["
        " {\"rank\": \"0\", \"children\": {\"core\": \"0-1\"},"
        "  \"slots\": [{\"label\": \"task\","
        "               \"count\": 1, \"core\": \"0-1\"}]},"
        " {\"rank\": \"1\", \"children\": {\"core\": \"0-1\"}}]}}",
        "slots must be present in all R_lite entries or none",
    },
    {
        "slot count of zero",
        "{\"version\": 1, \"execution\": {\"R_lite\": ["
        " {\"rank\": \"0\", \"children\": {\"core\": \"0-1\"},"
        "  \"slots\": [{\"label\": \"task\","
        "               \"count\": 0, \"core\": \"0-1\"}]}]}}",
        "rank 0: slots[0] (task).count must be > 0",
    },
    {
        "slot label missing",
        "{\"version\": 1, \"execution\": {\"R_lite\": ["
        " {\"rank\": \"0\", \"children\": {\"core\": \"0-1\"},"
        "  \"slots\": [{\"count\": 1, \"core\": \"0-1\"}]}]}}",
        "rank 0: slots[0].label must be a string",
    },
    {
        "slot count missing",
        "{\"version\": 1, \"execution\": {\"R_lite\": ["
        " {\"rank\": \"0\", \"children\": {\"core\": \"0-1\"},"
        "  \"slots\": [{\"label\": \"task\", \"core\": \"0-1\"}]}]}}",
        "rank 0: slots[0] (task).count must be > 0",
    },
    {
        "cores not divisible by count",
        "{\"version\": 1, \"execution\": {\"R_lite\": ["
        " {\"rank\": \"0\", \"children\": {\"core\": \"0-4\"},"
        "  \"slots\": [{\"label\": \"task\","
        "               \"count\": 2, \"core\": \"0-4\"}]}]}}",
        "rank 0: slots[0] (task).core not divisible by count",
    },
    {
        "slot core not in children",
        "{\"version\": 1, \"execution\": {\"R_lite\": ["
        " {\"rank\": \"0\", \"children\": {\"core\": \"0-3\"},"
        "  \"slots\": [{\"label\": \"task\","
        "               \"count\": 1, \"core\": \"0-4\"}]}]}}",
        "rank 0: slots[0] (task).core not in children.core",
    },
    {
        "core in multiple slots",
        "{\"version\": 1, \"execution\": {\"R_lite\": ["
        " {\"rank\": \"0\", \"children\": {\"core\": \"0-3\"},"
        "  \"slots\": [{\"label\": \"a\", \"count\": 1, \"core\": \"0-2\"},"
        "             {\"label\": \"b\", \"count\": 1, \"core\": \"2-3\"}]}]}}",
        "rank 0: slots[1] (b).core overlaps another slot",
    },
    {
        "slot resource type not in children",
        "{\"version\": 1, \"execution\": {\"R_lite\": ["
        " {\"rank\": \"0\", \"children\": {\"core\": \"0-3\"},"
        "  \"slots\": [{\"label\": \"task\", \"count\": 1, \"core\": \"0-3\","
        "                        \"gpu\": \"0\"}]}]}}",
        "rank 0: slots[0] (task).gpu not in children",
    },
    {
        "gpus not divisible by count",
        "{\"version\": 1, \"execution\": {\"R_lite\": ["
        " {\"rank\": \"0\", \"children\": {\"core\": \"0-3\", \"gpu\": \"0\"},"
        "  \"slots\": [{\"label\": \"task\","
        "               \"count\": 2, \"core\": \"0-3\", \"gpu\": \"0\"}]}]}}",
        "rank 0: slots[0] (task).gpu not divisible by count",
    },
    {
        "rank in multiple entries with slots",
        "{\"version\": 1, \"execution\": {\"R_lite\": ["
        " {\"rank\": \"0-1\", \"children\": {\"core\": \"0-1\"},"
        "  \"slots\": [{\"label\": \"task\","
        "               \"count\": 1, \"core\": \"0-1\"}]},"
        " {\"rank\": \"1\", \"children\": {\"core\": \"2-3\"},"
        "  \"slots\": [{\"label\": \"task\","
        "               \"count\": 1, \"core\": \"2-3\"}]}]}}",
        "rank 1 appears in multiple R_lite entries",
    },
    {
        "nslots mismatch",
        "{\"version\": 1, \"execution\": {\"nslots\": 3, \"R_lite\": ["
        " {\"rank\": \"0-1\", \"children\": {\"core\": \"0-1\"},"
        "  \"slots\": [{\"label\": \"task\","
        "               \"count\": 1, \"core\": \"0-1\"}]}]}}",
        "sum of slot counts (2) does not equal nslots (3)",
    },
    {
        "nslots mismatch with empty slots",
        "{\"version\": 1, \"execution\": {\"nslots\": 2, \"R_lite\": ["
        " {\"rank\": \"0-1\", \"children\": {\"core\": \"0-1\"},"
        "  \"slots\": []}]}}",
        "sum of slot counts (0) does not equal nslots (2)",
    },
    {
        "slots not an array",
        "{\"version\": 1, \"execution\": {\"R_lite\": ["
        " {\"rank\": \"0\", \"children\": {\"core\": \"0-1\"},"
        "  \"slots\": {}}]}}",
        "rank 0: slots must be an array",
    },
    {
        "rank in multiple entries",
        "{\"version\": 1, \"execution\": {\"R_lite\": ["
        " {\"rank\": \"0-1\", \"children\": {\"core\": \"0-1\"}},"
        " {\"rank\": \"1\", \"children\": {\"core\": \"2-3\"}}]}}",
        "rank 1 appears in multiple R_lite entries",
    },
    {
        "invalid slot core idset",
        "{\"version\": 1, \"execution\": {\"R_lite\": ["
        " {\"rank\": \"0\", \"children\": {\"core\": \"0-1\"},"
        "  \"slots\": [{\"label\": \"task\","
        "               \"count\": 1, \"core\": \"foo\"}]}]}}",
        "rank 0: invalid slots[0] (task).core",
    },
    {
        "invalid children idset",
        "{\"version\": 1, \"execution\": {\"R_lite\": ["
        " {\"rank\": \"0\", \"children\": {\"core\": \"foo\"}}]}}",
        "rank 0: invalid core or gpu idset",
    },
    {
        "invalid rank idset",
        "{\"version\": 1, \"execution\": {\"R_lite\": ["
        " {\"rank\": \"foo\", \"children\": {\"core\": \"0\"}}]}}",
        "invalid rank idset foo",
    },
    {
        "children missing core",
        "{\"version\": 1, \"execution\": {\"R_lite\": ["
        " {\"rank\": \"0\", \"children\": {\"gpu\": \"0\"}}]}}",
        "rank 0: Object item not found: core",
    },
    {
        "R_lite is not an array",
        "{\"version\": 1, \"execution\": {\"R_lite\": {}}}",
        "R_lite is not an array",
    },
    {
        "invalid version",
        "{\"version\": 2, \"execution\": {\"R_lite\": []}}",
        "unsupported R version 2",
    },
    {
        "slot count exceeds cores",
        "{\"version\": 1, \"execution\": {\"R_lite\": ["
        " {\"rank\": \"0\", \"children\": {\"core\": \"0-1\"},"
        "  \"slots\": [{\"label\": \"task\","
        "               \"count\": 3, \"core\": \"0-1\"}]}]}}",
        "rank 0: slots[0] (task).count exceeds its cores",
    },

    {
        "too many slots",
        "{\"version\": 1, \"execution\": {\"R_lite\": ["
        " {\"rank\": \"0-65535\", \"children\": {\"core\": \"0-65535\"},"
        "  \"slots\": [{\"label\": \"task\", \"count\": 65536,"
        "                        \"core\": \"0-65535\"}]}]}}",
        "too many slots in R",
    },
    { NULL, NULL, NULL },
};

/* Return a NULL terminated array of one label
 */
#define LABELS(l) ((const char *[]){ (l), NULL })

static struct slotmap *create (const char *s, flux_error_t *errp)
{
    json_t *R = json_loads (s, 0, NULL);
    struct slotmap *sm = slotmap_create (R, errp);
    json_decref (R);
    return sm;
}

static int nodes_used (struct slotmap *sm)
{
    int count = 0;
    for (int i = 0; i < slotmap_total_nodes (sm); i++) {
        struct slotmap_rankinfo ri;
        if (slotmap_get_nth (sm, i, &ri) == 0 && ri.ntasks > 0)
            count++;
    }
    return count;
}

/* Check rank `nodeid` has `ntasks` tasks, `ngroups` slot groups, and
 * resources `cores` and `gpus`.
 */
static void check_rank (struct slotmap *sm,
                        int nodeid,
                        int ntasks,
                        int ngroups,
                        const char *cores,
                        const char *gpus)
{
    struct slotmap_rankinfo ri;
    ok (slotmap_get_nth (sm, nodeid, &ri) == 0,
        "slotmap_get_nth %d works",
        nodeid);
    ok (ri.ntasks == ntasks,
        "nodeid %d: ntasks=%d (expected %d)",
        nodeid,
        ri.ntasks,
        ntasks);
    json_t *groups = slotmap_slots_json (sm, nodeid);
    ok (json_array_size (groups) == ngroups,
        "nodeid %d: ngroups=%zu (expected %d)",
        nodeid,
        json_array_size (groups),
        ngroups);
    json_decref (groups);
    char *c = slotmap_cores (sm, nodeid);
    char *g = slotmap_gpus (sm, nodeid);
    is (c, cores, "nodeid %d: cores=%s", nodeid, c);
    is (g, gpus, "nodeid %d: gpus=%s", nodeid, g);
    free (c);
    free (g);
}

/* Check that slot group `index` of rank `nodeid` has `label`, `count`
 * slots, `ntasks` tasks, and resources `cores` and `gpus`.
 */
static void check_group (struct slotmap *sm,
                         int nodeid,
                         int index,
                         const char *label,
                         int count,
                         int ntasks,
                         const char *cores,
                         const char *gpus)
{
    json_t *groups = slotmap_slots_json (sm, nodeid);
    const char *l = NULL;
    const char *c = NULL;
    const char *g = NULL;
    int n = -1;
    int k = -1;

    ok (groups != NULL
        && json_unpack (json_array_get (groups, index),
                        "{s:s s:i s:i s:s s:s}",
                        "label", &l,
                        "count", &k,
                        "ntasks", &n,
                        "cores", &c,
                        "gpus", &g) == 0,
        "nodeid %d group %d: unpack works",
        nodeid,
        index);
    is (l, label, "nodeid %d group %d: label=%s", nodeid, index, l);
    ok (k == count, "nodeid %d group %d: count=%d", nodeid, index, k);
    ok (n == ntasks, "nodeid %d group %d: ntasks=%d", nodeid, index, n);
    is (c, cores, "nodeid %d group %d: cores=%s", nodeid, index, c);
    is (g, gpus, "nodeid %d group %d: gpus=%s", nodeid, index, g);
    json_decref (groups);
}

static void test_invalid (void)
{
    flux_error_t error;
    struct slotmap_rankinfo ri;
    struct slotmap *sm;

    errno = 0;
    ok (slotmap_create (NULL, &error) == NULL && errno == EINVAL,
        "slotmap_create (NULL) fails with EINVAL");
    errno = 0;
    ok (create ("{}", &error) == NULL && errno == EINVAL,
        "slotmap_create with invalid R fails with EINVAL");

    ok (slotmap_has_slots (NULL) == false
        && slotmap_total_nodes (NULL) == 0
        && slotmap_total_slots (NULL) == 0,
        "accessors handle NULL slotmap");

    if (!(sm = create (R_noslots, &error)))
        BAIL_OUT ("slotmap_create failed: %s", error.text);

    errno = 0;
    ok (slotmap_set_slots_even (sm, NULL, 0, 1, &error) < 0
        && errno == EINVAL,
        "slotmap_set_slots_even nslots=0 fails with EINVAL");
    errno = 0;
    ok (slotmap_set_slots_per_resource (sm, NULL, "socket", &error) < 0
        && errno == EINVAL,
        "slotmap_set_slots_per_resource type=socket fails with EINVAL");
    is (error.text,
        "invalid per-resource type socket",
        "got expected error");
    errno = 0;
    ok (slotmap_distribute (sm, 1, &error) < 0 && errno == ENOENT,
        "slotmap_distribute with no slots fails with ENOENT");
    errno = 0;
    ok (slotmap_get_nth (sm, 8, &ri) < 0 && errno == EINVAL,
        "slotmap_get_nth with invalid nodeid fails with EINVAL");
    errno = 0;
    ok (slotmap_nodeid (sm, 42) < 0 && errno == ENOENT,
        "slotmap_nodeid with unknown rank fails with ENOENT");
    ok (slotmap_nodeid (sm, 7) == 7,
        "slotmap_nodeid works");
    errno = 0;
    ok (slotmap_slots_json (sm, -1) == NULL && errno == EINVAL,
        "slotmap_slots_json with invalid nodeid fails with EINVAL");
    errno = 0;
    ok (slotmap_cores (sm, 8) == NULL && errno == EINVAL,
        "slotmap_cores with invalid nodeid fails with EINVAL");
    errno = 0;
    ok (slotmap_gpus (NULL, 0) == NULL && errno == EINVAL,
        "slotmap_gpus (NULL) fails with EINVAL");
    errno = 0;
    ok (slotmap_children_gpus (sm, 8) == NULL && errno == EINVAL,
        "slotmap_children_gpus with invalid nodeid fails with EINVAL");
    errno = 0;
    ok (slotmap_children_cores (sm, 8) == NULL && errno == EINVAL,
        "slotmap_children_cores with invalid nodeid fails with EINVAL");
    errno = 0;
    ok (slotmap_update_map (sm, NULL) < 0 && errno == EINVAL,
        "slotmap_update_map map=NULL fails with EINVAL");
    errno = 0;
    ok (slotmap_normalize (NULL, 1, 0) < 0 && errno == EINVAL,
        "slotmap_normalize (NULL) fails with EINVAL");
    slotmap_destroy (sm);
}

static void test_bad_slots (void)
{
    for (int i = 0; bad_inputs[i].desc; i++) {
        flux_error_t error;
        struct slotmap *sm;

        error.text[0] = '\0';
        sm = create (bad_inputs[i].R, &error);
        ok (sm == NULL, "%s: slotmap_create fails", bad_inputs[i].desc);
        is (error.text,
            bad_inputs[i].errmsg,
            "%s: got expected error",
            bad_inputs[i].desc);
        slotmap_destroy (sm);
    }
}

static void test_example2 (void)
{
    flux_error_t error;
    struct slotmap *sm;

    if (!(sm = create (R_example2, &error)))
        BAIL_OUT ("slotmap_create failed: %s", error.text);

    ok (slotmap_has_slots (sm), "slotmap_has_slots is true");
    ok (slotmap_total_nodes (sm) == 4, "total nodes is 4");
    ok (slotmap_total_cores (sm) == 24, "total cores is 24");
    ok (slotmap_total_gpus (sm) == 2, "total gpus is 2");
    ok (slotmap_total_slots (sm) == 6, "total slots is 6");
    ok (slotmap_count_slots (sm, NULL) == 6, "6 slots in total");
    ok (slotmap_count_slots (sm, "cpu") == 4, "4 slots with label cpu");
    ok (slotmap_count_slots (sm, "gpu") == 2, "2 slots with label gpu");
    ok (slotmap_count_slots (sm, "foo") == 0, "0 slots with label foo");

    ok (slotmap_distribute (sm, 6, &error) == 0,
        "slotmap_distribute 6 tasks to all slots works");
    ok (slotmap_total_ntasks (sm) == 6, "total ntasks is 6");
    ok (nodes_used (sm) == 4, "4 nodes used");
    check_rank (sm, 0, 2, 2, "0-7", "0");
    check_rank (sm, 1, 2, 2, "0-7", "0");
    check_rank (sm, 2, 1, 1, "0-3", "");
    check_rank (sm, 3, 1, 1, "0-3", "");
    check_group (sm, 0, 0, "cpu", 1, 1, "0-3", "");
    check_group (sm, 0, 1, "gpu", 1, 1, "4-7", "0");

    ok (slotmap_distribute (sm, 2, &error) == 0,
        "slotmap_distribute 2 tasks works");
    ok (nodes_used (sm) == 2, "2 nodes used");
    check_rank (sm, 0, 1, 2, "0-7", "0");
    check_rank (sm, 1, 1, 2, "0-7", "0");
    check_rank (sm, 2, 0, 1, "0-3", "");
    check_group (sm, 0, 0, "cpu", 1, 1, "0-3", "");
    check_group (sm, 0, 1, "gpu", 1, 0, "4-7", "0");

    ok (slotmap_normalize (sm, 0, 0) == 0, "slotmap_normalize works");
    check_rank (sm, 0, 1, 1, "0-3", "");
    check_rank (sm, 2, 0, 0, "", "");

    slotmap_destroy (sm);
}

/* RFC 20 example 2 with the slot groups of rank 0-1 in reverse order
 */
static const char *R_example2_reversed =
"{\"version\": 1, \"execution\": {"
"  \"R_lite\": ["
"    {\"rank\": \"0-1\","
"     \"children\": {\"core\": \"0-7\", \"gpu\": \"0\"},"
"     \"slots\": ["
"       {\"label\": \"gpu\", \"count\": 1, \"core\": \"4-7\", \"gpu\": \"0\"},"
"       {\"label\": \"cpu\", \"count\": 1, \"core\": \"0-3\"}]},"
"    {\"rank\": \"2-3\","
"     \"children\": {\"core\": \"0-3\"},"
"     \"slots\": [{\"label\": \"cpu\", \"count\": 1, \"core\": \"0-3\"}]}"
"  ],"
"  \"nodelist\": [\"host[0-3]\"],"
"  \"nslots\": 6, \"starttime\": 0, \"expiration\": 0}}";

static void test_slot_order (void)
{
    flux_error_t error;
    struct slotmap *sm;

    if (!(sm = create (R_example2_reversed, &error)))
        BAIL_OUT ("slotmap_create failed: %s", error.text);
    check_group (sm, 0, 0, "cpu", 1, 0, "0-3", "");
    check_group (sm, 0, 1, "gpu", 1, 0, "4-7", "0");
    ok (slotmap_distribute (sm, 2, &error) == 0,
        "slotmap_distribute 2 tasks works");
    check_group (sm, 0, 0, "cpu", 1, 1, "0-3", "");
    check_group (sm, 0, 1, "gpu", 1, 0, "4-7", "0");
    slotmap_destroy (sm);
}

/* Find the label of a slot group that is not a jobspec task slot label.
 */
static void test_labels (void)
{
    flux_error_t error;
    struct slotmap *sm;
    const char *labels[] = { "gpu", "cpu", "unused", NULL };

    if (!(sm = create (R_example2, &error)))
        BAIL_OUT ("slotmap_create failed: %s", error.text);

    is (slotmap_unknown_label (sm, labels),
        NULL,
        "no unknown label with labels gpu, cpu, or unused");
    is (slotmap_unknown_label (sm, LABELS ("cpu")),
        "gpu",
        "gpu is an unknown label with labels cpu");
    slotmap_destroy (sm);
}

static void test_uneven (void)
{
    flux_error_t error;
    struct slotmap *sm;

    if (!(sm = create (R_uneven, &error)))
        BAIL_OUT ("slotmap_create failed: %s", error.text);

    ok (slotmap_total_slots (sm) == 4,
        "total slots is 4 (no nslots in R)");

    /* A group with a count > 1 is reported once, with all of its cores
     */
    check_group (sm, 0, 0, "task", 3, 0, "0-5", "");

    ok (slotmap_distribute (sm, 4, &error) == 0,
        "slotmap_distribute 4 tasks works");
    check_rank (sm, 0, 3, 1, "0-5", "");
    check_rank (sm, 1, 1, 1, "0-1", "");
    check_group (sm, 0, 0, "task", 3, 3, "0-5", "");

    /* Fewer tasks than slots: round-robin, most slots first.
     */
    ok (slotmap_distribute (sm, 3, &error) == 0,
        "slotmap_distribute 3 tasks works");
    check_rank (sm, 0, 2, 1, "0-5", "");
    check_rank (sm, 1, 1, 1, "0-1", "");

    /* #7174 quirk: normalize keeps all resources of a group with tasks
     * (see test_normalize_groups()).
     */
    ok (slotmap_normalize (sm, 0, 0) == 0, "slotmap_normalize works");
    check_rank (sm, 0, 2, 1, "0-5", "");
    check_rank (sm, 1, 1, 1, "0-1", "");

    /* Oversubscribe slots
     */
    ok (slotmap_distribute (sm, 6, &error) == 0,
        "slotmap_distribute 6 tasks works");
    check_rank (sm, 0, 4, 1, "0-5", "");
    check_rank (sm, 1, 2, 1, "0-1", "");
    check_group (sm, 0, 0, "task", 3, 4, "0-5", "");

    slotmap_destroy (sm);
}

/* These tests are only for the jobspec v1 #7174 quirk, the only use of
 * slotmap_normalize(): with -N2 -n3, the scheduler allocates 2 slots per
 * node, so rank 1 has a slot with no task, and the shell normalizes so
 * each task gets the same resources. With slots in R, normalize drops a
 * group that holds no task, but keeps all of a group that holds one, so
 * the result depends on how the scheduler grouped the slots. Schedulers
 * emit slots for such jobs only in testing today (sched-simple's slots
 * option), so a merged group is not reduced.
 */
static void test_normalize_groups (void)
{
    flux_error_t error;
    struct slotmap *sm;
    const char *R_merged =
"{\"version\": 1, \"execution\": {"
"  \"R_lite\": [{\"rank\": \"0-1\","
"     \"children\": {\"core\": \"0-1\"},"
"     \"slots\": [{\"label\": \"task\", \"count\": 2, \"core\": \"0-1\"}]}"
"  ]}}";
    const char *R_split =
"{\"version\": 1, \"execution\": {"
"  \"R_lite\": [{\"rank\": \"0-1\","
"     \"children\": {\"core\": \"0-1\"},"
"     \"slots\": [{\"label\": \"task\", \"count\": 1, \"core\": \"0\"},"
"                 {\"label\": \"task\", \"count\": 1, \"core\": \"1\"}]}"
"  ]}}";

    /* One group with both slots: the task on rank 1 keeps both cores.
     */
    if (!(sm = create (R_merged, &error)))
        BAIL_OUT ("slotmap_create failed: %s", error.text);
    ok (slotmap_distribute (sm, 3, &error) == 0,
        "merged: slotmap_distribute 3 tasks works");
    ok (slotmap_normalize (sm, 0, 0) == 0,
        "merged: slotmap_normalize works");
    check_rank (sm, 0, 2, 1, "0-1", "");
    check_rank (sm, 1, 1, 1, "0-1", "");
    slotmap_destroy (sm);

    /* One group per slot: the group without a task on rank 1 is dropped,
     * so its task gets one core, as without slots in R.
     */
    if (!(sm = create (R_split, &error)))
        BAIL_OUT ("slotmap_create failed: %s", error.text);
    ok (slotmap_distribute (sm, 3, &error) == 0,
        "split: slotmap_distribute 3 tasks works");
    ok (slotmap_normalize (sm, 0, 0) == 0,
        "split: slotmap_normalize works");
    check_rank (sm, 0, 2, 2, "0-1", "");
    check_rank (sm, 1, 1, 1, "0", "");
    slotmap_destroy (sm);
}

static void test_even (void)
{
    flux_error_t error;
    struct slotmap *sm;

    if (!(sm = create (R_noslots, &error)))
        BAIL_OUT ("slotmap_create failed: %s", error.text);

    ok (!slotmap_has_slots (sm), "slotmap_has_slots is false");
    ok (slotmap_total_slots (sm) == 0, "total slots is 0");
    ok (slotmap_count_slots (sm, NULL) == 0, "no slots exist yet");

    ok (slotmap_set_slots_even (sm, NULL, 9, 0, &error) == 0,
        "slotmap_set_slots_even 9 slots works");
    ok (!slotmap_has_slots (sm), "slotmap_has_slots is still false");
    ok (slotmap_count_slots (sm, "task") == 9, "9 slots created");
    ok (slotmap_distribute (sm, 9, &error) == 0,
        "slotmap_distribute 9 tasks works");
    check_rank (sm, 0, 2, 1, "0-3", "");
    check_rank (sm, 1, 1, 1, "0-3", "");
    check_rank (sm, 4, 1, 1, "0", "");
    /* Synthesized slots are one group per rank with all of its cores.
     * Slot size is limited by the smallest rank (1 core), so 2 slots fit
     * on ranks with 4 cores before the 1 core ranks.
     */
    check_group (sm, 0, 0, "task", 2, 2, "0-3", "");

    ok (slotmap_set_slots_even (sm, NULL, 4, 4, &error) == 0,
        "slotmap_set_slots_even 4 slots of 4 cores works");
    ok (slotmap_distribute (sm, 4, &error) == 0,
        "slotmap_distribute 4 tasks works");
    ok (nodes_used (sm) == 4, "4 nodes used");
    check_rank (sm, 3, 1, 1, "0-3", "");
    check_rank (sm, 4, 0, 0, "0", "");

    ok (slotmap_set_slots_per_resource (sm, NULL, "core", &error) == 0,
        "slotmap_set_slots_per_resource core works");
    ok (slotmap_count_slots (sm, NULL) == 20, "20 slots created");
    ok (slotmap_distribute (sm, 40, &error) == 0,
        "slotmap_distribute 40 tasks works");
    check_rank (sm, 0, 8, 1, "0-3", "");
    check_rank (sm, 7, 2, 1, "0", "");
    check_group (sm, 0, 0, "task", 4, 8, "0-3", "");

    ok (slotmap_set_slots_per_resource (sm, NULL, "node", &error) == 0,
        "slotmap_set_slots_per_resource node works");
    ok (slotmap_count_slots (sm, NULL) == 8, "8 slots created");
    ok (slotmap_distribute (sm, 8, &error) == 0,
        "slotmap_distribute 8 tasks works");
    check_rank (sm, 0, 1, 1, "0-3", "");
    check_rank (sm, 7, 1, 1, "0", "");

    /* #7174 quirk: without slots in R, normalize keeps cores_per_task
     * cores per task, as rcalc did.
     */
    ok (slotmap_distribute (sm, 4, &error) == 0,
        "slotmap_distribute 4 tasks works");
    ok (slotmap_normalize (sm, 2, 0) == 0,
        "slotmap_normalize 2 cores per task works");
    check_rank (sm, 0, 1, 1, "0-1", "");
    check_group (sm, 0, 0, "task", 1, 1, "0-1", "");
    check_rank (sm, 4, 0, 0, "", "");

    slotmap_destroy (sm);
}

static void test_update_map (void)
{
    flux_error_t error;
    struct slotmap *sm;
    struct taskmap *map;

    if (!(sm = create (R_uneven, &error)))
        BAIL_OUT ("slotmap_create failed: %s", error.text);
    if (slotmap_distribute (sm, 4, &error) < 0)
        BAIL_OUT ("slotmap_distribute failed: %s", error.text);

    if (!(map = taskmap_decode ("[[0,1,1,1],[1,1,3,1]]", NULL)))
        BAIL_OUT ("taskmap_decode failed");
    ok (slotmap_update_map (sm, map) == 0, "slotmap_update_map works");
    ok (slotmap_total_ntasks (sm) == 4, "total ntasks is 4");
    check_rank (sm, 0, 1, 1, "0-5", "");
    check_rank (sm, 1, 3, 1, "0-1", "");
    check_group (sm, 0, 0, "task", 3, 1, "0-5", "");
    check_group (sm, 1, 0, "task", 1, 3, "0-1", "");

    errno = 0;
    ok (slotmap_update_map (sm, NULL) < 0 && errno == EINVAL,
        "slotmap_update_map (NULL) fails with EINVAL");

    taskmap_destroy (map);
    slotmap_destroy (sm);
}

/* Create a block taskmap from the current task counts in `sm`
 */
static struct taskmap *map_from_slotmap (struct slotmap *sm)
{
    struct taskmap *map = taskmap_create ();
    if (!map)
        BAIL_OUT ("taskmap_create failed");
    for (int i = 0; i < slotmap_total_nodes (sm); i++) {
        struct slotmap_rankinfo ri;
        if (slotmap_get_nth (sm, i, &ri) < 0)
            BAIL_OUT ("slotmap_get_nth %d failed", i);
        if (ri.ntasks > 0 && taskmap_append (map, i, 1, ri.ntasks) < 0)
            BAIL_OUT ("failed to create taskmap for nodeid %d", i);
    }
    return map;
}

/* The taskmap last given to slotmap_update_map(), to find the rank and
 * local id of a task in check_task().
 */
static struct taskmap *current_map;

static void update_map (struct slotmap *sm, const char *s)
{
    struct taskmap *map;
    flux_error_t error;

    if (s) {
        if (!(map = taskmap_decode (s, &error)))
            BAIL_OUT ("taskmap_decode %s: %s", s, error.text);
    }
    else
        map = map_from_slotmap (sm);
    ok (slotmap_update_map (sm, map) == 0,
        "slotmap_update_map %s works",
        s ? s : "(block)");
    taskmap_destroy (current_map);
    current_map = map;
}

/* Return the slot object of task `taskid` from the rank and local id of
 * the task in the current taskmap.
 */
static json_t *task_slot (struct slotmap *sm, int taskid)
{
    const struct idset *ids;
    int nodeid;
    int index = 0;

    if (!current_map
        || (nodeid = taskmap_nodeid (current_map, taskid)) < 0
        || !(ids = taskmap_taskids (current_map, nodeid)))
        return NULL;
    for (unsigned int id = idset_first (ids);
         id != (unsigned int) taskid;
         id = idset_next (ids, id))
        index++;
    return slotmap_task_slot_json (sm, nodeid, index);
}

/* Return true if group `id` of some rank in slotmap_slots_json() has task
 * `taskid` and the label and cores of task slot `o`.
 */
static bool rank_slot_has_task (struct slotmap *sm,
                                int id,
                                int taskid,
                                json_t *o)
{
    bool found = false;

    for (int i = 0; i < slotmap_total_nodes (sm) && !found; i++) {
        json_t *slots = slotmap_slots_json (sm, i);
        json_t *slot = json_array_get (slots, id);
        const char *taskids;
        struct idset *ids;

        if (slot
            && json_unpack (slot, "{s:s}", "taskids", &taskids) == 0
            && (ids = idset_decode (taskids))) {
            found = idset_test (ids, taskid)
                    && json_equal (json_object_get (slot, "label"),
                                   json_object_get (o, "label"))
                    && json_equal (json_object_get (slot, "cores"),
                                   json_object_get (o, "cores"));
            idset_destroy (ids);
        }
        json_decref (slots);
    }
    return found;
}

static void check_task (struct slotmap *sm,
                        int taskid,
                        const char *label,
                        int ntasks,
                        int index,
                        const char *cores,
                        const char *gpus)
{
    json_t *o = task_slot (sm, taskid);
    const char *l = "";
    const char *c = "";
    const char *g = "";
    int n = -1;
    int i = -1;
    int id = -1;

    if (!o
        || json_unpack (o,
                        "{s:i s:s s:i s:i s:s s:s}",
                        "id", &id,
                        "label", &l,
                        "ntasks", &n,
                        "task_index", &i,
                        "cores", &c,
                        "gpus", &g) < 0) {
        fail ("task %d: slotmap_task_slot_json failed", taskid);
        json_decref (o);
        return;
    }
    ok (streq (l, label)
        && n == ntasks
        && i == index
        && streq (c, cores)
        && streq (g, gpus),
        "task %d: label=%s ntasks=%d task_index=%d cores=%s gpus=%s",
        taskid,
        l,
        n,
        i,
        c,
        g);
    ok (rank_slot_has_task (sm, id, taskid, o),
        "task %d: rank slot %d has the task",
        taskid,
        id);
    json_decref (o);
}

static void check_group_taskids (struct slotmap *sm,
                                 int nodeid,
                                 int index,
                                 const char *expected)
{
    json_t *groups = slotmap_slots_json (sm, nodeid);
    const char *taskids = NULL;

    ok (groups != NULL
        && json_unpack (json_array_get (groups, index),
                        "{s:s}",
                        "taskids", &taskids) == 0,
        "nodeid %d group %d: unpack taskids works",
        nodeid,
        index);
    is (taskids,
        expected,
        "nodeid %d group %d: taskids=%s",
        nodeid,
        index,
        taskids);
    json_decref (groups);
}

static void test_task_slot_invalid (void)
{
    flux_error_t error;
    struct slotmap *sm;

    if (!(sm = create (R_example2, &error)))
        BAIL_OUT ("slotmap_create failed: %s", error.text);

    errno = 0;
    ok (slotmap_task_slot_json (NULL, 0, 0) == NULL && errno == EINVAL,
        "slotmap_task_slot_json sm=NULL fails with EINVAL");
    errno = 0;
    ok (slotmap_task_slot_json (sm, 4, 0) == NULL && errno == EINVAL,
        "slotmap_task_slot_json with invalid nodeid fails with EINVAL");
    errno = 0;
    ok (slotmap_task_slot_json (sm, 0, -1) == NULL && errno == EINVAL,
        "slotmap_task_slot_json index=-1 fails with EINVAL");
    errno = 0;
    ok (slotmap_task_slot_json (sm, 0, 0) == NULL && errno == ENOENT,
        "slotmap_task_slot_json before slotmap_distribute fails with ENOENT");
    check_group_taskids (sm, 0, 0, "");

    if (slotmap_distribute (sm, 6, &error) < 0)
        BAIL_OUT ("slotmap_distribute failed: %s", error.text);
    update_map (sm, NULL);
    errno = 0;
    ok (slotmap_task_slot_json (sm, 0, 2) == NULL && errno == ENOENT,
        "slotmap_task_slot_json with index >= ntasks fails with ENOENT");

    slotmap_destroy (sm);
}

static void test_task_slot_example2 (void)
{
    flux_error_t error;
    struct slotmap *sm;

    if (!(sm = create (R_example2, &error)))
        BAIL_OUT ("slotmap_create failed: %s", error.text);

    /* All slots: one task per slot
     */
    if (slotmap_distribute (sm, 6, &error) < 0)
        BAIL_OUT ("slotmap_distribute failed: %s", error.text);
    update_map (sm, NULL);
    check_task (sm, 0, "cpu", 1, 0, "0-3", "");
    check_task (sm, 1, "gpu", 1, 0, "4-7", "0");
    check_task (sm, 2, "cpu", 1, 0, "0-3", "");
    check_task (sm, 3, "gpu", 1, 0, "4-7", "0");
    check_task (sm, 4, "cpu", 1, 0, "0-3", "");
    check_task (sm, 5, "cpu", 1, 0, "0-3", "");
    check_group_taskids (sm, 0, 0, "0");
    check_group_taskids (sm, 0, 1, "1");
    check_group_taskids (sm, 3, 0, "5");

    /* Fewer tasks than slots: the first slot of each rank gets a task
     */
    if (slotmap_distribute (sm, 2, &error) < 0)
        BAIL_OUT ("slotmap_distribute failed: %s", error.text);
    update_map (sm, NULL);
    check_task (sm, 0, "cpu", 1, 0, "0-3", "");
    check_task (sm, 1, "cpu", 1, 0, "0-3", "");
    check_group_taskids (sm, 0, 0, "0");
    check_group_taskids (sm, 0, 1, "");
    check_group_taskids (sm, 2, 0, "");

    /* A taskmap may place tasks on other ranks
     */
    update_map (sm, "[[0,1,1,1],[2,1,1,1]]");
    check_task (sm, 0, "cpu", 1, 0, "0-3", "");
    check_task (sm, 1, "cpu", 1, 0, "0-3", "");

    slotmap_destroy (sm);
}

/* Tasks per slot differ by label, e.g. for MPMD with a jobspec task per
 * label: one task per cpu slot, and 3 per gpu slot.
 */
static void test_per_slot (void)
{
    flux_error_t error;
    struct slotmap *sm;

    if (!(sm = create (R_example2, &error)))
        BAIL_OUT ("slotmap_create failed: %s", error.text);
    errno = 0;
    ok (slotmap_set_per_slot (sm, "gpu", 0) < 0 && errno == EINVAL,
        "slotmap_set_per_slot n=0 fails with EINVAL");
    ok (slotmap_set_per_slot (sm, "gpu", 3) == 0,
        "slotmap_set_per_slot gpu 3 works");
    ok (slotmap_distribute (sm, 10, &error) == 0,
        "slotmap_distribute 10 tasks works");
    check_rank (sm, 0, 4, 2, "0-7", "0");
    check_rank (sm, 1, 4, 2, "0-7", "0");
    check_rank (sm, 2, 1, 1, "0-3", "");
    check_rank (sm, 3, 1, 1, "0-3", "");
    update_map (sm, NULL);
    check_task (sm, 0, "cpu", 1, 0, "0-3", "");
    check_task (sm, 1, "gpu", 3, 0, "4-7", "0");
    check_task (sm, 3, "gpu", 3, 2, "4-7", "0");
    check_task (sm, 8, "cpu", 1, 0, "0-3", "");
    check_group_taskids (sm, 0, 1, "1-3");

    /* Extra tasks oversubscribe the slots in the same order
     */
    ok (slotmap_distribute (sm, 20, &error) == 0,
        "slotmap_distribute 20 tasks works");
    check_rank (sm, 0, 8, 2, "0-7", "0");
    check_rank (sm, 2, 2, 1, "0-3", "");
    slotmap_destroy (sm);
}

static void test_task_slot_taskmap (void)
{
    flux_error_t error;
    struct slotmap *sm;

    if (!(sm = create (R_uneven, &error)))
        BAIL_OUT ("slotmap_create failed: %s", error.text);
    if (slotmap_distribute (sm, 4, &error) < 0)
        BAIL_OUT ("slotmap_distribute failed: %s", error.text);

    /* Block taskmap: the 3 tasks of rank 0 share its group of 3 slots,
     * and each task reports the cores of the group.
     */
    update_map (sm, NULL);
    check_task (sm, 0, "task", 3, 0, "0-5", "");
    check_task (sm, 1, "task", 3, 1, "0-5", "");
    check_task (sm, 2, "task", 3, 2, "0-5", "");
    check_task (sm, 3, "task", 1, 0, "0-1", "");
    check_group_taskids (sm, 0, 0, "0-2");

    /* Non-contiguous task ids on a rank are indexed in task id order
     */
    update_map (sm, "[[0,1,1,1],[1,1,1,1],[0,1,2,1]]");
    check_task (sm, 0, "task", 3, 0, "0-5", "");
    check_task (sm, 1, "task", 1, 0, "0-1", "");
    check_task (sm, 2, "task", 3, 1, "0-5", "");
    check_task (sm, 3, "task", 3, 2, "0-5", "");
    check_group_taskids (sm, 0, 0, "0,2-3");

    /* Fewer tasks than slots on a rank
     */
    update_map (sm, "[[0,1,1,1],[1,1,3,1]]");
    check_task (sm, 0, "task", 1, 0, "0-5", "");
    check_task (sm, 1, "task", 3, 0, "0-1", "");
    check_task (sm, 2, "task", 3, 1, "0-1", "");
    check_task (sm, 3, "task", 3, 2, "0-1", "");

    /* Oversubscribed slots: all tasks of a rank share its group
     */
    if (slotmap_distribute (sm, 6, &error) < 0)
        BAIL_OUT ("slotmap_distribute failed: %s", error.text);
    update_map (sm, NULL);
    check_group_taskids (sm, 0, 0, "0-3");
    check_group_taskids (sm, 1, 0, "4-5");
    check_task (sm, 0, "task", 4, 0, "0-5", "");
    check_task (sm, 3, "task", 4, 3, "0-5", "");
    check_task (sm, 5, "task", 2, 1, "0-1", "");

    /* Task counts are taken from a taskmap with repeated blocks, and the
     * groups of tasks are found as tasks alternate between ranks.
     */
    update_map (sm, "[[0,2,2,2]]");
    ok (slotmap_total_ntasks (sm) == 8, "taskmap with repeat has 8 tasks");
    check_rank (sm, 0, 4, 1, "0-5", "");
    check_rank (sm, 1, 4, 1, "0-1", "");
    check_task (sm, 0, "task", 4, 0, "0-5", "");
    check_task (sm, 1, "task", 4, 1, "0-5", "");
    check_task (sm, 4, "task", 4, 2, "0-5", "");
    check_task (sm, 5, "task", 4, 3, "0-5", "");
    check_task (sm, 2, "task", 4, 0, "0-1", "");
    check_task (sm, 7, "task", 4, 3, "0-1", "");
    check_group_taskids (sm, 0, 0, "0-1,4-5");
    check_group_taskids (sm, 1, 0, "2-3,6-7");

    /* A taskmap with more nodes than the slotmap fails
     */
    {
        struct taskmap *map = taskmap_decode ("[[0,3,1,1]]", NULL);
        errno = 0;
        ok (map
            && slotmap_update_map (sm, map) < 0
            && errno == EINVAL,
            "slotmap_update_map with too many nodes fails with EINVAL");
        ok (slotmap_total_ntasks (sm) == 8,
            "slotmap is unchanged after failed slotmap_update_map");
        taskmap_destroy (map);
    }
    update_map (sm, NULL);

    /* Task counts from slotmap_distribute() match the assigned task ids
     * for the block taskmap.
     */
    for (int i = 0; i < slotmap_total_nodes (sm); i++) {
        json_t *slots = slotmap_slots_json (sm, i);
        size_t index;
        json_t *o;
        json_array_foreach (slots, index, o) {
            const char *taskids;
            int ntasks;
            struct idset *ids = NULL;
            if (json_unpack (o,
                             "{s:i s:s}",
                             "ntasks", &ntasks,
                             "taskids", &taskids) < 0
                || !(ids = idset_decode (taskids)))
                BAIL_OUT ("failed to unpack group");
            ok (idset_count (ids) == ntasks,
                "nodeid %d group %zu: %d taskids for %d tasks",
                i,
                index,
                (int) idset_count (ids),
                ntasks);
            idset_destroy (ids);
        }
        json_decref (slots);
    }
    slotmap_destroy (sm);
}

static void test_task_slot_noslots (void)
{
    flux_error_t error;
    struct slotmap *sm;

    if (!(sm = create (R_noslots, &error)))
        BAIL_OUT ("slotmap_create failed: %s", error.text);

    /* Task to slot mapping also works for slots created by the shell
     */
    if (slotmap_set_slots_per_resource (sm, NULL, "node", &error) < 0
        || slotmap_distribute (sm, 16, &error) < 0)
        BAIL_OUT ("failed to distribute tasks: %s", error.text);
    update_map (sm, NULL);
    check_task (sm, 0, "task", 2, 0, "0-3", "");
    check_task (sm, 1, "task", 2, 1, "0-3", "");
    check_task (sm, 15, "task", 2, 1, "0", "");

    /* Replacing slots clears task assignments
     */
    if (slotmap_set_slots_even (sm, NULL, 4, 1, &error) < 0)
        BAIL_OUT ("slotmap_set_slots_even failed: %s", error.text);
    errno = 0;
    ok (slotmap_task_slot_json (sm, 0, 0) == NULL && errno == ENOENT,
        "slotmap_task_slot_json fails after slots are replaced");

    slotmap_destroy (sm);
}

/* Slots spread over two sockets of 2 cores each (0-1 and 2-3), as two
 * groups with the same label and interleaved cores. RFC 20 example 3.
 */
static const char *R_spread =
"{\"version\": 1, \"execution\": {"
"  \"R_lite\": ["
"    {\"rank\": \"0-1\","
"     \"children\": {\"core\": \"0-3\"},"
"     \"slots\": ["
"       {\"label\": \"task\", \"count\": 1, \"core\": \"1,3\"},"
"       {\"label\": \"task\", \"count\": 1, \"core\": \"0,2\"}]}"
"  ],"
"  \"nslots\": 4}}";

static void test_spread (void)
{
    flux_error_t error;
    struct slotmap *sm;

    if (!(sm = create (R_spread, &error)))
        BAIL_OUT ("slotmap_create failed: %s", error.text);
    ok (slotmap_count_slots (sm, "task") == 4,
        "spread: 4 slots with label task");

    ok (slotmap_distribute (sm, 4, &error) == 0,
        "spread: slotmap_distribute 4 tasks works");
    update_map (sm, NULL);
    check_group (sm, 0, 0, "task", 1, 1, "0,2", "");
    check_group (sm, 0, 1, "task", 1, 1, "1,3", "");
    check_task (sm, 0, "task", 1, 0, "0,2", "");
    check_task (sm, 1, "task", 1, 0, "1,3", "");
    check_group_taskids (sm, 0, 0, "0");
    check_group_taskids (sm, 0, 1, "1");

    /* #7174 quirk: with one task per rank, normalize keeps only the cores
     * of the slot with a task, which are not consecutive.
     */
    ok (slotmap_distribute (sm, 2, &error) == 0,
        "spread: slotmap_distribute 2 tasks works");
    update_map (sm, NULL);
    ok (slotmap_normalize (sm, 0, 0) == 0,
        "spread: slotmap_normalize works");
    check_rank (sm, 0, 1, 1, "0,2", "");
    check_group (sm, 0, 0, "task", 1, 1, "0,2", "");

    slotmap_destroy (sm);
}

/* An exclusive allocation of 13 cores and 4 gpus with slots for 2 tasks
 * that use only cores 0-7 and gpus 0-1. Resources in no group are not
 * used (RFC 20).
 */
static const char *R_unused =
"{\"version\": 1, \"execution\": {"
"  \"R_lite\": ["
"    {\"rank\": \"0\","
"     \"children\": {\"core\": \"0-12\", \"gpu\": \"0-3\"},"
"     \"slots\": [{\"label\": \"task\","
"                  \"count\": 2, \"core\": \"0-7\", \"gpu\": \"0-1\"}]}"
"  ],"
"  \"nslots\": 2}}";

/* A rank with no task slots, e.g. a storage node with cores that tasks
 * do not use, has an empty slots array. RFC 20 allows this.
 */
static const char *R_empty_slots =
"{\"version\": 1, \"execution\": {"
"  \"R_lite\": ["
"    {\"rank\": \"0\", \"children\": {\"core\": \"0-3\"},"
"     \"slots\": [{\"label\": \"task\", \"count\": 2, \"core\": \"0-3\"}]},"
"    {\"rank\": \"1\", \"children\": {\"core\": \"0\"}, \"slots\": []}"
"  ],"
"  \"nslots\": 2}}";

/* A slot group with no cores is rejected (RFC 20 MAY).
 */
static const char *R_gpu_only =
"{\"version\": 1, \"execution\": {"
"  \"R_lite\": ["
"    {\"rank\": \"0\", \"children\": {\"core\": \"0-1\", \"gpu\": \"0\"},"
"     \"slots\": [{\"label\": \"cpu\", \"count\": 1, \"core\": \"0-1\"},"
"                {\"label\": \"gpu\", \"count\": 1, \"gpu\": \"0\"}]}"
"  ]}}";

/* An empty core idset is the same as no core key, and is rejected.
 */
static const char *R_gpu_only_empty_core =
"{\"version\": 1, \"execution\": {"
"  \"R_lite\": ["
"    {\"rank\": \"0\", \"children\": {\"core\": \"0-1\", \"gpu\": \"0\"},"
"     \"slots\": [{\"label\": \"cpu\", \"count\": 1, \"core\": \"0-1\"},"
"                {\"label\": \"gpu\", \"count\": 1, \"core\": \"\","
"                 \"gpu\": \"0\"}]}"
"  ]}}";

static void test_empty_slots (void)
{
    flux_error_t error;
    struct slotmap *sm;

    if (!(sm = create (R_empty_slots, &error)))
        BAIL_OUT ("slotmap_create failed: %s", error.text);
    ok (slotmap_has_slots (sm), "empty slots: R has slots");
    ok (slotmap_total_slots (sm) == 2, "empty slots: total slots is 2");
    ok (slotmap_distribute (sm, 2, &error) == 0,
        "empty slots: slotmap_distribute 2 tasks works");
    check_rank (sm, 0, 2, 1, "0-3", "");
    check_rank (sm, 1, 0, 0, "", "");
    slotmap_destroy (sm);

    ok (create (R_gpu_only, &error) == NULL && errno == EINVAL,
        "gpu only group: slotmap_create fails with EINVAL");
    is (error.text,
        "rank 0: slots[1] (gpu) has no cores",
        "gpu only group: error is %s",
        error.text);

    ok (create (R_gpu_only_empty_core, &error) == NULL && errno == EINVAL,
        "gpu only group with empty core: slotmap_create fails with EINVAL");
    is (error.text,
        "rank 0: slots[1] (gpu) has no cores",
        "gpu only group with empty core: error is %s",
        error.text);
}

static void test_unused (void)
{
    flux_error_t error;
    struct slotmap *sm;

    if (!(sm = create (R_unused, &error)))
        BAIL_OUT ("slotmap_create failed: %s", error.text);
    ok (slotmap_total_cores (sm) == 8,
        "unused: total cores is the cores in slot groups");
    ok (slotmap_total_gpus (sm) == 2,
        "unused: total gpus is the gpus in slot groups");
    ok (slotmap_distribute (sm, 2, &error) == 0,
        "unused: slotmap_distribute 2 tasks works");
    check_rank (sm, 0, 2, 1, "0-7", "0-1");
    check_group (sm, 0, 0, "task", 2, 2, "0-7", "0-1");
    {
        char *c = slotmap_children_cores (sm, 0);
        char *g = slotmap_children_gpus (sm, 0);
        is (c, "0-12", "unused: children cores include cores in no group");
        is (g, "0-3", "unused: children gpus include gpus in no group");
        free (c);
        free (g);
    }

    /* Slots created by the shell, e.g. for the per-resource shell option,
     * replace the slots from R and use all resources in children.
     */
    ok (slotmap_set_slots_per_resource (sm, NULL, "core", &error) == 0,
        "unused: slotmap_set_slots_per_resource core works");
    ok (slotmap_count_slots (sm, NULL) == 13,
        "unused: one slot per core in children");
    ok (slotmap_distribute (sm, 13, &error) == 0,
        "unused: slotmap_distribute 13 tasks works");
    check_rank (sm, 0, 13, 1, "0-12", "0-3");
    slotmap_destroy (sm);
}

int main (int argc, char **argv)
{
    plan (NO_PLAN);

    test_invalid ();
    test_bad_slots ();
    test_example2 ();
    test_slot_order ();
    test_spread ();
    test_unused ();
    test_empty_slots ();
    test_labels ();
    test_uneven ();
    test_normalize_groups ();
    test_even ();
    test_update_map ();
    test_task_slot_invalid ();
    test_task_slot_example2 ();
    test_task_slot_taskmap ();
    test_per_slot ();
    test_task_slot_noslots ();

    taskmap_destroy (current_map);
    done_testing ();
    return 0;
}

/*
 * vi:tabstop=4 shiftwidth=4 expandtab
 */
