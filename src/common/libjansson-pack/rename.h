/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* rename.h - symbol renames for the vendored jansson pack/unpack code
 *
 * Force-included (-include) when compiling the vendored files, so that
 * the copies of jansson internals built here can never clash with, or
 * interpose on, the same symbols in the system libjansson. The "jp_"
 * prefix is used rather than "flux_" because libflux-core.so exports
 * everything matching "^flux_".
 */

#ifndef _LIBJANSSON_PACK_RENAME_H
#define _LIBJANSSON_PACK_RENAME_H

#define json_vpack_ex       jp_json_vpack_ex
#define json_pack_ex        jp_json_pack_ex
#define json_pack           jp_json_pack
#define json_vunpack_ex     jp_json_vunpack_ex
#define json_vpack_ext      jp_json_vpack_ext
#define json_vunpack_ext    jp_json_vunpack_ext
#define json_unpack_ex      jp_json_unpack_ex
#define json_unpack         jp_json_unpack

#define strbuffer_init          jp_strbuffer_init
#define strbuffer_close         jp_strbuffer_close
#define strbuffer_clear         jp_strbuffer_clear
#define strbuffer_value         jp_strbuffer_value
#define strbuffer_steal_value   jp_strbuffer_steal_value
#define strbuffer_append_byte   jp_strbuffer_append_byte
#define strbuffer_append_bytes  jp_strbuffer_append_bytes
#define strbuffer_pop           jp_strbuffer_pop

#define utf8_encode         jp_utf8_encode
#define utf8_check_first    jp_utf8_check_first
#define utf8_check_full     jp_utf8_check_full
#define utf8_iterate        jp_utf8_iterate
#define utf8_check_string   jp_utf8_check_string

#endif /* !_LIBJANSSON_PACK_RENAME_H */

/*
 * vi:tabstop=4 shiftwidth=4 expandtab
 */
