/*
 * Guest RAM mapping and shared-ring accessors.
 *
 * Mapping strategy: locate the QEMU process for the libvirt domain, request the guest RAM
 * memfd from winferry-shm-helper over SCM_RIGHTS, load the AWE PFN table (QGA guest file,
 * falling back to the host-side run/shm.txt), translate each 4 KiB guest-physical page to a
 * memfd offset, and expose re-entrant helper reads/writes for the control and data rings.
 */
#define _GNU_SOURCE
#include "wf_shm.h"
#include "wf_json.h"
#include "wf_qga.h"
#include "wf_util.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#define WF_DEFAULT_PFN_FILE "/mnt/1B5373A67C417B0A/winferry/run/shm.txt"
#define WF_BELOW_4G_SIZE (2ull * 1024ull * 1024ull * 1024ull)
#define WF_ABOVE_4G_BASE (4ull * 1024ull * 1024ull * 1024ull)

int wf_find_qemu_pid(const char *guest) {
    DIR *dir = opendir("/proc");
    if (!dir) return -1;
    char needle[256];
    g_snprintf(needle, sizeof(needle), "guest=%s", guest ? guest : "win10-phys");
    struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
        if (de->d_name[0] < '0' || de->d_name[0] > '9') continue;
        char path[64];
        g_snprintf(path, sizeof(path), "/proc/%s/comm", de->d_name);
        char *comm = NULL;
        if (!g_file_get_contents(path, &comm, NULL, NULL)) continue;
        g_strstrip(comm);
        gboolean is_qemu = g_str_has_prefix(comm, "qemu-system-x86");
        g_free(comm);
        if (!is_qemu) continue;
        g_snprintf(path, sizeof(path), "/proc/%s/cmdline", de->d_name);
        char *cmd = NULL;
        gsize len = 0;
        if (!g_file_get_contents(path, &cmd, &len, NULL)) continue;
        for (gsize i = 0; i < len; i++) if (cmd[i] == '\0') cmd[i] = ' ';
        gboolean match = strstr(cmd, needle) != NULL;
        g_free(cmd);
        if (match) {
            closedir(dir);
            return (int)g_ascii_strtoll(de->d_name, NULL, 10);
        }
    }
    closedir(dir);
    return -1;
}

gboolean wf_request_memfd(pid_t qemu_pid, const char *socket_path, int *out_fd,
                          uint64_t *out_size, char **error) {
    const char *sock_path = (socket_path && *socket_path) ? socket_path : "/run/winferry/shm-helper.sock";
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) {
        if (error) *error = g_strdup_printf("socket: %s", g_strerror(errno));
        return FALSE;
    }
    struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    struct sockaddr_un addr = {0};
    addr.sun_family = AF_UNIX;
    g_strlcpy(addr.sun_path, sock_path, sizeof(addr.sun_path));
    if (connect(s, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        if (error) *error = g_strdup_printf("connect %s: %s", sock_path, g_strerror(errno));
        close(s);
        return FALSE;
    }
    char req[64];
    int rn = g_snprintf(req, sizeof(req), "GET %d\n", (int)qemu_pid);
    if (send(s, req, (size_t)rn, MSG_NOSIGNAL) != rn) {
        if (error) *error = g_strdup_printf("send helper: %s", g_strerror(errno));
        close(s);
        return FALSE;
    }
    uint64_t size = 0;
    int fd = -1;
    char cbuf[CMSG_SPACE(sizeof(int))];
    struct iovec iov = { .iov_base = &size, .iov_len = sizeof(size) };
    struct msghdr msg = {0};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof(cbuf);
    ssize_t n = recvmsg(s, &msg, 0);
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
            memcpy(&fd, CMSG_DATA(c), sizeof(int));
        }
    }
    if (n == 4 && fd < 0) {
        int32_t code = 0;
        memcpy(&code, &size, sizeof(code));
        if (error) *error = g_strdup_printf("helper refused: %s (errno %d)", g_strerror(code), code);
        close(s);
        return FALSE;
    }
    if (n != 8 || fd < 0) {
        if (error) *error = g_strdup("bad helper reply");
        if (fd >= 0) close(fd);
        close(s);
        return FALSE;
    }
    close(s);
    if (out_fd) *out_fd = fd; else close(fd);
    if (out_size) *out_size = size;
    return TRUE;
}

