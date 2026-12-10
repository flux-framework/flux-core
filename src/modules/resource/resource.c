/************************************************************\
 * Copyright 2020 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* resource.c - resource discovery and monitoring service
 */

#if HAVE_CONFIG_H
#include "config.h"
#endif

#include <flux/core.h>
#include <math.h>
#include <time.h>
#include <jansson.h>

#include "src/common/libutil/errno_safe.h"
#include "src/common/libutil/errprintf.h"
#include "src/common/libidset/idset.h"
#include "src/common/libeventlog/eventlog.h"
#include "src/common/librlist/rlist.h"
#include "src/common/libutil/fsd.h"
#include "ccan/str/str.h"

#include "resource.h"
#include "inventory.h"
#include "reslog.h"
#include "topo.h"
#include "monitor.h"
#include "drain.h"
#include "exclude.h"
#include "acquire.h"
#include "rutil.h"
#include "status.h"
#include "upgrade.h"
#include "truncate.h"

/* Parse [resource] table.
 *
 * exclude = "targets"
 *   Exclude specified broker rank(s) or hosts from scheduling
 *
 * [[resource.config]]
 *   Resource configuration array
 *
 * path = "/path"
 *   Set path to resource object (if no resource.config array)
 *
 * noverify = boolean
 *   If true, skip all resource verification at broker startup (escape hatch)
 *
 * [resource.verify]
 *   Table controlling granular resource verification behavior.
 *
 * norestrict = false
 *   When generating hwloc topology XML, do not restrict to current cpumask
 *
 * no-update-watch = false
 *   For testing purposes, simulate missing job-info.update-watch service
 *   in parent instance by sending to an invalid service name.
 *
 * rediscover = false
 *   Force rediscovery of local resources via hwloc. Do not fetch R or hwloc
 *   XML from the enclosing instance.
 *
 * journal-max = 100000
 *   Maximum size allowed of the resource journal before it is truncated.
 *
 * history = 0
 *   An amount of time specified in Flux Standard Duration (FSD) to preserve
 *   resource.eventlog entries.
 */

/* Initialize a resource_config object
 */
static void resource_config_init (struct resource_config *config)
{
    memset (config, 0, sizeof (*config));
}

/* Free memory associated with a resource_config object
 */
static void resource_config_deinit (struct resource_config *config)
{
    if (config) {
        int saved_errno = errno;
        json_decref (config->R);
        rlist_verify_config_destroy (config->verify);
        config->verify = NULL;
        errno = saved_errno;
    }
}

static struct rlist_verify_config *parse_verify_config (json_t *verify_obj,
                                                        flux_error_t *errp)
{
    struct rlist_verify_config *verify;

    if (!(verify = rlist_verify_config_create (NULL, errp)))
        return NULL;

    if (!verify_obj) {
        /* Preserve existing resource module behavior by setting:
         * - default = "allow-extra"
         * - gpu = "ignore"
         * - hostname = "strict"
         */
        if (rlist_verify_config_set_mode (verify,
                                          "default",
                                          RLIST_VERIFY_ALLOW_EXTRA) < 0
        || rlist_verify_config_set_mode (verify,
                                         "gpu",
                                         RLIST_VERIFY_IGNORE) < 0
        || rlist_verify_config_set_mode (verify,
                                         "hostname",
                                         RLIST_VERIFY_STRICT) < 0) {
            errprintf (errp, "failed to set resource.verify defaults");
            goto error;
        }
        return verify;
    }
    if (rlist_verify_config_update (verify, verify_obj, errp) < 0)
        goto error;

    return verify;
error:
    rlist_verify_config_destroy (verify);
    return NULL;
}

