/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* init-count.c - count calls to flux_plugin_init()
 *
 * Increments a global counter each time flux_plugin_init() is called and
 * returns it from plugin.query. Since dlopen(3) of an already loaded DSO
 * returns the existing handle, the counter is shared across all loads of
 * this plugin, so a test can detect whether flux_plugin_init() was called
 * for a rejected duplicate load.
 */

#include <flux/core.h>
#include <flux/jobtap.h>

static int init_count = 0;

static int query_cb (flux_plugin_t *p,
                     const char *topic,
                     flux_plugin_arg_t *args,
                     void *arg)
{
    return flux_plugin_arg_pack (args,
                                 FLUX_PLUGIN_ARG_OUT,
                                 "{s:i}",
                                 "init_count", init_count);
}

int flux_plugin_init (flux_plugin_t *p)
{
    init_count++;
    return flux_plugin_add_handler (p, "plugin.query", query_cb, NULL);
}

// vi:ts=4 sw=4 expandtab
