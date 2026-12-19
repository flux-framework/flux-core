/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* Log each shell.kill callback and optionally act like a debugger.
 *
 * Options, set in the "test-kill" shell option object:
 *
 * trace    At shell.start, fork a tracer that attaches to every task and
 *          holds it stopped.  The shell.kill callback has the tracer
 *          detach from the tasks, or kills the tracer on SIGKILL.
 *          Logs "tracing N tasks" or "ptrace unavailable".
 * ready    With trace, wait until this directory holds one file per task
 *          before attaching, so that tasks can finish setting up first.
 * block    Sleep this many seconds in the shell.kill callback.
 * fail     Return failure from the shell.kill callback.
 * die      Call shell_die() from the shell.kill callback.
 * fatal    Call shell_die() from shell.start, after the tracer starts.
 * file     Also append log messages to this file, and at shell.start, the
 *          pid of each task as "pid=N".  Messages logged after a fatal
 *          error do not reach the eventlog, so this is how a test observes
 *          the callback and checks the tasks on that path.
 */
#define FLUX_SHELL_PLUGIN_NAME "test-kill"

#if HAVE_CONFIG_H
#include "config.h"
#endif
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <dirent.h>
#include <jansson.h>
#ifdef __linux__
#include <sys/ptrace.h>
#include <sys/prctl.h>
#endif
#include <flux/core.h>
#include <flux/shell.h>

struct test_kill {
    flux_shell_t *shell;
    int trace;
    double block;
    int fail;
    int die;
    int fatal;
    const char *file;
    const char *ready;
    pid_t tracer;
    int cmdfd;  // tracer reads a command byte
    int ackfd;  // tracer writes a reply byte
};

static void tk_log (struct test_kill *tk, const char *fmt, ...)
    __attribute__ ((format (printf, 2, 3)));

static void tk_log (struct test_kill *tk, const char *fmt, ...)
{
    char buf[256];
    va_list ap;

    va_start (ap, fmt);
    vsnprintf (buf, sizeof (buf), fmt, ap);
    va_end (ap);
    shell_log ("%s", buf);
    if (tk->file) {
        FILE *f = fopen (tk->file, "a");
        if (f) {
            fprintf (f, "%s\n", buf);
            fclose (f);
        }
    }
}

#ifdef __linux__
/* Hold the tasks stopped under ptrace, as a debugger does at a breakpoint,
 * until the shell says to detach or exits.  A signal sent to a held task
 * is not delivered until the task is detached, and a held task that dies
 * is not reaped by the shell until the tracer exits.
 */
static void tracer (pid_t *pids, int n, int cmdfd, int ackfd)
{
    int status;
    char c;

    for (int i = 0; i < n; i++) {
        if (ptrace (PTRACE_SEIZE, pids[i], 0, 0) < 0
            || ptrace (PTRACE_INTERRUPT, pids[i], 0, 0) < 0
            || waitpid (pids[i], &status, __WALL) < 0
            || !WIFSTOPPED (status)) {
            if (write (ackfd, "u", 1) < 0)
                _exit (1);
            _exit (1);
        }
    }
    if (write (ackfd, "o", 1) < 0)
        _exit (1);
    if (read (cmdfd, &c, 1) != 1) // shell exited
        _exit (0);
    for (int i = 0; i < n; i++)
        (void)ptrace (PTRACE_DETACH, pids[i], 0, 0);
    if (write (ackfd, "d", 1) < 0)
        _exit (1);
    _exit (0);
}

static int count_entries (const char *path)
{
    DIR *dir;
    struct dirent *ent;
    int count = 0;

    if (!(dir = opendir (path)))
        return 0;
    while ((ent = readdir (dir))) {
        if (ent->d_name[0] != '.')
            count++;
    }
    closedir (dir);
    return count;
}

static int wait_ready (struct test_kill *tk, int n)
{
    for (int i = 0; i < 300; i++) {
        if (count_entries (tk->ready) >= n)
            return 0;
        usleep (100000);
    }
    shell_log_error ("tasks did not become ready");
    return -1;
}

static int trace_start (struct test_kill *tk)
{
    flux_shell_task_t *task;
    int cmd[2];
    int ack[2];
    char c;
    int n = 0;
    pid_t pids[64];

    task = flux_shell_task_first (tk->shell);
    while (task && n < 64) {
        json_int_t pid;
        if (flux_shell_task_info_unpack (task, "{s:I}", "pid", &pid) < 0)
            return shell_log_errno ("flux_shell_task_info_unpack");
        pids[n++] = pid;
        task = flux_shell_task_next (tk->shell);
    }
    if (tk->ready && wait_ready (tk, n) < 0)
        return -1;
    if (pipe (cmd) < 0 || pipe (ack) < 0)
        return shell_log_errno ("pipe");
    if ((tk->tracer = fork ()) < 0)
        return shell_log_errno ("fork");
    if (tk->tracer == 0) {
        close (cmd[1]);
        close (ack[0]);
        tracer (pids, n, cmd[0], ack[1]);
    }
    close (cmd[0]);
    close (ack[1]);
    tk->cmdfd = cmd[1];
    tk->ackfd = ack[0];
    if (read (tk->ackfd, &c, 1) != 1 || c != 'o') {
        tk_log (tk, "ptrace unavailable");
        (void)kill (tk->tracer, SIGKILL);
        tk->tracer = -1;
        return 0;
    }
    tk_log (tk, "tracing %d tasks", n);
    return 0;
}

