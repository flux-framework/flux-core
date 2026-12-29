/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* jpack.c - jansson pack/unpack with Flux format specifier extensions
 *
 * Formats that contain no extension (no '&') go straight to the system
 * jansson. Formats that do are handled by the vendored copy of
 * jansson's pack/unpack (libjansson-pack), to which the extension table
 * below is passed on each call. Each extension consumes its own
 * arguments from the va_list.
 *
 * Extensions are written as '&' followed by the extension letter:
 *   &J  flux_jobid_t (fluid_t). Pack: F58 string. Unpack: F58 string
 *       or JSON integer (legacy, see decode_jobid()).
 */

#if HAVE_CONFIG_H
#include "config.h"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <errno.h>
#include <stdbool.h>
#include <jansson.h>

#include "src/common/libjansson-pack/jext.h"
#include "ccan/array_size/array_size.h"
#include "fluid.h"
#include "jpack.h"

static void jerror (struct jext_error *error,
                    enum json_error_code code,
                    const char *fmt,
                    ...)
{
    va_list ap;
    error->code = code;
    va_start (ap, fmt);
    vsnprintf (error->text, sizeof (error->text), fmt, ap);
    va_end (ap);
}

/*
 * &J: jobid
 */

static int pack_jobid (va_list *ap, json_t **result, struct jext_error *error)
{
    char buf[32];
    fluid_t id = va_arg (*ap, fluid_t);

    if (fluid_encode (buf, sizeof (buf), id, FLUID_STRING_F58_PLAIN) < 0
        || !(*result = json_string (buf))) {
        jerror (error, json_error_out_of_memory, "failed to encode jobid");
        return -1;
    }
    return 0;
}

/* Decode a jobid from a JSON value. Accept an F58 string (RFC 19) or a
 * legacy integer. Legacy senders pack a flux_jobid_t with "I", so values
 * of 2^63 and above, including FLUX_JOBID_ANY, arrive as negative
 * integers. Convert them back the same way.
 */
static int unpack_jobid (json_t *o, va_list *ap, struct jext_error *error)
{
    fluid_t *idp = NULL;
    fluid_t id = 0;
    const char *s = NULL;

    if (ap && !(idp = va_arg (*ap, fluid_t *))) {
        jerror (error, json_error_null_value, "NULL jobid argument");
        return -1;
    }
    if (!o)
        return 0;
    if (json_is_integer (o))
        id = (fluid_t) json_integer_value (o);
    else if (!(s = json_string_value (o))
        || strlen (s) != json_string_length (o)
        || fluid_string_detect_type (s) != FLUID_STRING_F58
        || fluid_decode (s, &id, FLUID_STRING_F58) < 0) {
        jerror (error,
                json_error_wrong_type,
                s ? "invalid jobid '%.40s'" : "invalid jobid: got %s",
                s ? s : "non-string, non-integer");
        return -1;
    }
    if (idp)
        *idp = id;
    return 0;
}

/* The extension table, passed to the vendored pack/unpack on each call
 * that needs it. scripts/check-format-args reads the type strings from
 * this initializer (positional fields only), so keep it a plain static
 * array named ext_table.
 */
static const struct jext ext_table[] = {
    {
        'J',
        "jobid",
        0,
        "flux_jobid_t",
        "flux_jobid_t *",
        pack_jobid,
        unpack_jobid,
    },
};

/* Fast path check: if the format contains no extension prefix, the
 * system jansson handles it. '&' never appears in a jansson format, so
 * this is exact except for a '&' that is not in format position (e.g.
 * in a malformed format), which is harmless: the vendored code handles
 * every format jansson does.
 */
static bool has_ext (const char *fmt)
{
    return fmt && strchr (fmt, JEXT_PREFIX) != NULL;
}

/* Set errno from a jansson error code, so callers can rely on errno
 * after any failure, whichever implementation handled the format.
 * ENOMEM for allocation failure, EINVAL for an invalid format or
 * argument, otherwise 'data_errnum' (a value that did not match).
 */
static void set_errno (const json_error_t *error, int data_errnum)
{
    switch (json_error_code (error)) {
        case json_error_out_of_memory:
            errno = ENOMEM;
            break;
        case json_error_invalid_format:
        case json_error_invalid_argument:
        case json_error_null_value:
            errno = EINVAL;
            break;
        default:
            errno = data_errnum;
            break;
    }
}

int jvunpack_ex (json_t *root,
                 json_error_t *error,
                 size_t flags,
                 const char *fmt,
                 va_list ap)
{
    json_error_t err;
    int rc;

    if (!error)
        error = &err;
    if (!has_ext (fmt))
        rc = json_vunpack_ex (root, error, flags, fmt, ap);
    else
        rc = jp_json_vunpack_ext (ext_table,
                                  ARRAY_SIZE (ext_table),
                                  root,
                                  error,
                                  flags,
                                  fmt,
                                  ap);
    if (rc < 0)
        set_errno (error, EPROTO);
    return rc;
}

int junpack_ex (json_t *root,
                json_error_t *error,
                size_t flags,
                const char *fmt,
                ...)
{
    va_list ap;
    int rc;

    va_start (ap, fmt);
    rc = jvunpack_ex (root, error, flags, fmt, ap);
    va_end (ap);
    return rc;
}

int junpack (json_t *root, const char *fmt, ...)
{
    va_list ap;
    int rc;

    va_start (ap, fmt);
    rc = jvunpack_ex (root, NULL, 0, fmt, ap);
    va_end (ap);
    return rc;
}

json_t *jvpack_ex (json_error_t *error,
                   size_t flags,
                   const char *fmt,
                   va_list ap)
{
    json_error_t err;
    json_t *o;

    if (!error)
        error = &err;
    if (!has_ext (fmt))
        o = json_vpack_ex (error, flags, fmt, ap);
    else
        o = jp_json_vpack_ext (ext_table,
                               ARRAY_SIZE (ext_table),
                               error,
                               flags,
                               fmt,
                               ap);
    if (!o)
        set_errno (error, EINVAL);
    return o;
}

json_t *jpack_ex (json_error_t *error, size_t flags, const char *fmt, ...)
{
    va_list ap;
    json_t *o;

    va_start (ap, fmt);
    o = jvpack_ex (error, flags, fmt, ap);
    va_end (ap);
    return o;
}

json_t *jpack (const char *fmt, ...)
{
    va_list ap;
    json_t *o;

    va_start (ap, fmt);
    o = jvpack_ex (NULL, 0, fmt, ap);
    va_end (ap);
    return o;
}

/*
 * vi:tabstop=4 shiftwidth=4 expandtab
 */
