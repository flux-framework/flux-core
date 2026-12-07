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

# Usage: watch_cancel.py TOPIC MATCHTAG [MATCHTAG ...]
#
# Send a cancel request to TOPIC (e.g. job-info.eventlog-watch-cancel)
# for each MATCHTAG.  Since this is a new client, the sender uuid will
# not match any existing watch.

import sys

import flux
import flux.constants

if len(sys.argv) < 3:
    print("Usage: watch_cancel.py TOPIC MATCHTAG [MATCHTAG ...]", file=sys.stderr)
    sys.exit(1)

h = flux.Flux()
topic = sys.argv[1]
for matchtag in sys.argv[2:]:
    h.rpc(
        topic,
        {"matchtag": int(matchtag)},
        flags=flux.constants.FLUX_RPC_NORESPONSE,
    )

# vi: ts=4 sw=4 expandtab
