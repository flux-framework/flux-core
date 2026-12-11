#!/bin/false
##############################################################
# Copyright 2019 Lawrence Livermore National Security, LLC
# (c.f. AUTHORS, NOTICE.LLNS, COPYING)
#
# This file is part of the Flux resource manager framework.
# For details, see https://github.com/flux-framework.
#
# SPDX-License-Identifier: LGPL-3.0
##############################################################

import argparse
import errno
import json
import logging
import math
import os.path
import sys
import time
from itertools import combinations

import flux
from flux.cli.argparse import FluxArgumentParser
from flux.eventlog import EventLogFormatter
from flux.hostlist import Hostlist
from flux.idset import IDset
from flux.queue import QueueConf, queue_config_fetch
from flux.resource import (
    ResourceJournalConsumer,
    ResourceSet,
    ResourceStatus,
    SchedResourceList,
    resource_list,
    resource_status,
)
from flux.rpc import RPC
from flux.util import (
    AltField,
    ColorAction,
    Deduplicator,
    FilterActionSetUpdate,
    UtilConfig,
    parse_fsd,
)


class FluxResourceConfig(UtilConfig):
    """flux-resource specific user configuration class"""

    builtin_formats = {}
    builtin_formats["status"] = {
        "default": {
            "description": "Default flux-resource status format string",
            "format": "{state:>12} {color_up}{up:>2}{color_off} {nnodes:>6} {nodelist}",
        },
        "long": {
            "description": "Long flux-resource status format string",
            "format": (
                "{state:>12} {color_up}{up:>2}{color_off} "
                "{nnodes:>6} +:{reason:<30.30} {nodelist}"
            ),
        },
    }
    builtin_formats["drain"] = {
        "long": {
            "description": "Long flux-resource drain format string",
            "format": (
                "{timestamp!d:%b%d %R::<12} {state:<8.8} {ranks:<8.8+} "
                "+:{reason:<30.30} {nodelist}"
            ),
        },
        "default": {
            "description": "Default flux-resource drain format string",
            "format": (
                "{timestamp!d:%b%d %R::<12} {state:<8.8} {reason:<30.30+} {nodelist}"
            ),
        },
    }
    builtin_formats["list"] = {
        "default": {
            "description": "Default flux-resource list format string",
            "format": (
                "{state:>10} ?+:{queue:<5} ?:{propertiesx:<10.10+} {nnodes:>6} "
                "+:{ncores:>6} ?+:{ngpus:>5} {nodelist}"
            ),
        },
        "rlist": {
            "description": "Format including resource list details",
            "format": (
                "{state:>10} ?+:{queue:<5} ?:{propertiesx:<10.10+} {nnodes:>6} "
                "+:{ncores:>6} ?:+{ngpus:>5} {rlist}"
            ),
        },
    }

    def __init__(self, subcommand):
        initial_dict = {}
        for key, value in self.builtin_formats.items():
            initial_dict[key] = {"formats": value}
        super().__init__(
            name="flux-resource", subcommand=subcommand, initial_dict=initial_dict
        )

    def validate(self, path, conf):
        """Validate a loaded flux-resource config file as dictionary"""

        for key, value in conf.items():
            if key in ["status", "list", "drain"]:
                for key2, val2 in value.items():
                    if key2 == "formats":
                        self.validate_formats(path, val2)
                    elif key == "list" and key2 == "hidden-queues":
                        if not isinstance(val2, list) or not all(
                            isinstance(q, str) for q in val2
                        ):
                            raise ValueError(
                                f"{path}: list.hidden-queues must be a list of strings"
                            )
                    else:
                        raise ValueError(f"{path}: invalid key {key}.{key2}")
            else:
                raise ValueError(f"{path}: invalid key {key}")


def reload(args):
    """
    Send a "reload" request to resource module
    """
    RPC(
        flux.Flux(),
        "resource.reload",
        {"path": os.path.realpath(args.path), "xml": args.xml, "force": args.force},
        nodeid=0,
    ).get()


def acquire_mute(args):
    """
    Send an "acquire-mute" request to resource module, to avoid the stream of
    DOWN acquire responses to the scheduler during shutdown.
    """
    RPC(flux.Flux(), "resource.acquire-mute", {}, nodeid=0).get()


def drain(args):
    """
    Send a drain request to resource module for args.targets, if args.targets
    not specified, then list currently drained targets
    """
    if args.targets is None:
        drain_list(args)
        return
    payload = {
        "targets": args.targets,
    }
    if args.update and args.force:
        LOGGER.error("Only one of --force and --update may be specified")
        sys.exit(1)
    if args.update:
        payload["mode"] = "update"
    elif args.force == 1:
        payload["mode"] = "overwrite"
    elif args.force == 2:
        payload["mode"] = "force-overwrite"
    if args.reason:
        payload["reason"] = " ".join(args.reason)
    try:
        RPC(
            flux.Flux(),
            "resource.drain",
            payload,
            nodeid=0,
        ).get()
    except OSError as exc:
        LOGGER.error(exc)
        if exc.errno == errno.EEXIST:
            LOGGER.info("Use --force to overwrite existing drain reason")
        sys.exit(1)


