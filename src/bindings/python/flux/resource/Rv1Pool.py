###############################################################
# Copyright 2026 Lawrence Livermore National Security, LLC
# (c.f. AUTHORS, NOTICE.LLNS, COPYING)
#
# This file is part of the Flux resource manager framework.
# For details, see https://github.com/flux-framework.
#
# SPDX-License-Identifier: LGPL-3.0
###############################################################

"""Rv1 resource pool: combined resource-set and scheduler-layer implementation.

:class:`Rv1Pool` inherits from both :class:`~flux.resource.Rv1Set.Rv1Set`
(resource-set tracking) and
:class:`~flux.resource.ResourcePoolImplementation.ResourcePoolImplementation`
(scheduler-layer protocol).  It adds per-rank availability and allocation
tracking to the base Rv1Set representation.

The internal ``_ranks`` dict is extended with three extra keys beyond what
``Rv1Set`` uses::

    {"hostname": str, "cores": frozenset, "gpus": frozenset,
     "up": bool, "allocated_cores": set, "allocated_gpus": set}

``Rv1Pool`` supports GPU scheduling and worst-fit allocation.  Constraints (properties, hostlist, ranks,
boolean operators) are supported via the inherited
:meth:`~flux.resource.Rv1Set.Rv1Set._matches_constraint` method.

To obtain an ``Rv1Pool`` from an R JSON string or dict, call::

    from flux.resource import ResourcePool
    pool = ResourcePool(R)          # factory dispatch → Rv1Pool

or directly::

    from flux.resource.Rv1Pool import Rv1Pool
    pool = Rv1Pool(R)
"""

import json
import syslog
import time
from collections.abc import Mapping
from typing import Dict, List, Tuple

from flux.idset import IDset
from flux.job import JobID
from flux.resource.ResourcePoolImplementation import (
    InfeasibleRequest,
    InsufficientResources,
    ResourcePoolImplementation,
)
from flux.resource.Rv1Set import Rv1Set
from flux.resourcecount import ResourceCount

# Maximum resource nesting depth accepted by the recursive jobspec parser.
# jobspecs nest only a handful of levels (node/slot/core/gpu); this bound is
# far above any legitimate request but well below Python's recursion limit.
MAX_RESOURCE_DEPTH = 100


