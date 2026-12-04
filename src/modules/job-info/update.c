/************************************************************\
 * Copyright 2023 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* update.c - handle job-info.update-watch for job-info */

#if HAVE_CONFIG_H
#include "config.h"
#endif
#include <jansson.h>
#include <flux/core.h>

#include "src/common/libczmqcontainers/czmq_containers.h"
#include "src/common/libjob/job.h"
#include "src/common/libeventlog/eventlog.h"
#include "ccan/str/str.h"

#include "job-info.h"
#include "update.h"
#include "util.h"

struct update_msg {
    const flux_msg_t *msg;
    char *matchtag_key;
    void *handle;
};

struct update_ctx {
    struct info_ctx *ctx;
    zlistx_t *update_msgs;
    uint32_t userid;
    flux_jobid_t id;
    char *key;
    int flags;
    const char *update_name;
    flux_future_t *lookup_f;
    flux_future_t *eventlog_watch_f;
    bool eventlog_watch_canceled;
    json_t *update_object;
    int initial_update_count;
    int watch_update_count;
    char *index_key;
    void *handle;               /* zlistx_t handle */
};

static void update_ctx_destroy (void *data)
{
    if (data) {
        struct update_ctx *uc = data;
        int save_errno = errno;
        zlistx_destroy (&uc->update_msgs);
        free (uc->key);
        flux_future_destroy (uc->lookup_f);
        flux_future_destroy (uc->eventlog_watch_f);
        json_decref (uc->update_object);
        free (uc->index_key);
        free (uc);
        errno = save_errno;
    }
}

/* zlistx_destructor_fn */
static void update_ctx_destroy_wrapper (void **data)
{
    if (data) {
        update_ctx_destroy (*data);
        *data = NULL;
    }
}

static char *get_index_key (flux_jobid_t id, const char *key)
{
    char *s;
    if (asprintf (&s, "%ju-%s", (uintmax_t)id, key) < 0)
        return NULL;
    return s;
}

static void update_msg_destroy (struct update_msg *umsg)
{
    if (umsg) {
        flux_msg_decref (umsg->msg);
        free (umsg->matchtag_key);
        free (umsg);
    }
}

/* zlistx_destructor_fn */
static void update_msg_destroy_wrapper (void **data)
{
    if (data) {
        struct update_msg *umsg = *data;
        update_msg_destroy (umsg);
        *data = NULL;
    }
}

static struct update_msg *update_msg_create (struct info_ctx *ctx,
                                             const flux_msg_t *msg)
{
    struct update_msg *umsg = calloc (1, sizeof (*umsg));

    if (!umsg)
        return NULL;

    if (!(umsg->matchtag_key = create_matchtag_key (ctx->h, msg)))
        goto cleanup;
    umsg->msg = flux_msg_incref (msg);
    return umsg;

 cleanup:
    update_msg_destroy (umsg);
    return NULL;
}

static struct update_ctx *update_ctx_create (struct info_ctx *ctx,
                                             const flux_msg_t *msg,
                                             flux_jobid_t id,
                                             const char *key,
                                             int flags)
{
    struct update_ctx *uc = calloc (1, sizeof (*uc));
    struct update_msg *umsg = NULL;

    if (!uc)
        return NULL;

    uc->ctx = ctx;
    uc->id = id;
    if (!(uc->key = strdup (key)))
        goto error;
    if (streq (key, "R"))
        uc->update_name = "resource-update";
    else if (streq (key, "jobspec"))
        uc->update_name = "jobspec-update";
    else {
        errno = EINVAL;
        goto error;
    }
    uc->flags = flags;

    if (!(uc->update_msgs = zlistx_new ()))
        goto error;
    zlistx_set_destructor (uc->update_msgs, update_msg_destroy_wrapper);

    if (!(umsg = update_msg_create (ctx, msg)))
        goto error;

    if (!(umsg->handle = zlistx_add_end (uc->update_msgs, umsg))) {
        update_msg_destroy (umsg);
        goto error;
    }

    /* use jobid + key as lookup key, in future we may support other
     * keys other than R
     */
    if (!(uc->index_key = get_index_key (uc->id, uc->key)))
        goto error;

    return uc;

error:
    update_ctx_destroy (uc);
    return NULL;
}

/* Remove uc from index_uw, but only if the index currently points at
 * this uc.  A canceled uc is unindexed early and a new uc may have
 * taken its index key.
 */
