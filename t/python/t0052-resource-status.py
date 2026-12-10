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

import unittest

import subflux  # noqa: F401
from flux.idset import IDset
from flux.resource import ResourceStatus
from pycotap import TAPTestRunner


def rstatus_payload(**kwargs):
    payload = {
        "R": {
            "version": 1,
            "execution": {
                "R_lite": [{"rank": "0-3", "children": {"core": "0-1"}}],
                "nodelist": ["foo[0-3]"],
                "starttime": 0,
                "expiration": 0,
            },
        },
        "online": "0-3",
        "offline": "",
        "exclude": "",
        "torpid": "",
        "drain": {},
    }
    payload.update(kwargs)
    return payload


class TestResourceStatus(unittest.TestCase):
    def test_states(self):
        rstatus = ResourceStatus(
            rstatus_payload(
                online="0-2",
                offline="3",
                exclude="0",
                drain={"1": {"timestamp": 1.0, "reason": "test"}},
            ),
            allocated_ranks=IDset("2"),
            housekeeping_ranks=IDset("2-3"),
        )
        self.assertEqual(str(rstatus.nodelist), "foo[0-3]")
        self.assertEqual(str(rstatus.all), "0-3")
        self.assertEqual(str(rstatus.online), "0-2")
        self.assertEqual(str(rstatus.offline), "3")
        self.assertEqual(str(rstatus.exclude), "0")
        self.assertEqual(str(rstatus.allocated), "2")
        self.assertEqual(str(rstatus.housekeeping), "2-3")
        self.assertEqual(str(rstatus.drained), "1")
        self.assertEqual(str(rstatus.avail), "2-3")
        self.assertEqual(rstatus.get_drain_info(1).reason, "test")

    def test_filter(self):
        rstatus = ResourceStatus(
            rstatus_payload(
                online="0-2",
                offline="3",
                drain={"0-1": {"timestamp": 1.0, "reason": "test"}},
            ),
            allocated_ranks=IDset("1-3"),
            housekeeping_ranks=IDset("0-3"),
        )
        rstatus.filter(include="1-2")
        expected = {
            "all": "1-2",
            "online": "1-2",
            "offline": "",
            "allocated": "1-2",
            "housekeeping": "1-2",
            "draining": "1",
            "drained": "",
            "avail": "2",
        }
        result = {name: str(rstatus[name]) for name in expected}
        self.assertEqual(result, expected)

    def test_filter_hosts(self):
        rstatus = ResourceStatus(rstatus_payload(), housekeeping_ranks=IDset("0-3"))
        rstatus.filter(include="foo[0,3]")
        self.assertEqual(str(rstatus.all), "0,3")
        self.assertEqual(str(rstatus.housekeeping), "0,3")

    def test_filter_repeated(self):
        rstatus = ResourceStatus(rstatus_payload(), housekeeping_ranks=IDset("0-3"))
        rstatus.filter(include="0-2")
        rstatus.filter(include="foo[1-3]")
        self.assertEqual(str(rstatus.all), "1-2")
        self.assertEqual(str(rstatus.housekeeping), "1-2")

    def test_dirty(self):
        # resource reports dirty ranks offline; ResourceStatus reports
        # them online, and not available
        rstatus = ResourceStatus(
            rstatus_payload(online="0-1", offline="2-3", dirty="2")
        )
        self.assertEqual(str(rstatus.dirty), "2")
        self.assertEqual(str(rstatus.online), "0-2")
        self.assertEqual(str(rstatus.offline), "3")
        self.assertEqual(str(rstatus.avail), "0-1,3")

    def test_dirty_missing(self):
        # a response from an older broker has no dirty idset
        rstatus = ResourceStatus(rstatus_payload())
        self.assertEqual(str(rstatus.dirty), "")
        self.assertEqual(str(rstatus.avail), "0-3")

    def test_filter_dirty(self):
        rstatus = ResourceStatus(
            rstatus_payload(online="0", offline="1-3", dirty="1-2")
        )
        rstatus.filter(include="2-3")
        expected = {
            "all": "2-3",
            "online": "2",
            "offline": "3",
            "dirty": "2",
            "avail": "3",
        }
        result = {name: str(rstatus[name]) for name in expected}
        self.assertEqual(result, expected)


if __name__ == "__main__":
    unittest.main(testRunner=TAPTestRunner())