static gboolean parse_pfn_text(const char *text, uint64_t **out_pfns, uint32_t *out_pages,
                               uint32_t *out_buffer_id, uint32_t *out_pid, char **error) {
    char **lines = g_strsplit(text, "\n", -1);
    gboolean ok = FALSE;
    uint64_t *pfns = NULL;
    uint32_t npages = 0, buffer_id = 1, pid = 0;
    if (lines[0] && g_str_has_prefix(lines[0], "magic=WFBUF001")) {
        char **kv = g_strsplit(lines[0], " ", -1);
        uint32_t declared_pages = 0;
        for (int i = 0; kv[i]; i++) {
            if (g_str_has_prefix(kv[i], "pages="))
                declared_pages = (uint32_t)g_ascii_strtoull(kv[i] + 6, NULL, 10);
            else if (g_str_has_prefix(kv[i], "buffer_id="))
                buffer_id = (uint32_t)g_ascii_strtoull(kv[i] + 10, NULL, 10);
            else if (g_str_has_prefix(kv[i], "pid="))
                pid = (uint32_t)g_ascii_strtoull(kv[i] + 4, NULL, 10);
        }
        g_strfreev(kv);
        if (declared_pages == WF_AWE_TOTAL_PAGES) {
            pfns = g_new0(uint64_t, declared_pages);
            for (int i = 1; lines[i]; i++) {
                char *end = NULL;
                guint64 v = g_ascii_strtoull(lines[i], &end, 16);
                if (end == lines[i]) continue;
                /* Skip the index token and parse the hex PFN token. */
                char **parts = g_strsplit_set(lines[i], " \t", -1);
                guint count = 0;
                const char *hex = NULL;
                for (int j = 0; parts[j]; j++) if (*parts[j]) { count++; if (count == 2) { hex = parts[j]; break; } }
                if (count >= 2 && hex) v = g_ascii_strtoull(hex, NULL, 16);
                g_strfreev(parts);
                if (npages < declared_pages) pfns[npages++] = v;
                else break;
            }
            if (npages == declared_pages) ok = TRUE;
        }
    }
    g_strfreev(lines);
    if (!ok) {
        g_free(pfns);
        if (error) *error = g_strdup("PFN table is invalid or incomplete");
        return FALSE;
    }
    if (out_pfns) *out_pfns = pfns; else g_free(pfns);
    if (out_pages) *out_pages = npages;
    if (out_buffer_id) *out_buffer_id = buffer_id;
    if (out_pid) *out_pid = pid;
    return TRUE;
}

gboolean wf_load_pfn_file(const char *path, uint64_t **out_pfns, uint32_t *out_pages,
                          uint32_t *out_buffer_id, uint32_t *out_pid, char **error) {
    const char *p = (path && *path) ? path : WF_DEFAULT_PFN_FILE;
    char *text = NULL;
    gsize len = 0;
    if (!g_file_get_contents(p, &text, &len, NULL)) {
        if (error) *error = g_strdup_printf("cannot read PFN file %s", p);
        return FALSE;
    }
    gboolean ok = parse_pfn_text(text, out_pfns, out_pages, out_buffer_id, out_pid, error);
    g_free(text);
    return ok;
}

gboolean wf_load_pfn_qga(const char *domain, const char *guest_path,
                         uint64_t **out_pfns, uint32_t *out_pages,
                         uint32_t *out_buffer_id, uint32_t *out_pid, char **error) {
    const char *gp = (guest_path && *guest_path) ? guest_path : "C:\\Windows\\Temp\\winferry-shm.txt";
    char *data = NULL;
    gsize len = 0;
    if (!wf_qga_read_guest_file(domain, gp, &data, &len, error)) return FALSE;
    gboolean ok = parse_pfn_text(data, out_pfns, out_pages, out_buffer_id, out_pid, error);
    g_free(data);
    return ok;
}

