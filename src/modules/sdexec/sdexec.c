/************************************************************\
 * Copyright 2023 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* sdexec.c - run subprocesses under systemd as transient units
 *
 * Configuration:
 *  [systemd]
 *  sdexec-debug = true   # enables debug logging
 *  sdexec-record-dir = "/path" # unit records (default: XDG_RUNTIME_DIR)
 *  enable = true         # enables auto loading by rc script
 */

#if HAVE_CONFIG_H
#include "config.h"
#endif
#include <sys/types.h>
#include <ctype.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#include <jansson.h>
#include <uuid.h>
#ifndef UUID_STR_LEN
#define UUID_STR_LEN 37     // defined in later libuuid headers
#endif
#include <flux/core.h>
#include <flux/taskmap.h>
#if HAVE_FLUX_SECURITY
#include <flux/security/version.h>
#endif


#include "src/common/libczmqcontainers/czmq_containers.h"
#include "src/common/libsubprocess/client.h"
#include "src/common/libioencode/ioencode.h"
#include "src/common/libutil/cgroup.h"
#include <flux/idset.h>
#include "src/common/libutil/errprintf.h"
#include "src/common/libutil/errno_safe.h"
#include "src/common/libutil/fdutils.h"
#include "src/common/libutil/jpath.h"
#include "src/common/libutil/monotime.h"
#include "src/common/libutil/parse_size.h"
#include "src/common/libutil/strstrip.h"
#include "src/common/libutil/basename.h"
#include "ccan/str/str.h"

#include "src/common/libsdexec/stop.h"
#include "src/common/libsdexec/start.h"
#include "src/common/libsdexec/channel.h"
#include "src/common/libsdexec/unit.h"
#include "src/common/libsdexec/property.h"
#include "src/common/libsdexec/record.h"
#include "src/common/libsdexec/list.h"

#include "sysmon.h"

#define MODULE_NAME "sdexec"

/* Maximum number of bytes of a waitable background process's most recent
 * output retained in memory for return in the wait response.  Oldest output
 * is dropped first once this cap is exceeded (see proc_retain_output()).
 */
#define RETAINED_OUTPUT_MAX 8192

/* Broker group this module joins once the node is clean (see
 * online_check_cb()).
 */
static const char *online_group = "sdexec.online";

struct sdexec_ctx {
    flux_t *h;
    uint32_t rank;
    char *local_uri;
    char *instance_name; // unit name suffix, derived from jobid-path
    char *sweep_suffix;  // ":[<rank>-]<instance>.service" (see sweep_suffix())
    bool append_rank;   // node is shared with other brokers (see ctx_create)
    char *record_dir;   // durable unit records (see sdproc_record_write())
    flux_msg_handler_t **handlers;
    zlistx_t *procs; // list of struct sdproc, owned by the module
    struct flux_msglist *kills;
    bool tearing_down;  // module unload in progress (see teardown_units())
    bool unloading;     // ctx is being destroyed; records must survive
    flux_future_t *f_sweep; // startup sweep unit list (see sweep_start())
    flux_watcher_t *sweep_timer; // retry/warning timer for the sweep
    struct timespec sweep_t0; // sweep start time
    bool sweep_warned;  // slow sweep warning has been logged
    bool swept;         // startup sweep is complete (see sweep_defer())
    flux_future_t *f_version; // user manager Version (see version_request())
    bool exec_wrap;     // work around systemd < 249 (see version_continuation())
    struct flux_msglist *deferred; // requests held until the sweep completes
    struct sysmon *sysmon; // system instance flux units, or NULL
    flux_watcher_t *online_check; // evaluates the online condition
    flux_future_t *f_join; // groups.join response
    bool online;        // joined the online group (see join_continuation())
    bool blocked_logged; // units holding the node offline were logged
};

enum stop_timer_state {
    STOP_TIMER_OFF,
    STOP_TIMER_SIGKILL,
    STOP_TIMER_ABANDON,
};

struct stop_timer {
    flux_watcher_t *timer;
    enum stop_timer_state state;
    int kill_signal;
    int timeout_sec;
    bool timed_out;
};

struct sdproc {
    const flux_msg_t *exec_request; // exec request; sdproc holds a reference
    void *list_handle;     // handle in ctx->procs for O(1) removal
    json_t *cmd;
    int flags;
    flux_future_t *f_map;
    flux_future_t *f_watch;
    flux_future_t *f_start;
    flux_future_t *f_stop;
    flux_future_t *f_reset;
    struct unit *unit;
    struct flux_msglist *write_requests;
    struct channel *in;
    struct channel *out;
    struct channel *err;
    uint8_t started_response_sent:1;
    uint8_t finished_response_sent:1;
    uint8_t out_eof_sent:1;
    uint8_t err_eof_sent:1;
    uint8_t bg:1;            // background (non-streaming) request
    uint8_t waitable:1;      // status collected later via a wait request
    uint8_t request_done:1;  // no more responses on the exec_request
    uint8_t record_written:1; // a record exists for this unit
    uint8_t label_generated:1; // label was made up, not set by the client
    uint8_t recovered:1;     // adopted by the startup sweep

    const flux_msg_t *waiter; // parked wait request, or NULL
    json_t *retained_output;  // bounded tail of bg output for wait response
    size_t retained_bytes;    // current size of retained_output payload
    int wait_errnum;          // if nonzero, terminal error for a waiter
    flux_error_t wait_error;  // accompanying error text for wait_errnum

    struct stop_timer stop;

    int errnum;
    flux_error_t error;

    char *expected_cpus;  /* expected AllowedCPUs idset string, or NULL */

    struct sdexec_ctx *ctx;
};

static const int default_stop_timeout_sec = -1; // disabled by default

// warn if the startup sweep is still waiting for sdbus after this long
static const double sweep_warn_sec = 30.;

// delay before re-sending a sweep unit list request that failed with EAGAIN
static const double sweep_retry_sec = 1.;

// unload teardown deadline, stragglers are logged and left behind
static const double teardown_timeout_sec = 30.;

static bool sdexec_debug;

static __attribute__ ((format (printf, 2, 3)))
void sdexec_log_debug (flux_t *h, const char *fmt, ...)
{
    if (sdexec_debug) {
        va_list ap;

        va_start (ap, fmt);
        flux_vlog (h, LOG_DEBUG, fmt, ap);
        va_end (ap);
    }
}

static struct sdproc *sdproc_lookup_bypid (struct sdexec_ctx *ctx, pid_t pid)
{
    struct sdproc *proc;

    proc = zlistx_first (ctx->procs);
    while (proc) {
        if (sdexec_unit_pid (proc->unit) == pid)
            return proc;
        proc = zlistx_next (ctx->procs);
    }
    return NULL;
}

static struct sdproc *sdproc_lookup_bylabel (struct sdexec_ctx *ctx,
                                             const char *label)
{
    struct sdproc *proc;

    proc = zlistx_first (ctx->procs);
    while (proc) {
        const char *l;
        if (json_unpack (proc->cmd, "{s:s}", "label", &l) == 0
            && streq (l, label))
            return proc;
        proc = zlistx_next (ctx->procs);
    }
    return NULL;
}

static const flux_msg_t *lookup_message_byaux (struct flux_msglist *msglist,
                                               const char *name,
                                               void *value)
{
    const flux_msg_t *m;

    m = flux_msglist_first (msglist);
    while (m) {
        if (flux_msg_aux_get (m, name) == value)
            return m;
        m = flux_msglist_next (msglist);
    }
    return NULL;
}

/* Find the sdproc whose exec request has the same sender as msg and matchtag
 * as specified in the msg matchtag field.
 * N.B. flux_cancel_match() happens to be helpful because RFC 42 subprocess
 * write works like RFC 6 cancel.
 */
static struct sdproc *sdproc_lookup_byclient (struct sdexec_ctx *ctx,
                                              const flux_msg_t *msg)
{
    struct sdproc *proc;

    proc = zlistx_first (ctx->procs);
    while (proc) {
        if (flux_cancel_match (msg, proc->exec_request))
            return proc;
        proc = zlistx_next (ctx->procs);
    }
    return NULL;
}

/* True if this process's exit status is to be collected later with a wait
 * request.  Only a background process started with the waitable flag qualifies;
 * the flag is cleared once the status has been delivered to a waiter.
 */
static bool sdproc_is_waitable (struct sdproc *proc)
{
    return proc->bg && proc->waitable;
}

/* Forget the parked wait request (if any) and clear the waitable flag so the
 * process is no longer retained on the module's behalf.
 */
static void sdproc_clear_waitable (struct sdproc *proc)
{
    proc->waitable = 0;
    flux_msg_decref (proc->waiter);
    proc->waiter = NULL;
}

/* If the process is waitable, complete, and has a parked waiter, respond to the
 * wait request and clear the waitable state.  Otherwise do nothing.  A process
 * is complete either because it finished normally (report exit status plus any
 * retained output) or because reaping hit a terminal error after it had already
 * started (wait_errnum set; report that error).  Mirrors the rexec server's
 * wait_notify().
 */
static void sdproc_wait_notify (struct sdproc *proc)
{
    flux_t *h = proc->ctx->h;

    if (!sdproc_is_waitable (proc) || !proc->waiter)
        return;
    if (proc->wait_errnum) {
        if (flux_respond_error (h,
                                proc->waiter,
                                proc->wait_errnum,
                                proc->wait_error.text) < 0)
            flux_log_error (h, "error responding to wait request");
        sdproc_clear_waitable (proc);
    }
    else if (sdexec_unit_has_finished (proc->unit)) {
        int status = sdexec_unit_wait_status (proc->unit);
        int rc;

        if (proc->retained_output
            && json_array_size (proc->retained_output) > 0)
            rc = flux_respond_pack (h,
                                    proc->waiter,
                                    "{s:i s:O}",
                                    "status", status,
                                    "output", proc->retained_output);
        else
            rc = flux_respond_pack (h,
                                    proc->waiter,
                                    "{s:i}",
                                    "status", status);
        if (rc < 0)
            flux_log_error (h, "error responding to wait request");
        sdproc_clear_waitable (proc);
    }
}

/* Return a short display name for a background process for use in log
 * messages: the subprocess label if the client set one, otherwise the
 * basename of argv[0], otherwise a label sdexec made up for it, otherwise
 * the unit name.
 */
static const char *sdproc_logname (struct sdproc *proc)
{
    const char *label;
    const char *arg0;

    if (!proc->label_generated
        && json_unpack (proc->cmd, "{s:s}", "label", &label) == 0)
        return label;
    if (json_unpack (proc->cmd, "{s:[s]}", "cmdline", &arg0) == 0)
        return basename_simple (arg0);
    if (json_unpack (proc->cmd, "{s:s}", "label", &label) == 0)
        return label;
    return sdexec_unit_name (proc->unit);
}

/* Format "name[pid]" for log messages, or just "name" if the pid is not
 * known (e.g. a recovered unit that systemd has already collected).
 */
static const char *sdproc_logid (struct sdproc *proc, char *buf, size_t size)
{
    pid_t pid = sdexec_unit_pid (proc->unit);

    if (pid > 0)
        snprintf (buf, size, "%s[%d]", sdproc_logname (proc), (int)pid);
    else
        snprintf (buf, size, "%s", sdproc_logname (proc));
    return buf;
}

/* Respond to the exec request with an error and remove the process.
 * A background process that has already received its single "started" response
 * (proc->request_done) is beyond the point where the client expects further
 * responses, so only the removal is performed in that case.  This lets the
 * shared "unit fully reaped" logic in finalize_exec_request_if_done() clean up
 * both foreground and background processes without a separate code path.
 *
 * There is one exception: a waitable background process whose client already
 * received "started" (started_response_sent) must survive an error so a later
 * wait request can report it - returning ESRCH after a successful exec_bg
 * would be wrong.  The terminal error is recorded and handed to a parked waiter
 * (or the process is retained until one arrives) instead of being destroyed.
 * An error before "started" fails the exec_bg request itself, so that process
 * is destroyed normally (it was never successfully waitable).
 */
static void exec_respond_error (struct sdproc *proc,
                                int errnum,
                                const char *errstr)
{
    struct sdexec_ctx *ctx = proc->ctx;

    if (!proc->request_done) {
        if (flux_respond_error (ctx->h, proc->exec_request, errnum, errstr) < 0)
            flux_log_error (ctx->h, "error responding to exec request");
        proc->request_done = 1;
    }
    /* The client detached after its single "started" response and cannot be
     * sent this error.  ENODATA is the clean-completion sentinel (not a
     * failure); anything else is a real error that would otherwise be lost, so
     * record it in the broker log.  A waitable process additionally reports it
     * via a wait request below.  wait_errnum guards against re-logging: a
     * retained waitable process is revisited on every subsequent unit event
     * (e.g. a SIGKILL-timeout unit that lingers in an error state), and its
     * terminal error has already been logged and recorded on the first pass.
     */
    else if (errnum != ENODATA && !proc->wait_errnum) {
        char id[128];
        flux_log (ctx->h,
                  LOG_ERR,
                  "%s: %s",
                  sdproc_logid (proc, id, sizeof (id)),
                  errstr && *errstr ? errstr : strerror (errnum));
    }
    if (proc->started_response_sent && sdproc_is_waitable (proc)) {
        proc->wait_errnum = errnum ? errnum : EIO;
        errprintf (&proc->wait_error, "%s", errstr ? errstr : "");
        sdproc_wait_notify (proc); // deliver to a parked waiter if present
        if (sdproc_is_waitable (proc))
            return; // no waiter yet: keep retained until one arrives
    }
    zlistx_delete (ctx->procs, proc->list_handle); // destroys proc too
}

/* True if the exec request is still expecting streaming responses (output and
 * a terminating status).  A foreground process always is; a background process
 * receives only a single "started" response and is then detached, so it never
 * is (no attach support yet), nor is a process with no request message.
 */
static bool client_listening (struct sdproc *proc)
{
    return !proc->bg && proc->exec_request != NULL;
}

/* Describe a wait status the way the rexec server logs one.
 */
static const char *status_str (int status, char *buf, size_t size)
{
    if (WIFSIGNALED (status))
        snprintf (buf, size, "Killed by signal %d", WTERMSIG (status));
    else
        snprintf (buf, size, "Exit %d", WEXITSTATUS (status));
    return buf;
}

/* Log a background process's exit status to the broker log (parity with the
 * rexec server's proc_completion_cb()).  A background process's status is not
 * streamed to a client, so this is the only record of its exit for a
 * non-waitable process.
 */
static void sdproc_log_exit (struct sdproc *proc, int status)
{
    char id[128];
    char st[64];

    flux_log (proc->ctx->h,
              LOG_INFO,
              "%s: %s",
              sdproc_logid (proc, id, sizeof (id)),
              status_str (status, st, sizeof (st)));
}

/* Send the streaming response IFF unit cleanup is complete and EOFs have
 * been sent.  Channel EOF and cleanup might(?) complete out of order so
 * call this from unit and channel callbacks.
 */
