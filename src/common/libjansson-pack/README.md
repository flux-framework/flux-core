libjansson-pack
===============

A vendored copy of the jansson 2.15.1 `json_pack()`/`json_unpack()`
implementation (`pack_unpack.c`, MIT license, see `LICENSE`) with a small
hook that lets Flux add its own format specifiers through an extension
table passed on each call. The only extension
registered today is `&J` (flux_jobid_t, see `src/common/libutil/jpack.c`).

This library is only used through `src/common/libutil/jpack.h`. A format
string with no extension (no `&`) is handed to the *system* libjansson;
only formats that contain one are handled here.

Layout
------

Vendored, byte-identical to jansson 2.15.1 except for the marked hooks in
`pack_unpack.c`:

| file                | upstream file                  |
|---------------------|--------------------------------|
| `pack_unpack.c`     | `src/pack_unpack.c` (+ 8 hunks) |
| `strbuffer.[ch]`    | `src/strbuffer.[ch]`           |
| `utf.[ch]`          | `src/utf.[ch]`                 |
| `LICENSE`           | `LICENSE`                      |

Flux code:

| file                      | purpose                                              |
|---------------------------|------------------------------------------------------|
| `jansson_private.h`       | shim: replaces upstream's private header, built on the public jansson API only |
| `jansson_private_config.h`| empty stub for `#include <jansson_private_config.h>` |
| `rename.h`                | force-included; renames every exported symbol to `jp_*` |
| `compat.h`                | force-included after `rename.h`; lets the 2.15.1 code compile with jansson 2.11 headers; also fallbacks for `json_object_getn()` and friends, added in jansson 2.14 |
| `jext.h`                  | the extension API (`struct jext`, `jp_json_vpack_ext()`, `jp_json_vunpack_ext()`) |
| `jext.c`                  | `json_vpack_ex()`/`json_vunpack_ex()` as calls with an empty table |
| `jext_hooks.h`            | `jext_resolve()`, `pack_ext()`, `unpack_ext()`, included by `pack_unpack.c` |
| `patches/0001-extension-hooks.patch` | the exact patch applied to `pack_unpack.c` |
| `test/`                   | upstream `test_pack.c`/`test_unpack.c` and a test of the extension mechanism |

Why vendor, and why this way (design decision)
----------------------------------------------

Two alternatives were weighed:

* (A) copy upstream `pack_unpack.c` essentially verbatim, plus a shim for
  the handful of private helpers it needs, plus a small hook patch.
* (B) write a fresh pack/unpack implementation with an extension table.

(A) was chosen. It brings 937 lines of upstream-tested logic (grammar,
error positions, `?`/`*`/`!`/`s%`/`+` handling, strict mode) that Flux then
does not have to get right again, and the upstream test-suite can be run
unmodified against it to show behavioral equality. Updating is a diff and
re-apply, not a re-implementation. A fresh implementation (B) would be
~600 lines of new code to review and would be free to diverge from
jansson in subtle ways (error text, positions, edge cases), which the
rest of Flux sees as bugs. The price of (A) is the shim, whose job is
to implement upstream's private internals using public API (the
`hashtable_t` key set is a `json_t` object, error helpers fill
`json_error_t` directly; see comments in `jansson_private.h`), and a
dependency on the layout of `json_error_t`, which is public and
unchanged from jansson 2.11 through 2.15.

Symbol hygiene
--------------

All vendored functions are renamed with a `jp_` prefix by `rename.h`
(force-included with `-include` for every vendored file, and for tests
that call the vendored `json_pack_ex()`). `jp_` and not `flux_` because
libflux-core exports `^flux_`. The code is a convenience library linked
into `libutil.la`, and therefore into the internal libraries only; none of
these symbols is exported from any installed shared library.

Updating to a new jansson release
---------------------------------

1. Unpack the new release. Copy `src/pack_unpack.c`, `src/strbuffer.[ch]`,
   `src/utf.[ch]` and `LICENSE` over the vendored files.