class ResourceRequest:
    """Parsed resource request extracted from a jobspec.

    Returned by :meth:`Rv1Pool.parse_resource_request` and stored on
    :class:`~flux.scheduler.PendingJob`.  Passed to
    :meth:`Rv1Pool.alloc` so that the pool does not need to
    re-parse jobspec on every scheduling pass.  Node and slot counts carry
    RFC 14 ranges (min/max).

    Attributes:
        node_count (ResourceCount | None): RFC 14 node count (scaled by
            nodefactor), or ``None`` for slot-only layouts.  For exclusive
            slot-only jobspecs this holds the slot count reinterpreted as
            node count.
        slot_count (ResourceCount): RFC 14 slot count.  For node-based layouts
            this is the per-node slot count; for slot-only layouts it is the
            total slot count; for exclusive slot-only layouts it is
            ``ResourceCount(1)``.
        slot_size (int): Cores per slot.
        gpu_per_slot (int): GPUs per slot.
        duration (float): Walltime in seconds; 0.0 means unlimited.
        constraint: RFC 31 constraint expression (dict) or None.
        exclusive (bool): Whole-node exclusive allocation.
        slot_label (str): Label of the jobspec slot, or ``"task"`` if unset.
        jobspec (dict): The raw jobspec dict from which this request was parsed.
            Available for reading site-specific hints from
            ``attributes.system`` that the standard parser does not extract,
            or for forwarding the full jobspec to an external resource service.
        nnodes (int): Minimum node count; derived from *node_count*.
        nnodes_max (int | None): Maximum node count; ``None`` for unbounded.
        nslots (int): Minimum total slot count; derived from *slot_count* and
            *node_count*.
        nslots_max (int | None): Maximum total slot count.
    """

    __slots__ = (
        "node_count",
        "slot_count",
        "slot_size",
        "gpu_per_slot",
        "duration",
        "constraint",
        "exclusive",
        "jobspec",
        "slot_label",
    )

    def __init__(
        self,
        node_count,
        slot_count,
        slot_size,
        gpu_per_slot,
        duration,
        constraint,
        exclusive,
        jobspec=None,
        slot_label="task",
    ):
        self.node_count = node_count
        self.slot_count = slot_count
        self.slot_size = slot_size
        self.gpu_per_slot = gpu_per_slot
        self.duration = duration
        self.constraint = constraint
        self.exclusive = exclusive
        self.jobspec = jobspec
        self.slot_label = slot_label

    @property
    def nnodes(self):
        """Minimum node count; 0 for slot-only layouts."""
        return self.node_count.first if self.node_count is not None else 0

    @property
    def nnodes_max(self):
        """Maximum node count; 0 for slot-only; None for unbounded."""
        return self.node_count.last if self.node_count is not None else 0

    @property
    def nslots(self):
        """Minimum total slot count."""
        if self.node_count is None:
            return self.slot_count.first
        return self.slot_count.first * self.node_count.first

    @property
    def nslots_max(self):
        """Maximum total slot count; None for unbounded."""
        if self.node_count is None:
            return self.slot_count.last
        if self.node_count.last is None or self.slot_count.last is None:
            return None
        return self.slot_count.last * self.node_count.last

    @classmethod
    def from_jobspec(cls, jobspec):
        """Parse a jobspec dict and return a :class:`ResourceRequest`.

        Walks the resource graph recursively, like libjjc, to support both
        RFC 25 V1 jobspecs and jobspecs with non-V1 resource hierarchies.
        Unknown resource types are skipped but their ``with`` children are
        still traversed.  The version key value is not checked (see #6682).

        RFC 14 range counts in all forms (integer, dict, RFC 45 string, idset
        string) on the node or slot resource are fully supported: the scheduler
        allocates as many resources as available up to the maximum.

        Raises:
            ValueError: If the jobspec cannot be parsed.
            KeyError: If required fields are missing.
        """
        # State accumulated during the recursive walk (last-write-wins,
        # matching libjjc behavior).
        state = {
            "nnodes": None,  # ResourceCount or None if no node vertex found
            "nslots": None,  # ResourceCount or None if no slot vertex found
            "slot_size": None,  # None until a core vertex is found
            "gpu_per_slot": 0,
            "exclusive": False,
            "slot_label": "task",
        }

        def walk(res_list, nodefactor, depth=0):
            if depth > MAX_RESOURCE_DEPTH:
                raise ValueError(
                    f"jobspec resource nesting exceeds maximum depth "
                    f"{MAX_RESOURCE_DEPTH}"
                )
            for vertex in res_list:
                rtype = vertex["type"]
                count = ResourceCount(vertex["count"])
                children = vertex.get("with", [])
                if rtype == "node":
                    # scale by non-node counts above node level
                    state["nnodes"] = count.scale(nodefactor)
                    if vertex.get("exclusive", False):
                        state["exclusive"] = True
                    if children:
                        walk(children, nodefactor, depth + 1)
                else:
                    # Non-node: accumulate nodefactor (use first for ranges),
                    # then record known types and recurse.
                    if rtype == "slot":
                        state["nslots"] = count
                        state["slot_label"] = vertex.get("label", "task")
                        if vertex.get("exclusive", False):
                            state["exclusive"] = True
                    elif rtype == "core":
                        state["slot_size"] = count.first
                    elif rtype == "gpu":
                        state["gpu_per_slot"] = count.first
                    # else: unknown type — ignore, continue recursing
                    if children:
                        walk(children, nodefactor * count.first, depth + 1)

        walk(jobspec["resources"], 1)

        # RFC 25: in jobspec V1, attributes.system and duration are required.
        # Check this before validating the resource structure so that the error
        # message matches what the C jj/jjc parsers produce for V1 jobspecs.
        system = jobspec.get("attributes", {}).get("system", {})
        if jobspec.get("version") == 1:
            if not system:
                raise ValueError("getting duration: Object item not found: system")
            if system.get("duration") is None:
                raise ValueError("getting duration: Object item not found: duration")
        duration = system.get("duration", 0.0)
        # Use `or` to also coerce present but empty "constraints" to None
        constraint = system.get("constraints") or None

        if state["nslots"] is None:
            raise ValueError("Unable to determine slot count")
        if state["slot_size"] is None:
            raise ValueError("Unable to determine slot size")

        # Exclusive allocation is per-node; if no node vertex was specified
        # (slot-only jobspec), each slot occupies one exclusive node.
        if state["exclusive"] and state["nnodes"] is None:
            state["nnodes"] = state["nslots"]  # slot count reinterpreted as node count
            state["nslots"] = ResourceCount(1)  # 1 slot per exclusive node

        return cls(
            state["nnodes"],
            state["nslots"],
            state["slot_size"],
            state["gpu_per_slot"],
            float(duration),
            constraint,
            state["exclusive"],
            jobspec,
            slot_label=state["slot_label"],
        )

    @property
    def ncores(self):
        """Total cores requested (nslots × slot_size)."""
        return self.nslots * self.slot_size

    @property
    def ngpus(self):
        """Total GPUs requested (nslots × gpu_per_slot)."""
        return self.nslots * self.gpu_per_slot


