/************************************************************\
 * Copyright 2014 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

#if HAVE_CONFIG_H
#include "config.h"
#endif
#include <unistd.h>
#include <stdio.h>
#ifdef HAVE_ARGZ_ADD
#include <argz.h>
#else
#include "src/common/libmissing/argz.h"
#endif
#include <flux/core.h>
#include <flux/optparse.h>

#include "src/common/libutil/xzmalloc.h"
#include "src/common/libutil/log.h"
#include "src/common/libutil/stdlog.h"
#include "src/common/libutil/read_all.h"

static const char *severity_names =
    "emerg|alert|crit|err|warning|notice|info|debug";

/* Validate each --severity value as it is parsed, so that an invalid
 * value is fatal even if a later --severity option overrides it.
 */
static int severity_cb (optparse_t *p,
                        struct optparse_option *o,
                        const char *arg)
{
    if (stdlog_string_to_severity (arg) < 0)
        log_msg_exit ("invalid severity: Use %s", severity_names);
    return 0;
}

static struct optparse_option cmdopts[] = {
    { .name = "severity", .key = 's', .has_arg = 1,
      .arginfo = "LEVEL",
      .usage = "Set the message severity (default: notice)",
      .cb = severity_cb,
    },
    { .name = "appname", .key = 'n', .has_arg = 1, .arginfo = "NAME",
      .usage = "Set the application name (default: logger)",
    },
    OPTPARSE_TABLE_END
};

int main (int argc, char *argv[])
{
    flux_t *h;
    optparse_t *opts;
    int optindex;
    char *message = NULL;
    size_t len = 0;
    int severity = LOG_NOTICE;
    const char *appname;
    const char *s;
    int e;

    log_init ("flux-logger");

    if (!(opts = optparse_create ("flux-logger")))
        log_msg_exit ("optparse_create");
    if (optparse_set (opts,
                      OPTPARSE_USAGE,
                      "[OPTIONS] [message ...]") != OPTPARSE_SUCCESS)
        log_msg_exit ("optparse_set (USAGE)");
    /* Allow options after the message, as getopt_long(3) does by default.
     */
    if (optparse_set (opts, OPTPARSE_POSIXLY_CORRECT, 0) != OPTPARSE_SUCCESS)
        log_msg_exit ("optparse_set (POSIXLY_CORRECT)");
    if (optparse_add_option_table (opts, cmdopts) != OPTPARSE_SUCCESS)
        log_msg_exit ("optparse_add_option_table");
    if (optparse_set_option_values (opts,
                                    "severity",
                                    severity_names) != OPTPARSE_SUCCESS)
        log_msg_exit ("optparse_set_option_values");
    if ((optindex = optparse_parse_args (opts, argc, argv)) < 0)
        exit (1);

    if ((s = optparse_get_str (opts, "severity", NULL)))
        severity = stdlog_string_to_severity (s);
    appname = optparse_get_str (opts, "appname", "logger");

    if (optindex == argc) {
        ssize_t n;
        if ((n = read_all (STDIN_FILENO, (void **)&message)) < 0)
            log_err_exit ("error reading stdin");
        if (n == 0)
            goto done;
        len = n;
    } else {
        if ((e = argz_create (argv + optindex, &message, &len)) != 0)
            log_errn_exit (e, "argz_create");
        argz_stringify (message, len, ' ');
    }

    if (!(h = flux_open (NULL, 0)))
        log_err_exit ("flux_open");

    flux_log_set_appname (h, appname);
    if (flux_log (h, severity, "%s", message) < 0)
        log_err_exit ("flux_log");

    flux_close (h);

done:
    free (message);
    optparse_destroy (opts);
    log_fini ();
    return 0;
}

/*
 * vi:tabstop=4 shiftwidth=4 expandtab
 */