def undrain(args):
    """
    Send an "undrain" request to resource module for args.targets
    """
    if args.update and args.force:
        LOGGER.error("Only one of --force and --update may be specified")
        sys.exit(1)
    payload = {"targets": args.targets}
    if args.update:
        payload["mode"] = "update"
    elif args.force == 1:
        payload["mode"] = "overwrite"
    elif args.force == 2:
        payload["mode"] = "force-overwrite"
    if args.reason:
        payload["reason"] = " ".join(args.reason)
    RPC(flux.Flux(), "resource.undrain", payload, nodeid=0).get()


def queue_conf(args, queue_conf_rpc):
    """
    Return the effective queue configuration as a name->entry dict, where
    each entry has its effective "requires" (an RFC 33 virtual queue's is
    resolved from its parent) and, for a virtual queue, its "parent". This
    is the job-manager's authoritative view.

    'queue_conf_rpc' is a queue_config_fetch() request the caller has
    already sent (so it can overlap with other RPCs). It is required on the
    online path and must be non-None unless ``--config-file`` is set. The
    hidden --config-file/--from-stdin test options derive the config from a
    file instead. Returns an empty dict when there is no source.
    """
    if args.config_file:
        with open(args.config_file) as fp:
            conf = QueueConf.from_config(json.load(fp))
    elif queue_conf_rpc is None:
        return {}
    else:
        conf = queue_conf_rpc.get()
    #  Return the raw name->entry dict: the resource rendering below iterates
    #  entries (filtering hidden/virtual queues, testing membership) rather
    #  than doing per-queue lookups, so QueueConf.entries fits it directly.
    return conf.entries


class QueueResources:
    """
    Convenience class to map queues to resource sets
    """

    def __init__(self, resource_set, queues):
        self._queues = {}
        for name, entry in queues.items():
            if "requires" in entry:
                result = resource_set.copy_constraint({"properties": entry["requires"]})
            else:
                result = resource_set.copy()
            self._queues[name] = result

    def queue(self, queue):
        if queue not in self._queues:
            raise ValueError(f"{queue}: no such queue")
        return self._queues[queue]


def ranks_by_queue(resource_set, queue_config, queues):
    """
    Return all ranks associated with a list of queues
    Args:
        resource_set: The resource set to query
        queue_config: effective queue config as a name->entry dict (see
            queue_conf())
        queues: one or more queues specified as a comma-separated string
    """
    queue_resources = QueueResources(resource_set, queue_config)
    ranks = IDset()
    for queue in queues:
        ranks.add(queue_resources.queue(queue).ranks)
    return ranks


class ResourceStatusLine:
    """Information specific to a given flux resource status line"""

    def __init__(self, state, online, ranks, nodelist, reason="", timestamp=""):
        self._state = state
        self._online = online
        self._ranks = IDset(ranks)
        #  nodelist is the rank-ordered Hostlist for the whole instance.
        #  The hostlist for this line is derived from its ranks so that
        #  combining lines that share ranks does not duplicate hosts.
        self._nodelist = nodelist
        self._hostlist = None
        self.reason = reason
        self.timestamp = timestamp

    def update(self, ranks):
        self._ranks.add(ranks)
        self._hostlist = None

    @property
    def hostlist(self):
        if self._hostlist is None:
            self._hostlist = self._nodelist[self._ranks]
        return self._hostlist

    @property
    def statex(self):
        return self._state

    @property
    def state(self):
        state = self._state
        if not self._online:
            state += "*"
        return state

    @property
    def offline(self):
        return not self._online

    @property
    def status(self):
        return "online" if self._online else "offline"

    @property
    def color_up(self):
        return "\033[01;32m" if self._online else "\033[01;31m"

    @property
    def color_off(self):
        return "\033[0;0m"

    @property
    def up(self):
        return AltField("✔", "y") if self._online else AltField("✗", "n")

    @property
    def nodelist(self):
        return str(self.hostlist)

    @property
    def ranks(self):
        return str(self._ranks)

    @property
    def nnodes(self):
        return self._ranks.count()

    def __repr__(self):
        return f"{self.state} {self.hostlist}"


def status_excluded(online, include_online, include_offline):
    """
    Return true if the current online status is excluded
    """
    included = (online and include_online) or (not online and include_offline)
    return not included


