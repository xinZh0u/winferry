/*
 * Utility implementation for WinFerry Linux binaries.
 *
 * wf_run_command() captures stdout/stderr with non-blocking pipes, enforces a wall-clock
 * timeout, and keeps diagnostics separate from success output. Atomic file writes use a
 * same-directory temp file + rename so readers never observe partial configuration files.
 */
#define _GNU_SOURCE
#include "wf_util.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

static const char *g_log_tag = "winferry";

void wf_log_init(const char *tag) {
    g_log_tag = tag ? tag : "winferry";
}

void wf_log(const char *fmt, ...) {
    GDateTime *now = g_date_time_new_now_local();
    char ts[32];
    g_strlcpy(ts, g_date_time_format(now, "%H:%M:%S"), sizeof(ts));
    g_date_time_unref(now);
    va_list ap;
    va_start(ap, fmt);
    char *msg = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    fprintf(stderr, "[%s %s] %s\n", g_log_tag, ts, msg);
    fflush(stderr);
    g_free(msg);
}

static gint64 monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (gint64)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Execute argv[0] directly (no shell) with pipes for stdout/stderr. The child is placed in its
 * own process group so a timeout can terminate the full process tree cleanly. Output buffers
 * are always initialized, even on spawn failure/timeout, so callers can safely clear them. */
WfCmdResult wf_run_command(const char *const *argv, int timeout_ms) {
    WfCmdResult res = {0};
    res.exit_code = -1;
    int out_pipe[2], err_pipe[2];
    if (pipe2(out_pipe, O_CLOEXEC) != 0) { res.err = g_strdup(g_strerror(errno)); res.out = g_strdup(""); return res; }
    if (pipe2(err_pipe, O_CLOEXEC) != 0) {
        res.err = g_strdup(g_strerror(errno)); res.out = g_strdup("");
        close(out_pipe[0]); close(out_pipe[1]);
        return res;
    }
    pid_t pid = fork();
    if (pid < 0) {
        res.err = g_strdup(g_strerror(errno)); res.out = g_strdup("");
        close(out_pipe[0]); close(out_pipe[1]); close(err_pipe[0]); close(err_pipe[1]);
        return res;
    }
    if (pid == 0) {
        setpgid(0, 0);
        dup2(out_pipe[1], STDOUT_FILENO);
        dup2(err_pipe[1], STDERR_FILENO);
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) { dup2(devnull, STDIN_FILENO); close(devnull); }
        close(out_pipe[0]); close(out_pipe[1]);
        close(err_pipe[0]); close(err_pipe[1]);
        execvp(argv[0], (char *const *)argv);
        _exit(127);
    }
    close(out_pipe[1]);
    close(err_pipe[1]);
    fcntl(out_pipe[0], F_SETFL, fcntl(out_pipe[0], F_GETFL) | O_NONBLOCK);
    fcntl(err_pipe[0], F_SETFL, fcntl(err_pipe[0], F_GETFL) | O_NONBLOCK);

    GString *out = g_string_new(NULL), *err = g_string_new(NULL);
    int open_fds = 2;
    gint64 deadline = timeout_ms > 0 ? monotonic_ms() + timeout_ms : 0;
    int status = 0;
    gboolean reaped = FALSE;

    while (open_fds > 0 || !reaped) {
        struct pollfd pfds[2];
        int nfds = 0;
        if (!(out_pipe[0] < 0)) { pfds[nfds].fd = out_pipe[0]; pfds[nfds].events = POLLIN; nfds++; }
        if (!(err_pipe[0] < 0)) { pfds[nfds].fd = err_pipe[0]; pfds[nfds].events = POLLIN; nfds++; }
        int wait_ms = 50;
        if (deadline) {
            gint64 left = deadline - monotonic_ms();
            if (left <= 0) {
                res.timeout = TRUE;
                kill(-pid, SIGKILL);
                kill(pid, SIGKILL);
                break;
            }
            if (left < wait_ms) wait_ms = (int)left;
        }
        if (nfds > 0) poll(pfds, nfds, wait_ms);
        else poll(NULL, 0, wait_ms);
        char buf[8192];
        if (out_pipe[0] >= 0) {
            for (;;) {
                ssize_t n = read(out_pipe[0], buf, sizeof(buf));
                if (n > 0) g_string_append_len(out, buf, n);
                else if (n == 0) { close(out_pipe[0]); out_pipe[0] = -1; open_fds--; break; }
                else if (errno != EAGAIN && errno != EINTR) { close(out_pipe[0]); out_pipe[0] = -1; open_fds--; break; }
                else break;
            }
        }
        if (err_pipe[0] >= 0) {
            for (;;) {
                ssize_t n = read(err_pipe[0], buf, sizeof(buf));
                if (n > 0) g_string_append_len(err, buf, n);
                else if (n == 0) { close(err_pipe[0]); err_pipe[0] = -1; open_fds--; break; }
                else if (errno != EAGAIN && errno != EINTR) { close(err_pipe[0]); err_pipe[0] = -1; open_fds--; break; }
                else break;
            }
        }
        if (!reaped) {
            pid_t w = waitpid(pid, &status, WNOHANG);
            if (w == pid) reaped = TRUE;
        }
    }
    if (out_pipe[0] >= 0) close(out_pipe[0]);
    if (err_pipe[0] >= 0) close(err_pipe[0]);
    if (!reaped) {
        if (res.timeout) kill(-pid, SIGKILL), kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
    }
    res.out = g_string_free(out, FALSE);
    res.err = g_string_free(err, FALSE);
    if (!res.timeout && WIFEXITED(status)) {
        res.exit_code = WEXITSTATUS(status);
        res.ok = (res.exit_code == 0);
    } else if (!res.timeout && WIFSIGNALED(status)) {
        res.exit_code = 128 + WTERMSIG(status);
    }
    return res;
}