static int parse_config (struct resource_ctx *ctx,
                         const flux_conf_t *conf,
                         struct resource_config *rconfig,
                         flux_error_t *errp)
{
    flux_error_t error;
    const char *exclude  = NULL;
    const char *path = NULL;
    const char *scheduling_path = NULL;
    json_t *verify_obj = NULL;
    int noverify = 0;
    int norestrict = 0;
    int no_update_watch = 0;
    int rediscover = 0;
    int journal_max = 100000;
    const char *history = "90d"; // temporarily changed from NULL #7669
    double history_time = 0.0;
    json_t *o = NULL;
    json_t *config = NULL;

    if (flux_conf_unpack (conf,
                          &error,
                          "{s?{s?s s?s s?o s?o s?s s?b s?b s?b s?b s?i s?s !}}",
                          "resource",
                            "path", &path,
                            "scheduling", &scheduling_path,
                            "config", &config,
                            "verify", &verify_obj,
                            "exclude", &exclude,
                            "norestrict", &norestrict,
                            "noverify", &noverify,
                            "no-update-watch", &no_update_watch,
                            "rediscover", &rediscover,
                            "journal-max", &journal_max,
                            "history", &history) < 0) {
        errprintf (errp,
                   "error parsing [resource] configuration: %s",
                   error.text);
        return -1;
    }
    if (config) {
        struct rlist *rl = rlist_from_config (config, &error);
        if (!rl) {
            errprintf (errp,
                       "error parsing [resource.config] array: %s",
                       error.text);
            return -1;
        }
        if (!(o = rlist_to_R (rl)))
            return errprintf (errp, "rlist_to_R: %s", strerror (errno));
        rlist_destroy (rl);
    }
    else if (path) {
        json_error_t e;
        if (!(o = json_load_file (path, 0, &e))) {
            errprintf (errp,
                       "%s: %s on line %d",
                       e.source,
                       e.text,
                       e.line);
            return -1;
        }
    }
    /* resource.scheduling key, if configured, is only required on rank 0,
     * since by definition it is used only by the scheduler.
     */
    if (scheduling_path && ctx->rank == 0) {
        json_t *scheduling;
        json_error_t e;
        if (!o) {
            errprintf (errp,
                       "resource.scheduling requires "
                       "resource.path or [resource.config]");
            return -1;
        }
        if (!(scheduling = json_load_file (scheduling_path, 0, &e))) {
            errprintf (errp,
                       "error loading resource.scheduling: %s on line %d",
                       e.text,
                       e.line);
            json_decref (o);
            return -1;
        }
        if (json_object_set_new (o, "scheduling", scheduling) < 0) {
            errprintf (errp, "failed to set scheduling key in R");
            json_decref (o);
            // jansson decrefs the new object on failure
            return -1;
        }
    }
    if (history) {
        if (fsd_parse_duration (history, &history_time) < 0) {
            errprintf (errp, "invalid history time");
            json_decref (o);
            return -1;
        }
    }
    /* Check systemd.enable so we know whether sdexec.online will be populated.
     * Configuration errors in [systemd] are handled elsewhere.
     */
    int systemd_enable = 0;
    (void)flux_conf_unpack (conf,
                            NULL,
                            "{s?{s?b}}",
                            "systemd",
                              "enable", &systemd_enable);
    if (rconfig) {
        if (!(rconfig->verify = parse_verify_config (verify_obj, errp)))
            return -1;
        rconfig->journal_max = journal_max;
        rconfig->exclude_idset = exclude;
        rconfig->noverify = noverify ? true : false;
        rconfig->norestrict = norestrict ? true : false;
        rconfig->no_update_watch = no_update_watch ? true : false;
        rconfig->rediscover = rediscover ? true : false;
        rconfig->R = o;
        rconfig->systemd_enable = systemd_enable ? true : false;
        rconfig->history = history_time;
    }
    else
        json_decref (o);
    return 0;
}

/* Broker is sending us a new config object because 'flux config reload'
 * was run.  Parse it and respond with human readable errors.
 * At the moment this doesn't do much - just cache the new config.
 */
static void config_reload_cb (flux_t *h,
                              flux_msg_handler_t *mh,
                              const flux_msg_t *msg,
                              void *arg)
{
    struct resource_ctx *ctx = arg;
    flux_conf_t *conf;
    flux_error_t error;
    const char *errstr = NULL;
    struct resource_config config;

    resource_config_init (&config);

    if (flux_module_config_request_decode (msg, &conf) < 0) {
        errstr = "error unpacking config-reload request";
        goto error;
    }
    if (parse_config (ctx, conf, &config, &error) < 0) {
        errstr = error.text;
        goto error_decref;
    }
    reslog_set_journal_max (ctx->reslog, config.journal_max);
    if (flux_set_conf_new (h, conf) < 0) {
        errstr = "error updating cached configuration";
        goto error_decref;
    }
    if (flux_respond (h, msg, NULL) < 0)
        flux_log_error (h, "error responding to config-reload request");

    resource_config_deinit (&config);
    return;
error_decref:
    flux_conf_decref (conf);
error:
    resource_config_deinit (&config);
    if (flux_respond_error (h, msg, errno, errstr) < 0)
        flux_log_error (h, "error responding to config-reload request");
}