def statuslines(rstatus, states, formatter, include_online=True, include_offline=True):
    """
    Given a ResourceStatus object and OutputFormat formatter,
    return a set of deduplicated ResourceStatusLine objects for
    display.
    """
    result = Deduplicator(
        formatter=formatter,
        except_fields=["nodelist", "ranks", "nnodes"],
        combine=lambda line, arg: line.update(arg.ranks),
    )
    states = set(states)
    for state in ["avail", "exclude", "allocated", "torpid", "dirty", "housekeeping"]:
        if not states & {state, "all"}:
            continue
        for online in (True, False):
            if status_excluded(online, include_online, include_offline):
                continue
            status_ranks = rstatus["online" if online else "offline"]
            ranks = rstatus[state].intersect(status_ranks)
            result.append(ResourceStatusLine(state, online, ranks, rstatus.nodelist))
    for state in ["draining", "drained"]:
        if not states & {state, "all"}:
            continue
        ranks = rstatus[state]
        if not ranks:
            if not status_excluded(True, include_online, include_offline):
                # Append one empty line for "draining" and "drained":
                result.append(ResourceStatusLine(state, True, "", rstatus.nodelist))
        for rank in ranks:
            online = rank in rstatus.online
            if status_excluded(online, include_online, include_offline):
                continue
            info = rstatus.get_drain_info(rank)
            result.append(
                ResourceStatusLine(
                    state,
                    online,
                    rank,
                    rstatus.nodelist,
                    timestamp=info.timestamp,
                    reason=info.reason,
                )
            )
    return result


def status_help(args, valid_states, headings):
    if args.states == "help":
        LOGGER.info("valid states: %s", ",".join(valid_states))
    sys.exit(0)


def status_get_state_list(args, valid_states, default_states):
    #  Get list of states from command, or a default:
    if args.states:
        states = args.states
    else:
        states = default_states

    #  Warn if listed state is not valid
    states = states.split(",")
    for state in states:
        if state not in valid_states:
            LOGGER.error("Invalid resource state %s specified", state)
            LOGGER.info("valid states: %s", ",".join(valid_states))
            sys.exit(1)

    #  If only offline and/or online are specified, then append other
    #  default states to states list, o/w status will return nothing
    copy = list(filter(lambda x: x not in ("offline", "online"), states))
    if not copy:
        states.extend(default_states.split(","))

    #  Expand special "drain" state to "draining", "drained"
    if "drain" in states:
        states.remove("drain")
        states.extend(("draining", "drained"))
    return states


def status(args):
    valid_states = [
        "all",
        "online",
        "avail",
        "offline",
        "exclude",
        "drain",
        "draining",
        "drained",
        "torpid",
        "dirty",
        "allocated",
        "housekeeping",
    ]
    default_states = "avail,exclude,draining,drained,torpid,dirty,housekeeping"

    headings = {
        "state": "STATE",
        "statex": "STATE",
        "nnodes": "NNODES",
        "ranks": "RANKS",
        "nodelist": "NODELIST",
        "reason": "REASON",
        "timestamp": "TIME",
        "status": "STATUS",
        "up": "UP",
        "up.ascii": "UP",
        "color_up": "",
        "color_off": "",
    }

    #  Emit list of valid states if requested
    if args.states == "help":
        status_help(args, valid_states, headings)

    #  Get state list from args or defaults:
    states = status_get_state_list(args, valid_states, default_states)

    fmt = FluxResourceConfig("status").load().get_format_string(args.format)

    handle = None
    queue_conf_rpc = None

    #  Get payload from stdin or from resource.status RPC:
    if args.from_stdin:
        input_str = sys.stdin.read()
        rstatus = ResourceStatus(json.loads(input_str) if input_str else None)
    else:
        handle = flux.Flux()
        #  Send the queue config request (only needed for --queue) before
        #  resource.status .get(), so the two overlap:
        if args.queue:
            queue_conf_rpc = queue_config_fetch(handle)
        rstatus = resource_status(handle).get()

    if args.queue:
        try:
            rstatus.filter(
                ranks_by_queue(
                    rstatus.rset,
                    queue_conf(args, queue_conf_rpc),
                    args.queue,
                )
            )
        except ValueError as exc:
            raise ValueError(f"--queue: {exc}") from None

    if args.include:
        try:
            rstatus.filter(include=args.include)
        except (ValueError, TypeError) as exc:
            raise ValueError(f"--include: {exc}") from None

    formatter = flux.util.OutputFormat(fmt, headings=headings)

    # Remove any `{color*}` fields if color is off
    if not args.color.enabled:
        formatter = formatter.copy(except_fields=["color_up", "color_off"])

    #  Skip empty lines unless --states or --skip-empty
    skip_empty = args.skip_empty or not args.states

    #  Skip empty offline lines unless offline explicitly requested
    skip_empty_offline = "offline" not in states

    #  Include both online and offline lines by default, except if
    #  one of those statuses are explicitly requested, then it
    #  becomes exclusive (unless both are present).
    include_online = "online" in states or "offline" not in states
    include_offline = "offline" in states or "online" not in states

    #  Remove drained/draining ranks from torpid and dirty sets if these
    #  are in the list of displayed states
    for drain_state in ("draining", "drained"):
        if "all" in states or drain_state in states:
            rstatus.torpid -= rstatus.get_idset(drain_state)
            rstatus.dirty -= rstatus.get_idset(drain_state)

    lines = []
    for line in statuslines(
        rstatus,
        states,
        formatter,
        include_online=include_online,
        include_offline=include_offline,
    ):
        if line.nnodes == 0:
            if skip_empty or line.offline and skip_empty_offline:
                continue
        lines.append(line)
    formatter.print_items(lines, no_header=args.no_header)


