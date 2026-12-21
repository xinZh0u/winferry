/*
 * Process, filesystem, logging, and text utilities shared by the Linux tools.
 *
 * WfCmdResult owns its stdout/stderr buffers. Subprocess execution is fork/exec without a
 * shell; timeouts terminate the whole process group so helper children cannot linger.
 */
#ifndef WF_UTIL_H
#define WF_UTIL_H

#include <glib.h>
#include <sys/types.h>

typedef struct {
    gboolean ok;       /* normal exit with status 0 */
    gboolean timeout;
    int exit_code;
    char *out;         /* stdout (UTF-8, trimmed by callers if needed) */
    char *err;         /* stderr */
} WfCmdResult;

void wf_log_init(const char *tag);
void wf_log(const char *fmt, ...) G_GNUC_PRINTF(1, 2);

/* Run argv synchronously without a shell, capturing stdout/stderr. Returns always non-NULL. */
WfCmdResult wf_run_command(const char *const *argv, int timeout_ms);
void wf_cmd_result_clear(WfCmdResult *r);
/* Human readable first error line, newly allocated. */
char *wf_cmd_result_error_text(const WfCmdResult *r);

char *wf_home_subpath(const char *rel);
gboolean wf_mkdir_parent(const char *file_path);
gboolean wf_write_file_atomic(const char *path, const char *data, gsize len);

/* Best-effort decode of Windows console/PowerShell bytes into valid UTF-8. */
char *wf_text_to_utf8(const char *data, gsize len);

/* PID helpers used by the control center for the separately running forwarding client. */
gboolean wf_pid_alive(pid_t pid);
char *wf_proc_cmdline(pid_t pid); /* newly allocated, NULs -> spaces */
gboolean wf_read_pid_file(const char *path, pid_t *out_pid);
gboolean wf_write_pid_file(const char *path, pid_t pid);

/* Spawn /bin/bash -c script detached, inheriting nothing, with cwd. Returns pid. */
gboolean wf_spawn_detached_bash(const char *script, const char *cwd, pid_t *out_pid);

#endif