static void finalize_exec_request_if_done (struct sdproc *proc)
{
    /* A recorded terminal error (wait_errnum) means no further unit events
     * are guaranteed, e.g. the unit is gone, so the inactive.dead gate below
     * may never be satisfied.  Once the error has been delivered to a waiter
     * (waitable cleared), there is nothing left to wait for: tear down now.
     */
    if (proc->wait_errnum && !sdproc_is_waitable (proc)) {
        zlistx_delete (proc->ctx->procs, proc->list_handle);
        return;
    }
    if (proc->stop.timed_out) {
        exec_respond_error (proc,
                            EDEADLK,
                            "SIGKILL timeout, unit may still be active");
    }
    else if (sdexec_unit_state (proc->unit) == STATE_INACTIVE
        && sdexec_unit_substate (proc->unit) == SUBSTATE_DEAD
        && (!proc->out || proc->out_eof_sent)
        && (!proc->err || proc->err_eof_sent)) {

        /* A post-start check failed and the unit was SIGKILLed to clean up.
         * Now that it has been reaped, return the stored error.
         */
        if (proc->errnum) {
            exec_respond_error (proc, proc->errnum, proc->error.text);
        }
        /* If there was an exec error, fail with ENOENT.
         * N.B. we have no way of discerning which exec(2) error occurred,
         * so guess ENOENT.  It could actually be EPERM, for example.
         */
        else if (sdexec_unit_has_failed (proc->unit)) {
            flux_error_t error;
            errprintf (&error,
                       "unit process could not be started (systemd error %d)",
                       sdexec_unit_systemd_error (proc->unit));
            exec_respond_error (proc, ENOENT, error.text);
        }
        else if (!proc->started_response_sent) {
            exec_respond_error (proc,
                                EINVAL,
                                "Internal error: unfailed inactive.dead unit"
                                " never received ExecMainPID property");
        }
        else if (!proc->finished_response_sent) {
            exec_respond_error (proc,
                                EINVAL,
                                "Internal error: unfailed inactive.dead unit"
                                " never received ExecMainCode and"
                                " ExecMainStatus properties.");
        }
        /* The unit was reaped cleanly.  A waitable background process delivers
         * its exit status (and any retained output) via a wait request: if a
         * client is already waiting, respond now and remove the process; if
         * not, retain it in ctx->procs until a wait request arrives or the
         * module unloads.  All other processes are torn down here.
         */
        else if (sdproc_is_waitable (proc)) {
            sdproc_wait_notify (proc);
            if (sdproc_is_waitable (proc))
                return; // no waiter yet: keep retained
            zlistx_delete (proc->ctx->procs, proc->list_handle);
        }
        else
            exec_respond_error (proc, ENODATA, NULL);
    }
}

static void stop_timer_start (struct stop_timer *stop,
                              enum stop_timer_state state)
{
    if (stop->timeout_sec < 0)
        return; // stop timer is disabled
    stop->state = state;
    flux_timer_watcher_reset (stop->timer, (double)stop->timeout_sec, 0.);
    flux_watcher_start (stop->timer);
}

static void stop_timer_cb (flux_reactor_t *r,
                           flux_watcher_t *w,
                           int revents,
                           void *arg)
{
    struct sdproc *proc = arg;

    switch (proc->stop.state) {
        case STOP_TIMER_SIGKILL:
            sdexec_log_debug (proc->ctx->h,
                              "%s: killing after %ds stop timeout",
                              sdexec_unit_name (proc->unit),
                              proc->stop.timeout_sec);
            flux_future_t *f = NULL;
            f = sdexec_kill_unit (proc->ctx->h,
                                  proc->ctx->rank,
                                  sdexec_unit_name (proc->unit),
                                  "main",
                                  proc->stop.kill_signal);
            flux_future_destroy (f);
            stop_timer_start (&proc->stop, STOP_TIMER_ABANDON);
            break;
        case STOP_TIMER_ABANDON:
            sdexec_log_debug (proc->ctx->h,
                              "%s: abandoning after %ds stop timeout",
                              sdexec_unit_name (proc->unit),
                              proc->stop.timeout_sec * 2);
            proc->stop.timed_out = true;
            finalize_exec_request_if_done (proc); // destroys proc
            break;
        case STOP_TIMER_OFF:
            break;
    }
}

static void stop_continuation (flux_future_t *f, void *arg)
{
    struct sdproc *proc = arg;

    if (flux_rpc_get (f, NULL) < 0) {
        flux_log (proc->ctx->h,
                  LOG_ERR,
                  "stop %s: %s",
                  sdexec_unit_name (proc->unit),
                  future_strerror (f, errno));
    }
}

static void reset_continuation (flux_future_t *f, void *arg)
{
    struct sdproc *proc = arg;

    if (flux_rpc_get (f, NULL) < 0) {
        flux_log (proc->ctx->h,
                  LOG_ERR,
                  "reset-failed %s: %s",
                  sdexec_unit_name (proc->unit),
                  future_strerror (f, errno));
    }
}

/* Verify that cpuset.cpus in the unit's cgroup matches
 * the expected AllowedCPUs idset. Returns 0 on success, -1 with errp set
 * if the constraint was not applied (controller not delegated, or mismatch).
 */
static int sdproc_check_allowed_cpus (struct sdproc *proc, flux_error_t *errp)
{
    struct cgroup_info cg;
    char *cpuset;
    FILE *fp;
    const char *fpath;
    struct idset *expected = NULL;
    struct idset *actual = NULL;
    int rc = -1;

    /* 2048 bytes easily fits worst-case cpu_list on a system with 1000 cores */
    char line[2048];

    if (cgroup_info_init_pid (&cg, sdexec_unit_pid (proc->unit)) < 0) {
        errprintf (errp,
                   "AllowedCPUs: cannot read cgroup for pid %d: %s",
                   (int)sdexec_unit_pid (proc->unit),
                   strerror (errno));
        return -1;
    }
    if (!(fpath = cgroup_path_to (&cg, "cpuset.cpus"))) {
        errprintf (errp, "AllowedCPUs: cgroup path too long");
        return -1;
    }
    if (!(fp = fopen (fpath, "r"))) {
        errprintf (errp,
                   "AllowedCPUs not enforced: cpuset.cpus unavailable "
                   "(is cpuset controller delegated to the user instance?)");
        return -1;
    }
    if (!fgets (line, sizeof (line), fp)) {
        errprintf (errp,
                   "AllowedCPUs: failed to read cpuset.cpus: %s",
                   strerror (errno));
        fclose (fp);
        return -1;
    }
    fclose (fp);
    cpuset = strstrip (line);

    if (!(expected = idset_decode (proc->expected_cpus))
        || !(actual = idset_decode (cpuset))) {
        errprintf (errp, "AllowedCPUs: failed to parse cpuset");
        goto done;
    }
    if (!idset_equal (expected, actual)) {
        errprintf (errp,
                   "AllowedCPUs not enforced: expected %s got %s "
                   "(is cpuset controller delegated to the user instance?)",
                   proc->expected_cpus,
                   cpuset);
        goto done;
    }
    rc = 0;
done:
    idset_destroy (expected);
    idset_destroy (actual);
    return rc;
}

/* Run post-start checks once the unit has entered the running state.
 * Returns 0 if all checks pass, -1 with errp set if any check fails.
 * Add new post-start checks here (e.g. sdproc_check_allowed_devices()).
 */
static int sdproc_post_start_checks (struct sdproc *proc, flux_error_t *errp)
{
    if (proc->expected_cpus) {
        if (sdproc_check_allowed_cpus (proc, errp) < 0)
            return -1;
    }
    return 0;
}

/* Advance proc->unit through the response protocol after its state has been
 * updated (from a PropertiesChanged signal or a GetAll snapshot) and send
 * exec responses as needed.  The caller is responsible for calling
 * finalize_exec_request_if_done() afterward in case this was the last thing
 * the exec request was waiting for.  This is shared by
 * property_changed_continuation (live units) and the startup sweep
 * (recovered units).
 */
static void sdproc_advance_state (struct sdproc *proc)
{
    flux_t *h = proc->ctx->h;

    sdexec_log_debug (h,
                      "%s: %s.%s",
                      sdexec_unit_name (proc->unit),
                      sdexec_statetostr (sdexec_unit_state (proc->unit)),
                      sdexec_substatetostr (sdexec_unit_substate (proc->unit)));

    /* The started response must be the first response to an exec request,
     * so channel output may begin after this.
     * If there is an exec error, "started" should not be sent.
     */
    if (!proc->started_response_sent && !proc->errnum) {
        if (sdexec_unit_has_started (proc->unit)) {
            flux_error_t check_error;
            if (sdproc_post_start_checks (proc, &check_error) < 0) {
                flux_future_t *f2;
                flux_log (h,
                          LOG_ERR,
                          "%s: post-start check failed: %s",
                          sdexec_unit_name (proc->unit),
                          check_error.text);
                /* The unit has already started, so we cannot simply respond
                 * with an error and destroy the sdproc - that would leak the
                 * running transient unit. Instead, record the error, SIGKILL
                 * the unit, and start channel output so streams reach EOF.
                 * The stored error is returned by
                 * finalize_exec_request_if_done() once the unit has been
                 * reaped (failed -> reset-failed -> inactive.dead), the same
                 * way disconnect_cb() relies on normal cleanup.
                 */
                proc->error = check_error;
                proc->errnum = EIO;
                if ((f2 = sdexec_kill_unit (h,
                                            proc->ctx->rank,
                                            sdexec_unit_name (proc->unit),
                                            "main",
                                            SIGKILL)))
                    flux_future_destroy (f2);
                else
                    flux_log_error (h, "error killing unit after failed check");
                sdexec_channel_start_output (proc->out);
                sdexec_channel_start_output (proc->err);
                return;
            }
            if (flux_respond_pack (h,
                                   proc->exec_request,
                                   "{s:s s:i}",
                                   "type", "started",
                                   "pid", sdexec_unit_pid (proc->unit)) < 0)
                flux_log_error (h, "error responding to exec request");
            proc->started_response_sent = 1;
            /* "started" is the single response to a background request, so no
             * further responses may be sent on proc->exec_request after this.
             */
            if (proc->bg)
                proc->request_done = 1;
            sdexec_channel_start_output (proc->out);
            sdexec_channel_start_output (proc->err);
        }
    }
    /* Process completion is handled once, when wait status becomes available.
     * If there was an exec error, completion is not reported here (the stored
     * error is returned later).  A foreground client is sent a "finished"
     * response; a background process does not stream one, but its exit status
     * is logged to the broker log for parity with the rexec server (and, if
     * waitable, delivered later via a wait request).  finished_response_sent
     * records that completion has been handled in either case.
     */
    if (!proc->finished_response_sent && !proc->errnum) {
        if (sdexec_unit_has_finished (proc->unit)) {
            int status = sdexec_unit_wait_status (proc->unit);
            if (client_listening (proc)) {
                if (flux_respond_pack (h,
                                       proc->exec_request,
                                       "{s:s s:i}",
                                       "type", "finished",
                                       "status", status) < 0)
                    flux_log_error (h, "error responding to exec request");
            }
            else
                sdproc_log_exit (proc, status);
            proc->finished_response_sent = 1;
        }
    }
    /* If the unit reaches active.exited call StopUnit to cause stdout
     * and stderr to reach eof, and the unit to transition to inactive.dead.
     * Normally we wait until the finished response has been sent, but on the
     * post-start check failure path (proc->errnum set) that response is
     * suppressed, so key off the stored error instead to ensure the unit is
     * still reaped rather than left in active.exited.  A background process
     * likewise sends no finished response, so key off proc->bg as well.
     */
    if (sdexec_unit_state (proc->unit) == STATE_ACTIVE
        && sdexec_unit_substate (proc->unit) == SUBSTATE_EXITED
        && (proc->finished_response_sent || proc->errnum || proc->bg)) {

        if (!proc->f_stop) {
            flux_future_t *f2;
            sdexec_log_debug (h, "stop %s", sdexec_unit_name (proc->unit));
            if (!(f2 = sdexec_stop_unit (h,
                                         proc->ctx->rank,
                                         sdexec_unit_name (proc->unit),
                                         "fail"))
                || flux_future_then (f2, -1, stop_continuation, proc) < 0) {
                flux_log_error (h, "error initiating unit stop");
                flux_future_destroy (f2);
                f2 = NULL;
            }
            proc->f_stop = f2;
        }
    }
    /* If the unit reaches deactivating state, start the stop timer.
     * The stop timer is necessary to help imp-shell make progress if the
     * shell has exited but processes remain in the cgroup.  More updates
     * may arrive while the unit is deactivating, so only start it once.
     */
    if (sdexec_unit_state (proc->unit) == STATE_DEACTIVATING
        && proc->stop.state == STOP_TIMER_OFF) {
        stop_timer_start (&proc->stop, STOP_TIMER_SIGKILL);
    }
    /* If the unit reaches failed.failed call ResetFailedUnit to cause stdout
     * and stderr to reach eof, and the unit to transition to inactive.dead.
     * We can land here for both a child failure and an exec failure.
     * Start channel output here in case of the latter so it can be finalized.
     * A unit can also fail after StopUnit was issued above, e.g. when its
     * ExecStopPost command exceeds TimeoutStopUSec, so the reset is tracked
     * separately from the stop rather than being skipped because a stop is
     * already in flight.
     */
    if (sdexec_unit_state (proc->unit) == STATE_FAILED
        && sdexec_unit_substate (proc->unit) == SUBSTATE_FAILED) {

        sdexec_channel_start_output (proc->out);
        sdexec_channel_start_output (proc->err);

        if (!proc->f_reset) {
            flux_future_t *f2;
            sdexec_log_debug (h,
                              "reset-failed %s",
                              sdexec_unit_name (proc->unit));
            if (!(f2 = sdexec_reset_failed_unit (h,
                                                 proc->ctx->rank,
                                                 sdexec_unit_name (proc->unit)))
                || flux_future_then (f2, -1, reset_continuation, proc) < 0) {
                flux_log_error (h, "error initiating unit reset");
                flux_future_destroy (f2);
                f2 = NULL;
            }
            proc->f_reset = f2;
        }
    }
}

/* sdbus.subscribe sent a PropertiesChanged response for a particular unit.
 * Advance the proc->unit state accordingly and send exec responses as needed.
 * call finalize_exec_request_if_done() in case this update is the last thing
 * the exec request was waiting for.
 */
static void property_changed_continuation (flux_future_t *f, void *arg)
{
    struct sdproc *proc = arg;
    json_t *properties;

    if (!(properties = sdexec_property_changed_dict (f))) {
        exec_respond_error (proc, errno, future_strerror (f, errno));
        return;
    }
    if (!sdexec_unit_update (proc->unit, properties)) {
        flux_future_reset (f);
        return;
    }
    sdproc_advance_state (proc);
    flux_future_reset (f);
    /* Conditionally send the final RPC response.
     */
    finalize_exec_request_if_done (proc);
}

/* StartTransientUnit reply does not normally generate a sdexec.exec response,
 * unless it fails.  Streaming responses continue as property change updates
 * are received from sdbus.
 */
