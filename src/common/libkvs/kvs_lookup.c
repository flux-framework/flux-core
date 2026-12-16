/************************************************************\
 * Copyright 2017 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

#if HAVE_CONFIG_H
#include "config.h"
#endif
#include <assert.h>
#include <errno.h>
#include <stdlib.h>
#include <stdbool.h>
#include <jansson.h>
#include <flux/core.h>

#include "kvs_dir_private.h"
#include "kvs_lookup.h"
#include "kvs_util_private.h"
#include "treeobj.h"
#include "src/common/libutil/jpack.h"

struct lookup_data {
    json_t *treeobj;
    char *treeobj_str; // json_dumps of tree object returned from lookup
    void *val_data;    // result of base64 decode of val object data
    size_t val_len;
    bool val_valid;
    json_t *val_obj;
    flux_kvsdir_t *dir;
};

struct lookup_ctx {
    flux_t *h;
    char *key;
    char *atref;
    int flags;
    struct lookup_data data;
};

static const char *auxkey = "flux::lookup_ctx";

#define FLUX_KVS_WATCH_FLAGS (FLUX_KVS_WATCH_FULL \
                              | FLUX_KVS_WATCH_UNIQ \
                              | FLUX_KVS_WATCH_APPEND \
                              | FLUX_KVS_WATCH_INITIAL_SENTINEL)

static void free_ctx (struct lookup_ctx *ctx)
{
    if (ctx) {
        free (ctx->key);
        free (ctx->atref);
        json_decref (ctx->data.treeobj);
        free (ctx->data.treeobj_str);
        free (ctx->data.val_data);
        json_decref (ctx->data.val_obj);
        flux_kvsdir_destroy (ctx->data.dir);
        free (ctx);
    }
}

static struct lookup_ctx *alloc_ctx (flux_t *h, int flags, const char *key)
{
    struct lookup_ctx *ctx;

    if (!(ctx = calloc (1, sizeof (*ctx))))
        goto nomem;
    ctx->h = h;
    ctx->flags = flags;
    if (!(ctx->key = strdup (key)))
        goto nomem;
    return ctx;
nomem:
    free_ctx (ctx);
    errno = ENOMEM;
    return NULL;
}

static int validate_lookup_flags (int flags, bool watch_ok)
{
    if ((flags & FLUX_KVS_WATCH) && !watch_ok)
        return -1;
    if ((flags & FLUX_KVS_WATCH_FLAGS)
        && !(flags & FLUX_KVS_WATCH))
        return -1;
    /* FLUX_KVS_WAITCREATE and FLUX_KVS_STREAM do not require
     * FLUX_KVS_WATCH to be set, but it requires that we be able to
     * communicate with the kvs-watch module, so we use the watch_ok
     * bool here.
     */
    if (((flags & FLUX_KVS_WAITCREATE)
         || (flags & FLUX_KVS_STREAM))
        && !watch_ok)
        return -1;
    if ((flags & FLUX_KVS_WAITCREATE_KEY_ONLY)
        && !(flags & FLUX_KVS_WAITCREATE))
        return -1;

    flags &= ~FLUX_KVS_WATCH;
    flags &= ~(FLUX_KVS_WATCH_FLAGS);

    flags &= ~FLUX_KVS_WAITCREATE;
    flags &= ~FLUX_KVS_WAITCREATE_KEY_ONLY;
    flags &= ~FLUX_KVS_STREAM;

    switch (flags) {
        case 0:
        case FLUX_KVS_TREEOBJ:
        case FLUX_KVS_READDIR:
        case FLUX_KVS_READDIR | FLUX_KVS_TREEOBJ:
        case FLUX_KVS_READLINK:
            return 0;
        default:
            return -1;
    }
}

flux_future_t *flux_kvs_lookup (flux_t *h,
                                const char *ns,
                                int flags,
                                const char *key)
{
    struct lookup_ctx *ctx;
    flux_future_t *f;
    const char *topic = "kvs.lookup";
    int rpc_flags = 0;

    if (!h
        || !key
        || strlen (key) == 0
        || validate_lookup_flags (flags, true) < 0) {
        errno = EINVAL;
        return NULL;
    }
    if (!ns) {
        if (!(ns = kvs_get_namespace ()))
            return NULL;
    }
    if (!(ctx = alloc_ctx (h, flags, key)))
        return NULL;
    if ((flags & FLUX_KVS_WATCH)
        || (flags & FLUX_KVS_WAITCREATE)
        || (flags & FLUX_KVS_STREAM))
        topic = "kvs-watch.lookup"; // redirect to kvs-watch module
    if ((flags & FLUX_KVS_WATCH)
        || (flags & FLUX_KVS_STREAM))
        rpc_flags |= FLUX_RPC_STREAMING;
    if (!(f = flux_rpc_pack (h,
                             topic,
                             FLUX_NODEID_ANY,
                             rpc_flags,
                             "{s:s s:s s:i}",
                             "key", key,
                             "namespace", ns,
                             "flags", flags))) {
        free_ctx (ctx);
        return NULL;
    }
    if (flux_future_aux_set (f, auxkey, ctx, (flux_free_f)free_ctx) < 0) {
        free_ctx (ctx);
        flux_future_destroy (f);
        return NULL;
    }
    return f;
}