static void index_uw_remove (struct info_ctx *ctx, struct update_ctx *uc)
{
    if (zhashx_lookup (ctx->index_uw, uc->index_key) == uc)
        zhashx_delete (ctx->index_uw, uc->index_key);
}

/* errno is preserved, so callers may respond with the prior errno */
static void eventlog_watch_cancel (struct update_ctx *uc)
{
    flux_future_t *f;
    int matchtag;
    int saved_errno = errno;

    /* in some cases, possible eventlog watch hasn't started yet */
    if (!uc->eventlog_watch_f || uc->eventlog_watch_canceled)
        return;

    matchtag = (int)flux_rpc_get_matchtag (uc->eventlog_watch_f);

    if (!(f = flux_rpc_pack (uc->ctx->h,
                             "job-info.eventlog-watch-cancel",
                             FLUX_NODEID_ANY,
                             FLUX_RPC_NORESPONSE,
                             "{s:i}",
                             "matchtag", matchtag))) {
        flux_log_error (uc->ctx->h, "%s: flux_rpc_pack", __FUNCTION__);
        goto out;
    }
    flux_future_destroy (f);
    uc->eventlog_watch_canceled = true;
    /* new watchers must not join a uc that is shutting down */
    index_uw_remove (uc->ctx, uc);
out:
    errno = saved_errno;
}

static void eventlog_continuation (flux_future_t *f, void *arg)
{
    struct update_ctx *uc = arg;
    struct info_ctx *ctx = uc->ctx;
    const char *s;
    json_t *event = NULL;
    const char *name;
    json_t *context = NULL;
    const char *errmsg = NULL;
    struct update_msg *umsg;

    if (flux_rpc_get (f, NULL) < 0) {
        /* ENODATA is normal when job finishes or we've sent cancel */
        if (errno != ENODATA)
            flux_log_error (ctx->h, "%s: job-info.eventlog-watch", __FUNCTION__);
        goto error;
    }

    /* if count == 0, all callers canceled streams */
    if (zlistx_size (uc->update_msgs) == 0)
        goto cleanup;

    if (flux_job_event_watch_get (f, &s) < 0) {
        flux_log_error (ctx->h, "%s: flux_job_event_watch_get", __FUNCTION__);
        eventlog_watch_cancel (uc);
        goto error;
    }

    if (!(event = eventlog_entry_decode (s))) {
        flux_log_error (uc->ctx->h, "%s: eventlog_entry_decode", __FUNCTION__);
        eventlog_watch_cancel (uc);
        goto error;
    }

    if (eventlog_entry_parse (event, NULL, &name, &context) < 0) {
        flux_log_error (uc->ctx->h, "%s: eventlog_entry_decode", __FUNCTION__);
        eventlog_watch_cancel (uc);
        goto error;
    }

    if (context && streq (name, uc->update_name)) {
        uc->watch_update_count++;

        /* don't apply update events that we've already applied from
         * initial lookup */
        if (uc->watch_update_count > uc->initial_update_count) {
            if (streq (uc->key, "R"))
                apply_updates_R (uc->ctx->h,
                                 uc->id,
                                 uc->key,
                                 uc->update_object,
                                 context);
            else if (streq (uc->key, "jobspec"))
                apply_updates_jobspec (uc->ctx->h,
                                       uc->id,
                                       uc->key,
                                       uc->update_object,
                                       context);

            umsg = zlistx_first (uc->update_msgs);
            while (umsg) {
                if (flux_respond_pack (uc->ctx->h,
                                       umsg->msg,
                                       "{s:O}",
                                       uc->key, uc->update_object) < 0) {
                    flux_log_error (ctx->h, "%s: flux_respond", __FUNCTION__);
                    eventlog_watch_cancel (uc);
                    goto error;
                }
                umsg = zlistx_next (uc->update_msgs);
            }
        }
    }

    flux_future_reset (f);
    json_decref (event);
    return;

error:
    umsg = zlistx_first (uc->update_msgs);
    while (umsg) {
        if (flux_respond_error (ctx->h, umsg->msg, errno, errmsg) < 0)
            flux_log_error (ctx->h, "%s: flux_respond_error", __FUNCTION__);
        umsg = zlistx_next (uc->update_msgs);
    }

cleanup:
    umsg = zlistx_first (uc->update_msgs);
    while (umsg) {
        uuid_count_decr (ctx->update_watchers_uuid_count, umsg->msg);
        zhashx_delete (ctx->update_watchers_matchtags, umsg->matchtag_key);
        umsg = zlistx_next (uc->update_msgs);
    }
    /* flux future destroyed in update_ctx_destroy, which is
     * called via zlistx_delete() */
    index_uw_remove (ctx, uc);
    zlistx_delete (ctx->update_watchers, uc->handle);
    json_decref (event);
}