static gboolean guest_phys_to_off(uint64_t phys, uint64_t *out) {
    if (phys < WF_BELOW_4G_SIZE) { *out = phys; return TRUE; }
    if (phys >= WF_ABOVE_4G_BASE) { *out = phys - WF_ABOVE_4G_BASE + WF_BELOW_4G_SIZE; return TRUE; }
    return FALSE;
}

gboolean wf_guest_mem_open(WfGuestMem *gm, int memfd, uint64_t size, const uint64_t *pfns,
                           uint32_t pages, char **error) {
    memset(gm, 0, sizeof(*gm));
    gm->fd = memfd;
    gm->size = size;
    gm->npages = pages;
    gm->mm = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, memfd, 0);
    if (gm->mm == MAP_FAILED) {
        if (error) *error = g_strdup_printf("mmap guest RAM: %s", g_strerror(errno));
        gm->mm = NULL;
        close(memfd);
        return FALSE;
    }
    gm->page_off = g_new(uint64_t, pages);
    for (uint32_t i = 0; i < pages; i++) {
        if (!guest_phys_to_off(pfns[i] * WF_PAGE_SIZE, &gm->page_off[i])) {
            if (error) *error = g_strdup("PFN points inside PCI MMIO hole");
            g_free(gm->page_off); gm->page_off = NULL;
            munmap(gm->mm, (size_t)size); gm->mm = NULL;
            close(memfd);
            return FALSE;
        }
    }
    return TRUE;
}

void wf_guest_mem_close(WfGuestMem *gm) {
    if (!gm) return;
    if (gm->mm) munmap(gm->mm, (size_t)gm->size);
    if (gm->fd >= 0) close(gm->fd);
    g_free(gm->page_off);
    memset(gm, 0, sizeof(*gm));
    gm->fd = -1;
}

gboolean wf_guest_mem_control_alive(WfGuestMem *gm) {
    if (!gm || !gm->mm || gm->npages == 0) return FALSE;
    uint8_t magic[8];
    if (!wf_guest_mem_read(gm, WF_CTL_OFF, magic, sizeof(magic))) return FALSE;
    if (memcmp(magic, WF_PROTO_MAGIC_CTL, 8) != 0) return FALSE;
    uint64_t pid = wf_ctl_u64(gm, WF_CTL_AGENT_PID);
    if (!pid) return FALSE;
    uint64_t hb1 = wf_ctl_u64(gm, WF_CTL_HEARTBEAT_MS);
    g_usleep(250 * 1000);
    uint64_t hb2 = wf_ctl_u64(gm, WF_CTL_HEARTBEAT_MS);
    return hb1 != 0 && hb2 != hb1;
}

gboolean wf_guest_mem_read(WfGuestMem *gm, uint64_t off, void *dst, size_t len) {
    uint8_t *out = dst;
    size_t pos = 0;
    while (pos < len) {
        uint64_t cur = off + pos;
        uint32_t pi = (uint32_t)(cur / WF_PAGE_SIZE);
        uint32_t ip = (uint32_t)(cur % WF_PAGE_SIZE);
        if (pi >= gm->npages || gm->page_off[pi] + ip >= gm->size) return FALSE;
        size_t chunk = MIN(len - pos, WF_PAGE_SIZE - ip);
        if (gm->page_off[pi] + ip + chunk > gm->size) return FALSE;
        memcpy(out + pos, gm->mm + gm->page_off[pi] + ip, chunk);
        pos += chunk;
    }
    return TRUE;
}

