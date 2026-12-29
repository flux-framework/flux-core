/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/
/* jext.h - format specifier extensions for the vendored jansson pack
 * and unpack
 *
 * An extension adds a format specifier (e.g. "&J") to the jansson pack
 * and unpack grammar. The extension consumes its own arguments from the
 * caller's va_list, so it may take pointers or structs of any size.
 *
 * Extensions live behind the fixed prefix JEXT_PREFIX ('&'). The
 * specifier is the prefix followed immediately by exactly one ASCII
 * letter, with no whitespace or separator between them: "&J" is
 * extension J, "& J" and "&1" are format errors, as is an unregistered
 * letter. Extension letters are a namespace of their own: they may equal
 * a native jansson letter (extension 's' is written "&s") and never
 * collide with native specifiers. Modifiers follow the extension letter,
 * e.g. "&J?" if JEXT_NULLABLE is set.
 *
 * Extensions are described by a table (an array of struct jext) that is
 * passed to jp_json_vpack_ext()/jp_json_vunpack_ext(). There is no global
 * registry.
 *
 * The *_ext() functions are the low-level primitive and are not meant
 * to be called throughout an application. Define the table once, and
 * wrap the primitive once (jpack.c in libutil is an example):
 *
 *   static const struct jext exts[] = { { 'J', "jobid", ... } };
 *
 *   json_t *app_pack (const char *fmt, ...)
 *   {
 *       va_list ap;
 *       va_start (ap, fmt);
 *       json_t *o = jp_json_vpack_ext (exts, 1, NULL, 0, fmt, ap);
 *       va_end (ap);
 *       return o;
 *   }
 *
 * Callers then see ordinary-looking json_pack()-style calls. A
 * context object (json_pack_ctx_create (exts, n), then
 * json_pack_ctx (ctx, fmt, ...)) was considered and rejected: it would
 * add lifetime management for what is one static const array per
 * application, and every wrapper would still need to exist.
 *
 * A format with no extension behaves exactly as in jansson, but
 * callers that care about speed should send such formats to the system
 * jansson instead.
 *
 * Callbacks take no user pointer. An extension that needs state may
 * use a file-scope variable, as the table itself is static anyway.
 */

#ifndef _LIBJANSSON_PACK_JEXT_H
#define _LIBJANSSON_PACK_JEXT_H

#include <stdarg.h>
#include <jansson.h>

/* The extension prefix. This is permanent public API (callers write
 * "&J" in formats) and is deliberately not configurable. '&' never
 * appears in a jansson format, so its presence also identifies formats
 * that need the vendored code.
 */
#define JEXT_PREFIX '&'

struct jext_error {
    enum json_error_code code;
    char text[80];
};

enum {
    /* Pack may return a NULL value (e.g. a NULL pointer argument) and
     * the specifier accepts jansson's '?' (pack null) and '*' (omit)
     * modifiers, as 'o' and 's' do. Without a modifier, NULL is an
     * error.
     */
    JEXT_NULLABLE = 1,
};

struct jext {
    char spec;          // letter after the prefix, [A-Za-z]
    const char *name;   // used in error messages, e.g. "jobid"
    int flags;

    /* C types of the arguments consumed by the callbacks, one string
     * per direction: a comma-separated list with one type per
     * argument, in order (empty or NULL for none). For &J these are
     * "flux_jobid_t" and "flux_jobid_t *". The library itself ignores
     * these; they are the single source for tools like
     * scripts/check-format-args, which reads them from the table
     * initializer. Types containing commas (function pointers) cannot
     * be expressed.
     */
    const char *pack_type;
    const char *unpack_type;

    /* Consume this specifier's arguments from *ap. On success set
     * *result to a new reference (or NULL if JEXT_NULLABLE and the
     * argument was NULL) and return 0. On failure fill 'error' and
     * return -1.
     */
    int (*pack) (va_list *ap, json_t **result, struct jext_error *error);

    /* Decode 'value' into the target(s) consumed from *ap.
     *  - ap == NULL: JSON_VALIDATE_ONLY. Validate 'value' but consume
     *    nothing and store nothing.
     *  - value == NULL: the value is absent or being skipped (optional
     *    object key not found). Consume the arguments, store nothing.
     * Return 0 on success. On failure fill 'error' and return -1. A
     * failed unpack should not modify the target(s).
     */
    int (*unpack) (json_t *value, va_list *ap, struct jext_error *error);
};

/* Vendored jansson 2.15.1 json_vpack_ex()/json_vunpack_ex() with the
 * extension table exts[nexts] (which may be NULL/0), renamed. The table
 * must stay valid for the duration of the call.
 */
json_t *jp_json_vpack_ext (const struct jext *exts,
                           size_t nexts,
                           json_error_t *error,
                           size_t flags,
                           const char *fmt,
                           va_list ap);
int jp_json_vunpack_ext (const struct jext *exts,
                         size_t nexts,
                         json_t *root,
                         json_error_t *error,
                         size_t flags,
                         const char *fmt,
                         va_list ap);

#endif /* !_LIBJANSSON_PACK_JEXT_H */

/*
 * vi:tabstop=4 shiftwidth=4 expandtab
 */