def drain_list(args):
    fmt = FluxResourceConfig("drain").load().get_format_string(args.format)
    args.from_stdin = False
    args.config_file = False
    args.format = fmt
    args.states = "drain"
    args.skip_empty = True
    status(args)


class ResourceSetExtra(ResourceSet):
    def __init__(  # lgtm[py/missing-call-to-init]
        self,
        arg=None,
        version=1,
        queue_config=None,
        queue=None,
        queue_filter=None,
        hidden_queues=None,
    ):
        self.queue_config = queue_config or {}
        self._queue = queue
        self._queue_filter = queue_filter
        self._hidden_queues = hidden_queues or set()
        if isinstance(arg, ResourceSet):
            self._rset = arg
            if arg.state:
                self.state = arg.state
        else:
            self._rset = ResourceSet(arg, version)

    def __getattr__(self, attr):
        return getattr(self._rset, attr)

    @property
    def propertiesx(self):
        properties = json.loads(self.get_properties())
        #  Strip properties used only for queue membership, so they are not
        #  displayed as ordinary resource properties: the queue names, and
        #  each queue's instance-local membership property (the "+NAME" of a
        #  queue that declares 'hosts'). An ordinary property named by
        #  'requires' is kept, since it describes the resource itself and is
        #  meaningful outside the queue.
        for name, entry in self.queue_config.items():
            properties.pop(name, None)
            for prop in entry.get("requires", []):
                if prop.startswith("+"):
                    properties.pop(prop, None)
        return ",".join(properties.keys())

    @property
    def queue(self):
        #  Note: queue may be set manually in self._queue for an empty
        #  ResourceSet, which cannot otherwise have an associated queue.
        if self._queue is not None:
            return self._queue

        #  If self._queue is not set, then build list of queues from
        #  set properties and queue configuration:
        queues = ""
        if self.queue_config:
            if not self.ranks:
                return ""
            properties = json.loads(self.get_properties())
            for key, entry in self.queue_config.items():
                if self._queue_filter:
                    if key not in self._queue_filter:
                        continue
                elif key in self._hidden_queues:
                    continue
                # RFC 33 virtual queues: only emit a vqueue name when it
                # was explicitly requested via -q (i.e. is in the filter),
                # otherwise it would match every node in the default QUEUE
                # column via its resolved parent's requires:
                if "parent" in entry and not self._queue_filter:
                    continue
                if "requires" not in entry or set(entry["requires"]).issubset(
                    set(properties)
                ):
                    queues = queues + "," + key if queues else key
        return queues


def split_by_property_combinations(rset):
    """
    Split a resource set by all combinations of its properties.
    This is done in hopes of splitting a resource into the minimum number
    of subsets that may produce unique lines in the resource listing output.
    """

    def constraint_combinations(rset):
        properties = set(json.loads(rset.get_properties()).keys())
        sets = [
            set(combination)
            for i in range(1, len(properties) + 1)
            for combination in combinations(properties, i)
        ]
        # Also include the empty set, i.e. resources with no properties
        sets.append(set())

        # generate RFC 31 constraint objects for each property combination
        result = []
        for cset in sets:
            diff = properties - cset
            cset.update(["^" + x for x in diff])
            result.append({"properties": list(cset)})
        return result

    return [rset.copy_constraint(x) for x in constraint_combinations(rset)]


def resources_uniq_lines(
    resources, states, formatter, queue_config, queues=None, hidden_queues=None
):
    """
    Generate a set of resource sets that would produce unique lines given
    the ResourceSet formatter argument. Include only the provided states
    """
    hidden_queues = hidden_queues or set()
    #  uniq_fields are the fields on which to combine like results
    uniq_fields = ["state", "properties", "propertiesx", "queue"]

    #
    #  Create the uniq format by combining all provided uniq fields:
    #   (but only if > 1 field was provided or "state" is in the list of
    #   fields. This allows something like
    #
    #       flux resource -s all -no {properties}
    #
    #   to work as expected)
    #
    uniq_fmt = ""
    if len(formatter.fields) > 1 or "state" in formatter.fields:
        for field in formatter.fields:
            if field in uniq_fields:
                uniq_fmt += "{" + field + "}:"

    fmt = flux.util.OutputFormat(uniq_fmt, headings=formatter.headings)

    #  If specific queues were requested, save them as a filter for
    #  ResourceSetExtra.queue before expanding 'queues' to the full
    #  configured queue list below. propertiesx always strips all
    #  configured queue names regardless of the filter.
    queue_filter = queues if queues else None

    #  Get a list of configured queues if a specific list of queues
    #  was not supplied by the caller. Hidden queues are excluded from the
    #  default list but are still visible when explicitly requested via -q.
    #  RFC 33 virtual queues are excluded from this default list, since
    #  they share their parent's resources and would otherwise duplicate
    #  the parent's rows. When requested explicitly via -q they are kept
    #  (queues == args.queue is truthy, so this branch is skipped) and
    #  resolve to their parent's slice in ResourceSetExtra.queue.
    #  If no queues are configured then one "anonymous" queue is simulated
    #  with [None].
    if not queues:
        if queue_config:
            queues = [
                q
                for q, entry in queue_config.items()
                if q not in hidden_queues and "parent" not in entry
            ]
            if not queues:
                queues = [None]
        else:
            queues = [None]

    #  Create a mapping of resources sets that generate uniq "lines":
    lines = {}
    for state in states:
        if not resources[state].ranks:
            #
            #  If there are no resources in this state, generate an empty
            #   resource set for output purposes. O/w the output for this
            #   state would be suppressed.
            #
            for queue in queues:
                rset = ResourceSetExtra(queue_config=queue_config, queue=queue)
                rset.state = state
                key = fmt.format(rset)
                if key not in lines:
                    lines[key] = rset
                else:
                    lines[key].add(rset)
            continue

        for rset in split_by_property_combinations(resources[state]):
            if not rset.ranks:
                continue
            rset.state = state
            rset = ResourceSetExtra(
                rset,
                queue_config=queue_config,
                queue_filter=queue_filter,
                hidden_queues=hidden_queues,
            )
            key = fmt.format(rset)

            if key not in lines:
                lines[key] = rset
            else:
                lines[key].add(rset)

    return lines