static int eventlog_watch (struct update_ctx *uc)
{
    const char *topic = "job-info.eventlog-watch";
    int rpc_flags = FLUX_RPC_STREAMING;
    flux_msg_t *msg = NULL;
    int save_errno, rc = -1;

    if (!(uc->eventlog_watch_f = flux_rpc_pack (uc->ctx->h,
                                                topic,
                                                FLUX_NODEID_ANY,
                                                rpc_flags,
                                                "{s:I s:s s:i}",
                                                "id", uc->id,
                                                "path", "eventlog",
                                                "flags", 0))) {
        flux_log_error (uc->ctx->h, "%s: flux_rpc_pack", __FUNCTION__);
        goto error;
    }

    if (flux_future_then (uc->eventlog_watch_f,
                          -1,
                          eventlog_continuation,
                          uc) < 0) {
        /* future cleanup handled with context destruction */
        flux_log_error (uc->ctx->h, "%s: flux_future_then", __FUNCTION__);
        goto error;
    }

    rc = 0;
error:
    save_errno = errno;
    flux_msg_destroy (msg);
    errno = save_errno;
    return rc;
}

static void lookup_continuation (flux_future_t *f, void *arg)
{
    struct update_ctx *uc = arg;
    struct info_ctx *ctx = uc->ctx;
    const char *key_str;
    const char *eventlog_str;
    json_t *eventlog = NULL;
    size_t index;
    json_t *entry;
    const char *errmsg = NULL;
    bool job_ended = false;
    bool submit_parsed = false;
    struct update_msg *umsg;

    if (flux_rpc_get_unpack (f,
                             "{s:s s:s}",
                             uc->key, &key_str,
                             "eventlog", &eventlog_str) < 0) {
        if (errno != ENOENT && errno != EPERM)
            flux_log_error (ctx->h, "%s: flux_rpc_get_unpack", __FUNCTION__);
        goto error;
    }

    /* if count == 0, all callers canceled streams */
    if (zlistx_size (uc->update_msgs) == 0)
        goto cleanup;

    if (!(uc->update_object = json_loads (key_str, 0, NULL))) {
        errno = EINVAL;
        errmsg = "lookup value cannot be parsed";
        goto error;
    }

    if (!(eventlog = eventlog_decode (eventlog_str))) {
        errno = EINVAL;
        errmsg = "lookup eventlog cannot be parsed";
        goto error;
    }
    json_array_foreach (eventlog, index, entry) {
        const char *name;
        json_t *context = NULL;
        if (eventlog_entry_parse (entry, NULL, &name, &context) < 0) {
            errmsg = "error parsing eventlog";
            goto error;
        }
        if (streq (name, "submit")) {
            if (!context) {
                errno = EPROTO;
                goto error;
            }
            if (json_unpack (context, "{ s:i }", "userid", &uc->userid) < 0) {
                errno = EPROTO;
                goto error;
            }
            submit_parsed = true;
        }
        else if (streq (name, uc->update_name)) {
            if (streq (uc->key, "R"))
                apply_updates_R (uc->ctx->h,
                                 uc->id,
                                 uc->key,
                                 uc->update_object,
                                 context);
            else if (streq (uc->key, "jobspec"))
                apply_updates_jobspec (uc->ctx->h,
                                       uc->id,
                                       uc->key,
                                       uc->update_object,
                                       context);
            uc->initial_update_count++;
        }
        else if (streq (name, "clean"))
            job_ended = true;
    }

    /* double check, generally speaking should be impossible */
    if (!submit_parsed) {
        errno = EPROTO;
        goto error;
    }

    umsg = zlistx_first (uc->update_msgs);
    while (umsg) {
        /* caller can't access this data, this is not a "fatal" error,
         * so send error to this one message and continue on the
         * msglist
         */
        if (flux_msg_authorize (umsg->msg, uc->userid) < 0) {
            if (flux_respond_error (ctx->h, umsg->msg, errno, NULL) < 0)
                flux_log_error (ctx->h, "%s: flux_respond_error", __FUNCTION__);
            uuid_count_decr (ctx->update_watchers_uuid_count, umsg->msg);
            zhashx_delete (ctx->update_watchers_matchtags, umsg->matchtag_key);
            zlistx_delete (uc->update_msgs, umsg->handle);
            goto next;
        }

        if (flux_respond_pack (uc->ctx->h, umsg->msg, "{s:O}",
                               uc->key, uc->update_object) < 0) {
            flux_log_error (ctx->h, "%s: flux_respond", __FUNCTION__);
            goto error;
        }

    next:
        umsg = zlistx_next (uc->update_msgs);
    }

    /* due to security check above, possible no more messages in this
     * watcher */
    if (zlistx_size (uc->update_msgs) == 0)
        goto cleanup;

    /* this job has ended, no need to watch the eventlog for future
     * updates */
    if (job_ended) {
        errno = ENODATA;
        goto error;
    }

    /* we've confirmed key is readable and sent to caller, now watch
     * eventlog for future changes */
    if (eventlog_watch (uc) < 0)
        goto error;

    json_decref (eventlog);
    return;

error:
    umsg = zlistx_first (uc->update_msgs);
    while (umsg) {
        if (flux_respond_error (ctx->h, umsg->msg, errno, errmsg) < 0)
            flux_log_error (ctx->h, "%s: flux_respond_error", __FUNCTION__);
        umsg = zlistx_next (uc->update_msgs);
    }

cleanup:
    umsg = zlistx_first (uc->update_msgs);
    while (umsg) {
        uuid_count_decr (ctx->update_watchers_uuid_count, umsg->msg);
        zhashx_delete (ctx->update_watchers_matchtags, umsg->matchtag_key);
        umsg = zlistx_next (uc->update_msgs);
    }
    /* flux future destroyed in update_ctx_destroy, which is called
     * via zlistx_delete() */
    index_uw_remove (ctx, uc);
    zlistx_delete (ctx->update_watchers, uc->handle);
    json_decref (eventlog);
}