gboolean wf_guest_mem_write(WfGuestMem *gm, uint64_t off, const void *src, size_t len) {
    const uint8_t *in = src;
    size_t pos = 0;
    while (pos < len) {
        uint64_t cur = off + pos;
        uint32_t pi = (uint32_t)(cur / WF_PAGE_SIZE);
        uint32_t ip = (uint32_t)(cur % WF_PAGE_SIZE);
        if (pi >= gm->npages || gm->page_off[pi] + ip >= gm->size) return FALSE;
        size_t chunk = MIN(len - pos, WF_PAGE_SIZE - ip);
        if (gm->page_off[pi] + ip + chunk > gm->size) return FALSE;
        memcpy(gm->mm + gm->page_off[pi] + ip, in + pos, chunk);
        pos += chunk;
    }
    return TRUE;
}

uint64_t wf_ctl_u64(WfGuestMem *gm, uint32_t off) {
    uint64_t v = 0;
    if (gm->npages == 0) return 0;
    uint64_t addr = gm->page_off[0] + off;
    if (addr + 8 <= gm->size) memcpy(&v, gm->mm + addr, 8);
    return v;
}

void wf_ctl_set_u64(WfGuestMem *gm, uint32_t off, uint64_t val) {
    if (gm->npages == 0) return;
    uint64_t addr = gm->page_off[0] + off;
    if (addr + 8 <= gm->size) memcpy(gm->mm + addr, &val, 8);
}

uint32_t wf_ctl_u32(WfGuestMem *gm, uint32_t off) {
    uint32_t v = 0;
    if (gm->npages == 0) return 0;
    uint64_t addr = gm->page_off[0] + off;
    if (addr + 4 <= gm->size) memcpy(&v, gm->mm + addr, 4);
    return v;
}

void wf_ctl_set_u32(WfGuestMem *gm, uint32_t off, uint32_t val) {
    if (gm->npages == 0) return;
    uint64_t addr = gm->page_off[0] + off;
    if (addr + 4 <= gm->size) memcpy(gm->mm + addr, &val, 4);
}

gboolean wf_ctl_set_launch_path(WfGuestMem *gm, const char *path) {
    if (!gm || !path) return FALSE;
    size_t n = strlen(path);
    if (n == 0 || n >= 1024) return FALSE;
    uint8_t buf[1024];
    memset(buf, 0, sizeof(buf));
    memcpy(buf, path, n);
    return wf_guest_mem_write(gm, WF_CTL_LAUNCH_PATH, buf, sizeof(buf));
}

gboolean wf_push_cmd_flags(WfGuestMem *gm, uint32_t type, uint32_t flags,
                           uint64_t window_id, int32_t a, int32_t b, int32_t c, int32_t d) {
    uint64_t head = wf_ctl_u64(gm, WF_CTL_CMD_HEAD);
    uint64_t tail = wf_ctl_u64(gm, WF_CTL_CMD_TAIL);
    if (head - tail >= WF_CMD_CAP) return FALSE;
    WfCommand cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.type = type; cmd.flags = flags; cmd.window_id = window_id;
    cmd.a = a; cmd.b = b; cmd.c = c; cmd.d = d;
    if (!wf_guest_mem_write(gm, WF_CMD_OFF + (head % WF_CMD_CAP) * WF_CMD_SIZE, &cmd, sizeof(cmd)))
        return FALSE;
    wf_ctl_set_u64(gm, WF_CTL_CMD_HEAD, head + 1);
    return TRUE;
}

gboolean wf_push_cmd(WfGuestMem *gm, uint32_t type, uint64_t window_id,
                     int32_t a, int32_t b, int32_t c, int32_t d) {
    return wf_push_cmd_flags(gm, type, 0, window_id, a, b, c, d);
}

WfInputEvent wf_input_make(uint32_t type, uint32_t flags, uint64_t window_id,
                           int32_t a, int32_t b, int32_t c, int32_t d) {
    WfInputEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = type; ev.flags = flags; ev.window_id = window_id;
    ev.a = a; ev.b = b; ev.c = c; ev.d = d;
    return ev;
}