static void start_continuation (flux_future_t *f, void *arg)
{
    struct sdproc *proc = arg;
    struct sdexec_ctx *ctx = proc->ctx;

    if (sdexec_start_transient_unit_get (f, NULL) < 0)
        goto error;
    /* Now that systemd has acknowledged the StartTransientUnit request, close
     * the systemd end of any channel(s).  The assumption is that systemd has
     * received its fd and has already called dup(2) on it.
     */
    sdexec_channel_close_fd (proc->in);
    sdexec_channel_close_fd (proc->out);
    sdexec_channel_close_fd (proc->err);
    /* Now that stdin is ready, re-queue any messages write_cb() left in
     * proc->write_requests.  Push these messages to the front of the flux_t
     * queue so that they come before unprocessed writes, if any.
     */
    if (proc->write_requests) {
        const flux_msg_t *request;
        while ((request = flux_msglist_pop (proc->write_requests))) {
            int rc = flux_requeue (ctx->h, request, FLUX_RQ_HEAD);
            flux_msg_decref (request);
            if (rc < 0) {
                flux_log_error (ctx->h, "error requeuing early sdexec.write");
                break;
            }
        }
    }
    return;
error:
    exec_respond_error (proc, errno, future_strerror (f, errno));
}

/* Log an error receiving data from unit stdout or stderr.  channel_cb will
 * be called with an EOF after this callback returns.
 */
static void cherror_cb (struct channel *ch, flux_error_t *error, void *arg)
{
    struct sdproc *proc = arg;
    flux_t *h = proc->ctx->h;

    flux_log (h, LOG_ERR, "%s: %s", sdexec_channel_get_name (ch), error->text);
}

/* Retain up to RETAINED_OUTPUT_MAX bytes of a waitable background process's
 * most recent output for return in the wait response, dropping the oldest io
 * objects first once the cap is exceeded (but always keeping at least one so a
 * single oversized record is retained whole).  A best effort operation: on
 * failure the output is simply not retained.  Mirrors the rexec server's
 * proc_retain_output(), but retains the already-encoded io object by reference
 * rather than re-encoding.
 */
static void proc_retain_output (struct sdproc *proc, json_t *io, int len)
{
    if (!proc->retained_output && !(proc->retained_output = json_array ()))
        return;
    if (json_array_append (proc->retained_output, io) < 0)
        return;
    proc->retained_bytes += len;

    while (proc->retained_bytes > RETAINED_OUTPUT_MAX
           && json_array_size (proc->retained_output) > 1) {
        json_t *old = json_array_get (proc->retained_output, 0);
        int oldlen = 0;
        if (iodecode (old, NULL, NULL, NULL, &oldlen, NULL) == 0)
            proc->retained_bytes -= oldlen;
        json_array_remove (proc->retained_output, 0);
    }
}

/* A background process's output is not streamed to a client (there is no
 * attach support yet).  Instead, log each line to the broker log so the log is
 * a complete record of the process's output (parity with the rexec server),
 * and, if the process is waitable, retain a bounded tail for the wait response.
 */
static void log_background_output (struct sdproc *proc, json_t *io)
{
    flux_t *h = proc->ctx->h;
    const char *stream;
    char *data = NULL;
    int len = 0;

    if (iodecode (io, &stream, NULL, &data, &len, NULL) < 0)
        return;
    if (len > 0) {
        int loglen = len;
        if (data[loglen - 1] == '\n') // trim trailing newline for readability
            loglen--;
        flux_log (h,
                  streq (stream, "stderr") ? LOG_ERR : LOG_INFO,
                  "%s[%d]: %.*s",
                  sdproc_logname (proc),
                  (int)sdexec_unit_pid (proc->unit),
                  loglen,
                  data);
        if (sdproc_is_waitable (proc))
            proc_retain_output (proc, io, len);
    }
    free (data);
}

/* Receive some data from unit stdout or stderr and forward it as an
 * exec response.  In case this was the last thing the exec request was
 * waiting to receive (e.g. a final EOF), call finalize_exec_request_if_done()
 * to take care of that if needed.
 */
static void channel_cb (struct channel *ch, json_t *io, void *arg)
{
    struct sdproc *proc = arg;
    flux_t *h = proc->ctx->h;

    if (client_listening (proc)) {
        if (flux_respond_pack (h,
                               proc->exec_request,
                               "{s:s s:i s:O}",
                               "type", "output",
                               "pid", sdexec_unit_pid (proc->unit),
                               "io", io) < 0)
            flux_log_error (h, "error responding to exec request");
    }
    else
        log_background_output (proc, io);

    const char *stream;
    bool eof;
    if (iodecode (io, &stream, NULL, NULL, NULL, &eof) == 0 && eof == true) {
        if (streq (stream, "stdout"))
            proc->out_eof_sent = true;
        else if (streq (stream, "stderr"))
            proc->err_eof_sent = true;
    }
    finalize_exec_request_if_done (proc);
}

/* An sdproc is owned by ctx->procs, so this is typically reached when the
 * proc is removed from that list, e.g. after unit reaping is complete and the
 * exec client has been sent ENODATA or another error response.  This ends the
 * sdbus.subscribe request for property updates on this unit.  The subscribe
 * future is destroyed here; we do not wait for the ENODATA response.
 */
static void sdproc_destroy (struct sdproc *proc)
{
    if (proc) {
        int saved_errno = errno;
        /* The record is the durable copy of this process's existence and
         * status.  It is removed when the process is torn down, with two
         * exceptions: a waitable process that still has a status to deliver
         * is torn down only at module unload, and must survive it for the
         * next instance to re-adopt; and the unload path tears down every
         * proc, including running ones whose status has yet to be recorded.
         * So remove the record only when the module is not unloading.
         */
        if (proc->ctx->record_dir
            && proc->record_written
            && !proc->ctx->unloading
            && sdexec_record_remove (proc->ctx->record_dir,
                                     sdexec_unit_name (proc->unit)) < 0)
            flux_log_error (proc->ctx->h,
                            "error removing record for %s",
                            sdexec_unit_name (proc->unit));
        sdexec_channel_destroy (proc->in);
        sdexec_channel_destroy (proc->out);
        sdexec_channel_destroy (proc->err);
        if (proc->f_watch) {
            flux_future_t *f;
            sdexec_log_debug (proc->ctx->h,
                              "unwatch %s",
                              sdexec_unit_name (proc->unit));
            f = flux_rpc_pack (proc->ctx->h,
                               "sdbus.subscribe-cancel",
                               proc->ctx->rank,
                               FLUX_RPC_NORESPONSE,
                               "{s:i}",
                               "matchtag",
                               flux_rpc_get_matchtag (proc->f_watch));
            flux_future_destroy (f);
            flux_future_destroy (proc->f_watch);
        }
        flux_future_destroy (proc->f_map);
        flux_future_destroy (proc->f_start);
        flux_future_destroy (proc->f_stop);
        flux_future_destroy (proc->f_reset);
        sdexec_unit_destroy (proc->unit);
        flux_watcher_destroy (proc->stop.timer);
        json_decref (proc->cmd);
        json_decref (proc->retained_output);
        flux_msglist_destroy (proc->write_requests);
        flux_msg_decref (proc->exec_request);
        flux_msg_decref (proc->waiter);
        free (proc->expected_cpus);
        free (proc);
        errno = saved_errno;
    }
}

// zlistx_destructor_fn footprint
static void sdproc_destructor (void **item)
{
    if (item) {
        sdproc_destroy (*item);
        *item = NULL;
    }
}

/* Unset key 'k' in the dictionary named 'name'.
 */
static void unset_dict (json_t *o, const char *name, const char *k)
{
    json_t *dict;
    if ((dict = json_object_get (o, name)))
        json_object_del (dict, k);
}

/* Set a key 'k', value 'v' pair in the dictionary named 'name'.
 * The dictionary is created if it does not exist.
 * If key is already set, the previous value is overwritten.
 */
static int set_dict (json_t *o,
                     const char *name,
                     const char *k,
                     const char *v)
{
    json_t *dict;
    json_t *vo;

    if (!(dict = json_object_get (o, name))) {
        if (!(dict = json_object ())
            || json_object_set_new (o, name, dict) < 0) {
            // jansson decrefs the new object on failure
            goto nomem;
        }
    }
    if (!(vo = json_string (v))
        || json_object_set_new (dict, k, vo) < 0) {
        // jansson decrefs the new object on failure
        goto nomem;
    }
    return 0;
nomem:
    errno = ENOMEM;
    return -1;
}

/* Look up key 'k' in dictionary named 'name' and assign value to 'vp'.
 */
static int get_dict (json_t *o,
                     const char *name,
                     const char *k,
                     const char **vp)
{
    const char *v;
    if (json_unpack (o, "{s:{s:s}}", name, k, &v) < 0) {
        errno = ENOENT;
        return -1;
    }
    *vp = v;
    return 0;
}

static int get_dict_int (json_t *o,
                         const char *name,
                         const char *k,
                         int *vp)
{
    const char *v;
    if (get_dict (o, name, k, &v) < 0)
        return -1;

    char *endptr;
    errno = 0;
    int i = strtol (v, &endptr, 10);
    if (errno != 0 || *endptr != '\0') {
        errno = EINVAL;
        return -1;
    }
    *vp = i;
    return 0;
}

static int get_stream_bufsize (json_t *cmd,
                               const char *stream,
                               size_t *vp)
{
    char key[64];
    const char *val;
    uint64_t result;

    snprintf (key, sizeof (key), "%s_BUFSIZE", stream);
    if (get_dict (cmd, "opts", key, &val) < 0) {
        *vp = 0;
        return 0;
    }
    if (parse_size (val, &result) < 0 || result > SIZE_MAX)
        return -1;
    *vp = result;
    return 0;
}

static int get_stream_line_buffer (json_t *cmd,
                                   const char *stream,
                                   bool *vp,
                                   bool default_value)
{
    char key[64];
    const char *val;

    snprintf (key, sizeof (key), "%s_LINE_BUFFER", stream);
    if (get_dict (cmd, "opts", key, &val) < 0) {
        *vp = default_value;
        return 0;
    }
    if (!strcasecmp (val, "false"))
        *vp = false;
    else if (!strcasecmp (val, "true"))
        *vp = true;
    else
        return -1;
    return 0;
}

static struct channel *create_out_channel (flux_t *h,
                                           json_t *cmd,
                                           const char *stream,
                                           void *arg)
{
    bool linebuf;
    size_t bufsize;

    if (get_stream_line_buffer (cmd, stream, &linebuf, true) < 0
        || get_stream_bufsize (cmd, stream, &bufsize) < 0)
        return NULL;
    return sdexec_channel_create_output (h,
                                         stream,
                                         bufsize,
                                         linebuf ? CHANNEL_LINEBUF : 0,
                                         channel_cb,
                                         cherror_cb,
                                         arg);
}

static struct sdproc *sdproc_create (struct sdexec_ctx *ctx,
                                     json_t *cmd,
                                     int flags,
                                     bool background)
{
    struct sdproc *proc;
    const int valid_flags = SUBPROCESS_REXEC_STDOUT
        | SUBPROCESS_REXEC_STDERR
        | SUBPROCESS_REXEC_CHANNEL;
    const char *name;
    char *tmp = NULL;
    int rc;
    flux_reactor_t *reactor = flux_get_reactor (ctx->h);

    if ((flags & ~valid_flags) != 0) {
        errno = EINVAL;
        return NULL;
    }
    if (!(proc = calloc (1, sizeof (*proc))))
        return NULL;
    proc->ctx = ctx;
    proc->flags = flags;
    proc->bg = background;
    if (!(proc->stop.timer = flux_timer_watcher_create (reactor,
                                                        0,
                                                        0,
                                                        stop_timer_cb,
                                                        proc)))
        goto error;
    if (!(proc->cmd = json_deep_copy (cmd))) {
        errno = ENOMEM;
        goto error;
    }
    /* Enable the stop timer by setting the SDEXEC_STOP_TIMER_SEC option to
     * a value in seconds.  The stop timer is disabled by default.
     * sOptionally set SDEXEC_STOP_TIMER_SIGNAL to a numerical signal
     * value to use instead of SIGKILL.
     */
    if (get_dict_int (proc->cmd,
                      "opts",
                      "SDEXEC_STOP_TIMER_SEC",
                      &proc->stop.timeout_sec) < 0)
        proc->stop.timeout_sec = default_stop_timeout_sec;
    if (get_dict_int (proc->cmd,
                      "opts",
                      "SDEXEC_STOP_TIMER_SIGNAL",
                      &proc->stop.kill_signal) < 0)
        proc->stop.kill_signal = SIGKILL;
    /* Set SDEXEC_NAME for sdexec_start_transient_unit().
     * Precedence: an explicit SDEXEC_NAME option wins and is used verbatim;
     * otherwise the name is built from the subprocess label so that it can be
     * mapped back to the label job-exec uses to look up and recover the unit.
     * A client that sets no label gets a truncated uuid as its label, so the
     * process has the same label before and after a restart (the record
     * carries it, and recovery finds it there).  Such a label is marked as
     * generated so logs still name the process by its command.
     *
     * The instance name is appended, so a unit created by this instance is
     * "<label>:<instance>.service".  Since the systemd user instance is
     * shared by every Flux instance running as this user, the suffix keeps
     * names from colliding and gives a glob (":<instance>.service") that
     * matches this instance's units and no others.
     *
     * The broker rank is included when this node hosts more than one
     * broker, since those brokers share a systemd user instance and their
     * labels do not (a label need only be unique within one sdexec).  It
     * goes after the colon, with the instance name, so that the first
     * colon always ends the label.
     */
    if (get_dict (proc->cmd, "opts", "SDEXEC_NAME", &name) < 0) {
        uuid_t uuid;
        char uuid_str[UUID_STR_LEN];
        const char *label;

        if (json_unpack (proc->cmd, "{s:s}", "label", &label) < 0) {
            json_t *o;

            uuid_generate (uuid);
            uuid_unparse (uuid, uuid_str);
            uuid_str[13] = '\0'; // plenty of uniqueness
            if (!(o = json_string (uuid_str))
                || json_object_set_new (proc->cmd, "label", o) < 0) {
                errno = ENOMEM;
                goto error;
            }
            label = uuid_str;
            proc->label_generated = 1;
        }
        if (ctx->append_rank) {
            rc = asprintf (&tmp,
                           "%s:%lu-%s.service",
                           label,
                           (unsigned long)ctx->rank,
                           ctx->instance_name);
        }
        else
            rc = asprintf (&tmp, "%s:%s.service", label, ctx->instance_name);
        if (rc < 0 || set_dict (proc->cmd, "opts", "SDEXEC_NAME", tmp) < 0)
            goto error;
        name = tmp;
    }
    /* Provide a default Description for systemctl status readers, unless
     * the client set one with SDEXEC_PROP_Description.  An SDEXEC_NAME unit
     * may have no label; fall back to the unit name in that case.
     */
    const char *dval;

    if (get_dict (proc->cmd, "opts", "SDEXEC_PROP_Description", &dval) < 0) {
        const char *dlabel;
        char *desc;

        if (json_unpack (proc->cmd, "{s:s}", "label", &dlabel) < 0)
            dlabel = name;
        if (asprintf (&desc,
                      "Flux subprocess %s of instance %s",
                      dlabel,
                      ctx->instance_name) < 0)
            goto error;
        if (set_dict (proc->cmd,
                      "opts",
                      "SDEXEC_PROP_Description",
                      desc) < 0) {
            ERRNO_SAFE_WRAP (free, desc);
            goto error;
        }
        free (desc);
    }
    if (!(proc->unit = sdexec_unit_create (name)))
        goto error;
    /* Ensure that FLUX_URI refers to the local broker.
     * Ensure systemd variables refer to the local systemd.
     */
    if (set_dict (proc->cmd, "env", "FLUX_URI", ctx->local_uri) < 0)
        goto error;
    unset_dict (proc->cmd, "env", "NOTIFY_SOCKET");
    unset_dict (proc->cmd, "env", "INVOCATION_ID");
    /* Create channels for stdio.
     * A background process has no stdin channel: per RFC 42 its standard input
     * is at end-of-file.  With no channel the StandardInputFileDescriptor
     * property is left unset and systemd applies its default (null), so reads
     * return EOF.  Its stdout and stderr are always captured (regardless of the
     * STDOUT and STDERR flags, which only gate streaming to a client) so the
     * output can be logged to the broker log and, if the process is waitable,
     * retained for the wait response.
     * A foreground process has a stdin channel and captures stdout/stderr only
     * as selected by the STDOUT and STDERR flags for streaming to the client.
     */
    if (background) {
        if (!(proc->out = create_out_channel (ctx->h,
                                              proc->cmd,
                                              "stdout",
                                              proc))
            || !(proc->err = create_out_channel (ctx->h,
                                                 proc->cmd,
                                                 "stderr",
                                                 proc)))
            goto error;
    }
    else {
        if (!(proc->in = sdexec_channel_create_input (ctx->h, "stdin")))
            goto error;
        if ((flags & SUBPROCESS_REXEC_STDOUT)) {
            if (!(proc->out = create_out_channel (ctx->h,
                                                  proc->cmd,
                                                  "stdout",
                                                  proc)))
                goto error;
        }
        if ((flags & SUBPROCESS_REXEC_STDERR)) {
            if (!(proc->err = create_out_channel (ctx->h,
                                                  proc->cmd,
                                                  "stderr",
                                                  proc)))
                goto error;
        }
    }
    free (tmp);
    return proc;
error:
    ERRNO_SAFE_WRAP (free, tmp);
    sdproc_destroy (proc);
    return NULL;
}

