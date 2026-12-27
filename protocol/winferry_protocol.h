/* WinFerry shared-memory protocol (Phase 1, version 1)
 *
 * The Windows agent allocates a 64 MiB AWE buffer backed by locked physical pages and publishes
 * its PFN list (D:\winferry\run\shm.txt). The Linux side maps the QEMU guest RAM memfd and
 * translates each 4 KiB AWE page via its PFN, so both processes address the same control block,
 * event/command/input rings, frame-descriptor ring, pixel data ring, and clipboard slot.
 *
 * Concurrency and memory ordering:
 *   - Control head/tail fields are 64-bit and accessed with single-producer/single-consumer
 *     release/acquire semantics. A slot is written before its producer tail advances.
 *   - Events/commands/input/frame descriptors are fixed-size records in their own ring. Pixel
 *     payloads live in the separate data ring and are referenced by data_off/data_len.
 *   - All structs are packed deterministically because the C and C++ sides compile with
 *     different ABIs/toolchains; WfControl/WfEvent/etc. sizes are statically asserted.
 *
 * Keep this header and the guest-side copy under the Windows share root synchronized.
 */
#ifndef WINFERRY_PROTOCOL_H
#define WINFERRY_PROTOCOL_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WF_PROTO_MAGIC_CTL   "WFCTL001"
#define WF_PROTO_MAGIC_BUF   "WFBUF001"
#define WF_PROTO_VERSION     4u
#define WF_PAGE_SIZE         4096u
#define WF_AWE_SIZE_MB       64u
#define WF_AWE_SIZE_BYTES    (WF_AWE_SIZE_MB * 1024u * 1024u)
#define WF_AWE_TOTAL_PAGES   (WF_AWE_SIZE_BYTES / WF_PAGE_SIZE)

/* Layout inside the 64 MiB AWE buffer (all offsets are 4096-aligned). */
#define WF_CTL_OFF           0u
#define WF_EVT_OFF           4096u
#define WF_EVT_CAP           256u
#define WF_EVT_SIZE          352u
#define WF_CMD_OFF           94208u   /* 4096 + 256*352 */
#define WF_CMD_CAP           256u
#define WF_CMD_SIZE          64u
#define WF_INPUT_OFF         110592u  /* 27 * 4096 */
#define WF_INPUT_CAP         1024u
#define WF_INPUT_SIZE        48u
#define WF_FRAME_OFF         163840u  /* 40 * 4096 */
#define WF_FRAME_CAP         256u
#define WF_FRAME_SIZE        128u
#define WF_DATA_OFF          1048576u /* 1 MiB */
#define WF_DATA_SIZE         (48u * 1024u * 1024u)
#define WF_CLIP_OFF          (50u * 1024u * 1024u) /* dedicated UTF-8 text clipboard slot */
#define WF_CLIP_SIZE         (1u * 1024u * 1024u)

/* Offsets inside WfControl (used by Python side). */
#define WF_CTL_EVT_HEAD      64u
#define WF_CTL_EVT_TAIL      128u
#define WF_CTL_CMD_HEAD      192u
#define WF_CTL_CMD_TAIL      256u
#define WF_CTL_INPUT_HEAD    320u
#define WF_CTL_INPUT_TAIL    384u
#define WF_CTL_FRAME_HEAD    448u
#define WF_CTL_FRAME_TAIL    512u
#define WF_CTL_DATA_HEAD     576u
#define WF_CTL_DATA_TAIL     640u
#define WF_CTL_HEARTBEAT_MS  704u
#define WF_CTL_AGENT_PID     768u
#define WF_CTL_SESSION_STATE 832u
#define WF_CTL_SESSION_NAME  896u
#define WF_CTL_CLIP_SEQ      928u
#define WF_CTL_CLIP_LEN      992u
#define WF_CTL_CLIP_SOURCE   1056u
#define WF_CTL_LAUNCH_PATH   1120u /* UTF-8 shortcut/executable path for WF_CMD_LAUNCH_APP */

/* Window event types */
#define WF_EVT_WINDOW_ADD     1u
#define WF_EVT_WINDOW_UPDATE  2u
#define WF_EVT_WINDOW_REMOVE  3u

/* Event flags */
#define WF_EVTF_VISIBLE       0x1u
#define WF_EVTF_MINIMIZED     0x2u
#define WF_EVTF_MAXIMIZED     0x4u
#define WF_EVTF_TOOLWINDOW    0x8u
#define WF_EVTF_POPUP         0x10u
#define WF_EVTF_RESIZABLE     0x20u /* WS_THICKFRAME: user-resizable window */
#define WF_EVTF_CAPTURE_FAIL  0x80000000u

