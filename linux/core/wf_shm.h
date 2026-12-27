/*
 * Guest shared-memory transport.
 *
 * The Windows agent exposes a 64 MiB AWE buffer whose 4 KiB pages are locked physical pages.
 * The root helper passes the QEMU guest-RAM memfd to the client; wf_guest_mem_open() builds a
 * page lookup table and maps the memfd read/write. All rings are byte-offset based inside the
 * AWE buffer (see protocol/winferry_protocol.h). WfGuestMem is not thread-safe; serialize ring
 * consumers/producers (the client is single-threaded on its polling loop).
 */
#ifndef WF_SHM_H
#define WF_SHM_H

#include "winferry_protocol.h"
#include <glib.h>
#include <sys/types.h>

typedef struct {
    int fd;
    uint64_t size;
    uint8_t *mm;
    uint64_t *page_off; /* guest-phys -> memfd offset for each AWE 4K page */
    uint32_t npages;
    char magic_buf[32];
    uint32_t buffer_id;
    uint32_t agent_pid;
} WfGuestMem;

/* Helper socket (SCM_RIGHTS) + PFN table resolution. */
int wf_find_qemu_pid(const char *guest);
gboolean wf_request_memfd(pid_t qemu_pid, const char *socket_path, int *out_fd, uint64_t *out_size, char **error);
gboolean wf_load_pfn_file(const char *path, uint64_t **out_pfns, uint32_t *out_pages,
                          uint32_t *out_buffer_id, uint32_t *out_pid, char **error);
gboolean wf_load_pfn_qga(const char *domain, const char *guest_path,
                         uint64_t **out_pfns, uint32_t *out_pages,
                         uint32_t *out_buffer_id, uint32_t *out_pid, char **error);

gboolean wf_guest_mem_open(WfGuestMem *gm, int memfd, uint64_t size, const uint64_t *pfns, uint32_t pages, char **error);
void wf_guest_mem_close(WfGuestMem *gm);
gboolean wf_guest_mem_control_alive(WfGuestMem *gm);

/* Raw translate through AWE pages. */
gboolean wf_guest_mem_read(WfGuestMem *gm, uint64_t off, void *dst, size_t len);
gboolean wf_guest_mem_write(WfGuestMem *gm, uint64_t off, const void *src, size_t len);

/* Control block helpers (offsets from winferry_protocol.h). */
uint64_t wf_ctl_u64(WfGuestMem *gm, uint32_t off);
void wf_ctl_set_u64(WfGuestMem *gm, uint32_t off, uint64_t val);
uint32_t wf_ctl_u32(WfGuestMem *gm, uint32_t off);
void wf_ctl_set_u32(WfGuestMem *gm, uint32_t off, uint32_t val);
gboolean wf_ctl_set_launch_path(WfGuestMem *gm, const char *path);

/* Ring operations. */
gboolean wf_push_cmd(WfGuestMem *gm, uint32_t type, uint64_t window_id,
                     int32_t a, int32_t b, int32_t c, int32_t d);
gboolean wf_push_cmd_flags(WfGuestMem *gm, uint32_t type, uint32_t flags,
                           uint64_t window_id, int32_t a, int32_t b, int32_t c, int32_t d);
gboolean wf_push_input(WfGuestMem *gm, const WfInputEvent *ev);

/* Convenience input event builders (field layout mirrors protocol.py pack_input). */
WfInputEvent wf_input_make(uint32_t type, uint32_t flags, uint64_t window_id,
                           int32_t a, int32_t b, int32_t c, int32_t d);
void wf_push_input_key(WfGuestMem *gm, uint64_t wid, uint32_t vk, gboolean keyup, gboolean extended);
void wf_push_input_mouse_move(WfGuestMem *gm, uint64_t wid, int x, int y);
void wf_push_input_mouse_button(WfGuestMem *gm, uint64_t wid, int button, gboolean down);
void wf_push_input_mouse_wheel(WfGuestMem *gm, uint64_t wid, int delta, uint32_t mods);
void wf_push_input_text(WfGuestMem *gm, uint64_t wid, const char *utf8);
void wf_push_input_focus(WfGuestMem *gm, uint64_t wid);

/* Frame data ring read with wrap-around. */
gboolean wf_read_data_ring(WfGuestMem *gm, uint64_t ring_off, uint8_t *dst, uint32_t len);

#endif