/*  Capture AllowedCPUs from the map response for post-start verification.
 */
static int sdproc_set_allowed_cpus (struct sdproc *proc, json_t *map)
{
    const char *allowed_cpus;

    /* SDEXEC_TEST_EXPECTED_CPUS overrides the expected CPU idset used by the
     * post-start AllowedCPUs check.  Only available when sdexec-debug is true
     * so it cannot be set in production.  Used by the test suite to inject a
     * deliberate mismatch and verify that constraint failures are detected.
     */
    if (sdexec_debug
        && get_dict (proc->cmd,
                     "opts",
                     "SDEXEC_TEST_EXPECTED_CPUS",
                     &allowed_cpus) == 0) {
        if (!(proc->expected_cpus = strdup (allowed_cpus)))
            return -1;
        return 0;
    }
    else if (json_unpack (map, "{s:s}", "AllowedCPUs", &allowed_cpus) == 0) {
        if (!(proc->expected_cpus = strdup (allowed_cpus)))
            return -1;
    }
    return 0;
}

static int sdproc_apply_property_map (struct sdproc *proc, json_t *map)
{
    int rc = -1;
    const char *key;
    json_t *value;

    json_object_foreach (map, key, value) {
        char name[64];
        if (!json_is_string (value)) {
            flux_log (proc->ctx->h,
                      LOG_ERR,
                      "%s value is not a string",
                      key);
            goto out;
        }
        if (snprintf (name,
                      sizeof (name),
                      "SDEXEC_PROP_%s", key) >= sizeof (name)
            || set_dict (proc->cmd,
                         "opts",
                         name,
                         json_string_value (value)) < 0) {
            flux_log (proc->ctx->h,
                      LOG_ERR,
                      "Failed to set %s to %s",
                      key,
                      json_string_value (value));
            goto out;
        }
    }
    return sdproc_set_allowed_cpus (proc, map);
out:
    return rc;
}

/* Write the durable record for proc's unit and arrange for systemd to
 * append its exit status (see record.h).  The record carries what a later
 * instance of this module needs to re-adopt the unit after a restart: the
 * label it is looked up by, the command line for logs and ps, the bg and
 * waitable flags that decide whether its status must be kept for a wait,
 * and the stop timer settings that would otherwise be lost (the systemd
 * side of the unit does not retain them).  The exit status is appended by
 * the unit's ExecStopPost command, which systemd runs as the unit's user
 * with SERVICE_RESULT, EXIT_CODE and EXIT_STATUS in its environment in
 * every terminal case, including a Type=notify unit that has sent
 * STOPPING=1 and then exits 0, which systemd otherwise garbage collects
 * along with its status.  Must be called before the unit is started.
 */
static int sdproc_record_write (struct sdproc *proc, const char **errstrp)
{
    struct sdexec_ctx *ctx = proc->ctx;
    const char *name = sdexec_unit_name (proc->unit);
    json_t *cmdline = NULL;
    const char *label = NULL;
    json_t *o = NULL;
    json_t *stoppost = NULL;
    char *stoppost_str = NULL;
    int rc = -1;

    if (!ctx->record_dir)
        return 0;
    (void)json_unpack (proc->cmd, "{s:o}", "cmdline", &cmdline);
    (void)json_unpack (proc->cmd, "{s:s}", "label", &label);
    if (!(o = json_pack ("{s:s* s:O? s:b s:b s:b s:i s:i}",
                         "label", label,
                         "cmdline", cmdline,
                         "label_generated", proc->label_generated,
                         "bg", proc->bg,
                         "waitable", proc->waitable,
                         "stop_timer_sec", proc->stop.timeout_sec,
                         "stop_timer_signal", proc->stop.kill_signal))
        || !(stoppost = sdexec_record_execstoppost (ctx->record_dir, name))
        || !(stoppost_str = json_dumps (stoppost, JSON_COMPACT))) {
        errno = ENOMEM;
        *errstrp = "error building unit record";
        goto done;
    }
    if (set_dict (proc->cmd,
                  "opts",
                  "SDEXEC_PROP_ExecStopPost",
                  stoppost_str) < 0) {
        *errstrp = "error setting ExecStopPost";
        goto done;
    }
    if (sdexec_record_write (ctx->record_dir, name, o) < 0) {
        *errstrp = "error writing unit record";
        goto done;
    }
    proc->record_written = 1;
    rc = 0;
done:
    ERRNO_SAFE_WRAP (free, stoppost_str);
    ERRNO_SAFE_WRAP (json_decref, stoppost);
    ERRNO_SAFE_WRAP (json_decref, o);
    return rc;
}

/* Subscribe to PropertiesChanged signals for proc's unit so that unit state
 * transitions drive the response protocol.  Used both when starting a unit and
 * when recovering one that a previous instance of this module started.
 */
static int sdproc_start_watch (struct sdproc *proc, const char **errstrp)
{
    flux_t *h = proc->ctx->h;
    const char *unit_path = sdexec_unit_path (proc->unit);

    sdexec_log_debug (h, "watch %s", sdexec_unit_name (proc->unit));
    if (!(proc->f_watch = sdexec_property_changed (h,
                                                   "sdbus",
                                                   proc->ctx->rank,
                                                   unit_path))
        || flux_future_then (proc->f_watch,
                             -1,
                             property_changed_continuation,
                             proc) < 0) {
        if (errstrp)
            *errstrp = "sdbus watch operation failed";
        return -1;
    }
    return 0;
}

/*
 * Resource mapping is complete. Set systemd properties as encoded by
 * key in the response payload, then start the transient unit.
 */
static void map_continuation (flux_future_t *f, void *arg)
{
    flux_t *h = flux_future_get_flux (f);
    struct sdproc *proc = arg;
    struct sdexec_ctx *ctx = proc->ctx;
    json_t *map;
    flux_error_t error;
    const char *errstr = NULL;

    /* Unpack and apply any systemd properties from map response:
     */
    if (flux_rpc_get_unpack (f, "o", &map) < 0) {
        flux_log (ctx->h,
                  LOG_ERR,
                  "sdexec-mapper.lookup: %s", future_strerror (f, errno));
        errstr = "sdexec-mapper.lookup failed";
        goto error;
    }
    if (sdproc_apply_property_map (proc, map) < 0) {
        errstr = "unable to apply systemd properties set in resource map";
        goto error;
    }

    if (sdproc_record_write (proc, &errstr) < 0
        || sdproc_start_watch (proc, &errstr) < 0)
        goto error;

    if (ctx->exec_wrap
        && set_dict (proc->cmd,
                     "opts",
                     "SDEXEC_EXEC_WRAP",
                     sdexec_unit_name (proc->unit)) < 0) {
        errstr = "error setting SDEXEC_EXEC_WRAP";
        goto error;
    }
    sdexec_log_debug (h, "start %s", sdexec_unit_name (proc->unit));
    if (!(proc->f_start = sdexec_start_transient_unit (h,
                                             ctx->rank,
                                             "fail", // mode
                                             proc->cmd,
                                             sdexec_channel_get_fd (proc->in),
                                             sdexec_channel_get_fd (proc->out),
                                             sdexec_channel_get_fd (proc->err),
                                             &error))) {
        errstr = error.text;
        goto error;
    }
    if (flux_future_then (proc->f_start, -1, start_continuation, proc) < 0)
        goto error;
    return;
error:
    exec_respond_error (proc, errno, errstr);
}

/* If SDEXEC_R_LOCAL is set in options then send the contents to
 * sdexec-mapper service, which returns a set of systemd properties to
 * set in order to constrain resources in R_local. If SDEXEC_R_LOCAL
 * is not set, then fulfill with an empty payload.
 */
static flux_future_t *sdexec_request_map (flux_t *h, struct sdproc *proc)
{
    const char *R_local;
    if (get_dict (proc->cmd, "opts", "SDEXEC_R_LOCAL", &R_local) < 0) {
        flux_future_t *f;
        flux_msg_t *msg;

        /* No R_local found. Fulfill future immediately using message with
         * empty payload so continuation code can be the same for RPC vs no
         * RPC case:
         */
        if (!(msg = flux_msg_create (FLUX_MSGTYPE_RESPONSE))
            || flux_msg_pack (msg, "{}") < 0
            || !(f = flux_future_create (NULL, NULL))) {
            flux_msg_destroy (msg);
            return NULL;
        }
        flux_future_set_flux (f, h);
        flux_future_fulfill (f, msg, (flux_free_f) flux_msg_destroy);
        return f;
    }
    return flux_rpc_pack (h,
                          "sdexec-mapper.lookup",
                          FLUX_NODEID_ANY,
                          0,
                          "{s:s}",
                          "R", R_local);
}

static int authorize_request (const flux_msg_t *msg,
                              uint32_t rank,
                              flux_error_t *error)
{
    if (rank != 0 || flux_msg_is_local (msg))
        return 0;
    errprintf (error, "Remote sdexec requests are not allowed on rank 0");
    errno = EPERM;
    return -1;
}

/* Until the startup sweep has finished (see sweep_start()), the process
 * table is not authoritative: a wait or kill could draw a false ESRCH for
 * a unit the sweep has yet to re-adopt, a list would be incomplete, and a
 * new unit started now could be mistaken for a leftover by the sweep.  So
 * every request that reads or changes the process table is held, in
 * arrival order, and requeued when the sweep finishes.  Return true if
 * 'msg' was held (or failed), in which case the handler returns at once.
 */
static bool sweep_defer (struct sdexec_ctx *ctx, const flux_msg_t *msg)
{
    if (ctx->swept)
        return false;
    if (flux_msglist_append (ctx->deferred, msg) < 0) {
        if (flux_respond_error (ctx->h, msg, errno, NULL) < 0)
            flux_log_error (ctx->h, "error responding to deferred request");
    }
    return true;
}

/* Start a process as a systemd transient unit.  A streaming request runs the
 * process in the foreground (output and status are streamed back to the
 * client); a non-streaming request runs it in the background (a single
 * "started" response is sent and the process is detached).
 * It first triggers a request to the sdexec-mapper service to map resources
 * to systemd properties for containment. If there is no SDEXEC_R_LOCAL opt
 * set in the sdexec cmd, then the sdexec-mapper future is fulfilled immediately
 * with an empty set.
 *
 * When the map is available (map_continuation() callback is called), two
 * sdbus RPCs will then be triggered:
 * 1) sdbus.subscribe (streaming) for updates to this unit's properties
 * 2) sdbus.call StartTransientUnit to launch the transient unit.
 * Responses to those are handled in property_changed_continuation()
 * and start_continuation().
 */
static void exec_cb (flux_t *h,
                     flux_msg_handler_t *mh,
                     const flux_msg_t *msg,
                     void *arg)
{
    struct sdexec_ctx *ctx = arg;
    json_t *cmd;
    int flags;
    int local_flags = 0;
    bool background;
    bool waitable = false;
    flux_error_t error;
    const char *errstr = NULL;
    struct sdproc *proc;

    if (sweep_defer (ctx, msg))
        return;

    if (flux_request_unpack (msg,
                             NULL,
                             "{s:o s:i s?i}",
                             "cmd", &cmd,
                             "flags", &flags,
                             "local_flags", &local_flags) < 0)
        goto error;
    if (ctx->tearing_down) {
        errstr = "module is unloading";
        errno = ENOSYS;
        goto error;
    }
    /* Per RFC 42, a non-streaming exec request runs the process in the
     * background: a single "started" response is sent, then the process is
     * detached and the client may disconnect without terminating it.
     */
    background = !flux_msg_is_streaming (msg);
    if (authorize_request (msg, ctx->rank, &error) < 0) {
        errstr = error.text;
        goto error;
    }
    if ((flags & SUBPROCESS_REXEC_CHANNEL)) {
        errstr = "subprocess auxiliary channels are not supported yet";
        errno = EINVAL;
        goto error;
    }
    /* Per RFC 42, a background subprocess's stdin is at end-of-file and its
     * output is not streamed to the client, so flags that request input
     * handling or output fall-through are not permitted in background mode.
     */
    if (background && (flags & SUBPROCESS_REXEC_WRITE_CREDIT)) {
        errstr = "write-credit flag is not allowed in background mode";
        errno = EINVAL;
        goto error;
    }
    if (background
        && (local_flags & FLUX_SUBPROCESS_FLAGS_STDIO_FALLTHROUGH)) {
        errstr = "stdio-fallthrough flag is not allowed in background mode";
        errno = EINVAL;
        goto error;
    }
    /* The waitable flag is only meaningful for a background subprocess, whose
     * exit status is collected later with a wait request.  Strip it from flags
     * before handing them to sdproc_create(), which validates channel flags.
     */
    if ((flags & SUBPROCESS_REXEC_WAITABLE)) {
        if (!background) {
            errstr = "waitable flag only supported in background mode";
            errno = EINVAL;
            goto error;
        }
        waitable = true;
        flags &= ~SUBPROCESS_REXEC_WAITABLE;
    }
    if (!(proc = sdproc_create (ctx, cmd, flags, background)))
        goto error;
    proc->waitable = waitable;
    /* The sdproc is owned by ctx->procs and holds its own reference to the
     * exec request message, so it outlives this callback.  Insert it into the
     * list first; on any later failure exec_respond_error() removes it (which
     * destroys it), so the goto error path below only covers pre-insertion
     * failures.
     */
    proc->exec_request = flux_msg_incref (msg);
    if (!(proc->list_handle = zlistx_add_end (ctx->procs, proc))) {
        sdproc_destroy (proc);
        errno = ENOMEM;
        goto error;
    }
    sdexec_log_debug (h, "sdexec-mapper %s", sdexec_unit_name (proc->unit));
    if (!(proc->f_map = sdexec_request_map (h, proc))
        || flux_future_then (proc->f_map,
                             -1.,
                             map_continuation,
                             proc) < 0) {
        exec_respond_error (proc, errno, "error requesting resource map");
        return;
    }
    return; // response occurs later
error:
    if (flux_respond_error (h, msg, errno, errstr) < 0)
        flux_log_error (h, "error responding to exec request");
}

