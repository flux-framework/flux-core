/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* Race a commit against kvs-watch namespace monitor setup.
 *
 * Usage: watch_getroot_race NAMESPACE KEY ITERATIONS MAXDELAY TIMEOUT
 *
 * Each iteration commits KEY=i without waiting for the commit to
 * complete, sleeps a random interval of up to MAXDELAY microseconds,
 * then starts a watch on KEY. No other watchers of NAMESPACE should
 * exist on the local broker, so kvs-watch must set up a new namespace
 * monitor (getroot request and event subscription) for each watch.
 *
 * The commit lands at some point during the watch setup. If the
 * initial value is older than i, updates must follow until the watcher
 * gets KEY=i, since no other commit will follow to trigger one. If the
 * watcher waits more than TIMEOUT seconds for its next value, it is
 * counted as stuck. The watch is then canceled, and kvs-watch destroys
 * the monitor.
 */

#if HAVE_CONFIG_H
#include "config.h"
#endif
#include <stdlib.h>
#include <unistd.h>
#include <flux/core.h>

#include "src/common/libutil/log.h"

static flux_future_t *commit_value (flux_t *h,
                                    const char *ns,
                                    const char *key,
                                    int val)
{
    flux_kvs_txn_t *txn;
    flux_future_t *f;

    if (!(txn = flux_kvs_txn_create ())
        || flux_kvs_txn_pack (txn, 0, key, "i", val) < 0
        || !(f = flux_kvs_commit (h, ns, 0, txn)))
        log_err_exit ("commit %s=%d", key, val);
    flux_kvs_txn_destroy (txn);
    return f;
}

static int get_value (flux_future_t *f, double timeout)
{
    int val;

    if (flux_future_wait_for (f, timeout) < 0)
        return -1;
    if (flux_kvs_lookup_get_unpack (f, "i", &val) < 0)
        log_err_exit ("flux_kvs_lookup_get_unpack");
    flux_future_reset (f);
    return val;
}

static void cancel_watch (flux_future_t *f, double timeout)
{
    if (flux_kvs_lookup_cancel (f) < 0)
        log_err_exit ("flux_kvs_lookup_cancel");
    for (;;) {
        if (flux_future_wait_for (f, timeout) < 0)
            log_msg_exit ("timed out waiting for ENODATA");
        if (flux_kvs_lookup_get (f, NULL) < 0) {
            if (errno != ENODATA)
                log_err_exit ("flux_kvs_lookup_get");
            break;
        }
        flux_future_reset (f);
    }
}

int main (int argc, char *argv[])
{
    flux_t *h;
    const char *ns;
    const char *key;
    int iters;
    int maxdelay;
    double timeout;
    flux_future_t *f;
    int stuck = 0;
    int raced = 0;
    int i;

    log_init ("watch_getroot_race");

    if (argc != 6) {
        fprintf (stderr,
                 "Usage: watch_getroot_race NAMESPACE KEY ITERATIONS"
                 " MAXDELAY TIMEOUT\n");
        exit (1);
    }
    ns = argv[1];
    key = argv[2];
    iters = strtol (argv[3], NULL, 10);
    maxdelay = strtol (argv[4], NULL, 10);
    timeout = strtod (argv[5], NULL);

    if (!(h = flux_open (NULL, 0)))
        log_err_exit ("flux_open");

    f = commit_value (h, ns, key, 0);
    if (flux_future_get (f, NULL) < 0)
        log_err_exit ("commit %s=0", key);
    flux_future_destroy (f);

    for (i = 1; i <= iters; i++) {
        flux_future_t *fc;
        int val;

        fc = commit_value (h, ns, key, i);
        if (maxdelay > 0)
            usleep (random () % maxdelay);
        if (!(f = flux_kvs_lookup (h, ns, FLUX_KVS_WATCH, key)))
            log_err_exit ("flux_kvs_lookup");
        if ((val = get_value (f, timeout)) < 0)
            log_msg_exit ("%d: timed out waiting for initial value", i);
        if (val < i) {
            raced++;
            while (val >= 0 && val < i)
                val = get_value (f, timeout);
            if (val < 0) {
                log_msg ("%d: watcher stuck, never got %s=%d", i, key, i);
                stuck++;
            }
        }
        if (val > i)
            log_msg_exit ("%d: unexpected value %s=%d", i, key, val);
        cancel_watch (f, timeout);
        flux_future_destroy (f);

        if (flux_future_get (fc, NULL) < 0)
            log_err_exit ("commit %s=%d", key, i);
        flux_future_destroy (fc);
    }
    flux_close (h);

    log_msg ("%d iterations, %d raced the commit, %d stuck",
             iters,
             raced,
             stuck);
    log_fini ();
    return stuck > 0 ? 1 : 0;
}

/*
 * vi:tabstop=4 shiftwidth=4 expandtab
 */