static int update_lookup (struct info_ctx *ctx,
                          const flux_msg_t *msg,
                          flux_jobid_t id,
                          const char *key,
                          int flags)
{
    struct update_ctx *uc = NULL;
    const char *topic = "job-info.lookup";
    struct update_msg *umsg;

    if (!(uc = update_ctx_create (ctx,
                                  msg,
                                  id,
                                  key,
                                  flags)))
        goto error;

    if (!(uc->lookup_f = flux_rpc_pack (uc->ctx->h,
                                        topic,
                                        FLUX_NODEID_ANY,
                                        0,
                                        "{s:I s:[ss] s:i}",
                                        "id", uc->id,
                                        "keys", uc->key, "eventlog",
                                        "flags", 0))) {
        flux_log_error (uc->ctx->h, "%s: flux_rpc_pack", __FUNCTION__);
        goto error;
    }

    if (flux_future_then (uc->lookup_f,
                          -1,
                          lookup_continuation,
                          uc) < 0) {
        /* future cleanup handled with context destruction */
        flux_log_error (uc->ctx->h, "%s: flux_future_then", __FUNCTION__);
        goto error;
    }

    if (!(uc->handle = zlistx_add_end (ctx->update_watchers, uc))) {
        errno = ENOMEM;
        flux_log_error (ctx->h, "%s: zlistx_add_end", __FUNCTION__);
        goto error;
    }

    if (zhashx_insert (ctx->index_uw, uc->index_key, uc) < 0) {
        errno = EEXIST;
        flux_log_error (ctx->h, "%s: zhashx_insert", __FUNCTION__);
        goto error_list;
    }

    /* we just created this update ctx, there's only one message on
     * update_msgs so far */
    umsg = zlistx_first (uc->update_msgs);
    if (zhashx_insert (ctx->update_watchers_matchtags,
                       umsg->matchtag_key,
                       uc) < 0) {
        errno = EEXIST;
        flux_log_error (ctx->h, "%s: zhashx_insert", __FUNCTION__);
        goto error_index_key;
    }
    uuid_count_incr (ctx->update_watchers_uuid_count, umsg->msg);

    return 0;

error_index_key:
    index_uw_remove (ctx, uc);

error_list:
    zlistx_delete (ctx->update_watchers, uc->handle);
    return -1;

error:
    update_ctx_destroy (uc);
    return -1;
}