/* Send some data to stdin of a unit started with sdexec.exec.
 * The unit is looked up by pid. This request is "fire and forget"
 * (no response) per libsubprocess protocol.
 */
static void write_cb (flux_t *h,
                      flux_msg_handler_t *mh,
                      const flux_msg_t *msg,
                      void *arg)
{
    struct sdexec_ctx *ctx = arg;
    int matchtag;
    json_t *io;
    flux_error_t error;
    struct sdproc *proc;
    const char *stream;

    if (sweep_defer (ctx, msg))
        return;

    if (flux_request_unpack (msg,
                             NULL,
                             "{s:i s:o}",
                             "matchtag", &matchtag,
                             "io", &io) < 0) {
        flux_log_error (h, "error decoding write request");
        return;
    }
    if (!flux_msg_is_noresponse (msg)) {
        flux_log (h, LOG_ERR, "write request is missing NORESPONSE flag");
        return;
    }
    if (authorize_request (msg, ctx->rank, &error) < 0) {
        flux_log_error (h, "%s", error.text);
        return;
    }
    if (!(proc = sdproc_lookup_byclient (ctx, msg))) {
        flux_log (h, LOG_ERR, "sdexec.write: subprocess no longer exists");
        return;
    }
    if (proc->bg) {
        flux_log (h,
                  LOG_ERR,
                  "sdexec.write: stdin is closed for a background process");
        return;
    }
    /* If the systemd unit has not started yet, enqueue the write request for
     * later processing in start_continuation().  We can tell that it hasn't
     * started if start_continuation() has not yet handed the stdin channel
     * file descriptor over to systemd by calling the close function.
     */
    if (sdexec_channel_get_fd (proc->in) != -1) { // not yet claimed by systemd
        if (!proc->write_requests) {
            if (!(proc->write_requests = flux_msglist_create ())) {
                flux_log_error (h, "sdexec.write: error creating write queue");
                return;
            }
        }
        if (flux_msglist_push (proc->write_requests, msg) < 0)
            flux_log_error (h, "sdexec.write: error enqueueing write request");
        return;
    }
    if (iodecode (io, &stream, NULL, NULL, NULL, NULL) == 0
        && !streq (stream, "stdin")) {
        flux_log (h, LOG_ERR, "sdexec.write: %s is an invalid stream", stream);
        return;
    }
    if (sdexec_channel_write (proc->in, io) < 0) {
        flux_log_error (h, "sdexec.write %s", stream);
        return;
    }
}

static void kill_continuation (flux_future_t *f, void *arg)
{
    struct sdexec_ctx *ctx = arg;
    flux_t *h = ctx->h;
    const flux_msg_t *msg = lookup_message_byaux (ctx->kills, "kill", f);
    int rc;

    if (flux_rpc_get (f, NULL) < 0)
        rc = flux_respond_error (h, msg, errno, future_strerror (f, errno));
    else
        rc = flux_respond (h, msg, NULL) ;
    if (rc < 0)
        flux_log_error (h, "error responding to kill request");
    flux_msglist_delete (ctx->kills); // destroys msg and f
}

/* Handle a kill by pid request.  This does not work on arbitrary pids,
 * only the pids of units started with sdexec.exec since the sdexec module
 * was loaded.  Since this sends an sdbus RPC, the response is handled in
 * kill_continuation() when the sdbus response is received.
 */
static void kill_cb (flux_t *h,
                     flux_msg_handler_t *mh,
                     const flux_msg_t *msg,
                     void *arg)
{
    struct sdexec_ctx *ctx = arg;
    pid_t pid;
    const char *label = NULL;
    int signum;
    struct sdproc *proc;
    flux_error_t error;
    const char *errstr = NULL;
    flux_future_t *f;

    if (sweep_defer (ctx, msg))
        return;

    if (flux_request_unpack (msg,
                             NULL,
                             "{s:i s:i s?s}",
                             "pid", &pid,
                             "signum", &signum,
                             "label", &label) < 0)
        goto error;
    if (authorize_request (msg, ctx->rank, &error) < 0) {
        errstr = error.text;
        goto error;
    }
    if (label)
        proc = sdproc_lookup_bylabel (ctx, label);
    else
        proc = sdproc_lookup_bypid (ctx, pid);
    if (!proc) {
        if (label)
            errprintf (&error, "kill label=%s not found", label);
        else
            errprintf (&error, "kill pid=%d not found", pid);
        errstr = error.text;
        errno = ESRCH;
        goto error;
    }
    sdexec_log_debug (h,
                      "kill main %s (signal %d)",
                      sdexec_unit_name (proc->unit),
                      signum);
    if (!(f = sdexec_kill_unit (h,
                                ctx->rank,
                                sdexec_unit_name (proc->unit),
                                "main",
                                signum))
        || flux_future_then (f, -1, kill_continuation, ctx) < 0
        || flux_msg_aux_set (msg,
                             "kill",
                             f,
                             (flux_free_f)flux_future_destroy) < 0) {
        flux_future_destroy (f);
        errstr = "error sending KillUnit request";
        goto error;
    }
    /* Retain the request until kill_continuation() responds.  The future f is
     * attached to it as aux, so the message must outlive this callback (the
     * dispatcher destroys its reference on return) or the future is torn down
     * before the KillUnit reply arrives and no response is ever sent.
     */
    if (flux_msglist_append (ctx->kills, msg) < 0) {
        errstr = "error queuing kill request";
        goto error;
    }
    // kill_continuation will respond
    return;
error:
    if (flux_respond_error (h, msg, errno, errstr) < 0)
        flux_log_error (h, "error responding to kill request");
}

/* Handle a wait request for a background process started with the waitable
 * flag, looked up by pid or label.  If the process has already finished, its
 * exit status (and any retained output) is returned immediately; otherwise the
 * request is parked and answered when the unit is reaped
 * (finalize_exec_request_if_done() -> sdproc_wait_notify()).  A given process
 * may have only one outstanding waiter, and wait consumes the exit status: once
 * answered the process is removed from ctx->procs.
 */
static void wait_cb (flux_t *h,
                     flux_msg_handler_t *mh,
                     const flux_msg_t *msg,
                     void *arg)
{
    struct sdexec_ctx *ctx = arg;
    pid_t pid;
    const char *label = NULL;
    struct sdproc *proc;
    flux_error_t error;
    const char *errstr = NULL;

    if (sweep_defer (ctx, msg))
        return;

    if (flux_request_unpack (msg,
                             NULL,
                             "{s:i s?s}",
                             "pid", &pid,
                             "label", &label) < 0)
        goto error;
    if (authorize_request (msg, ctx->rank, &error) < 0) {
        errstr = error.text;
        goto error;
    }
    proc = label ? sdproc_lookup_bylabel (ctx, label)
                 : sdproc_lookup_bypid (ctx, pid);
    if (!proc) {
        errprintf (&error,
                   "wait %s%s not found",
                   label ? "label=" : "pid=",
                   label ? label : "");
        errstr = error.text;
        errno = ESRCH;
        goto error;
    }
    if (!sdproc_is_waitable (proc)) {
        errstr = "process is not waitable";
        errno = EINVAL;
        goto error;
    }
    if (proc->waiter) {
        errstr = "process is already being waited on";
        errno = EINVAL;
        goto error;
    }
    proc->waiter = flux_msg_incref (msg);
    /* If the process has already finished, respond now and remove it;
     * otherwise the parked waiter is answered when the unit is reaped.
     */
    sdproc_wait_notify (proc);
    if (!sdproc_is_waitable (proc)) // answered above
        zlistx_delete (ctx->procs, proc->list_handle);
    return;
error:
    if (flux_respond_error (h, msg, errno, errstr) < 0)
        flux_log_error (h, "error responding to wait request");
}

/* Handle an sdexec.list request.
 * At this time, this RPC is only used in test and the returned data
 * is sparse.  It could be expanded later if needed.
 */
static void list_cb (flux_t *h,
                     flux_msg_handler_t *mh,
                     const flux_msg_t *msg,
                     void *arg)
{
    struct sdexec_ctx *ctx = arg;
    flux_error_t error;
    const char *errstr = NULL;
    json_t *procs = NULL;
    struct sdproc *proc;

    if (sweep_defer (ctx, msg))
        return;

    if (authorize_request (msg, ctx->rank, &error) < 0) {
        errstr = error.text;
        goto error;
    }
    if (!(procs = json_array ()))
        goto nomem;
    proc = zlistx_first (ctx->procs);
    while (proc) {
        const char *arg0;
        const char *label = NULL;
        const char *state;
        json_t *o;

        /* A finished process retained for a wait request is a zombie ("Z"),
         * as is one holding a terminal error for a waiter (e.g. a lost
         * unit); anything else is still running ("R").  Mirrors the rexec
         * server.
         */
        state = (sdexec_unit_has_finished (proc->unit) || proc->wait_errnum)
              ? "Z" : "R";
        (void)json_unpack (proc->cmd, "{s:s}", "label", &label);
        /* A recovered proc may have no cmdline; fall back to the unit name
         * for the "cmd" field rather than omitting the entry.
         */
        if (json_unpack (proc->cmd, "{s:[s]}", "cmdline", &arg0) < 0)
            arg0 = sdexec_unit_name (proc->unit);
        if ((o = json_pack ("{s:i s:s s:s s:s s:b s:b s:b}",
                            "pid", sdexec_unit_pid (proc->unit),
                            "cmd", arg0,
                            "label", label ? label : "",
                            "state", state,
                            "bg", proc->bg,
                            "waitable", sdproc_is_waitable (proc),
                            "attached", client_listening (proc)
                                        || proc->waiter != NULL))) {
            if (json_array_append_new (procs, o) < 0) {
                // jansson decrefs the new object on failure
                goto nomem;
            }
        }
        proc = zlistx_next (ctx->procs);
    }
    if (flux_respond_pack (h,
                           msg,
                           "{s:i s:O}",
                           "rank", ctx->rank,
                           "procs", procs) < 0)
        flux_log_error (h, "error responding to list request");
    json_decref (procs);
    return;
nomem:
    errno = ENOMEM;
error:
    if (flux_respond_error (h, msg, errno, errstr) < 0)
        flux_log_error (h, "error responding to list request");
    json_decref (procs);
}

/* Make a string like "inactive.dead" in buf[size]
 */
static int get_statestr (char *buf, size_t size, struct unit *unit)
{
    const char *s = sdexec_statetostr (sdexec_unit_state (unit));
    const char *ss = sdexec_substatetostr (sdexec_unit_substate (unit));
    if (snprintf (buf, size, "%s.%s", s, ss) >= size) {
        errno = EOVERFLOW;
        return -1;
    }
    return 0;
}

static json_t *get_proc_stats (struct sdproc *proc)
{
    json_t *o;
    char statebuf[64];
    json_t *in_stats;
    json_t *out_stats;
    json_t *err_stats;

    if (!proc->unit
        || get_statestr (statebuf, sizeof (statebuf), proc->unit) < 0)
        return NULL;
    in_stats = sdexec_channel_get_stats (proc->in);
    out_stats = sdexec_channel_get_stats (proc->out);
    err_stats = sdexec_channel_get_stats (proc->err);
    o = json_pack ("{s:s s:i s:O s:O s:O}",
                   "state", statebuf,
                   "pid", sdexec_unit_pid (proc->unit),
                   "in", in_stats ? in_stats : json_null (),
                   "out", out_stats ? out_stats : json_null (),
                   "err", err_stats ? err_stats : json_null ());
    json_decref (in_stats);
    json_decref (out_stats);
    json_decref (err_stats);
    return o;
}

static bool sdproc_blocks_online (struct sdproc *proc);

/* Build the list of unit names holding the node offline: recovered units
 * that block online, and running flux units on the system instance.
 * Empty once the node is online.
 */
static json_t *get_strays (struct sdexec_ctx *ctx, json_t *sysunits)
{
    json_t *strays;
    struct sdproc *proc;
    size_t index;
    json_t *entry;

    if (!(strays = json_array ()))
        goto nomem;
    if (ctx->online)
        return strays;
    proc = zlistx_first (ctx->procs);
    while (proc) {
        if (sdproc_blocks_online (proc)) {
            const char *name = sdexec_unit_name (proc->unit);

            if (json_array_append_new (strays, json_string (name)) < 0)
                goto nomem;
        }
        proc = zlistx_next (ctx->procs);
    }
    json_array_foreach (sysunits, index, entry) {
        json_t *name = json_object_get (entry, "name");

        if (name && json_array_append (strays, name) < 0)
            goto nomem;
    }
    return strays;
nomem:
    json_decref (strays);
    errno = ENOMEM;
    return NULL;
}

static void stats_cb (flux_t *h,
                      flux_msg_handler_t *mh,
                      const flux_msg_t *msg,
                      void *arg)
{
    struct sdexec_ctx *ctx = arg;
    json_t *procs;
    json_t *sysunits = NULL;
    json_t *strays = NULL;
    struct sdproc *proc;

    if (!(procs = json_object ()))
        goto nomem;
    proc = zlistx_first (ctx->procs);
    while (proc) {
        json_t *entry = NULL;

        if (!(entry = get_proc_stats (proc)))
            goto nomem;
        if (json_object_set_new (procs,
                                 sdexec_unit_name (proc->unit),
                                 entry) < 0) {
            // jansson decrefs the new object on failure
            goto nomem;
        }
        proc = zlistx_next (ctx->procs);
    }
    if (!(sysunits = ctx->sysmon ? sysmon_stats (ctx->sysmon) : json_array ())
        || !(strays = get_strays (ctx, sysunits)))
        goto nomem;
    if (flux_respond_pack (h,
                           msg,
                           "{s:O s:O s:b s:O}",
                           "procs", procs,
                           "sysunits", sysunits,
                           "online", ctx->online,
                           "strays", strays) < 0)
        flux_log_error (h, "error responding to stats-get request");
    json_decref (procs);
    json_decref (sysunits);
    json_decref (strays);
    return;
nomem:
    errno = ENOMEM;
    if (flux_respond_error (h, msg, errno, NULL) < 0)
        flux_log_error (h, "error responding to stats-get request");
    json_decref (procs);
    json_decref (sysunits);
    json_decref (strays);
}