/* Handle client disconnect.
 */
static void disconnect_cb (flux_t *h,
                           flux_msg_handler_t *mh,
                           const flux_msg_t *msg,
                           void *arg)
{
    struct resource_ctx *ctx = arg;

    if (ctx->acquire)
        acquire_disconnect (ctx->acquire, msg);
    if (ctx->status)
        status_disconnect (ctx->status, msg);
    if (ctx->reslog)
        reslog_disconnect (ctx->reslog, msg);
}

flux_t *resource_parent_handle_open (struct resource_ctx *ctx)
{
    if (!ctx->parent_h) {
        const char *uri = flux_attr_get (ctx->h, "parent-uri");
        if (!uri || !flux_attr_get (ctx->h, "jobid")) {
            errno = ENOENT;
            return NULL;
        }
        if (!(ctx->parent_h = flux_open (uri, 0)))
            flux_log_error (ctx->h, "error opening %s", uri);
    }
    ctx->parent_refcount++;
    return ctx->parent_h;
}

void resource_parent_handle_close (struct resource_ctx *ctx)
{
    if (ctx && --ctx->parent_refcount == 0) {
        flux_close (ctx->parent_h);
        ctx->parent_h = NULL;
    }
}

static void resource_ctx_destroy (struct resource_ctx *ctx)
{
    if (ctx) {
        int saved_errno = errno;
        status_destroy (ctx->status);
        acquire_destroy (ctx->acquire);
        drain_destroy (ctx->drain);
        topo_destroy (ctx->topology);
        monitor_destroy (ctx->monitor);
        exclude_destroy (ctx->exclude);
        reslog_destroy (ctx->reslog);
        inventory_destroy (ctx->inventory);
        flux_msg_handler_delvec (ctx->handlers);
        free (ctx);
        errno = saved_errno;
    }
}

static struct resource_ctx *resource_ctx_create (flux_t *h)
{
    struct resource_ctx *ctx;

    if (!(ctx = calloc (1, sizeof (*ctx))))
        return NULL;
    ctx->h = h;
    return ctx;
}

static const struct flux_msg_handler_spec htab[] = {
    {
        .typemask = FLUX_MSGTYPE_REQUEST,
        .topic_glob = "resource.config-reload",
        .cb = config_reload_cb,
        .rolemask = 0
    },
    {
        .typemask = FLUX_MSGTYPE_REQUEST,
        .topic_glob = "resource.disconnect",
        .cb = disconnect_cb,
        .rolemask = FLUX_ROLE_USER
    },
    FLUX_MSGHANDLER_TABLE_END,
};

/* Synchronously read resource.eventlog, and parse into
 * a JSON array for replay by the various subsystems.
 * 'eventlog' is set to NULL if it doesn't exist (no error).
 */
static int reload_eventlog (flux_t *h, json_t **eventlog)
{
    flux_future_t *f;
    const char *s;
    json_t *o;

    if (!(f = flux_kvs_lookup (h, NULL, 0, RESLOG_KEY)))
        return -1;
    if (flux_kvs_lookup_get (f, &s) < 0) {
        if (errno != ENOENT) {
            flux_log_error (h, "%s: lookup error", RESLOG_KEY);
            goto error;
        }
        o = NULL;
    }
    else {
        if (s) {
            if (!(o = eventlog_decode (s))) {
                flux_log (h, LOG_ERR, "%s: decode error", RESLOG_KEY);
                goto error;
            }
        }
        else
            /* s == NULL, RESLOG_KEY has been set to empty string */
            o = NULL;
    }
    *eventlog = o;
    flux_future_destroy (f);
    return 0;
error:
    flux_future_destroy (f);
    return -1;
}

int parse_args (flux_t *h, int argc,
                char **argv,
                struct resource_config *config)
{
    int i;
    for (i = 0; i < argc; i++) {
        /* Test option to force all ranks to be marked online in the initial
         * 'restart' event posted to resource.eventlog.
         */
        if (streq (argv[i], "monitor-force-up"))
            config->monitor_force_up = true;
        else if (streq (argv[i], "noverify"))
            config->noverify = true;
        else if (streq (argv[i], "notruncate"))
            config->notruncate = true;
        else  {
            flux_log (h, LOG_ERR, "unknown option: %s", argv[i]);
            errno = EINVAL;
            return -1;
        }
    }
    return 0;
}