void update_watch_cb (flux_t *h,
                      flux_msg_handler_t *mh,
                      const flux_msg_t *msg,
                      void *arg)
{
    struct info_ctx *ctx = arg;
    struct update_ctx *uc = NULL;
    flux_jobid_t id;
    const char *key = NULL;
    int flags;
    int valid_flags = 0;
    const char *errmsg = NULL;
    char *index_key = NULL;

    if (flux_request_unpack (msg,
                             NULL,
                             "{s:I s:s s:i}",
                             "id", &id,
                             "key", &key,
                             "flags", &flags) < 0)
        goto error;
    if ((flags & ~valid_flags)) {
        errno = EPROTO;
        errmsg = "update-watch request rejected with invalid flag";
        goto error;
    }
    if (!flux_msg_is_streaming (msg)) {
        errno = EPROTO;
        errmsg = "update-watch request rejected without streaming RPC flag";
        goto error;
    }
    if (!streq (key, "R") && !streq (key, "jobspec")) {
        errno = EINVAL;
        errmsg = "update-watch unsupported key specified";
        goto error;
    }

    if (!(index_key = get_index_key (id, key)))
        goto error;

    /* if no watchers for this jobid yet, start it */
    if (!(uc = zhashx_lookup (ctx->index_uw, index_key))) {
        if (update_lookup (ctx,
                           msg,
                           id,
                           key,
                           flags) < 0)
            goto error;
    }
    else {
        struct update_msg *umsg;

        /* if uc->update_object has not been set, the initial lookup
         * has not completed.  The security check will be done in
         * watch_lookup_continuation when the initial lookup completes.
         */
        if (uc->update_object
            && flux_msg_authorize (msg, uc->userid) < 0)
            goto error;

        if (!(umsg = update_msg_create (ctx, msg)))
            goto error;

        if (!(umsg->handle = zlistx_add_end (uc->update_msgs, umsg))) {
            update_msg_destroy (umsg);
            goto error;
        }

        if (zhashx_insert (ctx->update_watchers_matchtags,
                           umsg->matchtag_key,
                           uc) < 0) {
            zlistx_delete (uc->update_msgs, umsg->handle);
            errno = EEXIST;
            flux_log_error (ctx->h, "%s: zhashx_insert", __FUNCTION__);
            goto error;
        }
        uuid_count_incr (ctx->update_watchers_uuid_count, umsg->msg);

        if (uc->update_object) {
            if (flux_respond_pack (uc->ctx->h,
                                   msg,
                                   "{s:O}",
                                   uc->key, uc->update_object) < 0) {
                flux_log_error (ctx->h, "%s: flux_respond", __FUNCTION__);
                uuid_count_decr (ctx->update_watchers_uuid_count, msg);
                zhashx_delete (ctx->update_watchers_matchtags,
                               umsg->matchtag_key);
                zlistx_delete (uc->update_msgs, umsg->handle);
                goto cleanup;
            }
        }
    }

    free (index_key);
    return;

error:
    if (flux_respond_error (h, msg, errno, errmsg) < 0)
        flux_log_error (h, "%s: flux_respond_error", __FUNCTION__);
cleanup:
    free (index_key);
}

int update_watch_get_cached (struct info_ctx *ctx,
                             flux_jobid_t id,
                             const char *key,
                             json_t **current_object)
{
    struct update_ctx *uc;
    char *index_key;
    int rv = 0;

    /* if somebody is already watching this jobid + key, we read the
     * cached value */

    if (!(index_key = get_index_key (id, key))) {
        errno = ENOMEM;
        return -1;
    }

    if ((uc = zhashx_lookup (ctx->index_uw, index_key))
        && uc->update_object) {
        (*current_object) = json_incref (uc->update_object);
        rv = 1;
    }

    free (index_key);
    return rv;
}

/* Cancel update_watch if it matches message.
 */
