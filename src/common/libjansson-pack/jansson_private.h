/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* jansson_private.h - shim for jansson's private header
 *
 * The vendored pack_unpack.c, strbuffer.c and utf.c include
 * "jansson_private.h". This file replaces upstream's, implementing the
 * handful of private helpers they use on top of jansson's PUBLIC API
 * only (jansson >= 2.11), so the system libjansson can be used.
 *
 * Differences from upstream's internals, all deliberate:
 *  - allocation uses malloc/realloc/free, not json_set_alloc_funcs()
 *    hooks (jsonp_malloc, jsonp_realloc, jsonp_free)
 *  - the strict-unpack key set is a json_t object (see hashtable_t)
 *  - jsonp_stringn_nocheck_own() copies, then frees the buffer
 *
 * When updating the vendored jansson, check upstream's jansson_private.h
 * and pack_unpack.c for NEW private helpers: the build fails (undefined
 * function) if one is used that is not provided here.
 */

#ifndef JANSSON_PRIVATE_H
#define JANSSON_PRIVATE_H

#include <stddef.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <jansson.h>

#include "strbuffer.h"

#ifndef max
#define max(a, b) ((a) > (b) ? (a) : (b))
#endif

static inline void *jsonp_malloc (size_t size)
{
    return malloc (size);
}

/* oldsize is only used by upstream's allocator hooks and is ignored.
 */
static inline void *jsonp_realloc (void *ptr, size_t oldsize, size_t newsize)
{
    (void) oldsize;
    return realloc (ptr, newsize);
}

static inline void jsonp_free (void *ptr)
{
    free (ptr);
}

/* Create a string by taking ownership of an existing buffer.
 */
static inline json_t *jsonp_stringn_nocheck_own (const char *value, size_t len)
{
    json_t *o = json_stringn_nocheck (value, len);
    jsonp_free ((void *) value);
    return o;
}

/* Error message formatting.  json_error_t is part of the public API:
 * the error code is stored in the last byte of 'text' (jansson >= 2.11).
 */
static inline void jsonp_error_set_source (json_error_t *error,
                                           const char *source)
{
    size_t length;

    if (!error || !source)
        return;
    length = strlen (source);
    if (length < JSON_ERROR_SOURCE_LENGTH)
        memcpy (error->source, source, length + 1);
    else {
        size_t extra = length - JSON_ERROR_SOURCE_LENGTH + 4;
        memcpy (error->source, "...", 3);
        memcpy (error->source + 3, source + extra, length - extra + 1);
    }
}

static inline void jsonp_error_init (json_error_t *error, const char *source)
{
    if (error) {
        error->text[0] = '\0';
        error->line = -1;
        error->column = -1;
        error->position = 0;
        if (source)
            jsonp_error_set_source (error, source);
        else
            error->source[0] = '\0';
    }
}

static inline void jsonp_error_vset (json_error_t *error,
                                     int line,
                                     int column,
                                     size_t position,
                                     enum json_error_code code,
                                     const char *msg,
                                     va_list ap)
{
    if (!error)
        return;
    if (error->text[0] != '\0')
        return; /* error already set */
    error->line = line;
    error->column = column;
    error->position = (int) position;
    vsnprintf (error->text, JSON_ERROR_TEXT_LENGTH - 1, msg, ap);
    error->text[JSON_ERROR_TEXT_LENGTH - 2] = '\0';
    error->text[JSON_ERROR_TEXT_LENGTH - 1] = (char) code;
}

static inline void jsonp_error_set (json_error_t *error,
                                    int line,
                                    int column,
                                    size_t position,
                                    enum json_error_code code,
                                    const char *msg,
                                    ...)
{
    va_list ap;
    va_start (ap, msg);
    jsonp_error_vset (error, line, column, position, code, msg, ap);
    va_end (ap);
}

/* Stand-in for upstream's hashtable_t, which pack_unpack.c uses only as
 * a set of object keys (strict unpack). Keys are always NUL-terminated
 * there, so the length argument is ignored.  'size' mirrors the upstream
 * field of the same name.
 */
typedef struct {
    json_t *set;
    size_t size;
} hashtable_t;

static inline int hashtable_init (hashtable_t *ht)
{
    ht->size = 0;
    return (ht->set = json_object ()) ? 0 : -1;
}

static inline void hashtable_close (hashtable_t *ht)
{
    json_decref (ht->set);
    ht->set = NULL;
}

static inline int hashtable_set (hashtable_t *ht,
                                 const char *key,
                                 size_t key_len,
                                 json_t *value)
{
    int rc = json_object_set_new_nocheck (ht->set, key, value);
    ht->size = json_object_size (ht->set);
    return rc;
}

static inline void *hashtable_get (hashtable_t *ht,
                                   const char *key,
                                   size_t key_len)
{
    return json_object_get (ht->set, key);
}

#endif /* !JANSSON_PRIVATE_H */

/*
 * vi:tabstop=4 shiftwidth=4 expandtab
 */
