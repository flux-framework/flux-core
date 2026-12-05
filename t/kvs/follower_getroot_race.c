/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* Race commits against kvs root setup on a follower rank.
 *
 * Usage: follower_getroot_race PREFIX COUNT ITERATIONS TIMEOUT
 *
 * Run this on a rank other than 0.  Each iteration creates COUNT new
 * namespaces, so the local kvs has no root for them.  For each
 * namespace, it sends a commit directly to rank 0 and a lookup to the
 * local kvs, without waiting for either.  Each lookup makes the local
 * kvs fetch the root from upstream while the commit is in progress.
 *
 * A setroot event follows each commit, so the local kvs must reach the
 * root sequence number in the commit response.  If it does not within
 * TIMEOUT seconds, the namespace is counted as stuck.
 */

#if HAVE_CONFIG_H
#include "config.h"
#endif
#include <stdlib.h>
#include <unistd.h>
#include <flux/core.h>

#include "src/common/libutil/log.h"

/* Commit key=1 by sending kvs.commit to rank 0 directly, so the local
 * kvs does not set up a root for the namespace.  libkvs is not used
 * because flux_kvs_commit() sends to the local kvs module, which would
 * fetch the root before forwarding the commit upstream.  The op is
 * built by hand: "MQ==" is the base64 encoding of "1".
 */
static flux_future_t *commit_rank0 (flux_t *h, const char *ns)
{
    flux_future_t *f;

    if (!(f = flux_rpc_pack (h,
                             "kvs.commit",
                             0,
                             0,
                             "{s:s s:i s:[{s:s s:i s:{s:i s:s s:s}}]}",
                             "namespace", ns,
                             "flags", 0,
                             "ops",
                               "key", "key",
                               "flags", 0,
                               "dirent",
                                 "ver", 1,
                                 "type", "val",
                                 "data", "MQ==")))
        log_err_exit ("commit key=1 in %s", ns);
    return f;
}

static flux_future_t *wait_version (flux_t *h, const char *ns, int seq)
{
    flux_future_t *f;

    if (!(f = flux_rpc_pack (h,
                             "kvs.wait-version",
                             FLUX_NODEID_ANY,
                             0,
                             "{s:i s:s}",
                             "rootseq", seq,
                             "namespace", ns)))
        log_err_exit ("kvs.wait-version %s", ns);
    return f;
}

static int run_iteration (flux_t *h,
                          const char *prefix,
                          int iter,
                          int count,
                          double timeout)
{
    char ns[count][128];
    flux_future_t *fc[count];
    flux_future_t *fl[count];
    flux_future_t *f;
    int stuck = 0;
    int seq;
    int i;

    for (i = 0; i < count; i++) {
        snprintf (ns[i], sizeof (ns[i]), "%s-%d-%d", prefix, iter, i);
        if (!(f = flux_kvs_namespace_create (h, ns[i], getuid (), 0))
            || flux_future_get (f, NULL) < 0)
            log_err_exit ("namespace create %s", ns[i]);
        flux_future_destroy (f);
    }
    for (i = 0; i < count; i++) {
        fc[i] = commit_rank0 (h, ns[i]);
        if (!(fl[i] = flux_kvs_lookup (h, ns[i], 0, "key")))
            log_err_exit ("flux_kvs_lookup %s", ns[i]);
    }
    for (i = 0; i < count; i++) {
        if (flux_future_wait_for (fl[i], timeout) < 0)
            log_msg_exit ("%s: lookup timed out", ns[i]);
        if (flux_kvs_lookup_get (fl[i], NULL) < 0 && errno != ENOENT)
            log_err_exit ("flux_kvs_lookup_get %s", ns[i]);
        flux_future_destroy (fl[i]);
        if (flux_future_wait_for (fc[i], timeout) < 0)
            log_msg_exit ("%s: commit timed out", ns[i]);
        if (flux_kvs_commit_get_sequence (fc[i], &seq) < 0)
            log_err_exit ("commit key=1 in %s", ns[i]);
        flux_future_destroy (fc[i]);

        f = wait_version (h, ns[i], seq);
        if (flux_future_wait_for (f, timeout) < 0) {
            log_msg ("%s: local kvs never reached rootseq %d", ns[i], seq);
            stuck++;
        }
        else if (flux_future_get (f, NULL) < 0)
            log_err_exit ("kvs.wait-version %s", ns[i]);
        flux_future_destroy (f);
    }
    for (i = 0; i < count; i++) {
        if (!(f = flux_kvs_namespace_remove (h, ns[i]))
            || flux_future_get (f, NULL) < 0)
            log_err_exit ("namespace remove %s", ns[i]);
        flux_future_destroy (f);
    }
    return stuck;
}

int main (int argc, char *argv[])
{
    flux_t *h;
    const char *prefix;
    int count;
    int iters;
    double timeout;
    int stuck = 0;
    int i;

    log_init ("follower_getroot_race");

    if (argc != 5) {
        fprintf (stderr,
                 "Usage: follower_getroot_race PREFIX COUNT ITERATIONS"
                 " TIMEOUT\n");
        exit (1);
    }
    prefix = argv[1];
    count = strtol (argv[2], NULL, 10);
    iters = strtol (argv[3], NULL, 10);
    timeout = strtod (argv[4], NULL);
    if (count < 1 || count > 1000 || iters < 1 || timeout <= 0.)
        log_msg_exit ("invalid COUNT, ITERATIONS or TIMEOUT");

    if (!(h = flux_open (NULL, 0)))
        log_err_exit ("flux_open");

    for (i = 0; i < iters; i++)
        stuck += run_iteration (h, prefix, i, count, timeout);

    flux_close (h);

    log_msg ("%d namespaces, %d stuck", count * iters, stuck);
    log_fini ();
    return stuck > 0 ? 1 : 0;
}

/*
 * vi:tabstop=4 shiftwidth=4 expandtab
 */
