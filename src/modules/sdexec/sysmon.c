/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* sysmon.c - track running flux units on the systemd system instance
 *
 * Housekeeping, prolog, and epilog run as units of the systemd system
 * instance, not through sdexec.  A node where one of them is still running
 * from a previous broker (e.g. stuck on a hung file system) must not be
 * handed to the scheduler until it finishes, so sdexec consults this
 * monitor before declaring the node clean.
 *
 * A subscription to property updates is obtained for units matching the
 * glob, then the initial unit list is requested.  After the list arrives,
 * monitoring is driven solely by property updates.  Monitoring continues
 * after the node is clean so the stats reflect the current state.
 */

#if HAVE_CONFIG_H
#include "config.h"
#endif
#include <jansson.h>
#include <flux/core.h>

#include "ccan/str/str.h"
#include "ccan/array_size/array_size.h"
#include "src/common/libczmqcontainers/czmq_containers.h"
#include "src/common/libutil/errprintf.h"
#include "src/common/libutil/errno_safe.h"
#include "src/common/libsdexec/list.h"
#include "src/common/libsdexec/property.h"
#include "src/common/libsdexec/unit.h"
#include "src/common/libsdexec/state.h"

#include "sysmon.h"

struct sysmon {
    flux_t *h;
    uint32_t rank;
    char *service;
    char *glob;
    flux_future_t *fp;  // SERVICE.subscribe (PropertiesChanged)
    flux_future_t *fl;  // SERVICE.call (ListUnitsByPatterns)
    bool listed;        // initial list has been processed
    bool failed;        // fatal monitoring error
    zhashx_t *units;    // unit name => (struct unit *), running units only
    sysmon_f cb;
    void *arg;
};

static const char *unit_allow[] = {
    "flux-housekeeping",
    "flux-prolog",
    "flux-epilog",
};

static int sysmon_start (struct sysmon *sm, flux_error_t *error);

static bool match_unit_name (const char *name)
{
    for (int i = 0; i < ARRAY_SIZE (unit_allow); i++) {
        if (strstarts (name, unit_allow[i]))
            return true;
    }
    return false;
}

static bool unit_is_running (struct unit *unit)
{
    switch (sdexec_unit_state (unit)) {
        case STATE_ACTIVATING:
        case STATE_ACTIVE:
        case STATE_DEACTIVATING:
            return true;
        case STATE_UNKNOWN:
        case STATE_INACTIVE:
        case STATE_FAILED:
            break;
    }
    return false;
}

bool sysmon_is_clean (struct sysmon *sm)
{
    return sm && sm->listed && !sm->failed && zhashx_size (sm->units) == 0;
}

static void notify (struct sysmon *sm)
{
    if (sm->cb)
        sm->cb (sm, sm->arg);
}

json_t *sysmon_stats (struct sysmon *sm)
{
    json_t *units;
    struct unit *unit;

    if (!(units = json_array ()))
        goto nomem;
    unit = zhashx_first (sm->units);
    while (unit) {
        json_t *o;
        char state[64];

        snprintf (state,
                  sizeof (state),
                  "%s.%s",
                  sdexec_statetostr (sdexec_unit_state (unit)),
                  sdexec_substatetostr (sdexec_unit_substate (unit)));
        if (!(o = json_pack ("{s:s s:s}",
                             "name", sdexec_unit_name (unit),
                             "state", state))
            || json_array_append_new (units, o) < 0) {
            // jansson decrefs the new object on failure
            goto nomem;
        }
        unit = zhashx_next (sm->units);
    }
    return units;
nomem:
    json_decref (units);
    errno = ENOMEM;
    return NULL;
}

/* A non-EAGAIN error leaves the set of running units unknown.  Rather than
 * take down sdexec (and with it job execution), stop monitoring and stay
 * unclean, so the node is held back until the module is reloaded.
 */
static void sysmon_fail (struct sysmon *sm)
{
    flux_log (sm->h,
              LOG_ERR,
              "%s: system unit monitoring failed, node cannot be clean",
              sm->service);
    sm->failed = true;
    flux_future_destroy (sm->fp);
    flux_future_destroy (sm->fl);
    sm->fp = sm->fl = NULL;
    notify (sm);
}

/* sdbus answers EAGAIN when its D-Bus connection drops, and holds requests
 * while it reconnects, so restart without a backoff.
 */
static void sysmon_restart (struct sysmon *sm)
{
    flux_error_t error;

    flux_log (sm->h,
              LOG_INFO,
              "%s: restarting system unit monitor after non-fatal error",
              sm->service);
    flux_future_destroy (sm->fp);
    flux_future_destroy (sm->fl);
    sm->fp = sm->fl = NULL;
    sm->listed = false;
    zhashx_purge (sm->units);
    if (sysmon_start (sm, &error) < 0) {
        flux_log (sm->h, LOG_ERR, "%s", error.text);
        sysmon_fail (sm);
    }
}

/* A unit matching the glob has changed properties.  Track it while it is
 * running, and forget it once it is not.
 */