/* Command types (host -> agent) */
#define WF_CMD_CAPTURE_START  1u
#define WF_CMD_CAPTURE_STOP   2u
#define WF_CMD_WINDOW_CLOSE   3u
#define WF_CMD_WINDOW_MINIMIZE 4u
#define WF_CMD_WINDOW_FOCUS   5u
#define WF_CMD_WINDOW_SET_RECT 6u  /* a=x, b=y, c=outer width, d=outer height (guest screen pixels) */
#define WF_CMD_HELLO          7u
#define WF_CMD_WINDOW_RESTORE 8u  /* restore guest window from maximized/minimized */
#define WF_CMD_WINDOW_MAXIMIZE 9u /* maximize guest window to match host maximized/fullscreen */
#define WF_CMD_CLIENT_HEARTBEAT 10u /* periodic client liveness for fullscreen/taskbar cleanup */
#define WF_CMD_CLIENT_SHUTDOWN 11u  /* graceful client exit: release taskbar leases owned by a=session token */
#define WF_CMD_LAUNCH_APP     12u  /* launch UTF-8 shortcut path stored at WF_CTL_LAUNCH_PATH */
#define WF_CMD_TASKBAR_SYNC   13u  /* acquire (WF_CMDF_ZOOM_TASKBAR) / release taskbar lease only; no window action */

/* WfCommand.flags for window commands */
#define WF_CMDF_ZOOM_TASKBAR  0x1u /* host window is maximized/fullscreen: temporarily auto-hide Windows taskbar */

/* Input event types (host -> agent) */
#define WF_INPUT_KEY          1u
#define WF_INPUT_TEXT         2u
#define WF_INPUT_MOUSE_MOVE   3u
#define WF_INPUT_MOUSE_BUTTON 4u
#define WF_INPUT_MOUSE_WHEEL  5u
#define WF_INPUT_FOCUS        6u
/* input flags */
#define WF_INPUTF_KEYUP       0x1u
#define WF_INPUTF_EXTENDED    0x2u
#define WF_INPUTF_BUTTON_DOWN 0x4u
#define WF_INPUTF_CTRL        0x8u  /* wheel modifier: Ctrl held (e.g. Ctrl+wheel zoom) */
#define WF_INPUTF_SHIFT       0x10u /* wheel modifier: Shift held */
#define WF_INPUTF_ALT         0x20u /* wheel modifier: Alt held */

/* Frame descriptor types / formats */
#define WF_FRAME_FULL         1u
#define WF_FMT_BGRA8          1u

#pragma pack(push, 1)

typedef struct WfControl {
    char     magic[8];
    uint32_t version;
    uint32_t page_size;
    uint32_t total_pages;
    uint32_t buffer_id;
    uint32_t evt_off, evt_cap;
    uint32_t cmd_off, cmd_cap;
    uint32_t input_off, input_cap;
    uint32_t frame_off, frame_cap;
    uint32_t data_off, data_size;

    volatile uint64_t evt_head;   uint8_t _pad_evt_head[56];
    volatile uint64_t evt_tail;   uint8_t _pad_evt_tail[56];
    volatile uint64_t cmd_head;   uint8_t _pad_cmd_head[56];
    volatile uint64_t cmd_tail;   uint8_t _pad_cmd_tail[56];
    volatile uint64_t input_head; uint8_t _pad_input_head[56];
    volatile uint64_t input_tail; uint8_t _pad_input_tail[56];
    volatile uint64_t frame_head; uint8_t _pad_frame_head[56];
    volatile uint64_t frame_tail; uint8_t _pad_frame_tail[56];
    volatile uint64_t data_head;  uint8_t _pad_data_head[56];
    volatile uint64_t data_tail;  uint8_t _pad_data_tail[56];
    volatile uint64_t heartbeat_ms; uint8_t _pad_heartbeat[56];
    volatile uint64_t agent_pid;  uint8_t _pad_agent_pid[56];
    uint32_t session_state;
    uint8_t  _pad_session_state[60];
    char     session_name[32];
    volatile uint64_t clip_seq;    uint8_t _pad_clip_seq[56];
    volatile uint64_t clip_len;    uint8_t _pad_clip_len[56];
    uint32_t clip_source;          uint8_t _pad_clip_source[60];
    char     launch_path[1024];    /* UTF-8 .lnk path for WF_CMD_LAUNCH_APP (kept until command consumed) */
    uint8_t  _pad[4096 - 1120 - 1024];
} WfControl;

