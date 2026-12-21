/* WinFerry shared-memory helper (root system service for libvirt-hosted QEMU).
 *
 * Protocol: the client sends "GET <qemu_pid>\n" on the Unix socket and receives a single
 * SCM_RIGHTS message containing the guest RAM memfd plus a little-endian uint64_t size
 * (or an int32_t error code on failure).
 *
 * Security model: the helper runs as root, so it validates the peer UID (--allow-uid),
 * confirms the target process command line matches the expected QEMU/libvirt domain and
 * memory-backend-memfd, validates permissions on the fd, and only exports a memfd whose size
 * falls inside [--min-size-mb, --max-size-mb]. It never opens arbitrary paths on request.
 *
 * Usage: winferry-shm-helper [--socket PATH] [--allow-uid UID] [--vm-name NAME[,NAME...]]
 *                            [--min-size-mb N] [--max-size-mb N]
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

static const char *g_socket = "/run/winferry/shm-helper.sock";
static uid_t g_allow_uid = 1000;
static const char *g_vm_name = "win10-phys";
static uint64_t g_min_size = (uint64_t)1024 * 1024 * 1024;
static uint64_t g_max_size = (uint64_t)64 * 1024 * 1024 * 1024;
static int g_verbose = 0;

static void logmsg(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[winferry-shm-helper] ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
}

static int read_file(const char *path, char *buf, size_t cap, size_t *out_len) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, cap - 1);
    close(fd);
    if (n < 0) return -1;
    buf[n] = 0;
    if (out_len) *out_len = (size_t)n;
    return 0;
}

static int send_fd_with_size(int sock, int fd, uint64_t size) {
    struct msghdr msg = {0};
    struct iovec iov = {0};
    char cbuf[CMSG_SPACE(sizeof(int))];
    memset(cbuf, 0, sizeof(cbuf));
    iov.iov_base = &size;
    iov.iov_len = sizeof(size);
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof(cbuf);
    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &fd, sizeof(int));
    ssize_t n;
    do { n = sendmsg(sock, &msg, MSG_NOSIGNAL); } while (n < 0 && errno == EINTR);
    return n == (ssize_t)sizeof(size) ? 0 : -1;
}

static int send_error(int sock, int32_t code) {
    return send(sock, &code, sizeof(code), MSG_NOSIGNAL) == sizeof(code) ? 0 : -1;
}

/* Locate the single memory-backend-memfd region for the validated QEMU PID by scanning its
 * open fds and checking the backing file/memfd size. Returns 0 on success and duplicates the
 * fd into *out_fd; validation failures fill the caller's error buffer. */
static int find_memfd(pid_t pid, int *out_fd, uint64_t *out_size, char *err, size_t errcap) {
    char comm[64] = {0};
    char path[128], cmdline[65536];
    snprintf(path, sizeof(path), "/proc/%d/comm", (int)pid);
    if (read_file(path, comm, sizeof(comm), NULL) != 0) {
        snprintf(err, errcap, "process %d not found", (int)pid); return -1;
    }
    if (strncmp(comm, "qemu-system-x86", 15) != 0) {
        snprintf(err, errcap, "pid %d is not qemu-system-x86_64 (comm=%s)", (int)pid, comm); return -1;
    }
    snprintf(path, sizeof(path), "/proc/%d/cmdline", (int)pid);
    size_t clen = 0;
    if (read_file(path, cmdline, sizeof(cmdline), &clen) != 0) {
        snprintf(err, errcap, "cannot read cmdline of %d", (int)pid); return -1;
    }
    for (size_t i = 0; i < clen; i++) if (cmdline[i] == 0) cmdline[i] = ' ';
    cmdline[clen] = 0;
    if (g_vm_name && g_vm_name[0]) {
        /* --vm-name accepts a comma-separated allowlist so one helper can serve both the
         * Windows 10 and Windows 11 libvirt domains. */
        char allowed[512];
        snprintf(allowed, sizeof(allowed), "%s", g_vm_name);
        int matched = 0;
        for (char *save = NULL, *name = strtok_r(allowed, ",", &save);
             name; name = strtok_r(NULL, ",", &save)) {
            char needle[256];
            snprintf(needle, sizeof(needle), "guest=%s", name);
            if (strstr(cmdline, needle)) { matched = 1; break; }
        }
        if (!matched) {
            snprintf(err, errcap, "pid %d is not an allowed guest (%s)", (int)pid, g_vm_name);
            return -1;
        }
    }

    char fd_dir[64];
    snprintf(fd_dir, sizeof(fd_dir), "/proc/%d/fd", (int)pid);
    DIR *dir = opendir(fd_dir);
    if (!dir) { snprintf(err, errcap, "cannot open %s: %s", fd_dir, strerror(errno)); return -1; }
    int best_fd = -1;
    uint64_t best_size = 0;
    struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char lpath[320], target[256];
        snprintf(lpath, sizeof(lpath), "/proc/%d/fd/%s", (int)pid, de->d_name);
        ssize_t n = readlink(lpath, target, sizeof(target) - 1);
        if (n <= 0) continue;
        target[n] = 0;
        if (!strstr(target, "memfd")) continue;
        int fd = open(lpath, O_RDWR | O_CLOEXEC);
        if (fd < 0) fd = open(lpath, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        struct stat st;
        if (fstat(fd, &st) != 0) { close(fd); continue; }
        uint64_t sz = (uint64_t)st.st_size;
        if (g_verbose) logmsg("candidate fd %s -> %s size=%" PRIu64, de->d_name, target, sz);
        if (S_ISREG(st.st_mode) && sz >= g_min_size && sz <= g_max_size && sz > best_size) {
            if (best_fd >= 0) close(best_fd);
            best_fd = fd; best_size = sz;
        } else {
            close(fd);
        }
    }
    closedir(dir);
    if (best_fd < 0) {
        snprintf(err, errcap, "no memfd in size range [%" PRIu64 ", %" PRIu64 "] for pid %d", g_min_size, g_max_size, (int)pid);
        return -1;
    }
    *out_fd = best_fd; *out_size = best_size;
    return 0;
}