/* When a client (like flux-exec or job-exec) disconnects, send any running
 * foreground units that were started by that UUID a SIGKILL to begin cleanup.
 * Leave the sdproc in ctx->procs so the unit can be "reaped".  Let normal
 * cleanup of the sdproc (including generating a response which shouldn't hurt)
 * occur when that happens.  Background units are intentionally left running:
 * detaching the client is the whole point of background execution.
 */
static void disconnect_cb (flux_t *h,
                           flux_msg_handler_t *mh,
                           const flux_msg_t *msg,
                           void *arg)
{
    struct sdexec_ctx *ctx = arg;
    struct sdproc *proc;
    const flux_msg_t *req;

    /* Requests held for the sweep have no state yet; just drop them.
     */
    req = flux_msglist_first (ctx->deferred);
    while (req) {
        if (flux_disconnect_match (msg, req))
            flux_msglist_delete (ctx->deferred);
        req = flux_msglist_next (ctx->deferred);
    }
    proc = zlistx_first (ctx->procs);
    while (proc) {
        if (!proc->bg && flux_disconnect_match (msg, proc->exec_request)) {
            flux_future_t *f;
            f = sdexec_kill_unit (h,
                                  ctx->rank,
                                  sdexec_unit_name (proc->unit),
                                  "main",
                                   SIGKILL);
            flux_future_destroy (f);
        }
        /* If the client waiting on a background process disconnects, drop the
         * parked wait request but leave the process waitable so a later wait
         * can still collect its status.
         */
        if (proc->waiter && flux_disconnect_match (msg, proc->waiter)) {
            flux_msg_decref (proc->waiter);
            proc->waiter = NULL;
        }
        proc = zlistx_next (ctx->procs);
    }
}

/* Module unload: kill and reap every non-waitable unit so that, after a
 * clean unload, only waitable units (and their retained statuses) remain
 * on the bus.  This mirrors the rexec subprocess server, which kills all
 * of its processes at shutdown; sdexec diverges only for waitable units,
 * whose exit status a client has asked to collect and systemd retains
 * with the unit.
 *
 * Killing is asynchronous: SIGKILL each unit, then run the reactor so
 * each per-unit watch can observe the death and the state machine can
 * reap the unit (StopUnit or ResetFailedUnit) and drop the proc.  The
 * drain is bounded by a deadline: stragglers are logged and left behind.
 *
 * Entering the reactor here is race-free because every listed proc holds
 * an sdbus property-change subscription: either a unit responds to the
 * SIGKILL and the resulting signal wakes the check watcher, or nothing
 * happens and the deadline expires, which is the right outcome for a unit
 * that would not die.
 *
 * N.B. this requires sdbus, which carries the kill and reap requests, to
 * still be loaded.  modprobe.toml orders sdexec after sdbus, so unload
 * takes sdexec down first.  Were that to change, every request here
 * would fail and the units would be left for the deadline.
 */
static int teardown_count (struct sdexec_ctx *ctx)
{
    struct sdproc *proc;
    int count = 0;

    proc = zlistx_first (ctx->procs);
    while (proc) {
        if (!sdproc_is_waitable (proc))
            count++;
        proc = zlistx_next (ctx->procs);
    }
    return count;
}

static void teardown_check_cb (flux_reactor_t *r,
                               flux_watcher_t *w,
                               int revents,
                               void *arg)
{
    struct sdexec_ctx *ctx = arg;

    if (teardown_count (ctx) == 0)
        flux_reactor_stop (r);
}

static void teardown_timeout_cb (flux_reactor_t *r,
                                 flux_watcher_t *w,
                                 int revents,
                                 void *arg)
{
    struct sdexec_ctx *ctx = arg;

    flux_log (ctx->h,
              LOG_ERR,
              "unload: %d unit(s) still not reaped, leaving them behind",
              teardown_count (ctx));
    flux_reactor_stop (r);
}

static void teardown_units (struct sdexec_ctx *ctx)
{
    flux_t *h = ctx->h;
    flux_reactor_t *r = flux_get_reactor (h);
    flux_watcher_t *timer = NULL;
    flux_watcher_t *check = NULL;
    struct sdproc *proc;
    int count = 0;

    ctx->tearing_down = true;
    /* An unfinished sweep must not adopt units while they are torn down.
     * Requests it was holding are failed when the ctx is destroyed.
     */
    flux_future_destroy (ctx->f_sweep);
    ctx->f_sweep = NULL;
    flux_future_destroy (ctx->f_version);
    ctx->f_version = NULL;
    flux_watcher_stop (ctx->sweep_timer);
    proc = zlistx_first (ctx->procs);
    while (proc) {
        if (!sdproc_is_waitable (proc)) {
            flux_future_t *f;
            f = sdexec_kill_unit (h,
                                  ctx->rank,
                                  sdexec_unit_name (proc->unit),
                                  "all",
                                  SIGKILL);
            flux_future_destroy (f); // fire and forget
            count++;
        }
        proc = zlistx_next (ctx->procs);
    }
    if (count == 0)
        return;
    flux_log (h, LOG_INFO, "unload: killing %d non-waitable unit(s)", count);
    if (!(timer = flux_timer_watcher_create (r,
                                             teardown_timeout_sec,
                                             0,
                                             teardown_timeout_cb,
                                             ctx))
        || !(check = flux_check_watcher_create (r, teardown_check_cb, ctx))) {
        flux_log_error (h, "unload: error creating teardown watchers");
        goto done;
    }
    flux_watcher_start (timer);
    flux_watcher_start (check);
    if (flux_reactor_run (r, 0) < 0)
        flux_log_error (h, "unload: teardown reactor exited abnormally");
done:
    flux_watcher_stop (timer);
    flux_watcher_stop (check);
    flux_watcher_destroy (timer);
    flux_watcher_destroy (check);
}

/* Unit records (see sdproc_record_write()) live in sdexec-record-dir if
 * configured, else in XDG_RUNTIME_DIR, the runtime directory of the user
 * systemd instance that owns the units.  That directory has exactly the
 * lifetime the records need: it is per user, independent of any broker's
 * rundir, survives a restart of the user systemd instance (unlike the
 * transient units themselves), and is cleared by a reboot, which is the
 * one event after which there is nothing left to recover.  The system
 * instance's flux.service sets XDG_RUNTIME_DIR for the broker.  If
 * neither is available, records are disabled and a status that is not
 * collected before a module restart is lost, as before.
 * N.B. the directory is set once at load: the records of units already
 * running are in the old directory, and a later sweep must look where
 * this instance wrote.
 *
 * N.B. systemd.enable is checked in rc1 and ignored here since
 * it should be OK to load the module manually for testing.
 */
static int sdexec_configure (struct sdexec_ctx *ctx,
                             const flux_conf_t *conf,
                             flux_error_t *error)
{
    flux_error_t conf_error;
    int debug = 0;
    const char *record_dir = NULL;

    if (flux_conf_unpack (conf,
                          &conf_error,
                          "{s?{s?b s?s}}",
                          "systemd",
                            "sdexec-debug", &debug,
                            "sdexec-record-dir", &record_dir) < 0) {
        errprintf (error,
                   "error reading [systemd] config table: %s",
                   conf_error.text);
        return -1;
    }
    sdexec_debug = (debug ? true : false);
    if (!ctx->record_dir) {
        if (!record_dir)
            record_dir = getenv ("XDG_RUNTIME_DIR");
        if (record_dir && !(ctx->record_dir = strdup (record_dir))) {
            errprintf (error, "out of memory");
            return -1;
        }
        if (!ctx->record_dir)
            flux_log (ctx->h,
                      LOG_WARNING,
                      "unit records disabled: sdexec-record-dir is not"
                      " configured and XDG_RUNTIME_DIR is not set");
    }
    return 0;
}

static void config_reload_cb (flux_t *h,
                              flux_msg_handler_t *mh,
                              const flux_msg_t *msg,
                              void *arg)
{
    struct sdexec_ctx *ctx = arg;
    flux_conf_t *conf;
    flux_error_t error;
    const char *errstr = NULL;

    if (flux_module_config_request_decode (msg, &conf) < 0) {
        errstr = "Error unpacking config-reload request";
        goto error;
    }
    if (sdexec_configure (ctx, conf, &error) < 0) {
        errstr = error.text;
        goto error_decref;
    }
    if (flux_set_conf_new (h, conf) < 0) {
        errstr = "error updating cached configuration";
        goto error_decref;
    }
    if (flux_respond (h, msg, NULL) < 0)
        flux_log_error (h, "error responding to config-reload request");
    return;
error_decref:
    flux_conf_decref (conf);
error:
    if (flux_respond_error (h, msg, errno, errstr) < 0)
        flux_log_error (h, "error responding to config-reload request");
}

/* Create an sdproc for a unit found by the startup sweep.  A previous
 * instance of this module started the unit and then went away; there is no
 * exec request to respond to and the stdio socketpairs died with the old
 * module, so a recovered proc has no request message and no channels.  A
 * NULL channel is treated as being at EOF by the finalize gate
 * (finalize_exec_request_if_done()), and both response-sent flags are
 * pre-set so the state machine (sdproc_advance_state()) never tries to
 * respond on the absent request.  The label, command line, flags and stop
 * timer settings come from the unit's record if it has one; a unit with
 * no record (started by something other than sdexec, or before records
 * existed) is adopted as background and waitable with its label derived
 * from the unit name, so its status remains collectable.
 */
static struct sdproc *sdproc_create_recovered (struct sdexec_ctx *ctx,
                                               const char *name,
                                               json_t *record)
{
    struct sdproc *proc;
    flux_reactor_t *reactor = flux_get_reactor (ctx->h);
    const char *label = NULL;
    json_t *cmdline = NULL;
    int bg = 1;
    int waitable = 1;
    int stop_timer_sec = default_stop_timeout_sec;
    int stop_timer_signal = SIGKILL;
    int label_generated = 0;
    char *tmp = NULL;

    if (!(proc = calloc (1, sizeof (*proc))))
        return NULL;
    proc->ctx = ctx;
    if (record) {
        (void)json_unpack (record,
                           "{s?s s?o s?b s?b s?b s?i s?i}",
                           "label", &label,
                           "cmdline", &cmdline,
                           "label_generated", &label_generated,
                           "bg", &bg,
                           "waitable", &waitable,
                           "stop_timer_sec", &stop_timer_sec,
                           "stop_timer_signal", &stop_timer_signal);
    }
    proc->bg = bg;
    proc->waitable = waitable;
    proc->label_generated = label_generated;
    proc->recovered = 1;
    /* No request message: the unit's "started" response went to a client of
     * the previous module instance, and no further response may be sent.
     */
    proc->started_response_sent = 1;
    proc->request_done = 1;
    proc->stop.timeout_sec = stop_timer_sec;
    proc->stop.kill_signal = stop_timer_signal;
    if (!(proc->stop.timer = flux_timer_watcher_create (reactor,
                                                        0,
                                                        0,
                                                        stop_timer_cb,
                                                        proc)))
        goto error;
    /* Without a record, the label is the unit name with this instance's
     * suffix removed, matching the label it was started with (the sweep
     * only admits names ending in the suffix, so the strip cannot
     * underflow).
     */
    if (!label) {
        if (!(tmp = strdup (name)))
            goto error;
        tmp[strlen (tmp) - strlen (ctx->sweep_suffix)] = '\0';
        label = tmp;
    }
    if (!(proc->cmd = json_pack ("{s:s s:O?}",
                                 "label", label,
                                 "cmdline", cmdline))) {
        errno = ENOMEM;
        goto error;
    }
    if (!(proc->unit = sdexec_unit_create (name)))
        goto error;
    /* Last, so that a failure above cannot remove the record (see
     * sdproc_destroy()): it is the only durable copy of the status.
     */
    if (record)
        proc->record_written = 1;
    free (tmp);
    return proc;
error:
    ERRNO_SAFE_WRAP (free, tmp);
    sdproc_destroy (proc);
    return NULL;
}

/* Settle a recovered proc whose unit is gone from the exit event systemd
 * appended to its record, if any.  On success the proc is finished and
 * inactive.dead, so the finalize gate retains a waitable proc for a wait,
 * or tears down a non-waitable one now (N.B. proc may be freed).  Return
 * 0 if the proc was settled, or -1 with errno set if there is no usable
 * exit event (ENOENT if none was recorded, EPROTO if it is unreadable).
 */
static int sdproc_recover_exit (struct sdproc *proc)
{
    struct sdexec_ctx *ctx = proc->ctx;
    const char *name = sdexec_unit_name (proc->unit);
    struct unit_info dead = {
        .active_state = "inactive",
        .sub_state = "dead",
    };
    json_t *exit;
    char id[128];
    char st[64];

    if (!ctx->record_dir || !proc->record_written) {
        errno = ENOENT;
        return -1;
    }
    if (!(exit = sdexec_record_read_exit (ctx->record_dir, name)))
        return -1;
    (void)sdexec_unit_update (proc->unit, exit);
    json_decref (exit);
    /* The unit is gone, so it is already reaped: settle it as
     * inactive.dead with completion handled, and log the outcome here in
     * one line rather than through the state machine, which has nothing
     * left to drive.
     */
    (void)sdexec_unit_update_frominfo (proc->unit, &dead);
    proc->finished_response_sent = 1;
    if (sdexec_unit_has_finished (proc->unit))
        status_str (sdexec_unit_wait_status (proc->unit), st, sizeof (st));
    else
        snprintf (st, sizeof (st), "could not be started");
    flux_log (ctx->h,
              LOG_INFO,
              "recover %s: %s: %s%s",
              name,
              sdproc_logid (proc, id, sizeof (id)),
              st,
              sdproc_is_waitable (proc) ? " (held for wait)" : "");
    finalize_exec_request_if_done (proc);
    return 0;
}

/* Record a terminal error on a recovered proc so that a wait fails rather
 * than parking forever, and tear the proc down now if nobody can wait.
 */
static void sdproc_recover_fail (struct sdproc *proc, int errnum, const char *errstr)
{
    proc->wait_errnum = errnum;
    errprintf (&proc->wait_error, "%s", errstr);
    sdproc_wait_notify (proc);
    finalize_exec_request_if_done (proc);
}

/* A recovered unit's GetAll snapshot (all interfaces, so ActiveState and
 * SubState arrive with ExecMain*) has arrived.  Feed it to the unit object
 * and drive the state machine so an already-exited unit is reaped and a
 * still-running unit is left to its per-unit watch (installed before this
 * request was sent, so no transition between the two is missed).  The
 * future is a one-shot, freed here.
 */
static void sweep_getall_continuation (flux_future_t *f, void *arg)
{
    struct sdproc *proc = arg;
    struct sdexec_ctx *ctx = proc->ctx;
    flux_t *h = ctx->h;
    const char *name = sdexec_unit_name (proc->unit);
    json_t *dict;

    /* dict is borrowed from f, so take a reference to use it past the
     * flux_future_destroy () below.
     */
    dict = json_incref (sdexec_property_get_all_dict (f));
    if (!dict) {
        flux_log (h,
                  LOG_ERR,
                  "recover %s: GetAll: %s",
                  name,
                  future_strerror (f, errno));
    }
    /* The one-shot GetAll future is done; drop it before advancing state,
     * since finalize_exec_request_if_done() may free proc and
     * sdproc_destroy () frees proc->f_map.
     */
    flux_future_destroy (f);
    proc->f_map = NULL;
    if (!dict) {
        /* The unit may have exited and been collected between the unit
         * list and this request, in which case its record holds the exit
         * status.  Otherwise the proc is frozen in the state seeded from
         * the unit list and no property update is coming to clear it, so
         * record a terminal error rather than let a waiter park forever.
         */
        if (sdproc_recover_exit (proc) < 0) {
            sdproc_recover_fail (proc,
                                 EIO,
                                 "unit state could not be recovered"
                                 " after restart");
        }
        return;
    }
    (void)sdexec_unit_update (proc->unit, dict);
    sdproc_advance_state (proc);
    finalize_exec_request_if_done (proc);
    json_decref (dict);
}

