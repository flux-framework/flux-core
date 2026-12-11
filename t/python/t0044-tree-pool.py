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

"""Unit tests for TreePool: NUMA-affinity GPU+core allocation."""

import copy
import json
import unittest

import subflux  # noqa: F401 - configures PYTHONPATH for flux imports
from flux.idset import IDset
from flux.resource import InfeasibleRequest, InsufficientResources
from flux.resource.Rv1Pool import ResourceRequest
from flux.resource.TreePool import TreePool
from flux.resourcecount import ResourceCount
from pycotap import TAPTestRunner


def rr(
    nnodes=0,
    nslots=1,
    slot_size=1,
    gpu_per_slot=0,
    exclusive=False,
    nnodes_max={},
    nslots_max={},
):
    """Build a ResourceRequest from flat parameters."""
    if nnodes > 0:
        node_spec = str(nnodes) + ("-" + str(nnodes_max) if nnodes_max else "")
        node_spec += "+" if nnodes_max is None else ""
        node_count = ResourceCount(node_spec)
        slot_count = ResourceCount(nslots // nnodes)  # slots per node (fixed)
    else:
        node_count = None
        slot_spec = str(nslots) + ("-" + str(nslots_max) if nslots_max else "")
        slot_spec += "+" if nslots_max is None else ""
        slot_count = ResourceCount(slot_spec)

    return ResourceRequest(
        node_count, slot_count, slot_size, gpu_per_slot, 0.0, None, exclusive, None
    )


# 2 nodes, 8 cores (0-7) + 2 GPUs (0-1) each.
# 2 sockets per node, each with 1 NUMA child:
#   socket 0: cores 0-3, gpu 0
#   socket 1: cores 4-7, gpu 1
_SOCKETS_2 = [
    {"numa": [{"cores": "0-3", "gpus": "0"}]},
    {"numa": [{"cores": "4-7", "gpus": "1"}]},
]
R_2NODE = {
    "version": 1,
    "execution": {
        "R_lite": [{"rank": "0-1", "children": {"core": "0-7", "gpu": "0-1"}}],
        "starttime": 0,
        "expiration": 0,
        "nodelist": ["gpu0", "gpu1"],
    },
    "scheduling": {
        "writer": "TreePool",
        "children": [{"ranks": "0-1", "topo": {"socket": _SOCKETS_2}}],
    },
}

# 1 node, 2 sockets, each with 4 cores + 1 GPU.
R_1NODE = {
    "version": 1,
    "execution": {
        "R_lite": [{"rank": "0", "children": {"core": "0-7", "gpu": "0-1"}}],
        "starttime": 0,
        "expiration": 0,
        "nodelist": ["gpu0"],
    },
    "scheduling": {
        "writer": "TreePool",
        "children": [{"ranks": "0", "topo": {"socket": _SOCKETS_2}}],
    },
}

# 2 nodes (ranks 0-1), 8 cores + 2 GPUs each, with 2 NUMA domains per node:
#   numa 0: cores 0-3, gpu 0   |   numa 1: cores 4-7, gpu 1
# A node carrying more than one container is what exposes whether
# container-exclusive selection honors the requested node count.
R_2NODE_2NUMA = {
    "version": 1,
    "execution": {
        "R_lite": [{"rank": "0-1", "children": {"core": "0-7", "gpu": "0-1"}}],
        "starttime": 0,
        "expiration": 0,
        "nodelist": ["n0", "n1"],
    },
    "scheduling": {
        "writer": "TreePool",
        "children": [
            {
                "ranks": "0-1",
                "topo": {
                    "numa": [
                        {"cores": "0-3", "gpus": "0"},
                        {"cores": "4-7", "gpus": "1"},
                    ]
                },
            }
        ],
    },
}


# Same as R_2NODE_2NUMA but with a property on each rank: rank 0 is "fast",
# rank 1 is "slow".  Used to exercise constraint-aware feasibility checks for
# container-exclusive requests.
R_2NODE_2NUMA_PROPS = copy.deepcopy(R_2NODE_2NUMA)
R_2NODE_2NUMA_PROPS["execution"]["properties"] = {"fast": "0", "slow": "1"}


def container_exclusive_jobspec(
    nnodes, containers_per_node, level="numa", constraint=None
):
    """Jobspec: node{nnodes} -> slot{containers_per_node} -> {level}{exclusive}."""
    attributes = {"system": {"duration": 0.0}}
    if constraint is not None:
        attributes["system"]["constraints"] = constraint
    return {
        "version": 1,
        "resources": [
            {
                "type": "node",
                "count": nnodes,
                "with": [
                    {
                        "type": "slot",
                        "count": containers_per_node,
                        "with": [{"type": level, "count": 1, "exclusive": True}],
                    }
                ],
            }
        ],
        "attributes": attributes,
    }


class TestTreePoolConstruct(unittest.TestCase):
    def test_valid_init(self):
        pool = TreePool(copy.deepcopy(R_2NODE))
        self.assertIn(0, pool.impl._rank_type)
        self.assertIn(1, pool.impl._rank_type)

    def test_from_json_string(self):
        pool = TreePool(json.dumps(R_2NODE))
        self.assertEqual(len(pool.impl._rank_type), 2)

    def test_missing_scheduling_raises(self):
        R = copy.deepcopy(R_2NODE)
        del R["scheduling"]
        with self.assertRaises(ValueError):
            TreePool(R)

    def test_missing_children_raises(self):
        R = copy.deepcopy(R_2NODE)
        R["scheduling"] = {"writer": "TreePool"}
        with self.assertRaises(ValueError):
            TreePool(R)

    def test_empty_children_raises(self):
        R = copy.deepcopy(R_2NODE)
        R["scheduling"]["children"] = []
        with self.assertRaises(ValueError):
            TreePool(R)

    def test_rank_count_mismatch_raises(self):
        R = copy.deepcopy(R_2NODE)
        R["scheduling"]["children"].append(
            {
                "ranks": "2",
                "topo": {"socket": [{"numa": [{"cores": "0-3", "gpus": "0"}]}]},
            }
        )
        with self.assertRaises(ValueError):
            TreePool(R)

    def test_non_zero_origin_pool_raises(self):
        """Topology remap requires a zero-origin pool; a non-zero-origin
        R_lite must fail loudly rather than silently map every rank to node
        type 0 (the remap targets range(N), so _rank_type would not cover the
        actual rank keys).

        The resource module always hands the scheduler 0-origin R, so this
        case does not arise in practice; the guard is defense-in-depth against
        that contract changing, and this test pins the loud-failure behavior.
        """
        R = copy.deepcopy(R_2NODE)
        R["execution"]["R_lite"] = [
            {"rank": "10-11", "children": {"core": "0-7", "gpu": "0-1"}}
        ]
        R["scheduling"]["children"] = [
            {"ranks": "10-11", "topo": {"socket": _SOCKETS_2}}
        ]
        with self.assertRaises(ValueError):
            TreePool(R)

    def test_children_rank_keys_remapped(self):
        """Children ranks are re-mapped to match pool-rank space."""
        R = copy.deepcopy(R_2NODE)
        R["scheduling"]["children"] = [
            {"ranks": "10", "topo": {"socket": _SOCKETS_2}},
            {"ranks": "11", "topo": {"socket": _SOCKETS_2}},
        ]
        pool = TreePool(R)
        self.assertIn(0, pool.impl._rank_type)
        self.assertIn(1, pool.impl._rank_type)
        self.assertNotIn(10, pool.impl._rank_type)

    def test_idset_range_key_equivalent_to_per_rank(self):
        """A single IDset range key covers all ranks identically to per-rank keys."""
        # R_2NODE already uses a range key "0-1"
        pool_range = TreePool(copy.deepcopy(R_2NODE))
        # Build per-rank version with separate entries
        R_perrank = copy.deepcopy(R_2NODE)
        R_perrank["scheduling"]["children"] = [
            {"ranks": "0", "topo": {"socket": _SOCKETS_2}},
            {"ranks": "1", "topo": {"socket": _SOCKETS_2}},
        ]
        pool_perrank = TreePool(R_perrank)
        self.assertEqual(pool_range.impl._type_levels, pool_perrank.impl._type_levels)

    def test_idset_range_key_with_remapping(self):
        """IDset range key with non-zero original ranks is correctly re-mapped."""
        R = copy.deepcopy(R_2NODE)
        R["scheduling"]["children"] = [
            {"ranks": "10-11", "topo": {"socket": _SOCKETS_2}}
        ]
        pool = TreePool(R)
        self.assertIn(0, pool.impl._rank_type)
        self.assertIn(1, pool.impl._rank_type)
        self.assertNotIn(10, pool.impl._rank_type)
        self.assertNotIn(11, pool.impl._rank_type)
        children = pool.impl.scheduling["children"]
        children_ranks = frozenset(
            r for e in children for r in IDset(e.get("ranks", ""))
        )
        self.assertEqual(children_ranks, frozenset([0, 1]))

    def test_type_dedup_homogeneous(self):
        """Identical topology on all ranks → one shared type object."""
        pool = TreePool(copy.deepcopy(R_2NODE))
        # Both ranks are homogeneous; deduplication must yield one type.
        self.assertEqual(len(pool.impl._type_levels), 1)
        self.assertEqual(pool.impl._rank_type[0], pool.impl._rank_type[1])

    def test_type_dedup_heterogeneous(self):
        """Different topologies on two ranks → two distinct type objects."""
        R = copy.deepcopy(R_2NODE)
        R["scheduling"]["children"] = [
            {"ranks": "0", "topo": {"socket": _SOCKETS_2}},
            {
                "ranks": "1",
                "topo": {"socket": [{"numa": [{"cores": "0-7", "gpus": "0"}]}]},
            },
        ]
        pool = TreePool(R)
        self.assertEqual(len(pool.impl._type_levels), 2)
        self.assertNotEqual(pool.impl._rank_type[0], pool.impl._rank_type[1])


class TestTreePoolAlloc(unittest.TestCase):
    def setUp(self):
        self.pool = TreePool(copy.deepcopy(R_2NODE))

    def _assert_affinity(self, pool, result):
        """Assert each rank's allocated GPUs and cores share an affinity group."""
        checked = 0
        for rank, rinfo in result.impl._ranks.items():
            alloc_cores = rinfo["cores"]
            alloc_gpus = rinfo["gpus"]
            if not alloc_gpus:
                continue
            checked += 1
            levels = pool.impl._rank_levels(rank)
            self.assertTrue(
                any(
                    alloc_cores <= g_cores and alloc_gpus <= g_gpus
                    for level_groups in levels
                    for g_cores, g_gpus in level_groups
                ),
                f"rank {rank}: cores {alloc_cores} and gpus {alloc_gpus} "
                f"violate affinity",
            )
        self.assertGreater(checked, 0, "no GPU-bearing rank was checked for affinity")

    def test_single_gpu_slot_affinity(self):
        """1-core 1-GPU slot: core and GPU must be in the same socket."""
        result = self.pool.alloc(1, rr(nslots=1, slot_size=1, gpu_per_slot=1))
        self._assert_affinity(self.pool, result)

    def test_full_group_slot_affinity(self):
        """4-core 1-GPU slot: fills one socket, affinity holds."""
        result = self.pool.alloc(1, rr(nslots=1, slot_size=4, gpu_per_slot=1))
        self._assert_affinity(self.pool, result)
        rank_info = list(result.impl._ranks.values())[0]
        self.assertEqual(len(rank_info["gpus"]), 1)

    def test_cpu_only_ignores_affinity(self):
        """CPU-only request succeeds without NUMA constraint."""
        result = self.pool.alloc(1, rr(nslots=1, slot_size=8, gpu_per_slot=0))
        self.assertEqual(len(result.impl._ranks), 1)
        rank_info = list(result.impl._ranks.values())[0]
        self.assertEqual(len(rank_info["cores"]), 8)
        self.assertEqual(len(rank_info["gpus"]), 0)

    def test_cpu_only_packs_into_partial_group(self):
        """CPU-only slots prefer partially-used groups, leaving intact groups free."""
        pool = TreePool(copy.deepcopy(R_1NODE))
        pool.alloc(1, rr(nslots=1, slot_size=2, gpu_per_slot=0))
        result2 = pool.alloc(2, rr(nslots=1, slot_size=2, gpu_per_slot=0))
        cores2 = result2.impl._ranks[0]["cores"]
        self.assertTrue(
            cores2 <= frozenset(range(4)),
            f"expected cores in group 0 (0-3), got {sorted(cores2)}",
        )

    def test_cpu_only_span_group_falls_back_to_base(self):
        """CPU-only slot larger than any single group falls back to base worst-fit."""
        pool = TreePool(copy.deepcopy(R_1NODE))
        result = pool.alloc(1, rr(nslots=1, slot_size=6, gpu_per_slot=0))
        rank_info = result.impl._ranks[0]
        self.assertEqual(len(rank_info["cores"]), 6)
        self.assertEqual(len(rank_info["gpus"]), 0)

    def test_two_slots_fill_one_node(self):
        """Two (4-core, 1-GPU) slots consume both sockets on one node."""
        result = self.pool.alloc(1, rr(nslots=2, slot_size=4, gpu_per_slot=1))
        self.assertEqual(len(result.impl._ranks), 1)
        rank_info = list(result.impl._ranks.values())[0]
        self.assertEqual(len(rank_info["cores"]), 8)
        self.assertEqual(len(rank_info["gpus"]), 2)

    def test_node_based_gpu_request(self):
        """Node-based (nnodes=1) GPU request uses affinity allocation."""
        result = self.pool.alloc(1, rr(nnodes=1, nslots=1, slot_size=4, gpu_per_slot=1))
        self._assert_affinity(self.pool, result)
        self.assertEqual(len(result.impl._ranks), 1)

    def test_cross_socket_gpu_slot_uses_whole_node(self):
        """5-core+1-GPU slot exceeds any socket group but succeeds via whole-node fallback."""
        result = self.pool.alloc(1, rr(nslots=1, slot_size=5, gpu_per_slot=1))
        rank_info = list(result.impl._ranks.values())[0]
        self.assertEqual(len(rank_info["cores"]), 5)
        self.assertEqual(len(rank_info["gpus"]), 1)

    def test_infeasible_slot_too_many_gpus(self):
        """1-core+3-GPU slot is infeasible (groups have at most 1 GPU)."""
        with self.assertRaises(InfeasibleRequest):
            self.pool.alloc(1, rr(nslots=1, slot_size=1, gpu_per_slot=3))

    def test_cpu_only_oversized_is_infeasible(self):
        """CPU-only job exceeding total capacity raises InfeasibleRequest."""
        with self.assertRaises(InfeasibleRequest):
            self.pool.alloc(1, rr(nslots=1, slot_size=64, gpu_per_slot=0))

    def test_children_trimmed_to_allocated_ranks(self):
        """Allocated R's children covers only the ranks used by the job."""
        result = self.pool.alloc(1, rr(nnodes=1, nslots=1, slot_size=1, gpu_per_slot=1))
        allocated_ranks = frozenset(result.impl._ranks.keys())
        children = result.impl.scheduling.get("children", [])
        children_ranks = frozenset(
            r for e in children for r in IDset(e.get("ranks", ""))
        )
        self.assertEqual(children_ranks, allocated_ranks)

    def test_full_allocation_children_complete(self):
        """Allocating all nodes preserves full children rank coverage."""
        result = self.pool.alloc(1, rr(nnodes=2, nslots=2, slot_size=1, gpu_per_slot=1))
        children = result.impl.scheduling.get("children", [])
        children_ranks = frozenset(
            r for e in children for r in IDset(e.get("ranks", ""))
        )
        self.assertEqual(children_ranks, frozenset([0, 1]))

    def test_sequential_single_gpu_allocations_affinity(self):
        """Two sequential single-slot GPU allocations are each affinity-local."""
        r1 = self.pool.alloc(1, rr(nslots=1, slot_size=4, gpu_per_slot=1))
        r2 = self.pool.alloc(2, rr(nslots=1, slot_size=4, gpu_per_slot=1))
        self._assert_affinity(self.pool, r1)
        self._assert_affinity(self.pool, r2)
        for rank in set(r1.impl._ranks) & set(r2.impl._ranks):
            self.assertTrue(
                r1.impl._ranks[rank]["cores"].isdisjoint(r2.impl._ranks[rank]["cores"])
            )

    def test_insufficient_after_full_allocation(self):
        """Slot request fails with InsufficientResources when pool is exhausted."""
        self.pool.alloc(1, rr(nslots=2, slot_size=4, gpu_per_slot=1))
        self.pool.alloc(2, rr(nslots=2, slot_size=4, gpu_per_slot=1))
        with self.assertRaises(InsufficientResources):
            self.pool.alloc(3, rr(nslots=1, slot_size=1, gpu_per_slot=1))

    def test_check_feasibility_infeasible(self):
        """check_feasibility raises InfeasibleRequest when GPUs exceed node capacity."""
        req = rr(nslots=1, slot_size=1, gpu_per_slot=3)
        with self.assertRaises(InfeasibleRequest):
            self.pool.check_feasibility(req)

    def test_check_feasibility_feasible(self):
        """check_feasibility passes for a request that fits within a socket."""
        req = rr(nslots=1, slot_size=4, gpu_per_slot=1)
        self.pool.check_feasibility(req)  # must not raise


class TestTreePoolSingleNode(unittest.TestCase):
    """Tests against a single-node pool to simplify rank reasoning."""

    def setUp(self):
        self.pool = TreePool(copy.deepcopy(R_1NODE))

    def _assert_affinity(self, result):
        checked = 0
        for rank, rinfo in result.impl._ranks.items():
            alloc_cores = rinfo["cores"]
            alloc_gpus = rinfo["gpus"]
            if not alloc_gpus:
                continue
            checked += 1
            levels = self.pool.impl._rank_levels(rank)
            self.assertTrue(
                any(
                    alloc_cores <= g_cores and alloc_gpus <= g_gpus
                    for level_groups in levels
                    for g_cores, g_gpus in level_groups
                ),
                f"rank {rank}: cores {alloc_cores} gpus {alloc_gpus} "
                f"not in one affinity group",
            )
        self.assertGreater(checked, 0, "no GPU-bearing rank was checked for affinity")

    def test_group0_allocation(self):
        """First 4-core+1-GPU slot uses group 0 (cores 0-3, GPU 0)."""
        result = self.pool.alloc(1, rr(nslots=1, slot_size=4, gpu_per_slot=1))
        self._assert_affinity(result)
        rinfo = result.impl._ranks[0]
        gpus = rinfo["gpus"]
        cores = rinfo["cores"]
        if 0 in gpus:
            self.assertTrue(cores <= frozenset(range(4)))
        else:
            self.assertTrue(cores <= frozenset(range(4, 8)))

    def test_second_slot_uses_other_group(self):
        """After first group is used, second allocation uses the other group."""
        r1 = self.pool.alloc(1, rr(nslots=1, slot_size=4, gpu_per_slot=1))
        r2 = self.pool.alloc(2, rr(nslots=1, slot_size=4, gpu_per_slot=1))
        self._assert_affinity(r1)
        self._assert_affinity(r2)
        cores1 = r1.impl._ranks[0]["cores"]
        cores2 = r2.impl._ranks[0]["cores"]
        self.assertTrue(cores1.isdisjoint(cores2), "second alloc overlaps first")

    def test_third_slot_insufficient(self):
        """Third slot request fails after both groups are consumed."""
        self.pool.alloc(1, rr(nslots=1, slot_size=4, gpu_per_slot=1))
        self.pool.alloc(2, rr(nslots=1, slot_size=4, gpu_per_slot=1))
        with self.assertRaises(InsufficientResources):
            self.pool.alloc(3, rr(nslots=1, slot_size=1, gpu_per_slot=1))

    def test_cpu_packing_preserves_group_for_gpu_job(self):
        """CPU-only packing leaves an intact group available for a subsequent GPU job."""
        self.pool.alloc(1, rr(nslots=1, slot_size=2, gpu_per_slot=0))
        result = self.pool.alloc(2, rr(nslots=1, slot_size=4, gpu_per_slot=1))
        self._assert_affinity(result)
        rinfo = result.impl._ranks[0]
        self.assertTrue(
            rinfo["cores"] <= frozenset(range(4, 8)),
            f"GPU job should use intact group 1, got cores {sorted(rinfo['cores'])}",
        )

    def test_children_trimmed_single_node(self):
        """Single-node pool: children trimmed to rank 0."""
        result = self.pool.alloc(1, rr(nslots=1, slot_size=1, gpu_per_slot=1))
        children = result.impl.scheduling.get("children", [])
        children_ranks = frozenset(
            r for e in children for r in IDset(e.get("ranks", ""))
        )
        self.assertEqual(children_ranks, frozenset([0]))


class TestTreePoolExclusive(unittest.TestCase):
    """Tests for exclusive node allocation path through TreePool affinity logic."""

    def setUp(self):
        self.pool = TreePool(copy.deepcopy(R_2NODE))

    def test_exclusive_gpu_claims_full_node(self):
        """Exclusive GPU request: affinity validates the node, full complement claimed.
        nslots must reflect the requested slot count, not the blocked core count."""
        result = self.pool.alloc(
            1, rr(nnodes=1, nslots=1, slot_size=4, gpu_per_slot=1, exclusive=True)
        )
        self.assertEqual(len(result.impl._ranks), 1)
        rinfo = list(result.impl._ranks.values())[0]
        self.assertEqual(len(rinfo["cores"]), 8, "exclusive must claim all 8 cores")
        self.assertEqual(len(rinfo["gpus"]), 2, "exclusive must claim all 2 GPUs")
        self.assertEqual(result.impl._nslots, 1, "nslots must not be inflated")

    def test_exclusive_cpu_claims_full_node(self):
        """Exclusive CPU-only request: full core AND GPU complement is claimed so
        the node is truly exclusive.  nslots must not be inflated."""
        result = self.pool.alloc(
            1, rr(nnodes=1, nslots=1, slot_size=4, gpu_per_slot=0, exclusive=True)
        )
        self.assertEqual(len(result.impl._ranks), 1)
        rinfo = list(result.impl._ranks.values())[0]
        self.assertEqual(len(rinfo["cores"]), 8, "exclusive must claim all 8 cores")
        self.assertEqual(len(rinfo["gpus"]), 2, "exclusive must claim all 2 GPUs")
        self.assertEqual(result.impl._nslots, 1, "nslots must not be inflated")

    def test_sequential_exclusive_use_separate_nodes(self):
        """Two sequential exclusive allocations land on different nodes."""
        r1 = self.pool.alloc(
            1, rr(nnodes=1, nslots=1, slot_size=4, gpu_per_slot=1, exclusive=True)
        )
        r2 = self.pool.alloc(
            2, rr(nnodes=1, nslots=1, slot_size=4, gpu_per_slot=1, exclusive=True)
        )
        ranks1 = set(r1.impl._ranks)
        ranks2 = set(r2.impl._ranks)
        self.assertTrue(
            ranks1.isdisjoint(ranks2), "exclusive allocs must land on different nodes"
        )

    def test_exclusive_prevents_double_booking(self):
        """After exclusive alloc, second job cannot use the same node."""
        self.pool.alloc(
            1, rr(nnodes=1, nslots=1, slot_size=4, gpu_per_slot=1, exclusive=True)
        )
        # Only one node remains free; exhaust it with another exclusive alloc.
        self.pool.alloc(
            2, rr(nnodes=1, nslots=1, slot_size=4, gpu_per_slot=1, exclusive=True)
        )
        # Pool is now fully exclusive — third request must fail.
        with self.assertRaises(InsufficientResources):
            self.pool.alloc(
                3, rr(nnodes=1, nslots=1, slot_size=1, gpu_per_slot=1, exclusive=True)
            )

    def test_exclusive_coarser_level_slot(self):
        """Exclusive slot_size=6 exceeds any socket group (4 cores): validated at
        the whole-node (coarser) level, which only fires outside the lvl_idx==0
        fast-path.  Full 8-core complement must still be claimed."""
        result = self.pool.alloc(
            1, rr(nnodes=1, nslots=1, slot_size=6, gpu_per_slot=0, exclusive=True)
        )
        self.assertEqual(len(result.impl._ranks), 1)
        rinfo = list(result.impl._ranks.values())[0]
        self.assertEqual(len(rinfo["cores"]), 8, "exclusive must claim all 8 cores")

    def test_exclusive_multi_slot_spans_groups(self):
        """Exclusive alloc of 2 slots/node (one per socket group) validates both
        finest-level groups then claims the full node complement.
        nslots must be 2, not inflated by the extra blocked cores."""
        result = self.pool.alloc(
            1, rr(nnodes=1, nslots=2, slot_size=4, gpu_per_slot=1, exclusive=True)
        )
        self.assertEqual(len(result.impl._ranks), 1)
        rinfo = list(result.impl._ranks.values())[0]
        self.assertEqual(len(rinfo["cores"]), 8, "exclusive must claim all 8 cores")
        self.assertEqual(len(rinfo["gpus"]), 2, "exclusive must claim all 2 GPUs")
        self.assertEqual(result.impl._nslots, 2, "nslots must not be inflated")


class TestContainerExclusiveNodeCount(unittest.TestCase):
    """A multi-node container-exclusive request must span the requested number
    of distinct nodes rather than packing every container onto one node.

    _container_exclusive_select() consults request.nnodes and takes
    ``nslots // nnodes`` containers per node, so a node{N} request spreads
    across N distinct nodes instead of collapsing onto a single node that
    could supply all the requested containers.
    """

    def _alloc(self, R, jobspec):
        pool = TreePool(copy.deepcopy(R))
        req = pool.parse_resource_request(jobspec)
        return req, pool.alloc(1, req)

    def test_two_node_request_spans_two_nodes(self):
        req, result = self._alloc(
            R_2NODE_2NUMA, container_exclusive_jobspec(2, containers_per_node=1)
        )
        used = sorted(result.impl._ranks.keys())
        self.assertEqual(req.nnodes, 2)
        self.assertEqual(
            len(used), 2, f"2-node request placed on {len(used)} node(s): {used}"
        )

    def test_two_node_request_one_container_per_node(self):
        _, result = self._alloc(
            R_2NODE_2NUMA, container_exclusive_jobspec(2, containers_per_node=1)
        )
        # One numa container == 4 cores; no node should receive two containers.
        for rank, info in result.impl._ranks.items():
            self.assertEqual(
                len(info["cores"]),
                4,
                f"rank {rank} got {len(info['cores'])} cores (expected one container)",
            )

    def test_constrained_container_request_honors_constraint(self):
        """A container-exclusive request constrained to a property set must
        only count containers on matching ranks.  Here a 2-node request is
        pinned to "fast" (rank 0 only), so feasibility must fail rather than
        counting rank 1's containers toward the total."""
        pool = TreePool(copy.deepcopy(R_2NODE_2NUMA_PROPS))
        jobspec = container_exclusive_jobspec(
            2, containers_per_node=1, constraint={"properties": ["fast"]}
        )
        req = pool.parse_resource_request(jobspec)
        with self.assertRaises(InfeasibleRequest):
            pool.check_feasibility(req)

    def test_constrained_container_request_feasible_on_matching_rank(self):
        """The same constraint is feasible for a 1-node request: rank 0 (fast)
        alone supplies the single requested container."""
        pool = TreePool(copy.deepcopy(R_2NODE_2NUMA_PROPS))
        jobspec = container_exclusive_jobspec(
            1, containers_per_node=1, constraint={"properties": ["fast"]}
        )
        req = pool.parse_resource_request(jobspec)
        # Should not raise.
        pool.check_feasibility(req)


class TestTreePoolSlots(unittest.TestCase):
    """RFC 20 task slots in R allocated by TreePool use the jobspec label."""

    def test_slot_label_from_jobspec(self):
        jobspec = {
            "version": 1,
            "resources": [
                {
                    "type": "slot",
                    "count": 1,
                    "label": "foo",
                    "with": [{"type": "core", "count": 1}],
                }
            ],
            "tasks": [{"command": ["true"], "slot": "foo", "count": {"total": 1}}],
            "attributes": {"system": {"duration": 0}},
        }
        pool = TreePool(copy.deepcopy(R_2NODE), slots=True)
        request = pool.parse_resource_request(jobspec)
        self.assertEqual(request.slot_label, "foo")
        execution = pool.alloc(1, request).to_dict()["execution"]
        self.assertEqual(execution["R_lite"][0]["slots"][0]["label"], "foo")


if __name__ == "__main__":
    unittest.main(testRunner=TAPTestRunner())
