/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* compat.h - build the vendored jansson 2.15.1 code with older jansson
 *
 * Force-included (-include) after rename.h when compiling the vendored
 * files, so jansson.h is first read with the renames in effect.
 * The vendored code is unchanged from jansson 2.15.1, but is compiled against
 * the system jansson headers, which may be as old as 2.11:
 *
 *  - JANSSON_ATTRS(x) takes one parenthesized argument in 2.14, e.g.
 *    JANSSON_ATTRS((warn_unused_result)). jansson 2.12 and 2.13 define
 *    it as a variadic macro that adds its own parentheses, and 2.11 does
 *    not define it. Redefine it in the 2.14 form after jansson.h has
 *    declared its own functions.
 *
 *  - json_object_getn(), json_object_setn_new_nocheck() and
 *    json_object_keylen_foreach() were added in jansson 2.14. For older
 *    headers they are provided below on top of the NUL-terminated key
 *    functions. In pack_unpack.c the unpack paths (getn and keylen_foreach)
 *    only ever see C strings, so key_len == strlen (key) always holds
 *    there and the length is ignored. The pack path (setn) can be given
 *    an explicit length by the "s#", "s%" and "+" formats, so the key is
 *    copied to a NUL-terminated buffer there. A key with an embedded NUL
 *    cannot be represented by old jansson and is rejected.
 */

#ifndef _LIBJANSSON_PACK_COMPAT_H
#define _LIBJANSSON_PACK_COMPAT_H

#include <jansson.h>

#undef JANSSON_ATTRS
#if defined(__GNUC__) || defined(__clang__)
#define JANSSON_ATTRS(x) __attribute__(x)
#else
#define JANSSON_ATTRS(x)
#endif

#if JANSSON_VERSION_HEX < 0x020e00

#include <stdlib.h>
#include <string.h>

/* Precondition: key is NUL-terminated and strlen (key) == key_len. */
static inline json_t *json_object_getn (const json_t *object,
                                        const char *key,
                                        size_t key_len)
{
    (void) key_len;
    return json_object_get (object, key);
}

/* Steals a reference to value, also on failure (like the original).
 */
static inline int json_object_setn_new_nocheck (json_t *object,
                                                const char *key,
                                                size_t key_len,
                                                json_t *value)
{
    char *copy;
    int rc;

    if (memchr (key, '\0', key_len) != NULL
        || !(copy = malloc (key_len + 1))) {
        json_decref (value);
        return -1;
    }
    memcpy (copy, key, key_len);
    copy[key_len] = '\0';
    rc = json_object_set_new_nocheck (object, copy, value);
    free (copy);
    return rc;
}

/* Keys are NUL-terminated, so the length is strlen (key).
 */
#define json_object_keylen_foreach(object, key, key_len, value)              \
    for (key = json_object_iter_key (json_object_iter (object)),             \
         key_len = key ? strlen (key) : 0;                                   \
         key && (value = json_object_iter_value (                            \
                            json_object_key_to_iter (key)));                 \
         key = json_object_iter_key (                                        \
                   json_object_iter_next (object,                            \
                                          json_object_key_to_iter (key))),   \
         key_len = key ? strlen (key) : 0)

#endif /* JANSSON_VERSION_HEX < 0x020e00 */

#endif /* !_LIBJANSSON_PACK_COMPAT_H */

/*
 * vi:tabstop=4 shiftwidth=4 expandtab
 */
