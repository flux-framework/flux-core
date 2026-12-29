/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* Test the extension mechanism with two throwaway extensions:
 *
 *  "&D" (non-nullable) pack: int -> JSON string of the decimal value
 *                     unpack: decimal JSON string -> int *
 *  "&P" (nullable)    pack: const char * -> JSON string "<str>"
 *                     unpack: JSON string "<str>" -> const char **
 *
 * Native jansson behavior is covered by the ported upstream tests.
 */

#if HAVE_CONFIG_H
#include "config.h"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <jansson.h>

#include "src/common/libtap/tap.h"
#include "ccan/array_size/array_size.h"
#include "ccan/str/str.h"
#include "jext.h"

static int pack_d (va_list *ap, json_t **result, struct jext_error *error)
{
    *result = json_sprintf ("%d", va_arg (*ap, int));
    return *result ? 0 : -1;
}

static int unpack_d (json_t *o, va_list *ap, struct jext_error *error)
{
    int *ip = ap ? va_arg (*ap, int *) : NULL;
    const char *s;
    char *end;
    long n;

    if (ap && !ip) {
        error->code = json_error_null_value;
        snprintf (error->text, sizeof (error->text), "NULL decimal argument");
        return -1;
    }
    if (!o)
        return 0;
    if (!(s = json_string_value (o))
        || *s == '\0'
        || (n = strtol (s, &end, 10), *end != '\0')) {
        error->code = json_error_wrong_type;
        snprintf (error->text, sizeof (error->text), "not a decimal string");
        return -1;
    }
    if (ip)
        *ip = (int) n;
    return 0;
}

static int pack_p (va_list *ap, json_t **result, struct jext_error *error)
{
    const char *s = va_arg (*ap, const char *);
    *result = s ? json_sprintf ("<%s>", s) : NULL;
    return 0;
}

static int unpack_p (json_t *o, va_list *ap, struct jext_error *error)
{
    const char **sp = ap ? va_arg (*ap, const char **) : NULL;
    const char *s;

    if (!o)
        return 0;
    if (!(s = json_string_value (o)) || s[0] != '<') {
        error->code = json_error_wrong_type;
        snprintf (error->text, sizeof (error->text), "not a <string>");
        return -1;
    }
    if (sp)
        *sp = s;
    return 0;
}

static const struct jext dp_table[] = {
    {
        'D',
        "decimal",
        0,
        "int",
        "int *",
        pack_d,
        unpack_d,
    },
    {
        'P',
        "pstring",
        JEXT_NULLABLE,
        "const char *",
        "const char **",
        pack_p,
        unpack_p,
    },
};

/* An extension whose letter equals a native jansson letter. It packs an
 * int as the JSON string "s<n>" and unpacks the same, so it is easy to
 * tell from native 's'.
 */
static int pack_s (va_list *ap, json_t **result, struct jext_error *error)
{
    *result = json_sprintf ("s%d", va_arg (*ap, int));
    return *result ? 0 : -1;
}

static int unpack_s (json_t *o, va_list *ap, struct jext_error *error)
{
    int *ip = ap ? va_arg (*ap, int *) : NULL;
    const char *str;

    if (!o)
        return 0;
    if (!(str = json_string_value (o)) || str[0] != 's') {
        error->code = json_error_wrong_type;
        snprintf (error->text, sizeof (error->text), "not an s string");
        return -1;
    }
    if (ip)
        *ip = atoi (str + 1);
    return 0;
}

static const struct jext s_table[] = {
    {
        's',
        "sint",
        0,
        "int",
        "int *",
        pack_s,
        unpack_s,
    },
};

/* Each call passes its table explicitly, so the tests share no state.
 * rename.h is force-included: jp_json_vpack_ext() etc. are the vendored
 * implementation.
 */

static json_t *pack_with (const struct jext *exts,
                          size_t n,
                          json_error_t *error,
                          const char *fmt,
                          ...)
{
    va_list ap;
    json_t *o;

    va_start (ap, fmt);
    o = jp_json_vpack_ext (exts, n, error, 0, fmt, ap);
    va_end (ap);
    return o;
}

static int unpack_with (const struct jext *exts,
                        size_t n,
                        json_t *root,
                        json_error_t *error,
                        size_t flags,
                        const char *fmt,
                        ...)
{
    va_list ap;
    int rc;

    va_start (ap, fmt);
    rc = jp_json_vunpack_ext (exts, n, root, error, flags, fmt, ap);
    va_end (ap);
    return rc;
}

#define DP_SIZE ARRAY_SIZE (dp_table)
#define pack_dp(error, ...) \
    pack_with (dp_table, DP_SIZE, error, __VA_ARGS__)