2. Re-apply the hooks: `patch -p1 < patches/0001-extension-hooks.patch`
   (run in this directory). If it fails, redo the edits by hand: they
   are marked `FLUX PATCH` and are
   (a) `scanner_t` gets `exts`/`nexts` fields,
   (b) `#include "jext_hooks.h"` after `set_error()`,
   (c) `default:` in `pack()` calls `pack_ext()` for the prefix `&`,
   (d) `unpack_array()`'s value-starter check also accepts the prefix,
   (e) `default:` in `unpack()` calls `unpack_ext()`,
   (f) `json_vpack_ex()` and `json_vunpack_ex()` become
   `json_vpack_ext()`/`json_vunpack_ext()`, which take the table and
   initialize it in `scanner_t` (`= {.exts = exts, .nexts = nexts}`),
   (g) `pack_object()` and `pack_array()` also test `jext_omitted()`
   where they test for a `*` modifier, because for `&P*` the token
   after the prefix is the letter, not `*`.
   `jext.c` then supplies `json_vpack_ex()`/`json_vunpack_ex()` as calls
   with no table. Regenerate the patch afterwards with `diff -u`.
3. Diff upstream `src/jansson_private.h` against what `jansson_private.h`
   here implements. The build will fail to link or compile if
   `pack_unpack.c`/`strbuffer.c`/`utf.c` start using a new private helper.
   Also check for new `jsonp_error_*` semantics and new `json_error_code`
   values.
4. Copy `test/suites/api/test_pack.c`, `test_unpack.c` and `util.h` over
   `test/`. `util.h` carries a small Flux change (TAP output in `main()`);
   re-apply by hand. Run `make check`.
5. Review the `CHANGES` of EVERY jansson release since the vendored one
   for fixes to pack/unpack, strbuffer or utf, and for new public API or
   private helpers they now use (2.15.1 uses `json_object_getn()`,
   `json_object_setn_new_nocheck()` and `json_object_keylen_foreach()`,
   added in jansson 2.14, and the private `jsonp_realloc()`; see `compat.h` and `jansson_private.h`). Port any new
   format specifier handling to `jext_hooks.h` if the scanner API changed
   (`next_token()`, `prev_token()`, `token()`, `set_error()`).
6. Verify `diff` of each vendored file against the upstream tarball shows
   only the `FLUX PATCH` hunks.
7. Build against the oldest jansson that flux-core supports (see
   `config/x_ac_jansson.m4`), not only the system version. Vendored code
   from a newer jansson may use macros or functions from its own
   `jansson.h` that older headers lack. Handle these in `compat.h`, not
   by editing the vendored files.

Intentional differences from upstream behavior
----------------------------------------------

* Allocation uses `malloc()`/`realloc()`/`free()` (`jsonp_malloc()`,
  `jsonp_realloc()`, `jsonp_free()` in the shim), not the hooks installed by
  `json_set_alloc_funcs()`. Nothing in Flux installs them.
* `jsonp_stringn_nocheck_own()` copies the string (public API cannot adopt
  a buffer).
* Strings go through the public `json_stringn_nocheck()`; behavior is the
  same.
* Upstream fixes reach the vendored code only when it is re-vendored.
  The system jansson still serves every format without an extension, so
  a fix to the vendored copy matters only for formats that use one.
* The vendored build is compiled with `-Wno-error` for upstream warnings.

The extension API
-----------------

An extension is a `struct jext` (see `jext.h`):

    struct jext {
        char spec;          // letter after the '&' prefix, [A-Za-z]
        const char *name;   // for error messages, e.g. "jobid"
        int flags;          // JEXT_NULLABLE or 0
        const char *pack_type;    // e.g. "flux_jobid_t"
        const char *unpack_type;  // e.g. "flux_jobid_t *"
        int (*pack) (va_list *ap, json_t **result, struct jext_error *error);
        int (*unpack) (json_t *value, va_list *ap, struct jext_error *error);
    };

    json_t *jp_json_vpack_ext (const struct jext *exts, size_t nexts,
                               json_error_t *error, size_t flags,
                               const char *fmt, va_list ap);
    int jp_json_vunpack_ext (const struct jext *exts, size_t nexts,
                             json_t *root, json_error_t *error,
                             size_t flags, const char *fmt, va_list ap);