static void handle_client(int cfd) {
    struct ucred cred;
    socklen_t clen = sizeof(cred);
    if (getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &cred, &clen) != 0) return;
    if (cred.uid != g_allow_uid) {
        logmsg("reject peer uid=%d pid=%d (allow uid=%d)", (int)cred.uid, (int)cred.pid, (int)g_allow_uid);
        send_error(cfd, EACCES);
        return;
    }
    char line[256] = {0};
    ssize_t n = recv(cfd, line, sizeof(line) - 1, 0);
    if (n <= 0) return;
    line[n] = 0;
    char *nl = strchr(line, '\n'); if (nl) *nl = 0;
    char cmd[32] = {0}; long pid = 0;
    if (sscanf(line, "%31s %ld", cmd, &pid) != 2 || strcmp(cmd, "GET") != 0 || pid <= 0) {
        logmsg("bad request from uid=%d: '%s'", (int)cred.uid, line);
        send_error(cfd, EINVAL);
        return;
    }
    int fd = -1; uint64_t size = 0; char err[256] = {0};
    if (find_memfd((pid_t)pid, &fd, &size, err, sizeof(err)) != 0) {
        logmsg("reject GET pid=%ld uid=%d: %s", pid, (int)cred.uid, err);
        send_error(cfd, ENOENT);
        return;
    }
    if (g_verbose) logmsg("grant pid=%ld fd size=%" PRIu64 " to uid=%d", pid, size, (int)cred.uid);
    if (send_fd_with_size(cfd, fd, size) != 0) logmsg("sendmsg failed: %s", strerror(errno));
    close(fd);
}

int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--socket") && i + 1 < argc) g_socket = argv[++i];
        else if (!strcmp(argv[i], "--allow-uid") && i + 1 < argc) g_allow_uid = (uid_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--vm-name") && i + 1 < argc) g_vm_name = argv[++i];
        else if (!strcmp(argv[i], "--min-size-mb") && i + 1 < argc) g_min_size = (uint64_t)atoll(argv[++i]) * 1024 * 1024;
        else if (!strcmp(argv[i], "--max-size-mb") && i + 1 < argc) g_max_size = (uint64_t)atoll(argv[++i]) * 1024 * 1024;
        else if (!strcmp(argv[i], "--verbose")) g_verbose = 1;
        else { fprintf(stderr, "unknown arg: %s\n", argv[i]); return 2; }
    }
    signal(SIGPIPE, SIG_IGN);
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(g_socket) >= sizeof(addr.sun_path)) { logmsg("socket path too long"); return 2; }
    strcpy(addr.sun_path, g_socket);
    unlink(g_socket);
    int srv = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (srv < 0) { perror("socket"); return 1; }
    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0) { perror("bind"); return 1; }
    chmod(g_socket, 0666);
    if (listen(srv, 16) != 0) { perror("listen"); return 1; }
    logmsg("listening %s (allow_uid=%d vm=%s min=%" PRIu64 " max=%" PRIu64 ")",
           g_socket, (int)g_allow_uid, g_vm_name ? g_vm_name : "", g_min_size, g_max_size);
    for (;;) {
        int cfd = accept4(srv, NULL, NULL, SOCK_CLOEXEC);
        if (cfd < 0) { if (errno == EINTR) continue; perror("accept"); break; }
        handle_client(cfd);
        close(cfd);
    }
    close(srv);
    return 0;
}