def get_resource_list(args):
    """
    Common function for list_handler() and emit_R()
    """
    valid_states = ["up", "down", "allocated", "free", "all"]
    handle = None

    args.states = args.states.split(",")
    for state in args.states:
        if state not in valid_states:
            LOGGER.error("Invalid resource state %s specified", state)
            sys.exit(1)

    queue_conf_rpc = None
    if args.from_stdin:
        resources = SchedResourceList(json.load(sys.stdin))
    else:
        handle = flux.Flux()
        queue_conf_rpc = queue_config_fetch(handle)
        resources = resource_list(handle).get()

    #  The job-manager may be unavailable (e.g. not loaded); still list
    #  resources, just without queue annotation.
    try:
        queue_config_dict = queue_conf(args, queue_conf_rpc)
    except OSError as e:
        LOGGER.warning("Could not get queue configuration: " + str(e))
        queue_config_dict = {}

    if args.queue:
        try:
            resources.filter(
                ranks_by_queue(resources.all, queue_config_dict, args.queue)
            )
        except ValueError as exc:
            raise ValueError(f"--queue: {exc}") from None

    if args.include:
        try:
            resources.filter(include=args.include)
        except (ValueError, TypeError) as exc:
            raise ValueError(f"--include: {exc}") from None

    return resources, queue_config_dict


def sort_output(args, items):
    """
    Sort by args.states order, then first rank in resource set
    """
    statepos = {x[1]: x[0] for x in enumerate(args.states)}
    return sorted(items, key=lambda x: (statepos[x.state], x.ranks.first()))


def list_handler(args):
    headings = {
        "state": "STATE",
        "queue": "QUEUE",
        "properties": "PROPERTIES",
        "propertiesx": "PROPERTIES",
        "nnodes": "NNODES",
        "ncores": "NCORES",
        "ngpus": "NGPUS",
        "ranks": "RANKS",
        "nodelist": "NODELIST",
        "rlist": "LIST",
    }
    resources, queue_config_dict = get_resource_list(args)

    list_config = FluxResourceConfig("list").load()
    fmt = list_config.get_format_string(args.format)
    formatter = flux.util.OutputFormat(fmt, headings=headings)
    hidden_queues = set(list_config.config.get("hidden-queues", []))

    lines = resources_uniq_lines(
        resources,
        args.states,
        formatter,
        queue_config_dict,
        queues=args.queue,
        hidden_queues=hidden_queues,
    )
    items = sort_output(args, lines.values())
    if args.skip_empty or (args.include and not args.no_skip_empty):
        items = [x for x in items if x.ranks]
    formatter.print_items(items, no_header=args.no_header)


def info(args):
    """Convenience function that wraps flux-resource list"""
    if not args.states:
        args.states = "all"
    args.no_header = True
    args.format = "{nnodes} Nodes, {ncores} Cores, {ngpus} GPUs"
    list_handler(args)


def emit_R(args):
    """Emit R in JSON on stdout for requested set of resources"""
    resources, _ = get_resource_list(args)

    rset = ResourceSet()
    rset.starttime = resources["all"].starttime
    rset.expiration = resources["all"].expiration
    for state in args.states:
        try:
            rset.add(resources[state])
        except AttributeError:
            raise ValueError(f"unknown state {state}")
    print(rset.encode())


def hl_intersect(hl1, hl2):
    for host in hl1:
        if host in hl2:
            return True
    return False


