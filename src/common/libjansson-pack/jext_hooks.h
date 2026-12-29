/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/
/* jext_hooks.h - extension dispatch for the vendored pack_unpack.c
 *
 * #included by pack_unpack.c (see the FLUX PATCH markers there) after
 * scanner_t, token() and set_error() are defined, so these functions are
 * textually part of that translation unit. This is the only code
 * that needs the scanner's internals; everything else lives in jext.h.
 */

#ifndef _LIBJANSSON_PACK_JEXT_HOOKS_H
#define _LIBJANSSON_PACK_JEXT_HOOKS_H

#include "jext.h"

static void prev_token(scanner_t *s);
static void next_token(scanner_t *s);

/* Resolve the extension named by the current token, which is the prefix
 * JEXT_PREFIX. The extension letter must be the very next character of
 * the format: no whitespace or separators may intervene, which
 * next_token() would otherwise skip. The scanner may or may not already
 * have tokenized that character (a one-token lookahead after
 * prev_token()), so both cases are handled: a lookahead token is
 * accepted only if it is adjacent to the prefix (position + 1), and
 * otherwise the raw character at s->fmt is read. On success the
 * scanner's token becomes the letter, as if next_token() had been
 * called, so modifiers and error positions behave as for a native
 * specifier. On failure the error is set and NULL returned. Extension
 * letters are a namespace of their own and may equal native letters.
 */
static const struct jext *jext_resolve(scanner_t *s) {
    size_t prefix_pos = s->token.pos;
    char c;

    if (s->next_token.line) {
        if (s->next_token.pos != prefix_pos + 1)
            c = ' ';
        else
            c = s->next_token.token;
        next_token(s);
    } else {
        c = *s->fmt;
        s->prev_token = s->token;
        s->token.token = c;
        s->token.column = ++s->column;
        s->token.pos = ++s->pos;
        if (c)
            s->fmt++;
    }
    if (!c) {
        set_error(s, "<format>", json_error_invalid_format,
                  "Unexpected end of format string");
        return NULL;
    }
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) {
        for (size_t i = 0; i < s->nexts; i++) {
            if (s->exts[i].spec == c)
                return &s->exts[i];
        }
    }
    set_error(s, "<format>", json_error_invalid_format,
              "Unexpected format character '%c%c'", JEXT_PREFIX, c);
    return NULL;
}

/* True (once) if the extension just packed was a NULL with the '*'
 * modifier. The object and array packers look for '*' one token after
 * the value's first token, which for an extension is its letter, so
 * they ask here instead.
 */
static int jext_omitted(scanner_t *s) {
    int omit = s->ext_omit;
    s->ext_omit = 0;
    return omit;
}

static json_t *pack_ext(scanner_t *s, va_list *ap) {
    const struct jext *e = jext_resolve(s);
    struct jext_error err = { json_error_unknown, "unknown error" };
    json_t *json = NULL;
    char mod = 0;

    if (!e) {
        s->has_error = 1;
        return NULL;
    }

    if (e->flags & JEXT_NULLABLE) {
        next_token(s);
        mod = token(s);
        if (mod != '?' && mod != '*') {
            prev_token(s);
            mod = 0;
        }
    }
    if (e->pack(ap, &json, &err) < 0) {
        set_error(s, "<args>", err.code, "%s", err.text);
        s->has_error = 1;
        return NULL;
    }
    if (json)
        return json;
    if (mod == '?')
        return json_null();
    if (mod == '*') {
        s->ext_omit = 1;
        return NULL;
    }
    set_error(s, "<args>", json_error_null_value, "NULL %s", e->name);
    s->has_error = 1;
    return NULL;
}

static int unpack_ext(scanner_t *s, json_t *root, va_list *ap) {
    const struct jext *e = jext_resolve(s);
    va_list *argp = (s->flags & JSON_VALIDATE_ONLY) ? NULL : ap;
    struct jext_error err = { json_error_unknown, "unknown error" };

    if (!e)
        return -1;

    if (e->unpack(root, argp, &err) < 0) {
        set_error(s, "<validation>", err.code, "%s", err.text);
        return -1;
    }
    return 0;
}

#endif /* !_LIBJANSSON_PACK_JEXT_HOOKS_H */

/*
 * vi:tabstop=4 shiftwidth=4 expandtab
 */
