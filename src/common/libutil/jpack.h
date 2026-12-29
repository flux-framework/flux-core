/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* jansson pack/unpack with Flux format extensions, written as '&'
 * followed immediately by one letter (no space between them).
 *
 * Pack:   "&J" (flux_jobid_t) - encode as an RFC 19 F58 string ("fXXX").
 * Unpack: "&J" (flux_jobid_t *) - decode an F58 string, or a JSON integer
 *         (legacy encoding, as packed from flux_jobid_t with "I").
 *
 * Formats without '&' are passed directly to jansson. Formats with one
 * are handled by the vendored pack/unpack code in libjansson-pack, which
 * behaves like jansson for all other specifiers. "&J" takes no modifiers
 * in pack; in unpack use the object key modifier for optional values,
 * e.g. "{s?&J}".
 *
 * Unlike jansson, these functions set errno on failure:
 *   ENOMEM  allocation failure
 *   EINVAL  invalid format string or argument (e.g. NULL target)
 *   EPROTO  unpack: the JSON does not match the format (wrong type,
 *           missing key, invalid jobid, unpacked items with '!', ...)
 *   EINVAL  pack: any other failure (e.g. invalid UTF-8 string)
 */

#ifndef _UTIL_JPACK_H
#define _UTIL_JPACK_H

#include <stdarg.h>
#include <jansson.h>

json_t *jpack (const char *fmt, ...);
json_t *jpack_ex (json_error_t *error, size_t flags, const char *fmt, ...);
json_t *jvpack_ex (json_error_t *error,
                   size_t flags,
                   const char *fmt,
                   va_list ap);

int junpack (json_t *root, const char *fmt, ...);
int junpack_ex (json_t *root,
                json_error_t *error,
                size_t flags,
                const char *fmt,
                ...);
int jvunpack_ex (json_t *root,
                 json_error_t *error,
                 size_t flags,
                 const char *fmt,
                 va_list ap);

#endif /* !_UTIL_JPACK_H */

/*
 * vi:tabstop=4 shiftwidth=4 expandtab
 */