flux_future_t *flux_kvs_lookupat (flux_t *h,
                                  int flags,
                                  const char *key,
                                  const char *treeobj)
{
    flux_future_t *f;
    json_t *obj = NULL;
    struct lookup_ctx *ctx;

    /* N.B. FLUX_KVS_WATCH is not valid for lookupat (r/o snapshot).
     */
    if (!h
        || !key
        || strlen (key) == 0
        || !treeobj
        || validate_lookup_flags (flags, false) < 0) {
        errno = EINVAL;
        return NULL;
    }
    if (!(ctx = alloc_ctx (h, flags, key)))
        return NULL;
    if (!(ctx->atref = strdup (treeobj)))
        return NULL;
    if (!(obj = json_loads (treeobj, 0, NULL))) {
        errno = EINVAL;
        return NULL;
    }
    if (!(f = flux_rpc_pack (h,
                             "kvs.lookup",
                             FLUX_NODEID_ANY,
                             0,
                             "{s:s s:i s:O}",
                             "key", key,
                             "flags", flags,
                             "rootdir", obj))) {
        free_ctx (ctx);
        json_decref (obj);
        return NULL;
    }
    if (flux_future_aux_set (f, auxkey, ctx, (flux_free_f)free_ctx) < 0) {
        free_ctx (ctx);
        json_decref (obj);
        flux_future_destroy (f);
        return NULL;
    }
    json_decref (obj);
    return f;
}

static int decode_treeobj (flux_future_t *f, json_t **treeobj)
{
    json_t *obj;

    if (flux_rpc_get_unpack (f, "{s:o}", "val", &obj) < 0)
        return -1;
    if (treeobj_validate (obj) < 0) {
        errno = EPROTO;
        return -1;
    }
    *treeobj = obj;
    return 0;
}

static struct lookup_ctx *get_lookup_ctx (flux_future_t *f)
{
    struct lookup_ctx *ctx;

    if (!(ctx = flux_future_aux_get (f, auxkey))) {
        errno = EINVAL;
        return NULL;
    }
    return ctx;
}

static void cleanup_ctx_data (struct lookup_data *data)
{
    if (data->treeobj)
        json_decref (data->treeobj);
    if (data->treeobj_str)
        free (data->treeobj_str);
    if (data->val_valid)
        free (data->val_data);
    if (data->val_obj)
        json_decref (data->val_obj);
    if (data->dir)
        flux_kvsdir_destroy (data->dir);
    memset (data, 0, sizeof (*data));
}

/* Parse the lookup response message, extracting the 'val' treeobj.
 * If decoded results were previously cached and the response has
 * changed (e.g. future has been reset and another response has arrived),
 * invalidate the cached results.
 */
static int parse_response (flux_future_t *f, struct lookup_ctx *ctx)
{
    json_t *treeobj2;

    if (decode_treeobj (f, &treeobj2) < 0) {
        int save_errno = errno;
        if (ctx->flags & FLUX_KVS_WATCH_INITIAL_SENTINEL
            && errno == EPROTO) {
            const char *s;
            if (flux_rpc_get (f, &s) < 0) {
                errno = save_errno;
                return -1;
            }
            if (!s) {
                cleanup_ctx_data (&ctx->data);
                return 0;
            }
            errno = save_errno;
        }
        return -1;
    }
    if (!ctx->data.treeobj || !json_equal (ctx->data.treeobj, treeobj2)) {
        cleanup_ctx_data (&ctx->data);
        ctx->data.treeobj = json_incref (treeobj2);
    }
    return 0;
}

int flux_kvs_lookup_get (flux_future_t *f, const char **value)
{
    struct lookup_ctx *ctx;

    if (!(ctx = get_lookup_ctx (f)))
        return -1;
    if (parse_response (f, ctx) < 0)
        return -1;
    if (!ctx->data.val_valid) {
        /* ctx->data.treeobj may be NULL if sentinel received */
        if (ctx->data.treeobj) {
            if (treeobj_decode_val (ctx->data.treeobj,
                                    &ctx->data.val_data,
                                    &ctx->data.val_len) < 0)
                return -1;
        }
        ctx->data.val_valid = true;
        // N.B. val_data includes xtra 0 byte term not reflected in val_len
    }
    if (value)
        *value = ctx->data.val_data;
    return 0;
}