int mod_main (flux_t *h, int argc, char **argv)
{
    struct resource_ctx *ctx;
    flux_error_t error;
    json_t *eventlog = NULL;
    struct resource_config config;

    resource_config_init (&config);

    if (!(ctx = resource_ctx_create (h)))
        goto error;
    if (flux_get_size (h, &ctx->size) < 0)
        goto error;
    if (flux_get_rank (h, &ctx->rank) < 0)
        goto error;
    if (parse_config (ctx, flux_get_conf (h), &config, &error) < 0) {
        flux_log (h, LOG_ERR, "%s", error.text);
        goto error;
    }
    if (parse_args (h, argc, argv, &config) < 0)
        goto error;
    if (flux_attr_get (ctx->h, "broker.recovery-mode"))
        config.noverify = true;

    /*  Note: Order of creation of resource subsystems is important.
     *  Create inventory on all ranks first, since it is required by
     *  the exclude and drain subsystems on rank 0.
     */
    if (!(ctx->inventory = inventory_create (ctx, &config)))
        goto error;

    if (ctx->rank == 0) {
        double checkpoint_timestamp;
        /*  Create reslog and reload eventlog before initializing
         *  acquire, exclude, and drain subsystems, since these
         *  are required by acquire and exclude.
         */
        if (reload_eventlog (h, &eventlog) < 0)
            goto error;
        /* One time only: purge the eventlog (including KVS) of
         * pre-0.62.0 events, upgrading drain events with hostnames.
         * See flux-framework/flux-core#5931.
         */
        if (upgrade_eventlog (h, &eventlog) < 0)
            goto error;
        if (!(ctx->reslog = reslog_create (ctx, eventlog, config.journal_max)))
            goto error;
        if (!(ctx->acquire = acquire_create (ctx)))
            goto error;

        /*  Initialize exclude subsystem before drain since drain uses
         *  the exclude idset to ensure drained ranks that are now
         *  excluded are ignored.
         */
        if (!(ctx->exclude = exclude_create (ctx, config.exclude_idset)))
            goto error;
        if (!(ctx->drain = drain_create (ctx, eventlog, &checkpoint_timestamp)))
            goto error;
        if (!isinf (config.history)
            && !flux_attr_get (ctx->h, "broker.recovery-mode")
            && !config.notruncate) {
            json_t *curr_eventlog;
            if (reslog_sync (ctx->reslog) < 0) {
                flux_log_error (h, "failed to sync reslog");
                goto error;
            }
            /* must reload eventlog due to reslog_sync() call above */
            if (reload_eventlog (h, &curr_eventlog) < 0)
                goto error;
            truncate_eventlog (ctx,
                               curr_eventlog,
                               checkpoint_timestamp,
                               config.history);
            json_decref (curr_eventlog);
        }
    }
    /*  topology is initialized after exclude/drain etc since this
     *  rank may attempt to drain itself due to a topology mismatch.
     */
    if (!(ctx->topology = topo_create (ctx, &config)))
        goto error;
    if (!(ctx->monitor = monitor_create (ctx,
                                         inventory_get_size (ctx->inventory),
                                         &config)))
        goto error;
    if (!(ctx->status = status_create (ctx)))
        goto error;
    if (flux_msg_handler_addvec (h, htab, ctx, &ctx->handlers) < 0)
        goto error;
    if (flux_reactor_run (flux_get_reactor (h), 0) < 0) {
        flux_log_error (h, "flux_reactor_run");
        goto error;
    }
    /* Checkpoint final drain state */
    if (ctx->rank == 0)
        drain_checkpoint (ctx->drain);
    resource_config_deinit (&config);
    resource_ctx_destroy (ctx);
    json_decref (eventlog);
    return 0;
error:
    resource_config_deinit (&config);
    resource_ctx_destroy (ctx);
    ERRNO_SAFE_WRAP (json_decref, eventlog);
    return -1;
}

/*
 * vi:tabstop=4 shiftwidth=4 expandtab
 */