typedef struct WfEvent {
    uint32_t type;
    uint32_t flags;
    uint64_t window_id;
    uint32_t pid;
    int32_t  menu_h;           /* Windows menu-bar height kept in Linux-native-titlebar mode (0 = none) */
    int32_t  wx, wy, ww, wh;   /* outer window rect in guest screen coordinates */
    int32_t  cx, cy, cw, ch;   /* client area offset inside outer rect + client size */
    uint32_t dpi;
    int32_t  caret_x, caret_y, caret_w, caret_h; /* text caret rect in client coords; w/h <= 0 = unavailable */
    char     title[184];       /* UTF-8, NUL padded */
    char     cls[52];          /* window class name UTF-8 */
    /* WM_GETMINMAXINFO outer-window tracking limits in guest pixels; 0 = unspecified.
     * Valid for resizable windows; fixed windows have WF_EVTF_RESIZABLE cleared. */
    uint16_t min_w, min_h;
    uint16_t max_w, max_h;
    /* DWM extended frame bounds (the visible window frame, including its 1 px border)
     * and the primary work area sampled at the same time. Explicit frame dimensions are
     * required because maximized Win10 windows extend their client area outside the
     * visible frame (negative cy), so cw/cx alone cannot reconstruct the visible size. */
    int32_t  fx, fy, fw, fh;
    int32_t  work_x, work_y, work_w, work_h;
} WfEvent;

typedef struct WfCommand {
    uint32_t type;
    uint32_t flags;
    uint64_t window_id;
    int32_t  a, b, c, d;
    uint32_t reserved[8];
} WfCommand;

typedef struct WfInputEvent {
    uint32_t type;
    uint32_t flags;
    uint64_t window_id;
    int32_t  a, b, c, d;
    uint32_t pad[4];
} WfInputEvent;

typedef struct WfFrameDesc {
    uint32_t type;
    uint32_t format;
    uint64_t window_id;
    uint32_t seq;
    uint32_t width;
    uint32_t height;
    uint32_t content_w;    /* visible WGC frame size (excludes invisible DWM borders) */
    uint32_t content_h;
    uint32_t data_off;     /* offset inside data ring */
    uint32_t data_len;
    int32_t  wx, wy, ww, wh;
    int32_t  cx, cy, cw, ch;
    uint64_t timestamp_ms;
    int32_t  vis_x, vis_y; /* titlebar-mode crop origin (opaque visible content top-left in texture) */
    int32_t  tex_x, tex_y; /* visible-frame origin in guest screen coordinates */
    int32_t  def_x, def_y, def_w, def_h; /* Linux-native-titlebar crop (menu bar + client, no Windows titlebar) */
    uint8_t  pad[12];
} WfFrameDesc;

#pragma pack(pop)

#if defined(__cplusplus)
static_assert(sizeof(WfControl) == 4096, "WfControl size");
static_assert(sizeof(WfEvent) == WF_EVT_SIZE, "WfEvent size");
static_assert(sizeof(WfCommand) == WF_CMD_SIZE, "WfCommand size");
static_assert(sizeof(WfInputEvent) == WF_INPUT_SIZE, "WfInputEvent size");
static_assert(sizeof(WfFrameDesc) == WF_FRAME_SIZE, "WfFrameDesc size");
static_assert(offsetof(WfControl, evt_head) == WF_CTL_EVT_HEAD, "evt_head offset");
static_assert(offsetof(WfControl, evt_tail) == WF_CTL_EVT_TAIL, "evt_tail offset");
static_assert(offsetof(WfControl, cmd_head) == WF_CTL_CMD_HEAD, "cmd_head offset");
static_assert(offsetof(WfControl, input_head) == WF_CTL_INPUT_HEAD, "input_head offset");
static_assert(offsetof(WfControl, frame_head) == WF_CTL_FRAME_HEAD, "frame_head offset");
static_assert(offsetof(WfControl, data_head) == WF_CTL_DATA_HEAD, "data_head offset");
static_assert(offsetof(WfControl, heartbeat_ms) == WF_CTL_HEARTBEAT_MS, "heartbeat offset");
static_assert(offsetof(WfControl, session_name) == WF_CTL_SESSION_NAME, "session_name offset");
static_assert(offsetof(WfControl, launch_path) == WF_CTL_LAUNCH_PATH, "launch_path offset");
#else
_Static_assert(sizeof(WfControl) == 4096, "WfControl size");
_Static_assert(sizeof(WfEvent) == WF_EVT_SIZE, "WfEvent size");
_Static_assert(sizeof(WfCommand) == WF_CMD_SIZE, "WfCommand size");
_Static_assert(sizeof(WfInputEvent) == WF_INPUT_SIZE, "WfInputEvent size");
_Static_assert(sizeof(WfFrameDesc) == WF_FRAME_SIZE, "WfFrameDesc size");
#endif

#ifdef __cplusplus
}
#endif
#endif /* WINFERRY_PROTOCOL_H */