int flux_kvs_lookup_get_treeobj (flux_future_t *f, const char **treeobj)
{
    struct lookup_ctx *ctx;

    if (!(ctx = get_lookup_ctx (f)))
        return -1;
    if (parse_response (f, ctx) < 0)
        return -1;
    if (!ctx->data.treeobj_str) {
        if (!(ctx->data.treeobj_str = treeobj_encode (ctx->data.treeobj)))
            return -1;
    }
    if (treeobj)
        *treeobj = ctx->data.treeobj_str;
    return 0;
}

int flux_kvs_lookup_get_unpack (flux_future_t *f, const char *fmt, ...)
{
    struct lookup_ctx *ctx;
    va_list ap;
    int rc;

    if (!(ctx = get_lookup_ctx (f)))
        return -1;
    if (parse_response (f, ctx) < 0)
        return -1;
    if (!ctx->data.val_valid) {
        if (treeobj_decode_val (ctx->data.treeobj,
                                &ctx->data.val_data,
                                &ctx->data.val_len) < 0)
            return -1;
        ctx->data.val_valid = true;
    }
    if (!ctx->data.val_obj) {
        if (!(ctx->data.val_obj = json_loadb (ctx->data.val_data,
                                              ctx->data.val_len,
                                              JSON_DECODE_ANY,
                                              NULL))) {
            errno = EINVAL;
            return -1;
        }
    }
    va_start (ap, fmt);
    if ((rc = jvunpack_ex (ctx->data.val_obj, NULL, 0, fmt, ap)) < 0)
        errno = EINVAL;
    va_end (ap);

    return rc;
}

int flux_kvs_lookup_get_raw (flux_future_t *f, const void **data, size_t *len)
{
    struct lookup_ctx *ctx;

    if (!(ctx = get_lookup_ctx (f)))
        return -1;
    if (parse_response (f, ctx) < 0)
        return -1;
    if (!ctx->data.val_valid) {
        /* ctx->data.treeobj may be NULL if sentinel received */
        if (ctx->data.treeobj) {
            if (treeobj_decode_val (ctx->data.treeobj,
                                    &ctx->data.val_data,
                                    &ctx->data.val_len) < 0)
                return -1;
        }
        ctx->data.val_valid = true;
    }
    if (data)
        *data = ctx->data.val_data;
    if (len)
        *len = ctx->data.val_len;
    return 0;
}

int flux_kvs_lookup_get_dir (flux_future_t *f, const flux_kvsdir_t **dirp)
{
    struct lookup_ctx *ctx;

    if (!(ctx = get_lookup_ctx (f)))
        return -1;
    if (parse_response (f, ctx) < 0)
        return -1;
    if (!ctx->data.dir) {
        if (!(ctx->data.dir = kvsdir_create_fromobj (ctx->h,
                                                ctx->atref,
                                                ctx->key,
                                                ctx->data.treeobj)))
            return -1;
    }
    if (dirp)
        *dirp = ctx->data.dir;
    return 0;
}

int flux_kvs_lookup_get_symlink (flux_future_t *f,
                                 const char **ns,
                                 const char **target)
{
    struct lookup_ctx *ctx;
    const char *n = NULL, *t = NULL;

    if (!(ctx = get_lookup_ctx (f)))
        return -1;
    if (parse_response (f, ctx) < 0)
        return -1;
    if (!treeobj_is_symlink (ctx->data.treeobj)) {
        errno = EINVAL;
        return -1;
    }
    if (treeobj_get_symlink (ctx->data.treeobj, &n, &t) < 0)
        return -1;
    if (ns)
        *ns = n;
    if (target)
        *target = t;
    return 0;
}

const char *flux_kvs_lookup_get_key (flux_future_t *f)
{
    struct lookup_ctx *ctx;

    if (!(ctx = get_lookup_ctx (f)))
        return NULL;
    return ctx->key;
}


/* This only applies with FLUX_KVS_WATCH.
 * Causes a stream of lookup responses to end with an ENODATA response.
 */
int flux_kvs_lookup_cancel (flux_future_t *f)
{
    struct lookup_ctx *ctx;
    flux_future_t *f2;

    if (!f
        || !(ctx = flux_future_aux_get (f, auxkey))
        || (!(ctx->flags & FLUX_KVS_WATCH)
            && !(ctx->flags & FLUX_KVS_WAITCREATE)
            && !(ctx->flags & FLUX_KVS_STREAM))) {
        errno = EINVAL;
        return -1;
    }
    if (!(f2 = flux_rpc_pack (flux_future_get_flux (f),
                              "kvs-watch.cancel",
                              FLUX_NODEID_ANY,
                              FLUX_RPC_NORESPONSE,
                              "{s:i}",
                              "matchtag", (int)flux_rpc_get_matchtag (f))))
        return -1;
    flux_future_destroy (f2);
    return 0;
}

/*
 * vi:tabstop=4 shiftwidth=4 expandtab
 */