class Targets:
    """
    Match a set of targets in the resource eventlog given as either hosts
    or ranks. If targets is None, match all entries.
    """

    def __init__(self, handle, targets):
        self.all = False
        self.got_sentinel = False

        # If no targets given then default to all targets
        if targets is None:
            self.all = True
            return

        self.got_ranks = False
        self.got_hosts = False
        self.ranks = None
        self.hosts = None

        self.hostlist = Hostlist(handle.attr_get("hostlist"))
        try:
            self.ranks = IDset(targets)
            self.got_ranks = True
        except ValueError:
            try:
                self.hosts = Hostlist(targets)
                self.got_hosts = True
            except ValueError:
                raise ValueError(f"invalid targets {targets}")

        self.__remap()

    def __remap(self):
        """Remap target hosts or ranks based on current hostlist"""
        if not self.hosts:
            self.hosts = self.hostlist[self.ranks]
        else:
            self.ranks = IDset(self.hostlist.index(self.hosts))

    def __match_idset(self, event):
        key = "idset"
        if "ranks" in event.context:
            key = "ranks"
        if key in event.context:
            ranks = IDset(event.context[key])
            return len(self.ranks.intersect(ranks)) > 0
        return False

    def __match_nodelist(self, event):
        if "nodelist" in event.context:
            nodelist = Hostlist(event.context["nodelist"])
            return hl_intersect(self.hosts, nodelist)
        return False

    def match(self, event):
        """Return true if this event matches either idset or hosts"""
        if self.all:
            return True

        if event.name == "restart":
            # Note: the restart event should be used to recreate hosts and/or
            # ranks based on the new mapping in this event. However, this is
            # skipped for now since there is no guarantee that historical
            # events (in which rank mapping may be different than now) are
            # preceded by a "restart" event.
            pass

        # If user provided ranks, then only try to match ranks:
        # This is needed in the case of multiple brokers per node to avoid
        # erroneously matching all ranks.
        if self.got_ranks:
            return self.__match_idset(event)

        # O/w, try to match nodelist first
        if self.__match_nodelist(event):
            return True

        # Finally, if hosts provided, try idset (covers idset-only events):
        if self.got_hosts and self.__match_idset(event):
            return True

        return False


def eventlog(args):
    """Show the resource eventlog"""
    timeout = -1.0
    if args.human:
        args.format = "text"
        args.time_format = "human"
    if args.color is None:
        args.color = "auto"
    if args.wait:
        args.follow = True
    if args.timeout:
        timeout = parse_fsd(args.timeout) + time.time()

    h = flux.Flux()
    targets = Targets(h, args.include)

    evf = EventLogFormatter(
        format=args.format, timestamp_format=args.time_format, color=args.color
    )
    # The sentinel event is only used if we're not following the eventlog:
    sentinel = not args.follow
    consumer = ResourceJournalConsumer(h, include_sentinel=sentinel).start()
    while True:
        # Note: timeout=-1.0 if args.timeout not specified, this sets
        # consumer.poll() timeout < 0., which means unlimited
        #
        event = consumer.poll(timeout=timeout - time.time())
        if event is None or event.is_empty():
            break
        if targets.match(event):
            print(evf.format(event))
            if (
                args.wait
                and event.name == args.wait
                and args.match_context.match(event.context)
            ):
                break
    consumer.stop()


class KVArgs:
    def __init__(self):
        self._kv = {}

    def append(self, arg):
        try:
            key, val = arg.split("=", 1)
        except ValueError:
            raise argparse.ArgumentTypeError(
                f"invalid KEY=VAL argument: {arg!r} (missing '=')"
            )
        if not key:
            raise argparse.ArgumentTypeError(
                f"invalid KEY=VAL argument: {arg!r} (empty key)"
            )
        try:
            self._kv[key] = json.loads(val)
        except json.decoder.JSONDecodeError:
            self._kv[key] = val

    def match(self, other_dict: dict) -> bool:
        """
        Return True if all key/value pairs match `other` (empty matches all).
        Note: floats are matched using an absolute tolerance of 1e-5
        """
        for key, val in self._kv.items():
            other = other_dict.get(key)
            if isinstance(other, float):
                try:
                    val = float(val)
                    if not math.isclose(val, other, rel_tol=0, abs_tol=1e-5):
                        return False
                except (ValueError, TypeError):
                    return False
            else:
                if other != val:
                    return False
        return True

    def __repr__(self):
        return f"KVArgs({self._kv!r})"


class KVArgsAction(argparse.Action):
    def __init__(self, option_strings, dest, **kwargs):
        kwargs.setdefault("default", KVArgs())
        kwargs.setdefault("metavar", "KEY=VAL")
        kwargs["type"] = str
        super().__init__(option_strings, dest, **kwargs)

    def __call__(self, parser, namespace, values, option_string=None):
        getattr(namespace, self.dest).append(values)


LOGGER = logging.getLogger("flux-resource")