static void update_watch_cancel (struct update_ctx *uc,
                                 const flux_msg_t *msg,
                                 bool cancel)
{
    struct update_msg *umsg;
    if (cancel) {
        umsg = zlistx_first (uc->update_msgs);
        while (umsg) {
            if (flux_cancel_match (msg, umsg->msg)) {
                if (flux_respond_error (uc->ctx->h,
                                        umsg->msg,
                                        ENODATA,
                                        NULL) < 0) {
                    flux_log_error (uc->ctx->h,
                                    "%s: flux_respond_error",
                                    __FUNCTION__);
                }
                uuid_count_decr (uc->ctx->update_watchers_uuid_count,
                                 umsg->msg);
                zhashx_delete (uc->ctx->update_watchers_matchtags,
                               umsg->matchtag_key);
                zlistx_delete (uc->update_msgs, umsg->handle);
            }
            umsg = zlistx_next (uc->update_msgs);
        }
    }
    else {
        umsg = zlistx_first (uc->update_msgs);
        while (umsg) {
            if (flux_disconnect_match (msg, umsg->msg)) {
                uuid_count_decr (uc->ctx->update_watchers_uuid_count,
                                 umsg->msg);
                zhashx_delete (uc->ctx->update_watchers_matchtags,
                               umsg->matchtag_key);
                zlistx_delete (uc->update_msgs, umsg->handle);
            }
            umsg = zlistx_next (uc->update_msgs);
        }
    }

    if (zlistx_size (uc->update_msgs) == 0)
        eventlog_watch_cancel (uc);
}

void update_watchers_cancel (struct info_ctx *ctx,
                             const flux_msg_t *msg,
                             bool cancel)
{
    struct update_ctx *uc;

    if (cancel) {
        char buf[1024];
        if (get_matchtag_key (ctx->h, msg, buf, sizeof (buf)) < 0)
            goto fallthrough;
        if ((uc = zhashx_lookup (ctx->update_watchers_matchtags, buf))) {
            update_watch_cancel (uc, msg, cancel);
            return;
        }
        /* else fallthrough to possibly loop over everything */
    }

 fallthrough:
    if (!uuid_count_contains (ctx->update_watchers_uuid_count, msg))
        return;
    uc = zlistx_first (ctx->update_watchers);
    while (uc) {
        update_watch_cancel (uc, msg, cancel);
        uc = zlistx_next (ctx->update_watchers);
    }
}

void update_watch_cancel_cb (flux_t *h,
                             flux_msg_handler_t *mh,
                             const flux_msg_t *msg,
                             void *arg)
{
    struct info_ctx *ctx = arg;
    update_watchers_cancel (ctx, msg, true);
}

int update_watch_setup (struct info_ctx *ctx)
{
    /* N.B. no cleanup in this setup, caller will destroy info_ctx */
    if (!(ctx->update_watchers = zlistx_new ()))
        return -1;
    zlistx_set_destructor (ctx->update_watchers, update_ctx_destroy_wrapper);
    /* no destructor for index_uw, destruction handled on
     * update_watchers list */
    if (!(ctx->index_uw = zhashx_new ()))
        return -1;
    if (!(ctx->update_watchers_matchtags = zhashx_new ())
        || !(ctx->update_watchers_uuid_count = zhashx_new ()))
        return -1;
    return 0;
}

void update_watch_cleanup (struct info_ctx *ctx)
{
    if (ctx->update_watchers) {
        struct update_ctx *uc;
        while (zlistx_first (ctx->update_watchers)) {
            struct update_msg *umsg;
            uc = zlistx_detach_cur (ctx->update_watchers);
            eventlog_watch_cancel (uc);
            umsg = zlistx_first (uc->update_msgs);
            while (umsg) {
                if (flux_respond_error (ctx->h, umsg->msg, ENOSYS, NULL) < 0) {
                    flux_log_error (ctx->h,
                                    "%s: flux_respond_error",
                                    __FUNCTION__);
                }
                umsg = zlistx_next (uc->update_msgs);
            }
            update_ctx_destroy (uc);
        }
        zlistx_destroy (&ctx->update_watchers);
        ctx->update_watchers = NULL;
    }
    if (ctx->index_uw) {
        zhashx_destroy (&ctx->index_uw);
        ctx->index_uw = NULL;
    }
    if (ctx->update_watchers_matchtags)
        zhashx_destroy (&ctx->update_watchers_matchtags);
    if (ctx->update_watchers_uuid_count)
        zhashx_destroy (&ctx->update_watchers_uuid_count);
}

int update_watch_count (struct info_ctx *ctx)
{
    struct update_ctx *uc;
    int count = 0;

    uc = zlistx_first (ctx->update_watchers);
    while (uc) {
        count += zlistx_size (uc->update_msgs);
        uc = zlistx_next (ctx->update_watchers);
    }
    return count;
}

/*
 * vi:tabstop=4 shiftwidth=4 expandtab
 */
