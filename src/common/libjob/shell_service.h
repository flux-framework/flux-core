/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

#ifndef _LIBJOB_SHELL_SERVICE_H
#define _LIBJOB_SHELL_SERVICE_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "ccan/str/str.h"

/*  Return true if 'service' could be the job shell service of a job
 *  owned by 'userid', i.e. it begins with "<userid>-". The broker only
 *  lets a guest register services with this prefix, so a request sent
 *  to such a service cannot reach a service of another user.
 */
static inline bool job_shell_service_check (const char *service,
                                            uint32_t userid)
{
    char prefix[16];

    snprintf (prefix, sizeof (prefix), "%ju-", (uintmax_t)userid);
    return strstarts (service, prefix);
}

#endif /* !_LIBJOB_SHELL_SERVICE_H */

/*
 * vi:tabstop=4 shiftwidth=4 expandtab
 */