@flux.util.CLIMain(LOGGER)
def main():
    sys.stdout = open(
        sys.stdout.fileno(), "w", encoding="utf8", errors="surrogateescape"
    )

    parser = FluxArgumentParser(prog="flux-resource")
    subparsers = parser.add_subparsers(
        title="subcommands", description="", dest="subcommand"
    )
    subparsers.required = True

    acquire_mute_parser = subparsers.add_parser(
        "acquire-mute", help="Stop sending resource.acquire responses"
    )
    acquire_mute_parser.set_defaults(func=acquire_mute)

    drain_parser = subparsers.add_parser(
        "drain", help="Drain nodes, or list drained nodes"
    )
    drain_parser.add_argument(
        "-f",
        "--force",
        action="count",
        default=0,
        help="Force overwrite of existing drain reason. Specify twice "
        + "to also update drain timestamp.",
    )
    drain_parser.add_argument(
        "-u",
        "--update",
        action="store_true",
        help="Update only. Do not return an error if one or more targets "
        + "are already drained. Do not overwrite any existing drain reason.",
    )
    drain_parser.add_argument(
        "-i",
        "--include",
        metavar="TARGETS",
        help="Include only specified targets in output set. TARGETS may be "
        + "provided as an idset or hostlist.",
    )
    drain_parser.add_argument(
        "-q",
        "--queue",
        action=FilterActionSetUpdate,
        default=set(),
        metavar="QUEUE,...",
        help="Include only specified queues in output",
    )
    drain_parser.add_argument(
        "-o",
        "--format",
        default="default",
        help="Specify output format using Python's string format syntax "
        + "or a defined format by name "
        + "(only used when no drain targets specified)",
    )
    drain_parser.add_argument(
        "-n", "--no-header", action="store_true", help="Suppress header output"
    )
    drain_parser.add_argument(
        "-L",
        "--color",
        action=ColorAction,
    )
    drain_parser.add_argument(
        "targets", nargs="?", help="List of targets to drain (IDSET or HOSTLIST)"
    )
    drain_parser.add_argument("reason", help="Reason", nargs=argparse.REMAINDER)
    drain_parser.set_defaults(func=drain)

    undrain_parser = subparsers.add_parser("undrain", help="Undrain nodes")
    undrain_parser.add_argument(
        "-u",
        "--update",
        action="store_true",
        help="Update only. Do not return an error if one or more targets "
        + "are not drained. Do not overwrite any existing undrain reason.",
    )
    undrain_parser.add_argument(
        "-f",
        "--force",
        action="count",
        default=0,
        help="Force overwrite of existing undrain reason. Specify twice "
        + "to also update undrain timestamp.",
    )
    undrain_parser.add_argument(
        "targets", help="List of targets to resume (IDSET or HOSTLIST)"
    )
    undrain_parser.add_argument("reason", help="Reason", nargs=argparse.REMAINDER)
    undrain_parser.set_defaults(func=undrain)

    status_parser = subparsers.add_parser(
        "status", help="Show the system view of resources"
    )
    status_parser.add_argument(
        "-o",
        "--format",
        default="default",
        help="Specify output format using Python's string format syntax "
        + "or a defined format by name (use 'help' to get a list of names)",
    )
    status_parser.add_argument(
        "-s",
        "--states",
        hidden_aliases=("--state",),
        metavar="STATE,...",
        values="all|online|avail|offline|exclude|drain|draining|drained|"
        + "torpid|allocated|housekeeping,...",
        help="Output resources in given states",
    )
    status_parser.add_argument(
        "-i",
        "--include",
        metavar="TARGETS",
        help="Include only specified targets in output set. TARGETS may be "
        + "provided as an idset or hostlist.",
    )
    status_parser.add_argument(
        "-q",
        "--queue",
        action=FilterActionSetUpdate,
        default=set(),
        metavar="QUEUE,...",
        help="Include only specified queues in output",
    )
    status_parser.add_argument(
        "-n", "--no-header", action="store_true", help="Suppress header output"
    )
    status_parser.add_argument(
        "-L",
        "--color",
        action=ColorAction,
    )
    status_parser.add_argument(
        "--from-stdin", action="store_true", help=argparse.SUPPRESS
    )
    status_parser.add_argument("--config-file", metavar="FILE", help=argparse.SUPPRESS)
    status_parser.add_argument(
        "--skip-empty",
        action="store_true",
        help="Skip empty lines of output even with --states",
    )
    status_parser.set_defaults(func=status)

    list_parser = subparsers.add_parser(
        "list", help="Show the scheduler view of resources"
    )
    list_parser.add_argument(
        "-o",
        "--format",
        default="default",
        help="Specify output format using Python's string format syntax "
        + "or a defined format by name (use 'help' to get a list of names)",
    )
    list_parser.add_argument(
        "-s",
        "--states",
        hidden_aliases=("--state",),
        metavar="STATE,...",
        values="up|down|allocated|free|all,...",
        default="free,allocated,down",
        help="Output resources in given states",
    )
    list_parser.add_argument(
        "-i",
        "--include",
        metavar="TARGETS",
        help="Include only specified targets in output set. TARGETS may be "
        + "provided as an idset or hostlist.",
    )
    list_parser.add_argument(
        "-q",
        "--queue",
        action=FilterActionSetUpdate,
        default=set(),
        metavar="QUEUE,...",
        help="Include only specified queues in output",
    )
    list_parser.add_argument(
        "--skip-empty",
        action="store_true",
        help="Skip empty lines. This is the default with -i, --include.",
    )
    list_parser.add_argument(
        "--no-skip-empty",
        action="store_true",
        help="Do not skip empty lines, even with --include.",
    )
    list_parser.add_argument(
        "-n", "--no-header", action="store_true", help="Suppress header output"
    )
    list_parser.add_argument(
        "--from-stdin", action="store_true", help=argparse.SUPPRESS
    )
    list_parser.add_argument("--config-file", metavar="FILE", help=argparse.SUPPRESS)
    list_parser.set_defaults(func=list_handler)

    # flux-resource info:
    info_parser = subparsers.add_parser(
        "info", help="Show a summary of the scheduler view of resources"
    )
    info_parser.add_argument(
        "-s",
        "--states",
        hidden_aliases=("--state",),
        metavar="STATE,...",
        values="up|down|allocated|free|all,...",
        help="Show output only for resources in given states",
    )
    info_parser.add_argument(
        "-i",
        "--include",
        metavar="TARGETS",
        help="Include only specified targets in output set. TARGETS may be "
        + "provided as an idset or hostlist.",
    )
    info_parser.add_argument(
        "-q",
        "--queue",
        action=FilterActionSetUpdate,
        default=set(),
        metavar="QUEUE,...",
        help="Include only specified queues in output",
    )
    info_parser.add_argument(
        "--from-stdin", action="store_true", help=argparse.SUPPRESS
    )
    info_parser.add_argument("--config-file", metavar="FILE", help=argparse.SUPPRESS)
    # Options required in `info` because they are also present in `list`:
    info_parser.add_argument(
        "--skip-empty",
        action="store_true",
        help=argparse.SUPPRESS,
    )
    info_parser.add_argument(
        "--no-skip-empty", action="store_true", help=argparse.SUPPRESS
    )
    info_parser.set_defaults(func=info)

    reload_parser = subparsers.add_parser(
        "reload", help="Reload the resource inventory"
    )
    reload_parser.set_defaults(func=reload)
    reload_parser.add_argument("path", help="path to R or hwloc <rank>.xml dir")
    reload_parser.add_argument(
        "-x",
        "--xml",
        action="store_true",
        default=False,
        help="interpret path as XML dir",
    )
    reload_parser.add_argument(
        "-f",
        "--force",
        action="store_true",
        default=False,
        help="allow resources to contain invalid ranks",
    )

    R_parser = subparsers.add_parser("R", help="Emit an RFC 20 resource set")
    R_parser.set_defaults(func=emit_R)
    R_parser.add_argument(
        "-s",
        "--states",
        hidden_aliases=("--state",),
        metavar="STATE,...",
        values="up|down|allocated|free|all,...",
        default="all",
        help="Emit R for resources in given states",
    )
    R_parser.add_argument(
        "-i",
        "--include",
        metavar="TARGETS",
        help="Include only specified targets in output set. TARGETS may be "
        + "provided as an idset or hostlist.",
    )
    R_parser.add_argument(
        "-q",
        "--queue",
        action=FilterActionSetUpdate,
        default=set(),
        metavar="QUEUE,...",
        help="Include only specified queues in output",
    )
    R_parser.add_argument("--from-stdin", action="store_true", help=argparse.SUPPRESS)
    R_parser.add_argument("--config-file", metavar="FILE", help=argparse.SUPPRESS)

    eventlog_parser = subparsers.add_parser(
        "eventlog", help="Watch the resource journal"
    )
    eventlog_parser.add_argument(
        "-f",
        "--format",
        default="text",
        metavar="FORMAT",
        choices=["text", "json"],
        help="Specify output format: text, json",
    )
    eventlog_parser.add_argument(
        "-T",
        "--time-format",
        default="raw",
        metavar="FORMAT",
        choices=["raw", "iso", "offset", "human", "reltime"],
        help="Specify time format: raw, iso, offset, human",
    )
    eventlog_parser.add_argument(
        "-H", "--human", action="store_true", help="Display human-readable output."
    )
    eventlog_parser.add_argument(
        "-L",
        "--color",
        action=ColorAction,
    )
    eventlog_parser.add_argument(
        "-F",
        "--follow",
        action="store_true",
        help="Display new events as they are posted",
    )
    eventlog_parser.add_argument(
        "-t",
        "--timeout",
        metavar="TIME",
        help="With --follow or --wait, timeout after TIME has elapsed",
    )
    eventlog_parser.add_argument(
        "-w",
        "--wait",
        metavar="EVENT",
        help="Display events until EVENT is posted",
    )
    eventlog_parser.add_argument(
        "-m",
        "--match-context",
        action=KVArgsAction,
        help="With --wait, match KEY=VAL in context of EVENT",
    )
    eventlog_parser.add_argument(
        "-i",
        "--include",
        metavar="TARGETS",
        help="Only display events that include TARGETS (hosts or ranks)",
    )
    eventlog_parser.set_defaults(func=eventlog)

    args = parser.parse_args()
    args.func(args)


if __name__ == "__main__":
    main()

# vi: ts=4 sw=4 expandtab
