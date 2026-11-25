/************************************************************\
 * Copyright 2021 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

#define FLUX_SHELL_PLUGIN_NAME "tmpdir"

#if HAVE_CONFIG_H
#include "config.h"
#endif

#include <sys/types.h>
#include <sys/stat.h>
#include <unistd.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <limits.h>
#include <libgen.h>
#include <pwd.h>
#include <grp.h>

#include "src/common/libutil/cleanup.h"
#include "ccan/str/str.h"
#include "src/common/libjob/idf58.h"

#include "builtins.h"
#include "internal.h"
#include "info.h"

/* Return true if 'gid' is the private group of the current user, i.e. the
 * user's primary group, named after the user, with no other members. With
 * a user private group, a umask of 002 makes the user's own directories
 * group writable, but no other user can modify them.
 * Note: this does not detect another account that has 'gid' as its primary
 * group but is not listed as a group member, or a POSIX ACL that gives
 * another user write access (the mode bits then show the ACL mask). Only
 * the administrator or the directory owner can set those up.
 */
static bool gid_is_private (gid_t gid)
{
    struct passwd *pw;
    struct group *gr;

    if (gid != getegid ())
        return false;
    if (!(pw = getpwuid (geteuid ()))
        || !(gr = getgrgid (gid))
        || !streq (gr->gr_name, pw->pw_name))
        return false;
    for (int i = 0; gr->gr_mem[i] != NULL; i++) {
        if (!streq (gr->gr_mem[i], pw->pw_name))
            return false;
    }
    return true;
}

/* Return true if other users can create, rename, or remove entries in
 * directory 'sb'. This is not possible if the sticky bit is set, e.g.
 * /tmp, or if only the user's private group has write access.
 */
static bool dir_is_shared (struct stat *sb)
{
    if (!S_ISDIR (sb->st_mode) || (sb->st_mode & S_ISVTX))
        return false;
    if (sb->st_mode & S_IWOTH)
        return true;
    return (sb->st_mode & S_IWGRP) && !gid_is_private (sb->st_gid);
}

/* Return true if no component of absolute path 'path' can be replaced by
 * another user, and other users cannot replace entries in the final
 * directory. Each component must be owned by root or the current user.
 * Note: in a user namespace, files of root and of other users that are not
 * mapped into the namespace appear to be owned by the overflow uid. The
 * two cannot be told apart, so such components are not trusted.
 */
static bool path_is_secure (const char *path)
{
    char buf[PATH_MAX];
    struct stat sb;
    char *p = buf;

    if (path[0] != '/' || strlen (path) >= sizeof (buf))
        return false;
    strcpy (buf, path);
    do {
        if ((p = strchr (p + 1, '/')))
            *p = '\0';
        if (lstat (buf[0] ? buf : "/", &sb) < 0
            || (sb.st_uid != 0 && sb.st_uid != geteuid ())
            || dir_is_shared (&sb))
            return false;
        if (p)
            *p = '/';
    } while (p);
    return true;
}

/* Resolve directory 'path' into 'buf' and ensure that both 'path' and
 * the resolved path are secure. A relative 'path' is taken relative to
 * the current directory. 'buf' must have a size of PATH_MAX. On failure,
 * set errno to EPERM if other users can modify the path.
 */
static int resolve_secure_dir (const char *path, char *buf)
{
    char abspath[PATH_MAX];
    struct stat sb;

    if (path[0] != '/') {
        size_t len;

        if (!getcwd (abspath, sizeof (abspath)))
            return -1;
        len = strlen (abspath);
        if (snprintf (abspath + len,
                      sizeof (abspath) - len,
                      "/%s",
                      path) >= sizeof (abspath) - len) {
            errno = ENAMETOOLONG;
            return -1;
        }
        path = abspath;
    }
    if (!realpath (path, buf) || stat (buf, &sb) < 0)
        return -1;
    if (!S_ISDIR (sb.st_mode)) {
        errno = ENOTDIR;
        return -1;
    }
    if (!path_is_secure (path)
        || (!streq (path, buf) && !path_is_secure (buf))) {
        errno = EPERM;
        return -1;
    }
    return 0;
}

/* Create the job tmpdir in directory 'parent', which the caller has
 * checked, and return its path in 'buf'. The directory name is unique, and
 * mkdtemp(3) never uses an existing entry, so another user cannot provide
 * the directory.
 */
static int mkjobtmp (flux_shell_t *shell,
                     const char *parent,
                     char *buf,
                     size_t size)
{
    if (snprintf (buf,
                  size,
                  "%s/jobtmp-%d-%s-XXXXXX",
                  parent,
                  shell->info->shell_rank,
                  idf58 (shell->jobid)) >= size) {
        errno = EOVERFLOW;
        return -1;
    }
    if (!mkdtemp (buf))
        return -1;
    return 0;
}

/* Resolve rundir 'path' into 'buf' and ensure that the rundir is a
 * directory owned by the current user that other users cannot modify.
 * The directories above it are not checked: anyone who can modify those
 * can already replace the broker's socket and run code as the instance
 * owner, so the job tmpdir adds no exposure. This allows a job of the
 * instance owner to run where the directories above the rundir cannot be
 * checked, e.g. in an unprivileged container.
 */
static int resolve_owner_rundir (const char *path, char *buf)
{
    struct stat sb;

    if (!realpath (path, buf) || stat (buf, &sb) < 0)
        return -1;
    if (!S_ISDIR (sb.st_mode)
        || sb.st_uid != geteuid ()
        || dir_is_shared (&sb)) {
        errno = EPERM;
        return -1;
    }
    return 0;
}