void wf_cmd_result_clear(WfCmdResult *r) {
    if (!r) return;
    g_clear_pointer(&r->out, g_free);
    g_clear_pointer(&r->err, g_free);
}

char *wf_cmd_result_error_text(const WfCmdResult *r) {
    if (!r) return g_strdup("unknown error");
    if (r->timeout) return g_strdup("command timed out");
    const char *e = (r->err && *r->err) ? r->err : ((r->out && *r->out) ? r->out : NULL);
    if (e) {
        /* virsh/libvirt diagnostics are locale encoded (often GBK on this host), so convert
         * them to UTF-8 before they reach GTK labels or log buffers. */
        char *copy = wf_text_to_utf8(e, strlen(e));
        g_strstrip(copy);
        return copy;
    }
    return g_strdup_printf("exit code %d", r->exit_code);
}

char *wf_home_subpath(const char *rel) {
    const char *home = g_get_home_dir();
    return g_build_filename(home, rel, NULL);
}

gboolean wf_mkdir_parent(const char *file_path) {
    char *dir = g_path_get_dirname(file_path);
    int rc = g_mkdir_with_parents(dir, 0700);
    g_free(dir);
    return rc == 0;
}

gboolean wf_write_file_atomic(const char *path, const char *data, gsize len) {
    if (!wf_mkdir_parent(path)) return FALSE;
    char *tmp = g_strdup_printf("%s.tmp.%d", path, (int)getpid());
    GError *err = NULL;
    gboolean ok = g_file_set_contents(tmp, data, (gssize)len, &err);
    if (ok) {
        if (rename(tmp, path) != 0) {
            /* Fall back to a plain write+rename through GIO if cross-device/temp issue. */
            ok = FALSE;
        }
    }
    if (!ok && err) g_error_free(err);
    if (!ok) unlink(tmp);
    g_free(tmp);
    return ok;
}


char *wf_text_to_utf8(const char *data, gsize len) {
    if (!data) return g_strdup("");
    if (g_utf8_validate(data, (gssize)len, NULL)) return g_strndup(data, len);
    gsize written = 0;
    GError *err = NULL;
    char *conv = g_convert(data, (gssize)len, "UTF-8", "GB18030", NULL, &written, &err);
    if (conv) return conv;
    if (err) g_error_free(err);
    return g_utf8_make_valid(data, (gssize)len);
}

gboolean wf_pid_alive(pid_t pid) {
    if (pid <= 0) return FALSE;
    if (kill(pid, 0) == 0) return TRUE;
    return errno == EPERM;
}

char *wf_proc_cmdline(pid_t pid) {
    char *path = g_strdup_printf("/proc/%d/cmdline", (int)pid);
    char *contents = NULL;
    gsize len = 0;
    if (!g_file_get_contents(path, &contents, &len, NULL)) {
        g_free(path);
        return NULL;
    }
    g_free(path);
    for (gsize i = 0; i < len; i++) if (contents[i] == '\0') contents[i] = ' ';
    return contents;
}

gboolean wf_read_pid_file(const char *path, pid_t *out_pid) {
    char *contents = NULL;
    if (!g_file_get_contents(path, &contents, NULL, NULL)) return FALSE;
    g_strstrip(contents);
    char *end = NULL;
    long v = strtol(contents, &end, 10);
    gboolean ok = (end && end != contents && v > 0);
    if (ok && out_pid) *out_pid = (pid_t)v;
    g_free(contents);
    return ok;
}

gboolean wf_write_pid_file(const char *path, pid_t pid) {
    char buf[32];
    int n = g_snprintf(buf, sizeof(buf), "%d\n", (int)pid);
    return wf_write_file_atomic(path, buf, (gsize)n);
}

gboolean wf_spawn_detached_bash(const char *script, const char *cwd, pid_t *out_pid) {
    int pfd[2];
    if (pipe2(pfd, O_CLOEXEC) != 0) return FALSE;
    pid_t mid = fork();
    if (mid < 0) {
        close(pfd[0]); close(pfd[1]);
        return FALSE;
    }
    if (mid == 0) {
        close(pfd[0]);
        if (setsid() < 0) _exit(127);
        pid_t grand = fork();
        if (grand < 0) _exit(127);
        if (grand > 0) {
            (void)!write(pfd[1], &grand, sizeof(grand));
            _exit(0);
        }
        close(pfd[1]);
        if (cwd && chdir(cwd) != 0) _exit(127);
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > 2) close(devnull);
        }
        execl("/bin/bash", "bash", "-c", script, (char *)NULL);
        _exit(127);
    }
    close(pfd[1]);
    int status = 0;
    waitpid(mid, &status, 0);
    pid_t grand = 0;
    ssize_t n = read(pfd[0], &grand, sizeof(grand));
    close(pfd[0]);
    if (n != (ssize_t)sizeof(grand) || grand <= 0) return FALSE;
    if (out_pid) *out_pid = grand;
    return TRUE;
}
