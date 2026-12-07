/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

#ifndef _SDEXEC_SYSMON_H
#define _SDEXEC_SYSMON_H

#include <jansson.h>
#include <flux/core.h>

struct sysmon;

/* Called when sysmon_is_clean() may have changed value.
 */
typedef void (*sysmon_f) (struct sysmon *sm, void *arg);

/* Track running flux units (housekeeping, prolog, epilog) on the systemd
 * instance reached through 'service' (normally "sdbus-sys"), restricted
 * to units matching 'glob'.  Monitoring starts immediately.
 */
struct sysmon *sysmon_create (flux_t *h,
                              uint32_t rank,
                              const char *service,
                              const char *glob,
                              sysmon_f cb,
                              void *arg,
                              flux_error_t *error);
void sysmon_destroy (struct sysmon *sm);

/* True once the initial unit list has been received and no tracked unit
 * is running.  False after a fatal monitoring error.
 */
bool sysmon_is_clean (struct sysmon *sm);

/* Return an array of {"name":s, "state":s} for the units considered running.
 * Caller must json_decref().
 */
json_t *sysmon_stats (struct sysmon *sm);

#endif /* !_SDEXEC_SYSMON_H */

// vi:ts=4 sw=4 expandtab