/* Give up on recovering 'proc' after a transient failure, e.g. an sdbus
 * RPC error.  Its record is the only durable copy of the process's status,
 * so leave it for the next sweep rather than let sdproc_destroy() remove
 * it.  N.B. proc is freed.
 */
static void recover_abandon (struct sdproc *proc)
{
    proc->record_written = 0;
    zlistx_delete (proc->ctx->procs, proc->list_handle);
}

/* Adopt one unit found by the startup sweep.
 *
 * If the unit is still loaded in systemd ('info' is non-NULL), create a
 * recovered sdproc, seed its state from the list entry, subscribe to its
 * PropertiesChanged signals, then request a GetAll snapshot of all its
 * properties.  Subscribe before GetAll so no state transition between the
 * snapshot and the first signal is missed.
 *
 * If the unit is gone ('info' is NULL), its record is the only trace of
 * it.  If systemd recorded an exit status (via ExecStopPost), the proc is
 * created already finished so a wait collects the status, and non-waitable
 * leftovers are logged and torn down at once since nobody will collect
 * them.  If there is no exit status, the unit died without running its
 * stop path, e.g. the user systemd instance was SIGKILLed after a unit
 * failed to stop within its stop timeout: the process is lost, and the
 * proc carries a terminal ESRCH so a wait fails loudly rather than
 * parking forever, or mistaking the loss for a clean exit.
 */
static void recover_unit (struct sdexec_ctx *ctx,
                          const char *name,
                          struct unit_info *info,
                          json_t *record)
{
    struct sdproc *proc;
    const char *errstr;

    if (!(proc = sdproc_create_recovered (ctx, name, record))) {
        flux_log_error (ctx->h, "recover %s: create failed", name);
        return;
    }
    if (!(proc->list_handle = zlistx_add_end (ctx->procs, proc))) {
        flux_log (ctx->h, LOG_ERR, "recover %s: out of memory", name);
        proc->record_written = 0; // keep the record for the next sweep
        sdproc_destroy (proc);
        return;
    }
    if (!info) {
        if (sdproc_recover_exit (proc) < 0) {
            const char *why =
                errno == ENOENT
                    ? "unit vanished without recording an exit status"
                    : "unit vanished and its recorded exit status is unreadable";
            char id[128];
            flux_log (ctx->h,
                      LOG_ERR,
                      "recover %s: %s: lost: %s",
                      name,
                      sdproc_logid (proc, id, sizeof (id)),
                      why);
            sdproc_recover_fail (proc, ESRCH, why);
        }
        return;
    }
    sdexec_unit_update_frominfo (proc->unit, info);
    if (sdproc_start_watch (proc, &errstr) < 0) {
        flux_log (ctx->h, LOG_ERR, "recover %s: %s", name, errstr);
        recover_abandon (proc);
        return;
    }
    if (!(proc->f_map = sdexec_property_get_all (ctx->h,
                                                 "sdbus",
                                                 ctx->rank,
                                                 sdexec_unit_path (proc->unit),
                                                 ""))
        || flux_future_then (proc->f_map,
                             -1,
                             sweep_getall_continuation,
                             proc) < 0) {
        flux_log_error (ctx->h, "recover %s: GetAll request failed", name);
        recover_abandon (proc);
        return;
    }
    char id[128];
    flux_log (ctx->h,
              LOG_INFO,
              "recover %s: %s: %s.%s",
              name,
              sdproc_logid (proc, id, sizeof (id)),
              info->active_state,
              info->sub_state);
}

/* Re-adopt leftover units at startup so job-exec can reclaim them by label
 * (via sdexec.wait).
 *
 * The set of units to consider is the union of the records in the record
 * directory and the units loaded in systemd, both filtered by this
 * instance's suffix.  A record names a unit this module started; the unit
 * list adds units with no record (started by another tool, or before
 * records existed) and tells us which recorded units are still loaded.
 * An inactive loaded unit has nothing to wait on and is left to its record.
 *
 * 'f' is the fulfilled unit list.  Return 0 on success, or -1 with 'error'
 * set if the record directory cannot be read.
 */
static int sweep_units (struct sdexec_ctx *ctx, flux_future_t *f, flux_error_t *error)
{
    struct unit_info info;
    json_t *names = NULL;
    json_t *seen = NULL;
    size_t index;
    json_t *entry;
    int rc = -1;

    if (!(seen = json_object ())) {
        errprintf (error, "out of memory");
        goto done;
    }
    /* Loaded units first.  Any state but inactive is worth adopting:
     * activating and active are running, deactivating is an IMP waiting
     * for its cgroup, and failed retains an exit status until reset.
     */
    while (sdexec_list_units_next (f, &info)) {
        json_t *record = NULL;

        /* The glob already selects on the suffix; this re-check makes the
         * label inverse in sdproc_create_recovered () safe by construction.
         */
        if (!strends (info.name, ctx->sweep_suffix))
            continue;
        /* An inactive unit has nothing left to watch.  If it has a
         * record, leave it to the record pass below, which recovers it
         * from its exit event as if systemd had already collected it.
         */
        if (sdexec_strtostate (info.active_state) == STATE_INACTIVE)
            continue;
        if (json_object_set_new (seen, info.name, json_true ()) < 0) {
            errprintf (error, "out of memory");
            goto done;
        }
        if (ctx->record_dir)
            record = sdexec_record_read (ctx->record_dir, info.name);
        recover_unit (ctx, info.name, &info, record);
        json_decref (record);
    }
    /* Then records whose units are gone.  First remove any temporary file
     * left by a record write interrupted by a crash: no write can be in
     * progress for this instance's units while the sweep runs.
     */
    if (ctx->record_dir) {
        if (sdexec_record_remove_tmp (ctx->record_dir, ctx->sweep_suffix) < 0
            && errno != ENOENT)
            flux_log_error (ctx->h,
                            "error removing temporary records in %s",
                            ctx->record_dir);
        if (!(names = sdexec_record_list (ctx->record_dir,
                                          ctx->sweep_suffix))) {
            if (errno != ENOENT) {
                errprintf (error,
                           "error listing unit records in %s: %s",
                           ctx->record_dir,
                           strerror (errno));
                goto done;
            }
        }
        else {
            json_array_foreach (names, index, entry) {
                const char *name = json_string_value (entry);
                json_t *record;

                if (json_object_get (seen, name))
                    continue;
                if (!(record = sdexec_record_read (ctx->record_dir, name))) {
                    flux_log_error (ctx->h, "recover %s: reading record", name);
                    continue;
                }
                recover_unit (ctx, name, NULL, record);
                json_decref (record);
            }
        }
    }
    rc = 0;
done:
    json_decref (names);
    json_decref (seen);
    return rc;
}

/* The sweep is complete: the process table is now authoritative, so
 * requeue the requests sweep_defer() held, in arrival order, ahead of any
 * that arrived since.  Pushing each to the head of the queue in reverse
 * keeps their order.
 */
static void sweep_finish (struct sdexec_ctx *ctx)
{
    const flux_msg_t *msg;

    if (ctx->f_sweep || ctx->f_version)
        return; // wait for both the unit list and the version
    ctx->swept = true;
    flux_watcher_stop (ctx->sweep_timer);
    if (ctx->sweep_warned)
        flux_log (ctx->h, LOG_INFO, "unit recovery sweep complete");
    while ((msg = flux_msglist_last (ctx->deferred))) {
        if (flux_requeue (ctx->h, msg, FLUX_RQ_HEAD) < 0)
            flux_log_error (ctx->h, "error requeuing deferred request");
        flux_msglist_delete (ctx->deferred);
    }
}

static int sweep_request (struct sdexec_ctx *ctx);

/* The unit list has arrived.  sdbus holds a request sent before its D-Bus
 * connection is up and answers it after connecting (retried internally on
 * a backoff), so a slow or still-starting user bus just delays this; EAGAIN
 * is answered only if the connection drops, in which case the request is
 * re-sent after a short delay.  Any other error is fatal: without the list,
 * leftover units cannot be told apart from new ones.
 */
static void sweep_continuation (flux_future_t *f, void *arg)
{
    struct sdexec_ctx *ctx = arg;
    flux_error_t error;

    if (flux_future_get (f, NULL) < 0) {
        if (errno == EAGAIN) {
            flux_future_destroy (f);
            ctx->f_sweep = NULL;
            flux_timer_watcher_reset (ctx->sweep_timer, sweep_retry_sec, 0.);
            flux_watcher_start (ctx->sweep_timer);
            return;
        }
        flux_log (ctx->h,
                  LOG_CRIT,
                  "unit recovery sweep: ListUnitsByPatterns: %s",
                  future_strerror (f, errno));
        goto error;
    }
    if (sweep_units (ctx, f, &error) < 0) {
        flux_log (ctx->h, LOG_CRIT, "unit recovery sweep: %s", error.text);
        goto error;
    }
    flux_future_destroy (f);
    ctx->f_sweep = NULL;
    /* The list is in, so the timer has nothing left to retry.  Stop it
     * now: sweep_finish() may still be waiting for the systemd version,
     * and sweep_timer_cb() would take f_sweep == NULL to mean a retry
     * after EAGAIN and start a second sweep.
     */
    flux_watcher_stop (ctx->sweep_timer);
    sweep_finish (ctx);
    return;
error:
    flux_future_destroy (f);
    ctx->f_sweep = NULL;
    flux_reactor_stop_error (flux_get_reactor (ctx->h));
}

/* Before v249, systemd can busy-loop or crash if the main process of a
 * Type=exec unit with an ExecStopPost command (which every unit with a
 * record has) exits before systemd has seen it exec (systemd commit
 * bc989831e6).  On such a user manager, run Type=exec commands through a
 * shell that waits for systemd to see the exec before running them (see
 * SDEXEC_EXEC_WRAP in libsdexec/start.h).  The cost is that a command that
 * cannot be executed is reported as exit code 126 or 127, as from a shell,
 * rather than as a systemd exec failure.
 *
 * The version string is like "257.13-1~deb13u1" or "239 (239-82.el8_10)".
 * If it cannot be read or parsed, assume the bug is present.  Exec requests
 * are held until this is known, along with the sweep (see sweep_defer()).
 */
static const int exec_fd_fix_version = 249;

static void version_continuation (flux_future_t *f, void *arg)
{
    struct sdexec_ctx *ctx = arg;
    const char *version = NULL;
    char *endptr;
    long v = 0;

    if (sdexec_property_get_read (f, "s", &version) == 0) {
        errno = 0;
        v = strtol (version, &endptr, 10);
        if (errno != 0 || endptr == version)
            v = 0;
    }
    ctx->exec_wrap = v < exec_fd_fix_version;
    if (ctx->exec_wrap)
        flux_log (ctx->h,
                  LOG_INFO,
                  "systemd %s: running Type=exec commands via /bin/sh"
                  " to avoid a bug fixed in v%d",
                  version ? version : "version unknown",
                  exec_fd_fix_version);
    flux_future_destroy (f);
    ctx->f_version = NULL;
    sweep_finish (ctx);
}

static int version_request (struct sdexec_ctx *ctx)
{
    if (!(ctx->f_version = sdexec_property_get_manager (ctx->h,
                                                        "sdbus",
                                                        ctx->rank,
                                                        "Version"))
        || flux_future_then (ctx->f_version,
                             -1,
                             version_continuation,
                             ctx) < 0) {
        flux_log_error (ctx->h, "error requesting systemd version");
        flux_future_destroy (ctx->f_version);
        ctx->f_version = NULL;
        return -1;
    }
    return 0;
}

/* The sweep timer fires either to re-send the unit list request after
 * EAGAIN, or, while the request is outstanding, to note in the log that
 * requests are being held behind a slow user bus.  It does not give up:
 * a user bus that never answers leaves sdexec requests pending, as they
 * would be without the sweep, rather than failing the module.
 */
static void sweep_timer_cb (flux_reactor_t *r,
                            flux_watcher_t *w,
                            int revents,
                            void *arg)
{
    struct sdexec_ctx *ctx = arg;

    if (!ctx->f_sweep) {
        if (sweep_request (ctx) < 0)
            flux_reactor_stop_error (r);
        return;
    }
    flux_log (ctx->h,
              LOG_WARNING,
              "unit recovery sweep has waited %.0fs for sdbus,"
              " holding %d request(s)",
              monotime_since (ctx->sweep_t0) / 1000.,
              flux_msglist_count (ctx->deferred));
    ctx->sweep_warned = true;
}

static int sweep_request (struct sdexec_ctx *ctx)
{
    char *glob;

    if (asprintf (&glob, "*%s", ctx->sweep_suffix) < 0)
        return -1;
    if (!(ctx->f_sweep = sdexec_list_units (ctx->h, "sdbus", ctx->rank, glob))
        || flux_future_then (ctx->f_sweep, -1, sweep_continuation, ctx) < 0) {
        flux_log_error (ctx->h, "unit recovery sweep: error listing units");
        flux_future_destroy (ctx->f_sweep);
        ctx->f_sweep = NULL;
        free (glob);
        return -1;
    }
    free (glob);
    /* Arm the slow-sweep warning, unless it has already been logged.
     */
    if (!ctx->sweep_warned) {
        double elapsed = monotime_since (ctx->sweep_t0) / 1000.;
        double t = sweep_warn_sec > elapsed ? sweep_warn_sec - elapsed : 0.;
        flux_timer_watcher_reset (ctx->sweep_timer, t, 0.);
        flux_watcher_start (ctx->sweep_timer);
    }
    return 0;
}

/* Start the startup sweep.  It runs asynchronously, so module load
 * completes even if the user bus is slow to come up, but until it finishes
 * sdexec holds every request that depends on the process table (see
 * sweep_defer()).  So a wait can never race the sweep and draw a false
 * ESRCH, which a recovery wait (bgexec) must treat as a lost process: it
 * is answered once the leftovers have been adopted.
 */
static int sweep_start (struct sdexec_ctx *ctx)
{
    flux_reactor_t *r = flux_get_reactor (ctx->h);

    if (!(ctx->sweep_timer =
              flux_timer_watcher_create (r, 0., 0., sweep_timer_cb, ctx)))
        return -1;
    monotime (&ctx->sweep_t0);
    if (version_request (ctx) < 0)
        return -1;
    return sweep_request (ctx);
}