gboolean wf_push_input(WfGuestMem *gm, const WfInputEvent *ev) {
    uint64_t head = wf_ctl_u64(gm, WF_CTL_INPUT_HEAD);
    uint64_t tail = wf_ctl_u64(gm, WF_CTL_INPUT_TAIL);
    if (head - tail >= WF_INPUT_CAP) return FALSE;
    if (!wf_guest_mem_write(gm, WF_INPUT_OFF + (head % WF_INPUT_CAP) * WF_INPUT_SIZE, ev, sizeof(*ev)))
        return FALSE;
    wf_ctl_set_u64(gm, WF_CTL_INPUT_HEAD, head + 1);
    return TRUE;
}

void wf_push_input_key(WfGuestMem *gm, uint64_t wid, uint32_t vk, gboolean keyup, gboolean extended) {
    uint32_t flags = (keyup ? WF_INPUTF_KEYUP : 0) | (extended ? WF_INPUTF_EXTENDED : 0);
    WfInputEvent ev = wf_input_make(WF_INPUT_KEY, flags, wid, (int32_t)vk, 0, 0, 0);
    wf_push_input(gm, &ev);
}

void wf_push_input_mouse_move(WfGuestMem *gm, uint64_t wid, int x, int y) {
    WfInputEvent ev = wf_input_make(WF_INPUT_MOUSE_MOVE, 0, wid, x, y, 0, 0);
    wf_push_input(gm, &ev);
}

void wf_push_input_mouse_button(WfGuestMem *gm, uint64_t wid, int button, gboolean down) {
    WfInputEvent ev = wf_input_make(WF_INPUT_MOUSE_BUTTON, down ? WF_INPUTF_BUTTON_DOWN : 0, wid, button, 0, 0, 0);
    wf_push_input(gm, &ev);
}

void wf_push_input_mouse_wheel(WfGuestMem *gm, uint64_t wid, int delta, uint32_t mods) {
    WfInputEvent ev = wf_input_make(WF_INPUT_MOUSE_WHEEL, mods, wid, delta, 0, 0, 0);
    wf_push_input(gm, &ev);
}

void wf_push_input_focus(WfGuestMem *gm, uint64_t wid) {
    WfInputEvent ev = wf_input_make(WF_INPUT_FOCUS, 0, wid, 0, 0, 0, 0);
    wf_push_input(gm, &ev);
}

void wf_push_input_text(WfGuestMem *gm, uint64_t wid, const char *utf8) {
    glong n_units = 0;
    gunichar2 *u16 = g_utf8_to_utf16(utf8, -1, NULL, &n_units, NULL);
    if (!u16) return;
    const glong units_per_event = 16; /* 32 bytes UTF-16LE */
    for (glong i = 0; i < n_units; i += units_per_event) {
        WfInputEvent ev;
        memset(&ev, 0, sizeof(ev));
        ev.type = WF_INPUT_TEXT;
        ev.window_id = wid;
        /* Offsets 16..48 hold 16 UTF-16 code units little-endian; ev.a..d are the first 16 bytes
         * (4 code units) and pad[0..3] the remaining 12 code units. Protocol.py packed the
         * trailing 32 bytes of the 48-byte input event uniformly. */
        uint8_t raw[32];
        memset(raw, 0, sizeof(raw));
        for (glong j = 0; j < units_per_event && i + j < n_units; j++) {
            uint16_t cu = (uint16_t)u16[i + j];
            raw[j * 2] = (uint8_t)(cu & 0xff);
            raw[j * 2 + 1] = (uint8_t)(cu >> 8);
        }
        memcpy((uint8_t *)&ev + 16, raw, 32);
        wf_push_input(gm, &ev);
    }
    g_free(u16);
}

gboolean wf_read_data_ring(WfGuestMem *gm, uint64_t ring_off, uint8_t *dst, uint32_t len) {
    uint64_t off = ring_off % WF_DATA_SIZE;
    if (off + len <= WF_DATA_SIZE)
        return wf_guest_mem_read(gm, WF_DATA_OFF + off, dst, len);
    uint32_t first = (uint32_t)(WF_DATA_SIZE - off);
    return wf_guest_mem_read(gm, WF_DATA_OFF + off, dst, first) &&
           wf_guest_mem_read(gm, WF_DATA_OFF, dst + first, len - first);
}
