/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

#define FLUX_SHELL_PLUGIN_NAME "svc-race"

/* Test that a shell answers a request that arrives after it leaves
 * its reactor.
 *
 * Shell rank 1 sends a test-ready request to shell rank 0 from its
 * shell.exit callback.  Rank 0 first sends a test-ping request to
 * rank 1, then answers test-ready.  So test-ping reaches rank 1 after
 * rank 1 left its reactor.  Rank 0 holds a completion reference until
 * test-ping is answered.  If rank 1 drops test-ping, the job hangs.
 *
 * Run with exactly two shells.
 */

#if HAVE_CONFIG_H
#include "config.h"
#endif
#include <flux/core.h>
#include <flux/shell.h>

static int get_shell_rank (flux_shell_t *shell)
{
    int rank;

    if (flux_shell_info_unpack (shell, "{s:i}", "rank", &rank) < 0)
        shell_die_errno (1, "flux_shell_info_unpack");
    return rank;
}

/* Rank 0: test-ping was answered.
 */
static void ping_continuation (flux_future_t *f, void *arg)
{
    flux_shell_t *shell = arg;

    if (flux_future_get (f, NULL) < 0)
        shell_log_errno ("test-ping");
    else
        shell_log ("test-ping answered");
    if (flux_shell_remove_completion_ref (shell, "test::svc-race") < 0)
        shell_log_errno ("flux_shell_remove_completion_ref");
    flux_future_destroy (f);
}

/* Rank 0: rank 1 is in shell.exit.  Send test-ping, then answer.
 */
static void ready_cb (flux_t *h,
                      flux_msg_handler_t *mh,
                      const flux_msg_t *msg,
                      void *arg)
{
    flux_shell_t *shell = arg;
    flux_future_t *f;

    shell_log ("sending test-ping to rank 1");
    if (!(f = flux_shell_rpc_pack (shell, "test-ping", 1, 0, "{}"))
        || flux_future_then (f, -1., ping_continuation, shell) < 0) {
        shell_log_errno ("test-ping");
        flux_future_destroy (f);
    }
    if (flux_respond (h, msg, NULL) < 0)
        shell_log_errno ("error responding to test-ready");
}

/* Rank 1: answer test-ping.
 */
static void ping_cb (flux_t *h,
                     flux_msg_handler_t *mh,
                     const flux_msg_t *msg,
                     void *arg)
{
    shell_log ("answering test-ping");
    if (flux_respond (h, msg, NULL) < 0)
        shell_log_errno ("error responding to test-ping");
}

/* Rank 1: tell rank 0 that this shell left its reactor.
 */
static int exit_cb (flux_plugin_t *p,
                    const char *topic,
                    flux_plugin_arg_t *args,
                    void *arg)
{
    flux_shell_t *shell = arg;
    flux_future_t *f;
    int rc = 0;

    if (get_shell_rank (shell) != 1)
        return 0;
    if (!(f = flux_shell_rpc_pack (shell, "test-ready", 0, 0, "{}"))
        || flux_future_get (f, NULL) < 0)
        rc = shell_log_errno ("test-ready");
    flux_future_destroy (f);
    return rc;
}

int flux_plugin_init (flux_plugin_t *p)
{
    flux_shell_t *shell = flux_plugin_get_shell (p);
    int rank = get_shell_rank (shell);

    flux_plugin_set_name (p, FLUX_SHELL_PLUGIN_NAME);

    if (flux_plugin_add_handler (p, "shell.exit", exit_cb, shell) < 0)
        return -1;
    if (rank == 0) {
        if (flux_shell_add_completion_ref (shell, "test::svc-race") < 0
            || flux_shell_service_register (shell,
                                            "test-ready",
                                            ready_cb,
                                            shell) < 0)
            return -1;
    }
    else if (rank == 1) {
        if (flux_shell_service_register (shell,
                                         "test-ping",
                                         ping_cb,
                                         shell) < 0)
            return -1;
    }
    return 0;
}

/*
 * vi: ts=4 sw=4 expandtab
 */