The table is an ordinary array passed on each call and kept in the
scanner. There is no global registry, so independent libraries can each
have their own table and tests can use throwaway tables.

Decisions:

* Extensions are namespaced behind the fixed prefix `&` (`JEXT_PREFIX`
  in `jext.h`). The specifier is `&` and exactly one ASCII letter
  immediately after it, with no whitespace or separators between them
  (the hook reads the raw next character of the format, not the next
  token). `&` followed by anything else, or by an unregistered letter,
  is a format error. Extension letters are a namespace of their own: an
  extension `s` is `&s` and coexists with native `s`. The prefix is
  permanent public API, since callers write `&J` in formats, and is not
  configurable. `&` never appears in a jansson format, so its presence
  is the fast-path test. Modifiers follow the letter (`&T?`, `&T*`,
  `s?&J`).
* No `void *arg` per extension or per call. A callback that needs state
  can use a file-scope variable, as the table is static anyway. An
  argument would change the callback signatures and the `*_ext()`
  signatures for no current user, and is easy to add later.
* `pack_type`/`unpack_type` are comma-separated lists of C types, one per
  consumed argument, so an extension that takes several arguments can
  describe them. They are not used by the library, only by
  `scripts/check-format-args`, which reads them from the `ext_table`
  initializer in `jpack.c`.

Using it without passing the table everywhere: the `*_ext()` functions are
the low-level primitive. An application defines its table and wraps the
primitive once, as `jpack.c` does with `jpack()`, `jvpack_ex()` and the
unpack equivalents, and everything else calls those (in Flux, through
the libflux wrappers such as `flux_msg_pack()`, which already existed).
A context object (`ctx = json_pack_ctx_create (exts, n)`, then
`json_pack_ctx (ctx, fmt, ...)`) was considered and not added: it would
need lifetime management for what is one static array, and an application
would still define wrappers around it.

The Flux table is `ext_table` in `src/common/libutil/jpack.c`. Its
fast path check (`has_ext()`) is a search for `&` in the format.

Callbacks:

* `pack (ap, &result, error)` consumes exactly the arguments for this
  specifier from `*ap` with `va_arg()` (so a struct or pointer of any
  size works), sets `*result` to a NEW reference and returns 0. On
  failure fill `error->code` and `error->text` and return -1; the
  framework reports it with source `<args>`. If `JEXT_NULLABLE` is set
  and the argument was a NULL pointer, return 0 with `*result = NULL`: the
  framework then applies jansson's modifiers (`P?` packs `null`, `P*`
  omits the value from its object or array, no modifier is an error
  "NULL <name>"). Without `JEXT_NULLABLE` the framework does not read a
  modifier at all, so `&X?` is a format error.
* `unpack (value, ap, error)` decodes `value` into the targets it
  consumes from `*ap`. Three situations:
  - normal: `value` is a JSON value and `ap` is valid.
  - skipping or an absent optional key (`{s?X}`): `value == NULL`.
    Consume the arguments (so later ones line up) and store nothing.
  - `JSON_VALIDATE_ONLY`: `ap == NULL`. Check `value` (if non-NULL) and
    store nothing, consuming nothing.
  Fill `error` and return -1 on failure; do not modify the targets in
  that case. Reject a NULL target pointer when `ap != NULL`. The
  `?` after an object key is handled by jansson itself (the callback just
  sees `value == NULL`). `*` and `!` apply to whole containers and
  need nothing here.

Worked example (sketch only, not compiled): adding `T` for `struct timespec`
----------------------------------------------------------------------------

Suppose we want `T` to pack a `struct timespec` as
`{"tv_sec":I,"tv_nsec":I}` and unpack the same. This is an example of
something `jpack` could not do for pack (the old approach could only swap
an argument of `json_int_t` size). The changes, all in Flux code:

1. `src/common/libutil/jpack.c`: write the callbacks and add the table
   entry. Take the argument by pointer (`const struct timespec *`), so
   the type is passed as a single pointer in a variadic call and can be
   nullable.

        static int pack_timespec (va_list *ap,
                                  json_t **result,
                                  struct jext_error *error)
        {
            const struct timespec *ts = va_arg (*ap, const struct timespec *);

            if (!ts)
                return 0;   // JEXT_NULLABLE: framework applies ?/*/error
            if (!(*result = json_pack ("{s:I s:I}",
                                       "tv_sec", (json_int_t) ts->tv_sec,
                                       "tv_nsec", (json_int_t) ts->tv_nsec))) {
                jerror (error, json_error_out_of_memory, "out of memory");
                return -1;
            }
            return 0;
        }

        static int unpack_timespec (json_t *o,
                                    va_list *ap,
                                    struct jext_error *error)
        {
            struct timespec *tsp = NULL;
            json_int_t sec, nsec;

            if (ap && !(tsp = va_arg (*ap, struct timespec *))) {
                jerror (error, json_error_null_value, "NULL timespec argument");
                return -1;
            }
            if (!o)
                return 0;   // absent optional key, or skipped
            if (json_unpack (o, "{s:I s:I}", "tv_sec", &sec,
                                            "tv_nsec", &nsec) < 0
                || nsec < 0
                || nsec >= 1000000000) {
                jerror (error, json_error_wrong_type, "invalid timespec");
                return -1;
            }
            if (tsp) {                // NULL for JSON_VALIDATE_ONLY
                tsp->tv_sec = sec;
                tsp->tv_nsec = nsec;
            }
            return 0;
        }

        static const struct jext ext_table[] = {
            { 'J', "jobid", 0, "flux_jobid_t", "flux_jobid_t *",
              pack_jobid, unpack_jobid },
            { 'T', "timespec", JEXT_NULLABLE,
              "const struct timespec *", "struct timespec *",
              pack_timespec, unpack_timespec },
        };

   `has_ext()` and the calls into the vendored code pick the new entry
   up automatically.

   Note that `json_pack()` called from a callback is the system jansson
   (unextended), which is right here since the nested format has no
   extension. A callback that needs a registered extension must
   call `jp_json_vpack_ext()` with the table.

2. Unit tests: add cases to `src/common/libutil/test/jpack.c` in the same
   style as the `&J` ones: pack of a normal value and of nsec == 0;
   `&T?`/`&T*` with NULL in object and array; NULL without modifier fails
   with `json_error_null_value`; unpack round trip; unpack of missing
   `{s?&T}` leaves the target alone; invalid values (negative or >= 1e9
   nsec, missing member, wrong type, real instead of integer) fail with
   `json_error_wrong_type` and leave the target alone; `JSON_VALIDATE_ONLY`
   with and without a target argument consumed; NULL target is an error;
   the same `struct timespec *` target twice; `JSON_STRICT`.
   The mechanism itself is exercised by `test/test_jext.c` here, which
   does not need to change.

3. `doc/man3/common/json_pack.rst` and `doc/man3/common/json_unpack.rst`
   (where `&J` is documented) and anywhere else that lists
   specifiers: add a `&T` entry giving the argument type for pack
   (`const struct timespec *`) and for unpack (`struct timespec *`), the
   JSON representation, the nsec range, the `?`/`*` modifiers for pack and
   `{s?&T}` for unpack.

4. `scripts/check-format-args`: nothing to do. It reads the letter and
   the argument types from the `ext_table` initializer in `jpack.c`, so
   `&T` is checked as `const struct timespec *` for pack and
   `struct timespec *` for unpack as soon as the entry exists. For a
   non-integer type the check is an exact type match. Add `&T` cases to
   `t/scripts/test-check-format-args.py` if desired.

5. If the specifier needs to be recognized anywhere that classifies
   wrappers (the cocci rule `t/cocci/jpack_vpack.cocci`), no change is
   needed: it keys on the function, not the specifier.

Callers need no changes: every wrapper calls `jvpack_ex()`/`jvunpack_ex()`
already.