/* Allow the tracer, which is a sibling of the task, to attach under
 * Yama ptrace_scope=1.  Runs in the task before exec(2).
 */
static int task_exec_cb (flux_plugin_t *p,
                         const char *topic,
                         flux_plugin_arg_t *args,
                         void *data)
{
#ifdef PR_SET_PTRACER
    (void)prctl (PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);
#endif
    return 0;
}
#else
static int trace_start (struct test_kill *tk)
{
    tk_log (tk, "ptrace unavailable");
    return 0;
}
static int task_exec_cb (flux_plugin_t *p,
                         const char *topic,
                         flux_plugin_arg_t *args,
                         void *data)
{
    return 0;
}
#endif

static bool signal_excluded (int signum)
{
    switch (signum) {
        case SIGSTOP:
        case SIGTSTP:
        case SIGTTIN:
        case SIGTTOU:
        case SIGCONT:
        case SIGCHLD:
        case SIGURG:
        case SIGWINCH:
            return true;
    }
    return false;
}

static void trace_release (struct test_kill *tk, int signum)
{
    char c;

    if (tk->tracer <= 0)
        return;
    if (signum == SIGKILL) {
        (void)kill (tk->tracer, SIGKILL);
        tk_log (tk, "killed tracer");
    }
    else if (!signal_excluded (signum)) {
        if (write (tk->cmdfd, "d", 1) != 1 || read (tk->ackfd, &c, 1) != 1)
            tk_log (tk, "tracer is gone");
        else
            tk_log (tk, "detached tasks");
    }
    else
        return;
    tk->tracer = -1;
}

static int kill_cb (flux_plugin_t *p,
                    const char *topic,
                    flux_plugin_arg_t *args,
                    void *data)
{
    struct test_kill *tk = data;
    int signum;

    if (flux_plugin_arg_unpack (args,
                                FLUX_PLUGIN_ARG_IN,
                                "{s:i}",
                                "signum", &signum) < 0)
        return shell_log_errno ("shell.kill: %s",
                                flux_plugin_arg_strerror (args));
    tk_log (tk, "shell.kill signum=%d", signum);
    trace_release (tk, signum);
    if (tk->block > 0)
        usleep (tk->block * 1E6);
    if (tk->die)
        shell_die (1, "shell.kill: die requested");
    return tk->fail ? -1 : 0;
}

static void log_task_pids (struct test_kill *tk)
{
    flux_shell_task_t *task = flux_shell_task_first (tk->shell);

    while (task) {
        json_int_t pid;
        if (flux_shell_task_info_unpack (task, "{s:I}", "pid", &pid) == 0)
            tk_log (tk, "pid=%ld", (long)pid);
        task = flux_shell_task_next (tk->shell);
    }
}

static int start_cb (flux_plugin_t *p,
                     const char *topic,
                     flux_plugin_arg_t *args,
                     void *data)
{
    struct test_kill *tk = data;

    if (tk->file)
        log_task_pids (tk);
    if (tk->trace && trace_start (tk) < 0)
        return -1;
    if (tk->fatal)
        shell_die (1, "shell.start: fatal requested");
    return 0;
}

int flux_plugin_init (flux_plugin_t *p)
{
    flux_shell_t *shell = flux_plugin_get_shell (p);
    struct test_kill *tk;

    if (!(tk = calloc (1, sizeof (*tk))))
        return -1;
    tk->shell = shell;
    tk->tracer = -1;
    if (flux_shell_getopt_unpack (shell,
                                 "test-kill",
                                 "{s?i s?s s?F s?i s?i s?i s?s}",
                                 "trace", &tk->trace,
                                 "ready", &tk->ready,
                                 "block", &tk->block,
                                 "fail", &tk->fail,
                                 "die", &tk->die,
                                 "fatal", &tk->fatal,
                                 "file", &tk->file) < 0
        || flux_plugin_aux_set (p, NULL, tk, free) < 0) {
        free (tk);
        return -1;
    }
    if (flux_plugin_add_handler (p, "shell.kill", kill_cb, tk) < 0
        || flux_plugin_add_handler (p, "shell.start", start_cb, tk) < 0
        || flux_plugin_add_handler (p, "task.exec", task_exec_cb, tk) < 0)
        return -1;
    return 0;
}

// vi:ts=4 sw=4 expandtab