/* The node is online, that is, fit to be given new work, once nothing left
 * over from before this module loaded is still running on it.  A unit
 * recovered by the startup sweep that is running or stopping holds the node
 * offline unless a client has attached a waiter to it, which is taken to
 * mean the unit belongs to a job that has been reclaimed.  A flux unit still
 * running on the system instance (housekeeping, prolog, epilog) also holds
 * it offline.  Units started by this module never do.
 *
 * N.B. a client that reclaims recovered units must not wait for this node to
 * come online before attaching its waiters, or neither will happen.
 */
static bool sdproc_blocks_online (struct sdproc *proc)
{
    if (!proc->recovered || proc->waiter)
        return false;
    switch (sdexec_unit_state (proc->unit)) {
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

static int online_blocker_count (struct sdexec_ctx *ctx, bool log)
{
    struct sdproc *proc;
    int count = 0;

    proc = zlistx_first (ctx->procs);
    while (proc) {
        if (sdproc_blocks_online (proc)) {
            if (log)
                flux_log (ctx->h,
                          LOG_ERR,
                          "%s needs cleanup",
                          sdexec_unit_name (proc->unit));
            count++;
        }
        proc = zlistx_next (ctx->procs);
    }
    return count;
}

static void join_continuation (flux_future_t *f, void *arg)
{
    struct sdexec_ctx *ctx = arg;

    if (flux_future_get (f, NULL) < 0) {
        flux_log (ctx->h,
                  LOG_ERR,
                  "groups.join %s: %s",
                  online_group,
                  future_strerror (f, errno));
        flux_reactor_stop_error (flux_get_reactor (ctx->h));
        return;
    }
    ctx->online = true;
}

/* Called before the reactor blocks, i.e. after every handler of the loop
 * iteration has run, until the node is online.  So any event that clears
 * the last blocker is noticed without each one having to check.  Leaving
 * the group is left to the groups module, which does it when this module
 * disconnects.
 */
static void online_check_cb (flux_reactor_t *r,
                             flux_watcher_t *w,
                             int revents,
                             void *arg)
{
    struct sdexec_ctx *ctx = arg;
    int blockers;

    if (!ctx->swept || ctx->tearing_down)
        return;
    /* Count first: the system instance check must not skip the logging of
     * blocking units the one time it happens.
     */
    blockers = online_blocker_count (ctx, !ctx->blocked_logged);
    if (blockers > 0 || (ctx->sysmon && !sysmon_is_clean (ctx->sysmon))) {
        if (!ctx->blocked_logged) {
            flux_log (ctx->h,
                      LOG_ERR,
                      "node is dirty until cleanup is complete");
            ctx->blocked_logged = true;
        }
        return;
    }
    flux_watcher_stop (w);
    if (ctx->blocked_logged)
        flux_log (ctx->h, LOG_ERR, "cleanup complete - node is online");
    if (!(ctx->f_join = flux_rpc_pack (ctx->h,
                                       "groups.join",
                                       FLUX_NODEID_ANY,
                                       0,
                                       "{s:s}",
                                       "name", online_group))
        || flux_future_then (ctx->f_join, -1, join_continuation, ctx) < 0) {
        flux_log_error (ctx->h, "error sending groups.join request");
        flux_reactor_stop_error (r);
    }
}

static struct flux_msg_handler_spec htab[] = {
    { FLUX_MSGTYPE_REQUEST,
      "disconnect",
      disconnect_cb,
      0
    },
    { FLUX_MSGTYPE_REQUEST,
      "exec",
      exec_cb,
      0
    },
    { FLUX_MSGTYPE_REQUEST,
      "write",
      write_cb,
      0
    },
    { FLUX_MSGTYPE_REQUEST,
      "kill",
      kill_cb,
      0
    },
    { FLUX_MSGTYPE_REQUEST,
      "wait",
      wait_cb,
      0
    },
    { FLUX_MSGTYPE_REQUEST,
      "list",
      list_cb,
      0
    },
    { FLUX_MSGTYPE_REQUEST,
      "stats-get",
      stats_cb,
      0
    },
    { FLUX_MSGTYPE_REQUEST,
      "config-reload",
      config_reload_cb,
      0
    },
    FLUX_MSGHANDLER_TABLE_END
};

static void sdexec_ctx_destroy (struct sdexec_ctx *ctx)
{
    if (ctx) {
        int saved_errno = errno;
        flux_msg_handler_delvec (ctx->handlers);
        ctx->unloading = true;
        if (ctx->procs) {
            struct sdproc *proc;
            proc = zlistx_first (ctx->procs);
            while (proc) {
                const char *errstr = "sdexec module is unloading";
                /* A background process whose client already received its
                 * "started" response (request_done) owes no further response.
                 */
                if (!proc->request_done
                    && flux_respond_error (ctx->h,
                                           proc->exec_request,
                                           ENOSYS,
                                           errstr) < 0)
                    flux_log_error (ctx->h, "error responding to exec request");
                /* Fail any parked wait request the same way. */
                if (proc->waiter
                    && flux_respond_error (ctx->h,
                                           proc->waiter,
                                           ENOSYS,
                                           errstr) < 0)
                    flux_log_error (ctx->h, "error responding to wait request");
                proc = zlistx_next (ctx->procs);
            }
            zlistx_destroy (&ctx->procs);
        }
        flux_msglist_destroy (ctx->kills);
        free (ctx->local_uri);
        free (ctx->instance_name);
        if (ctx->deferred) {
            const flux_msg_t *msg;
            while ((msg = flux_msglist_pop (ctx->deferred))) {
                if (flux_respond_error (ctx->h,
                                        msg,
                                        ENOSYS,
                                        "sdexec module is unloading") < 0)
                    flux_log_error (ctx->h, "error responding to request");
                flux_msg_decref (msg);
            }
            flux_msglist_destroy (ctx->deferred);
        }
        flux_future_destroy (ctx->f_sweep);
        flux_future_destroy (ctx->f_version);
        flux_watcher_destroy (ctx->sweep_timer);
        sysmon_destroy (ctx->sysmon);
        flux_watcher_destroy (ctx->online_check);
        flux_future_destroy (ctx->f_join);
        free (ctx->sweep_suffix);
        free (ctx->record_dir);
        free (ctx);
        errno = saved_errno;
    }
}

/* Render jobid-path as an instance name usable in a systemd unit name:
 * the leading separator is dropped, further separators become dashes, the
 * "ƒ" F58 prefix of each job ID becomes the plain "f" of the f58plain
 * encoding, and any other character systemd would reject also becomes a
 * dash, so a root name from a foreign launcher cannot invalidate every
 * unit name.  The last mapping is lossy, which is acceptable: the names
 * Flux itself produces never trigger it.
 * N.B. job IDs are already plain if the enclosing instance encoded the path
 * with FLUX_F58_FORCE_ASCII set, so both forms yield the same name.
 * Ex: "/sys/ƒABC" -> "sys-fABC".  Caller must free.
 */
static char *unit_name_suffix (const char *path)
{
    char *name;
    char *w;
    const char *r = path;

    if (!(name = malloc (strlen (path) + 1)))
        return NULL;
    if (*r == '/')
        r++;
    w = name;
    while (*r != '\0') {
        unsigned char c = *r;
        bool f58_prefix = (c == 0xc6 && (unsigned char)r[1] == 0x92);

        r += f58_prefix ? 2 : 1;
        if (f58_prefix)
            *w++ = 'f';
        else if (isalnum (c) || c == ':' || c == '_' || c == '.')
            *w++ = c;
        else
            *w++ = '-'; // "/", and anything systemd would reject
    }
    *w = '\0';
    return name;
}

/* Does this node host more than one broker?  If so, those brokers share a
 * systemd user instance and their unit names must be distinguished by rank.
 *
 * The answer comes from the RFC 34 taskmap in the broker.mapping attribute,
 * decoded once here and cached, since it cannot change while the module is
 * loaded.  Return true if it is unavailable or cannot be decoded: adding a
 * rank that was not needed costs a few characters, while omitting one that
 * was needed lets two brokers collide on a unit name.
 */
static bool node_is_shared (flux_t *h, uint32_t rank)
{
    const char *s;
    struct taskmap *map;
    flux_error_t error;
    int nodeid;
    bool shared = true;

    if (!(s = flux_attr_get (h, "broker.mapping")))
        return true;
    if (!(map = taskmap_decode (s, &error))) {
        flux_log (h,
                  LOG_ERR,
                  "could not decode broker.mapping: %s",
                  error.text);
        return true;
    }
    if ((nodeid = taskmap_nodeid (map, rank)) >= 0)
        shared = taskmap_ntasks (map, nodeid) > 1;
    taskmap_destroy (map);
    return shared;
}

/* The startup sweep re-adopts units a previous incarnation of this module
 * started.  Every unit sdexec creates ends with this instance's suffix
 * (":<instance>.service", with the broker rank before the instance name
 * when the node is shared), so matching on the suffix finds this sdexec's
 * units and records and no others: not another instance's, and not a
 * sibling rank's.
 */
static char *sweep_suffix (struct sdexec_ctx *ctx)
{
    char *suffix;
    int rc;

    if (ctx->append_rank) {
        rc = asprintf (&suffix,
                       ":%lu-%s.service",
                       (unsigned long)ctx->rank,
                       ctx->instance_name);
    }
    else
        rc = asprintf (&suffix, ":%s.service", ctx->instance_name);
    return rc < 0 ? NULL : suffix;
}

static struct sdexec_ctx *sdexec_ctx_create (flux_t *h)
{
    struct sdexec_ctx *ctx;
    const char *s;

    if (!(ctx = calloc (1, sizeof (*ctx))))
        return NULL;
    ctx->h = h;
    if (flux_get_rank (h, &ctx->rank) < 0)
        goto error;
    if (!(s = flux_attr_get (h, "local-uri"))
        || !(ctx->local_uri = strdup (s)))
        goto error;
    /* Derive the unit name suffix from jobid-path once: it is immutable,
     * and a mid-flight change would strand every unit already named with
     * the old value.
     */
    if (!(s = flux_attr_get (h, "jobid-path"))
        || !(ctx->instance_name = unit_name_suffix (s)))
        goto error;
    ctx->append_rank = node_is_shared (h, ctx->rank);
    if (!(ctx->sweep_suffix = sweep_suffix (ctx)))
        goto error;
    if (!(ctx->procs = zlistx_new ())
        || !(ctx->kills = flux_msglist_create ())
        || !(ctx->deferred = flux_msglist_create ()))
        goto error;
    zlistx_set_destructor (ctx->procs, sdproc_destructor);
    return ctx;
error:
    sdexec_ctx_destroy (ctx);
    return NULL;
}

/* Check if the sdbus module is loaded on the local rank by pinging its
 * stats-get method.  N.B. sdbus handles its D-bus connect asynchronously
 * so stats-get should be responsive even if D-Bus is not.
 */
static int sdbus_is_loaded (flux_t *h,
                            const char *service,
                            uint32_t rank,
                            flux_error_t *error)
{
    flux_future_t *f;
    char topic[256];

    snprintf (topic, sizeof (topic), "%s.stats-get", service);
    if (!(f = flux_rpc (h, topic, NULL, rank, 0))
        || flux_rpc_get (f, NULL) < 0) {
        if (errno == ENOSYS)
            errprintf (error, "%s module is not loaded", service);
        else
            errprintf (error, "%s: %s", service, future_strerror (f, errno));
        flux_future_destroy (f);
        return -1;
    }
    flux_future_destroy (f);
    return 0;
}

static int check_security_version (void)
{
#if HAVE_FLUX_SECURITY
    int major, minor;

    if (flux_security_version (&major, &minor, NULL) < 0
        || (major == 0 && minor < 14)) {
        errno = EINVAL;
        return -1;
    }
#endif /* HAVE_FLUX_SECURITY */
    return 0;
}

/* Module options:
 *   sys_glob=GLOB     restrict system instance monitoring to units matching
 *                     GLOB (default "flux-*"), e.g. to isolate a test.
 *   sys_service=NAME  monitor "system" units through sdbus instance NAME
 *                     (default "sdbus-sys"), e.g. so a test can use the
 *                     user instance.
 */
static int parse_args (int argc,
                       char **argv,
                       const char **sys_glob,
                       const char **sys_service,
                       flux_error_t *error)
{
    for (int i = 0; i < argc; i++) {
        if (strstarts (argv[i], "sys_glob="))
            *sys_glob = argv[i] + 9;
        else if (strstarts (argv[i], "sys_service="))
            *sys_service = argv[i] + 12;
        else {
            errprintf (error, "%s: unknown option", argv[i]);
            errno = EINVAL;
            return -1;
        }
    }
    return 0;
}

/* An instance that was started as a job of another instance has the
 * parent-uri attribute.  modprobe.toml uses the same test for sdbus-sys.
 */
static bool is_subinstance (flux_t *h)
{
    return flux_attr_get (h, "parent-uri") != NULL;
}

int mod_main (flux_t *h, int argc, char **argv)
{
    struct sdexec_ctx *ctx;
    flux_error_t error;
    const char *sys_glob = "flux-*";
    const char *sys_service = "sdbus-sys";
    int rc = -1;

    /* sdexec launches work in transient Type=notify containers, but
     * this functionality requires flux-security v0.14.0 or greater.
     * Check for correct flux-security version here and abort if the
     * requirement is not met (check is skipped if flux-core is not
     * built with flux-security):
     */
    if (check_security_version () < 0) {
        flux_log (h, LOG_ERR, "sdexec requires flux-security >= v0.14.0 ");
        return -1;
    }

    if (!(ctx = sdexec_ctx_create (h)))
        goto error;
    if (sdexec_configure (ctx, flux_get_conf (h), &error) < 0) {
        flux_log (h, LOG_ERR, "%s", error.text);
        goto error;
    }
    if (flux_msg_handler_addvec_ex (h,
                                    MODULE_NAME,
                                    htab,
                                    ctx,
                                    &ctx->handlers) < 0)
        goto error;
    if (parse_args (argc, argv, &sys_glob, &sys_service, &error) < 0) {
        flux_log (h, LOG_ERR, "%s", error.text);
        goto error;
    }
    if (sdbus_is_loaded (h, "sdbus", ctx->rank, &error) < 0) {
        flux_log (h, LOG_ERR, "%s", error.text);
        goto error;
    }
    /* Only the system instance runs flux units on the systemd system
     * instance, so only it waits for them.  A subinstance on a shared node
     * would otherwise wait for the units of other jobs.
     */
    if (!is_subinstance (h)) {
        if (sdbus_is_loaded (h, sys_service, ctx->rank, &error) < 0
            || !(ctx->sysmon = sysmon_create (h,
                                              ctx->rank,
                                              sys_service,
                                              sys_glob,
                                              &error))) {
            flux_log (h, LOG_ERR, "%s", error.text);
            goto error;
        }
    }
    if (!(ctx->online_check = flux_prepare_watcher_create (flux_get_reactor (h),
                                                           online_check_cb,
                                                           ctx)))
        goto error;
    flux_watcher_start (ctx->online_check);
    if (sweep_start (ctx) < 0)
        goto error;
    if (flux_reactor_run (flux_get_reactor (h), 0) < 0) {
        flux_log_error (h, "reactor exited abnormally");
        goto error;
    }
    teardown_units (ctx);
    rc = 0;
error:
    sdexec_ctx_destroy (ctx);
    return rc;
}

// vi:ts=4 sw=4 expandtab