#define unpack_dp(o, error, flags, ...) \
    unpack_with (dp_table, DP_SIZE, o, error, flags, __VA_ARGS__)

int main (int argc, char *argv[])
{
    json_error_t error;
    json_t *o;
    json_t *expected;
    int a = 0;
    int b = 0;
    const char *s = NULL;

    plan (NO_PLAN);

    /* pack */
    o = pack_dp (&error,
                 "{s:&D s:[&D, &D] s:&P}",
                 "a", 42,
                 "b",
                   1,
                   2,
                 "c", "x");
    expected = json_pack ("{s:s s:[s, s] s:s}",
                          "a", "42",
                          "b",
                            "1",
                            "2",
                          "c", "<x>");
    ok (o && json_equal (o, expected),
        "pack: D and P in object and array");
    json_decref (o);
    json_decref (expected);

    o = pack_dp (&error, "&D", 7);
    ok (o
        && json_is_string (o)
        && streq (json_string_value (o), "7"),
        "pack: top level extension");
    json_decref (o);

    o = pack_dp (&error, "{s:&D s:&D}", "x", 1, "x", 2);
    ok (o
        && json_object_size (o) == 1
        && streq (json_string_value (json_object_get (o, "x")), "2"),
        "pack: repeated key with extension is last-wins like jansson");
    json_decref (o);

    o = pack_dp (&error, "{s:&P}", "k", NULL);
    ok (o == NULL
        && json_error_code (&error) == json_error_null_value,
        "pack: NULL for nullable ext without modifier fails: %s",
        error.text);
    o = pack_dp (&error, "{s:&P?}", "k", NULL);
    ok (o
        && json_is_null (json_object_get (o, "k")),
        "pack: P? with NULL packs null");
    json_decref (o);
    o = pack_dp (&error, "{s:&P* s:i}", "k", NULL, "i", 1);
    ok (o
        && json_object_size (o) == 1
        && !json_object_get (o, "k"),
        "pack: P* with NULL omits the key");
    json_decref (o);
    o = pack_dp (&error, "[&P*, &P*]", "x", NULL);
    ok (o
        && json_array_size (o) == 1,
        "pack: P* with NULL omits array element");
    json_decref (o);
    o = pack_dp (&error, "{s:&P?}", "k", "y");
    ok (o
        && streq (json_string_value (json_object_get (o, "k")), "<y>"),
        "pack: P? with non-NULL packs the value");
    json_decref (o);
    o = pack_dp (&error, "{s:&D?}", "k", 1);
    ok (o == NULL,
        "pack: modifier on non-nullable ext is a format error: %s",
        error.text);
    o = pack_dp (&error, "{s:&Q}", "k", 1);
    ok (o == NULL
        && json_error_code (&error) == json_error_invalid_format,
        "pack: unregistered letter is a format error: %s",
        error.text);

    /* unpack */
    if (!(o = json_pack ("{s:s s:s s:[s, s] s:i}",
                         "a", "42",
                         "p", "<hi>",
                         "arr",
                           "5",
                           "6",
                         "n", 9)))
        BAIL_OUT ("json_pack failed");
    ok (unpack_dp (o,
                   &error,
                   0,
                   "{s:&D s:&P s:[&D, &D]}",
                   "a", &a,
                   "p", &s,
                   "arr",
                     &a,
                     &b) == 0
        && a == 5
        && b == 6
        && streq (s, "<hi>"),
        "unpack: D and P, with D target a reused (last wins)");
    a = 1;
    ok (unpack_dp (o, &error, 0, "{s:&D s:&D}", "a", &a, "a", &a) == 0
        && a == 42,
        "unpack: same key and target twice works");
    a = 99;
    ok (unpack_dp (o, &error, 0, "{s?&D}", "missing", &a) == 0
        && a == 99,
        "unpack: optional missing key leaves target unchanged");
    ok (unpack_dp (o, &error, 0, "{s:&D}", "missing", &a) < 0
        && json_error_code (&error) == json_error_item_not_found,
        "unpack: required missing key fails: %s",
        error.text);
    a = 99;
    ok (unpack_dp (o, &error, 0, "{s:&D}", "n", &a) < 0
        && json_error_code (&error) == json_error_wrong_type
        && a == 99,
        "unpack: ext failure sets error and leaves target alone: %s",
        error.text);
    a = 99;
    ok (unpack_dp (o, &error, JSON_VALIDATE_ONLY, "{s:&D s:&P}", "a", "p") == 0
        && a == 99,
        "unpack: JSON_VALIDATE_ONLY consumes no args and stores nothing");
    ok (unpack_dp (o, &error, JSON_VALIDATE_ONLY, "{s:&D}", "n") < 0,
        "unpack: JSON_VALIDATE_ONLY still validates: %s",
        error.text);
    ok (unpack_dp (o, &error, 0, "{s:&D}", "a", NULL) < 0
        && json_error_code (&error) == json_error_null_value,
        "unpack: NULL target fails: %s",
        error.text);
    ok (unpack_dp (o,
                   &error,
                   JSON_STRICT,
                   "{s:&D s:&P s:o s:o}",
                   "a", &a,
                   "p", &s,
                   "arr", &expected,
                   "n", &expected) == 0,
        "unpack: JSON_STRICT counts ext keys as unpacked");
    ok (unpack_dp (o, &error, JSON_STRICT, "{s:&D}", "a", &a) < 0,
        "unpack: JSON_STRICT still detects unpacked keys: %s",
        error.text);
    ok (unpack_dp (o, &error, 0, "{s:&D !}", "a", &a) < 0,
        "unpack: ! works after ext: %s",
        error.text);
    ok (unpack_dp (o, &error, 0, "{s:&Q}", "a", &a) < 0
        && json_error_code (&error) == json_error_invalid_format,
        "unpack: unregistered letter is a format error: %s",
        error.text);
    json_decref (o);

    /* the prefix must be followed immediately by one registered letter */
    o = pack_dp (&error, "& D", 1);
    ok (o == NULL && json_error_code (&error) == json_error_invalid_format,
        "pack: '& D' (space after prefix) is a format error: %s",
        error.text);
    o = pack_dp (&error, "[&", 1);
    ok (o == NULL && json_error_code (&error) == json_error_invalid_format,
        "pack: '&' at end of format is a format error: %s",
        error.text);
    o = pack_dp (&error, "&1", 1);
    ok (o == NULL && json_error_code (&error) == json_error_invalid_format,
        "pack: '&1' is a format error: %s",
        error.text);
    o = pack_dp (&error, "&,D", 1);
    ok (o == NULL && json_error_code (&error) == json_error_invalid_format,
        "pack: '&,D' (separator after prefix) is a format error: %s",
        error.text);
    o = json_pack ("[i]", 1);
    ok (unpack_dp (o, &error, 0, "[& D]", &a) < 0
        && json_error_code (&error) == json_error_invalid_format,
        "unpack: '& D' (space after prefix) is a format error: %s",
        error.text);
    ok (unpack_dp (o, &error, 0, "[&", &a) < 0
        && json_error_code (&error) == json_error_invalid_format,
        "unpack: '&' at end of format is a format error: %s",
        error.text);
    ok (unpack_dp (o, &error, 0, "[&1]", &a) < 0
        && json_error_code (&error) == json_error_invalid_format,
        "unpack: '&1' is a format error: %s",
        error.text);
    json_decref (o);

    /* After an optional key (s?), jansson has already tokenized the next
     * token. The prefix must still be followed directly by its letter.
     */
    if (!(o = json_pack ("{s:s}", "a", "7")))
        BAIL_OUT ("json_pack failed");
    a = 0;
    ok (unpack_dp (o, &error, 0, "{s?&D}", "a", &a) == 0
        && a == 7,
        "unpack: s?&D works");
    ok (unpack_dp (o, &error, 0, "{s?& D}", "a", &a) < 0
        && json_error_code (&error) == json_error_invalid_format,
        "unpack: s?& D (space after prefix) is a format error: %s",
        error.text);
    json_decref (o);

    /* extension letters do not collide with native ones */
    o = pack_with (s_table,
                   ARRAY_SIZE (s_table),
                   &error,
                   "{s:&s s:s}",
                   "ext", 42,
                   "native", "str");
    expected = json_pack ("{s:s s:s}", "ext", "s42", "native", "str");
    ok (o != NULL && json_equal (o, expected),
        "pack: extension 's' (&s) and native s coexist in one format");
    json_decref (expected);
    a = 0;
    s = NULL;
    ok (unpack_with (s_table,
                     ARRAY_SIZE (s_table),
                     o,
                     &error,
                     0,
                     "{s:&s s:s}",
                     "ext", &a,
                     "native", &s) == 0
        && a == 42
        && s != NULL
        && streq (s, "str"),
        "unpack: extension 's' (&s) and native s coexist in one format");
    json_decref (o);
    o = pack_with (s_table, ARRAY_SIZE (s_table), &error, "s", "str");
    ok (o != NULL && json_is_string (o),
        "pack: native s is unaffected by an extension 's'");
    json_decref (o);

    done_testing ();
}
