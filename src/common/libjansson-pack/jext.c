/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* jext.c - jansson's json_vpack_ex()/json_vunpack_ex() entry points
 *
 * pack_unpack.c's own versions of these were turned into the
 * json_vpack_ext()/json_vunpack_ext() primitives that take an extension
 * table. The jansson entry points, which the rest of pack_unpack.c and
 * the upstream tests call, are the same calls with no extensions.
 * (rename.h maps json_vpack_ext to jp_json_vpack_ext, etc.)
 */

#if HAVE_CONFIG_H
#include "config.h"
#endif
#include <stdarg.h>
#include <jansson.h>

#include "jext.h"

json_t *jp_json_vpack_ex (json_error_t *error,
                          size_t flags,
                          const char *fmt,
                          va_list ap)
{
    return jp_json_vpack_ext (NULL, 0, error, flags, fmt, ap);
}

int jp_json_vunpack_ex (json_t *root,
                        json_error_t *error,
                        size_t flags,
                        const char *fmt,
                        va_list ap)
{
    return jp_json_vunpack_ext (NULL, 0, root, error, flags, fmt, ap);
}

/*
 * vi:tabstop=4 shiftwidth=4 expandtab
 */