class Rv1Pool(Rv1Set, ResourcePoolImplementation):
    """Pure-Python Rv1 resource pool combining resource-set and scheduler layers.

    MRO: ``Rv1Pool → Rv1Set → ResourceSetImplementation →
    ResourcePoolImplementation → ABC → object``

    The ``_ranks`` dict carries three extra pool-specific keys beyond the
    base :class:`~flux.resource.Rv1Set.Rv1Set` representation::

        up              – True if rank is schedulable
        allocated_cores – set of core IDs currently allocated on this rank
        allocated_gpus  – set of GPU IDs currently allocated on this rank
    """

    version = 1

    #: Pool options recognised by this implementation.  The scheduler logs
    #: a warning for any key in ``pool_kwargs`` not listed here.
    #:
    #: ``slots``: if True, add RFC 20 task slots to allocated R.
    known_options: frozenset = frozenset({"slots"})

    def __init__(self, R, log=None, slots: bool = False, **kwargs) -> None:
        """Construct from an R JSON string, dict, or ``None`` (empty)."""
        if log is not None:
            self.log = log
        self._emit_slots = bool(slots)
        if R is not None and not isinstance(R, (str, Mapping)):
            raise TypeError(f"Rv1Pool: expected str or Mapping, got {type(R)!r}")

        # Rv1Set.__init__ parses the core resource structure.  Pass
        # keep_scheduling=True so R.scheduling is retained for propagation
        # to allocations per RFC 20 §scheduling, without a second JSON parse.
        super().__init__(R, keep_scheduling=True)

        # Add pool-specific fields to each rank entry.
        for info in self._ranks.values():
            info["up"] = True
            info["allocated_cores"] = set()
            info["allocated_gpus"] = set()

        # _job_state: jobid -> (end_time, alloc) for all tracked jobs.
        self._job_state: Dict[int, Tuple[float, "Rv1Pool"]] = {}

    # ------------------------------------------------------------------
    # Rv1Set override: _copy_from_ranks must add pool-specific fields
    # ------------------------------------------------------------------

    @classmethod
    def _from_state(
        cls,
        expiration: float,
        starttime: float,
        has_nodelist: bool,
        properties: dict,
        ranks: dict,
        scheduling,
        job_state: dict,
        log,
        generation: int = 0,
        source=None,
    ):
        """Internal factory: construct from explicit state without parsing R JSON.

        Used by :meth:`copy`, :meth:`_copy_from_ranks`, and :meth:`alloc` to
        create instances without re-parsing R JSON. Subclasses that add instance
        attributes should override :meth:`_init_from_state` to initialize them
        from *source*.

        Args:
            expiration: Expiration timestamp for the pool.
            starttime: Start timestamp for the pool.
            has_nodelist: Whether this instance carries a nodelist.
            properties: Property-to-ranks dict.
            ranks: Rank dict with pool state.
            scheduling: R.scheduling value (dict or None).
            job_state: Job state dict (jobid -> (end_time, alloc)).
            log: Logger callable or None.
            generation: Generation counter for change tracking.
            source: Source instance to copy subclass-specific state from, or None.

        Returns:
            A new instance of ``cls`` with the given state.
        """
        # Create instance without calling __init__ (which expects R JSON)
        new = object.__new__(cls)
        new._expiration = expiration
        new._starttime = starttime
        new._has_nodelist = has_nodelist
        new._properties = properties
        new._ranks = ranks
        new.scheduling = scheduling
        new._job_state = job_state
        # Only set log attribute if non-None (otherwise use base class method)
        if log is not None:
            new.log = log
        new.generation = generation
        new._emit_slots = getattr(source, "_emit_slots", False)
        # Allow subclasses to initialize their attributes from source
        if source is not None:
            new._init_from_state(source)
        return new

    def _init_from_state(self, source: "Rv1Pool") -> None:
        """Initialize subclass-specific attributes when copying from *source*.

        Override this in subclasses that add instance attributes. The base
        implementation is a no-op; overrides do not need to call
        ``super()._init_from_state(source)``.

        This replaces the old ``_copy_extra()`` hook and is called by
        :meth:`_from_state` when *source* is not None.
        """
        pass

    def _copy_from_ranks(self, rank_set: set) -> "Rv1Pool":
        """Return a new Rv1Pool containing only the given ranks (alloc cleared)."""
        properties = {
            prop: ranks & rank_set
            for prop, ranks in self._properties.items()
            if ranks & rank_set
        }
        ranks = {
            rank: {
                "hostname": self._ranks[rank]["hostname"],
                "cores": self._ranks[rank]["cores"],
                "gpus": self._ranks[rank]["gpus"],
                "up": self._ranks[rank]["up"],
                "allocated_cores": set(),
                "allocated_gpus": set(),
            }
            for rank in rank_set
            if rank in self._ranks
        }
        return type(self)._from_state(
            expiration=self._expiration,
            starttime=self._starttime,
            has_nodelist=getattr(self, "_has_nodelist", False),
            properties=properties,
            ranks=ranks,
            scheduling=self.scheduling,
            job_state={},
            log=self.log,
            source=self,
        )

    # ------------------------------------------------------------------
    # ResourcePoolImplementation — availability management
    # ------------------------------------------------------------------

    def mark_up(self, ids: str) -> None:
        """Mark ranks as schedulable."""
        if ids == "all":
            for info in self._ranks.values():
                info["up"] = True
        else:
            for rank in IDset(ids):
                if rank in self._ranks:
                    self._ranks[rank]["up"] = True
        self._bump()

    def mark_down(self, ids: str) -> None:
        """Mark ranks as not schedulable."""
        if ids == "all":
            for info in self._ranks.values():
                info["up"] = False
        else:
            for rank in IDset(ids):
                if rank in self._ranks:
                    self._ranks[rank]["up"] = False
        self._bump()

    def remove_ranks(self, ranks) -> None:
        """Remove ranks from the pool (shrink event)."""
        if not isinstance(ranks, IDset):
            ranks = IDset(ranks)
        for rank in ranks:
            self._ranks.pop(rank, None)
            for prop_ranks in self._properties.values():
                prop_ranks.discard(rank)
        self._update_slots()
        self._bump()

    # ------------------------------------------------------------------
    # ResourcePoolImplementation — job lifecycle
    # ------------------------------------------------------------------

    def register_alloc(self, jobid: int, R: "Rv1Pool") -> None:
        """Register an existing allocation during scheduler reconnect.

        Raises:
            ValueError: If R contains ranks absent from this pool, which
                indicates the job's resources are no longer available (e.g.
                the rank was excluded from configuration before the scheduler
                was reloaded).  The caller should raise a fatal exception on
                the job.
        """
        missing = set(R._ranks.keys()) - set(self._ranks.keys())
        if missing:
            raise ValueError(
                f"allocation contains ranks not in resource pool: " f"{sorted(missing)}"
            )
        self._set_allocated(R)
        self._job_state[jobid] = (R.get_expiration(), R)
        self._bump()
        self.log(syslog.LOG_INFO, f"hello: {JobID(jobid).f58}: {R.dumps()}")

    def free(self, jobid: int, R=None, final: bool = False) -> None:
        """Return a job's allocated resources to this pool.

        The scheduler allocation protocol may partially release a job's
        resources by rank; each partial free updates both the pool and the
        job's tracked allocation in :attr:`_job_state`.

        Args:
            jobid: ID of the job whose resources are being freed.
            R: Resource set to free.  For a partial free this contains only
                the subset being freed; when ``final`` is True and ``R`` is
                provided it must exactly match the tracked allocation.
                If ``None``, all tracked resources for the job are freed.
            final: If True, all resources remaining in the tracked allocation
                are freed and the job state is removed.  For a partial free,
                ``R`` must be a subset of the tracked allocation.  These
                checks catch job manager accounting errors.

        Raises:
            ValueError: If ``R`` contains ranks not in the job's tracked
                allocation, or if ``final`` is True and ``R`` does not match
                the tracked allocation exactly.
        """
        if R is not None and jobid in self._job_state:
            _, alloc = self._job_state[jobid]
            extra = set(R._ranks.keys()) - set(alloc._ranks.keys())
            if extra:
                raise ValueError(
                    f"free: {JobID(jobid).f58}: R contains ranks not in "
                    f"job allocation: {extra}"
                )
            if final:
                missing = set(alloc._ranks.keys()) - set(R._ranks.keys())
                mismatched = {
                    rank
                    for rank in R._ranks
                    if R._ranks[rank]["cores"] != alloc._ranks[rank]["cores"]
                    or R._ranks[rank]["gpus"] != alloc._ranks[rank]["gpus"]
                }
                if missing or mismatched:
                    raise ValueError(
                        f"free: {JobID(jobid).f58}: final R mismatch: "
                        f"got {R.dumps()}, expected {alloc.dumps()}"
                    )
        if final:
            _, alloc = self._job_state.pop(jobid, (0.0, None))
            if alloc is None:
                return
            for rank, ainfo in alloc._ranks.items():
                if rank in self._ranks:
                    self._ranks[rank]["allocated_cores"] -= ainfo["cores"]
                    self._ranks[rank]["allocated_gpus"] -= ainfo["gpus"]
            freed_dumps = alloc.dumps()
        elif R is not None:
            for rank, ainfo in R._ranks.items():
                if rank in self._ranks:
                    self._ranks[rank]["allocated_cores"] -= ainfo["cores"]
                    self._ranks[rank]["allocated_gpus"] -= ainfo["gpus"]
            freed_dumps = R.dumps()
            if jobid in self._job_state:
                end_time, alloc = self._job_state[jobid]
                remaining = set(alloc._ranks.keys()) - set(R._ranks.keys())
                self._job_state[jobid] = (end_time, alloc._copy_from_ranks(remaining))
        else:
            _, alloc = self._job_state.pop(jobid, (0.0, None))
            if alloc is None:
                return
            for rank, ainfo in alloc._ranks.items():
                if rank in self._ranks:
                    self._ranks[rank]["allocated_cores"] -= ainfo["cores"]
                    self._ranks[rank]["allocated_gpus"] -= ainfo["gpus"]
            freed_dumps = alloc.dumps()
        self.log(
            syslog.LOG_DEBUG,
            f"free: {JobID(jobid).f58}: {freed_dumps}" + (" (final)" if final else ""),
        )
        self._bump()

    def update_expiration(self, jobid: int, expiration: float) -> None:
        """Update the end time for a tracked job."""
        if jobid in self._job_state:
            _, alloc = self._job_state[jobid]
            self._job_state[jobid] = (expiration, alloc)
            self._bump()

    def job_end_times(self) -> List[Tuple[int, float]]:
        """Return a list of ``(jobid, end_time)`` pairs for all tracked jobs."""
        return [(jid, end_time) for jid, (end_time, _) in self._job_state.items()]

    # ------------------------------------------------------------------
    # ResourcePoolImplementation — scheduling operations
    # ------------------------------------------------------------------

    def parse_resource_request(self, jobspec: dict) -> ResourceRequest:
        """Parse a V1 jobspec and return a :class:`ResourceRequest`."""
        return ResourceRequest.from_jobspec(jobspec)

    def check_feasibility(self, request) -> None:
        """Check whether a request is structurally satisfiable.

        Tests against total pool capacity (ignoring current allocations
        and availability) so that transient conditions don't affect the
        result.

        Args:
            request: A :class:`ResourceRequest` from
                :meth:`parse_resource_request`.

        Raises:
            InfeasibleRequest: If the request can never be satisfied by
                this pool's total capacity.
        """
        # Reject stepped and non-contiguous idset counts that this scheduler
        # cannot honor.  Such counts encode constraints (e.g. power-of-two
        # node counts) that the simple range allocator ignores; reject
        # immediately rather than silently violating the constraint.
        if request.node_count is not None and request.node_count.is_discrete:
            raise InfeasibleRequest(
                "node count specifies discrete valid values that this scheduler "
                "does not support; use a simple min-max range instead"
            )
        if request.slot_count is not None and request.slot_count.is_discrete:
            raise InfeasibleRequest(
                "slot count specifies discrete valid values that this scheduler "
                "does not support; use a simple min-max range instead"
            )
        self._check_feasibility(request)

    def alloc(self, jobid: int, request) -> "Rv1Pool":
        """Allocate resources for *jobid* matching *request*.

        Args:
            jobid (int): The job ID; stored in :attr:`_job_state`.
            request: A :class:`ResourceRequest` from
                :meth:`parse_resource_request`.

        Returns:
            A new :class:`Rv1Pool` containing the allocated resources.

        Raises:
            InsufficientResources: Resources temporarily insufficient.
            InfeasibleRequest: Request structurally infeasible.
        """
        if request.node_count is not None and request.node_count.is_discrete:
            raise InfeasibleRequest(
                "node count specifies discrete valid values that this scheduler "
                "does not support; use a simple min-max range instead"
            )
        if request.slot_count is not None and request.slot_count.is_discrete:
            raise InfeasibleRequest(
                "slot count specifies discrete valid values that this scheduler "
                "does not support; use a simple min-max range instead"
            )
        slot_size = request.slot_size
        gpu_per_slot = request.gpu_per_slot
        exclusive = request.exclusive
        constraint = request.constraint

        if constraint is not None and isinstance(constraint, str):
            constraint = json.loads(constraint)

        # Build candidate list: up ranks with enough free cores (and GPUs).
        # Each entry is (rank, info, free_cores, free_gpus).
        candidates = []
        for rank, info in self._ranks.items():
            if not info["up"]:
                continue
            free_cores = info["cores"] - info["allocated_cores"]
            free_gpus = info["gpus"] - info["allocated_gpus"]
            needed_cores = len(info["cores"]) if exclusive else slot_size
            if len(free_cores) < needed_cores:
                continue
            if gpu_per_slot > 0 and len(free_gpus) < gpu_per_slot:
                continue
            candidates.append((rank, info, free_cores, free_gpus))

        if constraint is not None:
            candidates = [
                (r, i, fc, fg)
                for r, i, fc, fg in candidates
                if self._matches_constraint(r, i, constraint)
            ]

        candidates = self._sort_candidates(candidates)

        selected, actual_nslots = self._select_resources(candidates, request)

        # Build result pool and update allocation state on self.
        # selected is [(rank, alloc_cores, alloc_gpus)] — info is looked up
        # directly so the override never holds a mutable reference to pool state.
        selected_ranks = {rank for rank, _, _ in selected}

        # Omit instance-local properties (RFC 20 leading '+') from the R
        # generated for the job. If every property is instance-local this
        # yields {}, which Rv1Set._build_dict() then omits from the encoded
        # R via its "if self._properties" guard.
        properties = {
            prop: ranks & selected_ranks
            for prop, ranks in self._properties.items()
            if ranks & selected_ranks and not prop.startswith("+")
        }
        ranks = {}
        for rank, alloc_cores, alloc_gpus in selected:
            info = self._ranks[rank]
            ranks[rank] = {
                "hostname": info["hostname"],
                "cores": alloc_cores,
                "gpus": alloc_gpus,
                "allocated_cores": set(alloc_cores),
                "allocated_gpus": set(alloc_gpus),
                "up": True,
            }
            info["allocated_cores"] |= alloc_cores
            info["allocated_gpus"] |= alloc_gpus
        slots = None
        if self._emit_slots:
            slots = self._assign_slots(ranks, request, actual_nslots)

        if request.duration > 0.0:
            end_time = time.time() + request.duration
        elif self._expiration > 0.0:
            end_time = self._expiration
        else:
            end_time = 0.0

        result = type(self)._from_state(
            expiration=0.0,
            starttime=0.0,
            has_nodelist=True,
            properties=properties,
            ranks=ranks,
            scheduling=self.scheduling,
            job_state={},
            log=self.log,
            source=self,
        )
        result._nslots = actual_nslots
        result._slots = slots
        self._job_state[jobid] = (end_time, result)
        self._bump()
        self.log(syslog.LOG_DEBUG, f"alloc: {JobID(jobid).f58}: {result.dumps()}")
        return result

    # ------------------------------------------------------------------
    # ResourcePoolImplementation — structural copies
    # ------------------------------------------------------------------

    def copy(self) -> "Rv1Pool":
        """Return a full independent copy preserving allocation state."""
        properties = {p: set(s) for p, s in self._properties.items()}
        ranks = {}
        for rank, info in self._ranks.items():
            ranks[rank] = dict(info)
            ranks[rank]["allocated_cores"] = set(info["allocated_cores"])
            ranks[rank]["allocated_gpus"] = set(info["allocated_gpus"])
        # Do not copy self.log: copies are used for simulation (forecast /
        # shadow-time) and their alloc/free calls must not emit log lines.
        return type(self)._from_state(
            expiration=self._expiration,
            starttime=self._starttime,
            has_nodelist=getattr(self, "_has_nodelist", False),
            properties=properties,
            ranks=ranks,
            scheduling=self.scheduling,
            job_state=dict(self._job_state),
            log=None,
            generation=self.generation,
            source=self,
        )

    def copy_allocated(self) -> Rv1Set:
        """Return an Rv1Set containing only the allocated resources.

        Properties are intersected with the allocated ranks so that
        queue/property information is preserved (e.g. for sched.resource-status).
        """
        new = object.__new__(Rv1Set)
        new._expiration = self._expiration
        new._starttime = self._starttime
        new._has_nodelist = False
        new._ranks = {
            rank: {
                "hostname": info["hostname"],
                "cores": frozenset(info["allocated_cores"]),
                "gpus": frozenset(info["allocated_gpus"]),
            }
            for rank, info in self._ranks.items()
            if info["allocated_cores"] or info["allocated_gpus"]
        }
        allocated_set = set(new._ranks)
        new._properties = {
            prop: ranks & allocated_set
            for prop, ranks in self._properties.items()
            if ranks & allocated_set
        }
        return new

    def copy_down(self) -> Rv1Set:
        """Return an Rv1Set containing only the down ranks."""
        new = object.__new__(Rv1Set)
        new._expiration = self._expiration
        new._starttime = self._starttime
        new._has_nodelist = False
        new._properties = {}
        new._ranks = {
            rank: {
                "hostname": info["hostname"],
                "cores": info["cores"],
                "gpus": info["gpus"],
            }
            for rank, info in self._ranks.items()
            if not info["up"]
        }
        return new

    def to_set(self) -> Rv1Set:
        """Return a topology+availability snapshot as an Rv1Set.

        The returned set contains all ranks with their topology (cores,
        gpus) and current up/down state, but no allocation information.
        """
        new = object.__new__(Rv1Set)
        new._expiration = self._expiration
        new._starttime = self._starttime
        new._has_nodelist = getattr(self, "_has_nodelist", False)
        new._properties = {p: set(s) for p, s in self._properties.items()}
        new._ranks = {
            rank: {
                "hostname": info["hostname"],
                "cores": info["cores"],
                "gpus": info["gpus"],
            }
            for rank, info in self._ranks.items()
        }
        return new

    # ------------------------------------------------------------------
    # Internal helpers
    # ------------------------------------------------------------------

    def _set_allocated(self, other: "Rv1Pool") -> None:
        """Mark resources in *other* as allocated in this pool."""
        for rank, oinfo in other._ranks.items():
            if rank in self._ranks:
                self._ranks[rank]["allocated_cores"] |= oinfo["cores"]
                self._ranks[rank]["allocated_gpus"] |= oinfo["gpus"]

    def _assign_slots(self, ranks: dict, request, nslots: int):
        """Return RFC 20 task slots for allocated *ranks*, or None.

        Each rank gets slot groups with the jobspec slot label that hold all
        allocated resources on the rank.  The slot count per rank is the
        number of slots that fit in the rank's cores.  If these counts do
        not sum to *nslots* (e.g. exclusive or custom selection), spread
        *nslots* evenly over the ranks instead.

        RFC 20 requires the resources of each type in a group to divide
        evenly among its slots, so a rank whose cores do not divide evenly
        gets two groups whose slot sizes differ by one core.  If the gpus do
        not divide evenly, if there are fewer slots than ranks, or if a rank
        has more slots than cores, no slots are assigned.  RFC 20 allows a
        scheduler to omit slots for a jobspec with one slot label.
        """
        label = request.slot_label
        order = sorted(ranks)
        if not order or nslots < len(order):
            return None
        slot_size = request.slot_size
        counts = {
            rank: len(ranks[rank]["cores"]) // slot_size if slot_size > 0 else 0
            for rank in order
        }
        if sum(counts.values()) != nslots or min(counts.values()) <= 0:
            base, extra = divmod(nslots, len(order))
            counts = {
                rank: base + (1 if i < extra else 0) for i, rank in enumerate(order)
            }
        if any(counts[rank] > len(ranks[rank]["cores"]) for rank in order):
            return None
        slots = {}
        for rank in order:
            groups = self._slot_groups(
                label, counts[rank], ranks[rank]["cores"], ranks[rank]["gpus"]
            )
            if groups is None:
                self.log(
                    syslog.LOG_DEBUG,
                    f"slots: omitted, {len(ranks[rank]['gpus'])} gpus on rank"
                    f" {rank} do not divide evenly among {counts[rank]} slots",
                )
                return None
            slots[rank] = groups
        return slots

    @staticmethod
    def _slot_groups(label: str, count: int, cores, gpus):
        """Return slot groups for *count* slots that hold *cores* and *gpus*.

        Each group is a tuple of label, count, and core and gpu idset
        strings.  If the cores do not divide evenly, give the first slots
        one more core than the rest, in a second group.  Return None if the
        gpus of a group do not divide evenly among its slots.
        """
        cores = sorted(cores)
        gpus = sorted(gpus)
        size, extra = divmod(len(cores), count)
        groups = []
        gpu_pos = 0
        for n, ncores, start in (
            (extra, size + 1, 0),
            (count - extra, size, extra * (size + 1)),
        ):
            if n == 0:
                continue
            ngpus = len(gpus) * n // count
            if ngpus % n != 0 or len(gpus) * n % count != 0:
                return None
            groups.append(
                (
                    label,
                    n,
                    str(IDset(cores[start : start + n * ncores])),
                    str(IDset(gpus[gpu_pos : gpu_pos + ngpus])),
                )
            )
            gpu_pos += ngpus
        return tuple(groups)

    def _sort_candidates(self, candidates: list) -> list:
        """Sort *candidates* for node selection order.

        Default: worst-fit (descending free cores, breaking ties by free GPUs).
        Subclasses may override to use a different ordering.
        """
        return sorted(
            candidates,
            key=lambda x: (len(x[2]), len(x[3])),
            reverse=True,
        )

    def _select_resources(self, candidates: list, request) -> tuple:
        """Select resources from *candidates* to satisfy *request*.

        *candidates* is a list of ``(rank, info, free_cores, free_gpus)``
        tuples, already filtered for availability and sorted by
        ``_sort_candidates``.

        .. warning::
           The *info* dict is live pool state shared with the parent Rv1Pool.
           Subclass overrides **must not mutate** it—mutation will corrupt
           resource tracking.  Read from *info* only; use the returned
           ``(rank, alloc_cores, alloc_gpus)`` tuples to specify allocations.

        Returns ``(selected, actual_nslots)`` where *selected* is a list of
        ``(rank, alloc_cores, alloc_gpus)`` tuples and *actual_nslots* is the
        total slot count to record in the allocated R (stored as
        ``execution.nslots``).

        Subclasses may override this method to implement topology-aware
        selection policies (e.g. locality or exclusivity within a chassis or
        rack).  The override receives the full candidate list with constraint
        filtering already applied.  If the request cannot be satisfied, the
        override must call ``self._check_feasibility(request)`` before raising
        :exc:`~flux.resource.ResourcePoolImplementation.InsufficientResources`
        so that a structurally impossible request is escalated to
        :exc:`~flux.resource.ResourcePoolImplementation.InfeasibleRequest`
        rather than retried indefinitely.
        """
        nnodes = request.nnodes
        nslots = request.nslots
        slot_size = request.slot_size
        gpu_per_slot = request.gpu_per_slot
        exclusive = request.exclusive
        selected: List[Tuple[int, frozenset, frozenset]] = []

        if nnodes > 0:
            nnodes_min = nnodes
            nnodes_target = request.nnodes_max
            slots_per_node = nslots // nnodes_min
            for rank, info, free_cores, free_gpus in candidates:
                if nnodes_target is not None and len(selected) >= nnodes_target:
                    break
                if exclusive:
                    if len(free_cores) < len(info["cores"]):
                        continue
                    alloc_cores = frozenset(free_cores)
                    alloc_gpus = frozenset(free_gpus)
                else:
                    need_cores = slots_per_node * slot_size
                    need_gpus = slots_per_node * gpu_per_slot
                    if len(free_cores) < need_cores or len(free_gpus) < need_gpus:
                        continue
                    alloc_cores = frozenset(sorted(free_cores)[:need_cores])
                    alloc_gpus = frozenset(sorted(free_gpus)[:need_gpus])
                selected.append((rank, alloc_cores, alloc_gpus))
            if len(selected) < nnodes_min:
                self._check_feasibility(request)
                raise InsufficientResources("insufficient resources")
            actual_nslots = slots_per_node * len(selected)
        else:
            nslots_min = nslots
            nslots_target = request.nslots_max
            allocated_slots = 0
            for rank, info, free_cores, free_gpus in candidates:
                if nslots_target is not None and allocated_slots >= nslots_target:
                    break
                free_core_slots = len(free_cores) // slot_size
                if gpu_per_slot > 0:
                    free_gpu_slots = len(free_gpus) // gpu_per_slot
                    free_slots = min(free_core_slots, free_gpu_slots)
                else:
                    free_slots = free_core_slots
                if nslots_target is not None:
                    take = min(free_slots, nslots_target - allocated_slots)
                else:
                    take = free_slots
                if take > 0:
                    ncores_take = take * slot_size
                    ngpus_take = take * gpu_per_slot
                    alloc_cores = frozenset(sorted(free_cores)[:ncores_take])
                    alloc_gpus = frozenset(sorted(free_gpus)[:ngpus_take])
                    selected.append((rank, alloc_cores, alloc_gpus))
                    allocated_slots += take
            if allocated_slots < nslots_min:
                self._check_feasibility(request)
                raise InsufficientResources("insufficient resources")
            actual_nslots = allocated_slots

        return selected, actual_nslots

    def _check_feasibility(self, request) -> None:
        """Raise :exc:`InfeasibleRequest` if *request* can structurally never
        be satisfied by this pool.

        Subclasses may override to add topology-aware feasibility checks on
        top of the base size and constraint checks.  Call
        ``super()._check_feasibility(request)`` first to run the base checks,
        then add subclass-specific checks.
        """
        nnodes = request.nnodes
        nslots = request.nslots
        slot_size = request.slot_size
        exclusive = request.exclusive
        gpu_per_slot = request.gpu_per_slot
        constraint = request.constraint
        if constraint is not None and isinstance(constraint, str):
            constraint = json.loads(constraint)
        all_candidates = list(self._ranks.items())
        if constraint is not None:
            all_candidates = [
                (r, i)
                for r, i in all_candidates
                if self._matches_constraint(r, i, constraint)
            ]

        if exclusive:
            need_nodes = max(nnodes, 1)
            eligible = [
                (r, i)
                for r, i in all_candidates
                if len(i["cores"]) >= slot_size
                and (gpu_per_slot == 0 or len(i["gpus"]) >= gpu_per_slot)
            ]
            if len(eligible) < need_nodes:
                raise InfeasibleRequest(
                    f"unsatisfiable request: need {need_nodes} exclusive node(s), "
                    f"only {len(eligible)} eligible",
                )
            return

        if nnodes > 0:
            slots_per_node = nslots // nnodes
            cores_per_node = slots_per_node * slot_size
            gpus_per_node = slots_per_node * gpu_per_slot
            eligible = [
                (r, i)
                for r, i in all_candidates
                if len(i["cores"]) >= cores_per_node and len(i["gpus"]) >= gpus_per_node
            ]
            if len(eligible) < nnodes:
                raise InfeasibleRequest(
                    f"unsatisfiable request: need {nnodes} node(s) with "
                    f"{cores_per_node} cores"
                    + (f" and {gpus_per_node} GPUs" if gpus_per_node else "")
                    + f" each, only {len(eligible)} eligible",
                )
            return

        # A slot must fit within a single rank, so check per-rank slot
        # capacity rather than total cores across all ranks.
        total_slots_avail = sum(len(i["cores"]) // slot_size for _, i in all_candidates)
        if total_slots_avail < nslots:
            total_cores = sum(len(i["cores"]) for _, i in all_candidates)
            raise InfeasibleRequest(
                f"unsatisfiable request: need {nslots} slot(s) of "
                f"{slot_size} core(s), only {total_slots_avail} such "
                f"slot(s) available (total cores: {total_cores})",
            )
        if gpu_per_slot > 0:
            total_gpu_slots = sum(
                min(len(i["cores"]) // slot_size, len(i["gpus"]) // gpu_per_slot)
                for _, i in all_candidates
            )
            if total_gpu_slots < nslots:
                total_gpus = sum(len(i["gpus"]) for _, i in all_candidates)
                raise InfeasibleRequest(
                    f"unsatisfiable request: need {nslots} slot(s) with "
                    f"{gpu_per_slot} GPU(s) each, only {total_gpu_slots} "
                    f"available (total GPUs: {total_gpus})",
                )