static void property_continuation (flux_future_t *f, void *arg)
{
    struct sysmon *sm = arg;
    const char *path;
    char *name = NULL;
    json_t *dict;
    struct unit *unit;
    bool unit_is_new = false;

    if (!(path = sdexec_property_changed_path (f))
        || !(dict = sdexec_property_changed_dict (f))) {
        flux_log (sm->h,
                  errno == EAGAIN ? LOG_INFO : LOG_ERR,
                  "%s.subscribe: %s",
                  sm->service,
                  future_strerror (f, errno));
        if (errno == EAGAIN)
            sysmon_restart (sm);
        else
            sysmon_fail (sm);
        return;
    }
    if (!sm->listed)
        goto done; // the list response will establish the initial state
    if (!(name = sdexec_unit_path_decode (path)) || !match_unit_name (name))
        goto done;
    if (!(unit = zhashx_lookup (sm->units, name))) {
        if (!(unit = sdexec_unit_create (name))) {
            flux_log_error (sm->h, "error creating unit %s", name);
            goto done;
        }
        unit_is_new = true;
    }
    if (!sdexec_unit_update (unit, dict) && !unit_is_new)
        goto done; // nothing changed
    if (unit_is_running (unit)) {
        if (unit_is_new && zhashx_insert (sm->units, name, unit) < 0) {
            flux_log (sm->h, LOG_ERR, "error tracking unit %s", name);
            sdexec_unit_destroy (unit);
            goto done;
        }
    }
    else {
        if (unit_is_new)
            sdexec_unit_destroy (unit);
        else
            zhashx_delete (sm->units, name);
    }
    notify (sm);
done:
    free (name);
    flux_future_reset (f);
}

/* The initial unit list has arrived.  Track the units that are running and
 * start applying property updates.
 */
static void list_continuation (flux_future_t *f, void *arg)
{
    struct sysmon *sm = arg;
    struct unit_info info;

    if (flux_future_get (f, NULL) < 0) {
        flux_log (sm->h,
                  errno == EAGAIN ? LOG_INFO : LOG_ERR,
                  "%s.call: %s",
                  sm->service,
                  future_strerror (f, errno));
        if (errno == EAGAIN)
            sysmon_restart (sm);
        else
            sysmon_fail (sm);
        return;
    }
    while (sdexec_list_units_next (f, &info)) {
        struct unit *unit;

        if (!match_unit_name (info.name))
            continue;
        if (!(unit = sdexec_unit_create (info.name))) {
            flux_log_error (sm->h, "error creating unit %s", info.name);
            continue;
        }
        (void)sdexec_unit_update_frominfo (unit, &info);
        if (!unit_is_running (unit)) {
            sdexec_unit_destroy (unit);
            continue;
        }
        flux_log (sm->h, LOG_ERR, "%s needs cleanup", info.name);
        if (zhashx_insert (sm->units, info.name, unit) < 0) {
            flux_log (sm->h, LOG_ERR, "error tracking unit %s", info.name);
            sdexec_unit_destroy (unit);
        }
    }
    sm->listed = true;
    notify (sm);
}

/* Subscribe before listing so no property update that immediately follows
 * the list response is missed.  Updates that arrive before the list
 * response are ignored.
 */
static int sysmon_start (struct sysmon *sm, flux_error_t *error)
{
    char *path;

    if (!(path = sdexec_unit_path_glob (sm->glob))) {
        errprintf (error, "invalid unit glob %s", sm->glob);
        return -1;
    }
    if (!(sm->fp = sdexec_property_changed (sm->h, sm->service, sm->rank, path))
        || flux_future_then (sm->fp, -1, property_continuation, sm) < 0) {
        errprintf (error, "%s.subscribe: %s", sm->service, strerror (errno));
        free (path);
        return -1;
    }
    free (path);
    if (!(sm->fl = sdexec_list_units (sm->h, sm->service, sm->rank, sm->glob))
        || flux_future_then (sm->fl, -1, list_continuation, sm) < 0) {
        errprintf (error, "%s.call: %s", sm->service, strerror (errno));
        return -1;
    }
    return 0;
}

// zhashx_destructor_fn footprint
static void unit_destructor (void **item)
{
    if (*item) {
        sdexec_unit_destroy (*item);
        *item = NULL;
    }
}

void sysmon_destroy (struct sysmon *sm)
{
    if (sm) {
        int saved_errno = errno;
        flux_future_destroy (sm->fp);
        flux_future_destroy (sm->fl);
        zhashx_destroy (&sm->units);
        free (sm->service);
        free (sm->glob);
        free (sm);
        errno = saved_errno;
    }
}

struct sysmon *sysmon_create (flux_t *h,
                              uint32_t rank,
                              const char *service,
                              const char *glob,
                              sysmon_f cb,
                              void *arg,
                              flux_error_t *error)
{
    struct sysmon *sm;

    if (!(sm = calloc (1, sizeof (*sm)))
        || !(sm->service = strdup (service))
        || !(sm->glob = strdup (glob))
        || !(sm->units = zhashx_new ())) {
        errprintf (error, "out of memory");
        goto error;
    }
    zhashx_set_destructor (sm->units, unit_destructor);
    sm->h = h;
    sm->rank = rank;
    sm->cb = cb;
    sm->arg = arg;
    if (sysmon_start (sm, error) < 0)
        goto error;
    return sm;
error:
    sysmon_destroy (sm);
    return NULL;
}

// vi:ts=4 sw=4 expandtab