/* Create the job tmpdir in the broker rundir. For a job of the instance
 * owner, only the rundir itself is checked. For a guest job, the rundir
 * and every directory above it are checked, so this fails for a guest
 * user in a multi-user instance, where the rundir is owned by the instance
 * owner.
 */
static int mkjobtmp_rundir (flux_shell_t *shell, char *buf, size_t size)
{
    const char *rundir;
    char path[PATH_MAX];
    int rc;

    if (!(rundir = flux_attr_get (shell->h, "rundir")))
        return -1;
    if (geteuid () == shell->broker_owner)
        rc = resolve_owner_rundir (rundir, path);
    else
        rc = resolve_secure_dir (rundir, path);
    if (rc < 0 || mkjobtmp (shell, path, buf, size) < 0) {
        shell_debug ("cannot create job tmpdir in rundir %s: %s",
                     rundir,
                     strerror (errno));
        return -1;
    }
    return 0;
}

static int mkjobtmp_tmpdir (flux_shell_t *shell,
                            const char *tmpdir,
                            char *buf,
                            size_t size)
{
    char path[PATH_MAX];

    if (resolve_secure_dir (tmpdir, path) < 0
        || mkjobtmp (shell, path, buf, size) < 0) {
        shell_log_errno ("error creating job tmpdir in %s", tmpdir);
        return -1;
    }
    return 0;
}

/* Create 'tmpdir' if it does not exist, but not in a parent directory
 * that other users can modify. Then ensure that other users cannot
 * modify 'tmpdir'. Unlike the rundir, every directory above TMPDIR is
 * checked, even for a job of the instance owner, so in an unprivileged
 * container a TMPDIR other than /tmp is reset to /tmp.
 */
static int tmpdir_check (const char *tmpdir)
{
    char path[PATH_MAX];
    char *parent;
    int rc;

    if (resolve_secure_dir (tmpdir, path) == 0)
        return 0;
    if (errno != ENOENT || !(parent = strdup (tmpdir)))
        return -1;
    rc = resolve_secure_dir (dirname (parent), path);
    free (parent);
    if (rc < 0
        || (mkdir (tmpdir, 0700) < 0 && errno != EEXIST)
        || resolve_secure_dir (tmpdir, path) < 0)
        return -1;
    return 0;
}

/* Return true if 'path' is /tmp, ignoring trailing slashes. Do not resolve
 * symbolic links: a link to /tmp may be in a directory another user can
 * modify.
 */
static bool is_tmp (const char *path)
{
    if (!strstarts (path, "/tmp"))
        return false;
    path += strlen ("/tmp");
    while (*path == '/')
        path++;
    return *path == '\0';
}

static int mustache_render_tmpdir (flux_plugin_t *p,
                                   const char *topic,
                                   flux_plugin_arg_t *args,
                                   void *data)
{
    flux_shell_t *shell = data;
    const char *jobtmp = flux_shell_getenv (shell, "FLUX_JOB_TMPDIR");
    return flux_plugin_arg_pack (args,
                                 FLUX_PLUGIN_ARG_OUT,
                                "{s:s}",
                                "result", jobtmp);
}

static int tmpdir_init (flux_plugin_t *p,
                        const char *topic,
                        flux_plugin_arg_t *args,
                        void *data)
{
    flux_shell_t *shell = flux_plugin_get_shell (p);
    const char *tmpdir = flux_shell_getenv (shell, "TMPDIR");
    char jobtmp[1024];

    /*  Attempt to create TMPDIR if set. If this fails, or other users
     *  can modify TMPDIR, fallback to /tmp. There is no need to check /tmp
     *  itself, since it is the fallback.
     */
    if (tmpdir && !is_tmp (tmpdir) && tmpdir_check (tmpdir) < 0) {
        shell_warn ("Unable to create or use TMPDIR=%s, resetting TMPDIR=/tmp",
                    tmpdir);
        tmpdir = "/tmp";
        if (flux_shell_setenvf (shell, 1, "TMPDIR", "%s", tmpdir) < 0)
            shell_die_errno (1, "Unable to set TMPDIR=/tmp");
    }

    /* Try to create jobtmp in broker rundir.
     * Fall back to ${TMPDIR:-/tmp} if that fails (e.g. guest user).
     */
    if (mkjobtmp_rundir (shell, jobtmp, sizeof (jobtmp)) < 0
        && mkjobtmp_tmpdir (shell,
                            tmpdir ? tmpdir : "/tmp",
                            jobtmp,
                            sizeof (jobtmp)) < 0)
        shell_die_errno (1, "error creating FLUX_JOB_TMPDIR");
    cleanup_push_string (cleanup_directory_recursive, jobtmp);

    /* Set/change FLUX_JOB_TMPDIR to jobtmp.
     */
    if (flux_shell_setenvf (shell, 1, "FLUX_JOB_TMPDIR", "%s", jobtmp) < 0)
        shell_die_errno (1, "error updating job environment");

    if (flux_plugin_add_handler (p,
                                 "mustache.render.tmpdir",
                                 mustache_render_tmpdir,
                                 shell) < 0)
        shell_die_errno (1, "unable to register mustache template callback");

    return 0;
}

struct shell_builtin builtin_tmpdir = {
    .name = FLUX_SHELL_PLUGIN_NAME,
    .init = tmpdir_init,
};

/*
 * vi:tabstop=4 shiftwidth=4 expandtab
 */
