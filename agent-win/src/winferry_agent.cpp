// WinFerry Windows agent (C++20, the only C++ module in the project).
//
// Build (MinGW-w64 in the Windows guest):
//   x86_64-w64-mingw32-g++ -std=c++20 -O2 -DUNICODE -D_UNICODE -DINITGUID -static \
//       -static-libgcc -static-libstdc++ -I <fixinc> -I <protocol> winferry_agent.cpp \
//       -o winferry-agent.exe -ld3d11 -ldxgi -lruntimeobject -lole32 -loleaut32 -luuid \
//       -luser32 -lgdi32 -lpsapi -ldwmapi -lshell32 -lversion
//
// Architecture:
//   - Allocates the 64 MiB AWE shared buffer and publishes its PFN table; the control block and
//     event/command/input/frame/data rings are laid out by protocol/winferry_protocol.h.
//   - Watcher thread enumerates visible top-level windows (120 ms cadence), tracks geometry,
//     menu-bar height, caret and minimized state, emits ADD/UPDATE/REMOVE events, and writes
//     per-process app identity metadata/icons for the Linux taskbar.
//   - Capture threads produce tightly cropped BGRA frames. Normal windows use Windows Graphics
//     Capture with a fixed monitor-sized frame pool (no per-resize pool recreate); maximized
//     windows and menu popups use single-window PrintWindow to avoid Win10 WGC bottom clipping
//     and any screen-wide capture/duplication. Frame pixels never drive host geometry.
//   - Input thread drains the input ring, coalesces mouse moves, and injects SendInput events.
//   - Clipboard thread mirrors Unicode text through the shared clipboard slot.
//   - Main thread drains the command ring in batches (coalescing stale SET_RECT targets) and
//     performs window actions/acknowledgements without blocking on capture work.
//
// Locking: g_frame_cs serializes frame/data ring publication; g_wins_cs protects g_wins and
// g_caps_cs protects capture task ownership. Only the main thread mutates window state via
// ShowWindow/SetWindowPos; worker threads snapshot geometry via GDI/DWM/Win32 getters.
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <dwmapi.h>
#include <psapi.h>
#include <shellapi.h>
#include <winver.h>
#include <roapi.h>
#include <winstring.h>
#include <inspectable.h>
#include <windows.graphics.h>
#include <windows.graphics.directx.h>
#include <windows.graphics.directx.direct3d11.h>
#include <windows.graphics.capture.h>
#include <windows.graphics.capture.interop.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "winferry_protocol.h"

using namespace ABI::Windows::Foundation;
using namespace ABI::Windows::Graphics;
using namespace ABI::Windows::Graphics::Capture;
using namespace ABI::Windows::Graphics::DirectX;
using namespace ABI::Windows::Graphics::DirectX::Direct3D11;

extern "C" HRESULT WINAPI CreateDirect3D11DeviceFromDXGIDevice(IDXGIDevice* dxgiDevice, IInspectable** graphicsDevice);
static const IID IID_IDirect3DDxgiInterfaceAccess =
    {0xa9b3d012, 0x3df2, 0x4ee3, {0xb8, 0xd1, 0x86, 0x95, 0xf4, 0x57, 0xd3, 0xc1}};
struct IDirect3DDxgiInterfaceAccess : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetInterface(REFIID iid, void** p) = 0;
};

// IGraphicsCaptureSession5 (UUID from Windows SDK): MinUpdateInterval property. Not present in the
// older MinGW metadata/header, so declare the vtable layout locally. Supported by newer Win10/11;
// absence is handled gracefully (QueryInterface fails).
struct IGraphicsCaptureSession5X : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_MinUpdateInterval(ABI::Windows::Foundation::TimeSpan* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_MinUpdateInterval(ABI::Windows::Foundation::TimeSpan value) = 0;
};
static const IID IID_IGraphicsCaptureSession5X =
    {0x67c0ea62, 0x1f85, 0x5061, {0x92, 0x5a, 0x23, 0x9b, 0xe0, 0xac, 0x09, 0xcb}};

static const wchar_t* kRunDir = L"D:\\winferry\\run";
static const wchar_t* kAppsDir = L"C:\\Windows\\Temp\\winferry-apps";
static const wchar_t* kLogDir = L"D:\\winferry\\logs";
static const wchar_t* kPfnFile = L"C:\\Windows\\Temp\\winferry-shm.txt";
static const wchar_t* kLogFile = L"D:\\winferry\\logs\\agent.log";

static FILE* g_log_file = nullptr;
static CRITICAL_SECTION g_log_cs;
static uint8_t* g_buf = nullptr;
static WfControl* g_ctl = nullptr;
static std::vector<ULONG_PTR> g_pfns;
static SIZE_T g_awe_pages = 0;

static void logmsg(const char* fmt, ...) {
    char line[2048];
    SYSTEMTIME st; GetLocalTime(&st);
    int n = snprintf(line, sizeof(line), "[%02d:%02d:%02d.%03d] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    va_list ap; va_start(ap, fmt);
    vsnprintf(line + n, sizeof(line) - n, fmt, ap);
    va_end(ap);
    EnterCriticalSection(&g_log_cs);
    if (g_log_file) { fprintf(g_log_file, "%s\n", line); fflush(g_log_file); }
    fprintf(stdout, "%s\n", line); fflush(stdout);
    LeaveCriticalSection(&g_log_cs);
}

static std::string to_utf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

static std::wstring from_wide(const wchar_t* w) { return w ? std::wstring(w) : std::wstring(); }

static bool enable_privilege(const wchar_t* name) {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok)) return false;
    LUID luid{}; bool ok = false;
    if (LookupPrivilegeValueW(nullptr, name, &luid)) {
        TOKEN_PRIVILEGES tp{};
        tp.PrivilegeCount = 1; tp.Privileges[0].Luid = luid; tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        ok = AdjustTokenPrivileges(tok, FALSE, &tp, sizeof(tp), nullptr, nullptr) && GetLastError() == ERROR_SUCCESS;
    }
    CloseHandle(tok);
    return ok;
}

static void ensure_dir(const wchar_t* dir) { CreateDirectoryW(dir, nullptr); }

// ------------------------------------------------------------------ shared rings
static CRITICAL_SECTION g_frame_cs;

static bool evt_push(const WfEvent& ev) {
    uint64_t head = g_ctl->evt_head, tail = g_ctl->evt_tail;
    if (head - tail >= WF_EVT_CAP) return false;
    uint8_t* dst = g_buf + WF_EVT_OFF + (head % WF_EVT_CAP) * WF_EVT_SIZE;
    memcpy(dst, &ev, WF_EVT_SIZE);
    MemoryBarrier();
    InterlockedExchange64((volatile LONG64*)&g_ctl->evt_head, (LONG64)(head + 1));
    return true;
}

static bool cmd_pop(WfCommand& out) {
    uint64_t head = g_ctl->cmd_head, tail = g_ctl->cmd_tail;
    if (tail >= head) return false;
    const uint8_t* src = g_buf + WF_CMD_OFF + (tail % WF_CMD_CAP) * WF_CMD_SIZE;
    memcpy(&out, src, WF_CMD_SIZE);
    MemoryBarrier();
    InterlockedExchange64((volatile LONG64*)&g_ctl->cmd_tail, (LONG64)(tail + 1));
    return true;
}

static bool input_pop(WfInputEvent& out) {
    uint64_t head = g_ctl->input_head, tail = g_ctl->input_tail;
    if (tail >= head) return false;
    const uint8_t* src = g_buf + WF_INPUT_OFF + (tail % WF_INPUT_CAP) * WF_INPUT_SIZE;
    memcpy(&out, src, WF_INPUT_SIZE);
    MemoryBarrier();
    InterlockedExchange64((volatile LONG64*)&g_ctl->input_tail, (LONG64)(tail + 1));
    return true;
}

// returns seq on success, 0 on drop
static uint32_t frame_push(uint64_t hwnd, const uint8_t* pixels, uint32_t w, uint32_t h,
                           int32_t src_x, int32_t src_y, uint32_t out_w, uint32_t out_h,
                           const RECT& wrext, const RECT& crect, uint32_t cx, uint32_t cy,
                           int32_t tex_x, int32_t tex_y, int32_t menu_h) {
    // Crop the canonical visible-frame rectangle instead of deriving a bounding box from
    // alpha values. WGC/DWM can report alpha 0 on the outer 1px window border, which used
    // to trim that border away; forcing opaque alpha also prevents the host texture from
    // blending the border into the Linux background.
    if (out_w == 0 || out_h == 0 || src_x < 0 || src_y < 0 ||
        (uint64_t)src_x + out_w > w || (uint64_t)src_y + out_h > h) {
        logmsg("frame_push invalid crop hwnd=%p src=(%d,%d) out=%ux%u tex=%ux%u",
               (void*)hwnd, src_x, src_y, out_w, out_h, w, h);
        return 0;
    }
    const uint32_t row_bytes = out_w * 4;
    const uint64_t len64 = (uint64_t)row_bytes * out_h;
    if (len64 > WF_DATA_SIZE) return 0;
    const uint32_t len = (uint32_t)len64;

    EnterCriticalSection(&g_frame_cs);
    uint32_t seq = 0;
    uint64_t fh = g_ctl->frame_head, ft = g_ctl->frame_tail;
    uint64_t dh = g_ctl->data_head, dt = g_ctl->data_tail;
    uint64_t data_free = (uint64_t)WF_DATA_SIZE - (dh - dt);
    if ((fh - ft) < WF_FRAME_CAP && data_free >= len) {
        uint32_t off = (uint32_t)(dh % WF_DATA_SIZE);
        uint8_t* data_base = g_buf + WF_DATA_OFF;
        std::vector<uint8_t> row(row_bytes);
        for (uint32_t y = 0; y < out_h; ++y) {
            const uint8_t* srcrow = pixels + ((size_t)(src_y + (int32_t)y) * w + (size_t)src_x) * 4;
            memcpy(row.data(), srcrow, row_bytes);
            for (uint32_t x = 3; x < row_bytes; x += 4) row[x] = 255;
            uint32_t dstpos = (uint32_t)((dh + (uint64_t)y * row_bytes) % WF_DATA_SIZE);
            uint32_t first = (uint32_t)std::min<uint64_t>(row_bytes, WF_DATA_SIZE - dstpos);
            memcpy(data_base + dstpos, row.data(), first);
            if (first < row_bytes) memcpy(data_base, row.data() + first, row_bytes - first);
        }
        MemoryBarrier();
        InterlockedExchange64((volatile LONG64*)&g_ctl->data_head, (LONG64)(dh + len));
        WfFrameDesc d{};
        d.type = WF_FRAME_FULL; d.format = WF_FMT_BGRA8; d.window_id = hwnd;
        d.seq = (uint32_t)(fh + 1); d.width = out_w; d.height = out_h;
        d.content_w = out_w; d.content_h = out_h;
        d.data_off = off; d.data_len = len;
        d.wx = wrext.left; d.wy = wrext.top; d.ww = wrext.right - wrext.left; d.wh = wrext.bottom - wrext.top;
        d.cx = (int32_t)cx; d.cy = (int32_t)cy; d.cw = (int32_t)crect.right; d.ch = (int32_t)crect.bottom;
        d.timestamp_ms = GetTickCount64();
        d.vis_x = 0; d.vis_y = 0; d.tex_x = tex_x; d.tex_y = tex_y;
        int32_t kmh = std::max<int32_t>(0, std::min<int32_t>(menu_h, (int32_t)cy));
        d.def_x = (int32_t)cx;
        if (d.def_x >= (int32_t)out_w) d.def_x = 0;
        d.def_y = (int32_t)cy - kmh;
        if (d.def_y < 0) d.def_y = 0;
        if (d.def_y >= (int32_t)out_h) d.def_y = 0;
        int32_t avail_w = (int32_t)out_w - d.def_x;
        int32_t def_w = std::min<int32_t>((int32_t)crect.right, avail_w);
        d.def_w = std::max<int32_t>(1, def_w);
        int32_t avail_h = (int32_t)out_h - d.def_y;
        int32_t def_h = std::min<int32_t>((int32_t)crect.bottom + kmh, avail_h);
        d.def_h = std::max<int32_t>(1, def_h);
        uint8_t* dst = g_buf + WF_FRAME_OFF + (fh % WF_FRAME_CAP) * WF_FRAME_SIZE;
        memcpy(dst, &d, WF_FRAME_SIZE);
        MemoryBarrier();
        InterlockedExchange64((volatile LONG64*)&g_ctl->frame_head, (LONG64)(fh + 1));
        seq = d.seq;
    }
    LeaveCriticalSection(&g_frame_cs);
    return seq;
}

// ------------------------------------------------------------------ window tracking
struct WinInfo {
    HWND hwnd = nullptr;
    std::wstring title, cls;
    DWORD pid = 0;
    RECT rect{};
    RECT frame{0, 0, 0, 0};      /* DWM extended frame bounds (visible frame including 1px border) */
    RECT workarea{0, 0, 0, 0};   /* primary work area when the window was sampled */
    POINT frame_origin{0, 0};   /* DWM extended frame bounds origin (WGC capture frame origin) */
    POINT client_origin{};
    int cw = 0, ch = 0;
    uint32_t flags = 0;
    UINT dpi = 96;
    RECT caret{0, 0, 0, 0};   /* text caret rect in client coords */
    bool has_caret = false;
    int menu_h = 0;           /* Windows menu-bar height (visible-frame coords) */
    uint16_t min_w = 0, min_h = 0; /* WM_GETMINMAXINFO outer tracking minimum, 0 = none */
    uint16_t max_w = 0, max_h = 0; /* WM_GETMINMAXINFO outer tracking maximum, 0 = none */
    int missing_count = 0;    /* grace counter for transient disappearance during minimize/restore */
};

static std::map<HWND, WinInfo> g_wins;
static CRITICAL_SECTION g_wins_cs;
/* Incremented around command-initiated window/taskbar transitions. The watcher samples a
 * generation before EnumWindows and discards its snapshot if a transition happened while it
 * was collecting data, so clients never observe the intermediate SW_RESTORE/workarea state. */
static volatile LONG g_transition_gen = 0;

// ------------------------------------------------------------------ fullscreen taskbar suppression
// Fullscreen host forwarding temporarily enables Windows taskbar auto-hide so the guest
// work area becomes the full monitor. The original appbar state is persisted before the
// change and restored on exit, window close, client heartbeat timeout, or agent restart.
static const wchar_t* kTaskbarStateFile = L"C:\\Windows\\Temp\\winferry-taskbar-state.txt";
static std::mutex g_taskbar_mu;
static std::condition_variable g_taskbar_cv;
static std::map<HWND, uint32_t> g_fullscreen_wins; /* HWND -> owning client session token */
static std::map<uint32_t, ULONGLONG> g_client_hb;  /* client session token -> last heartbeat */
static LONG g_taskbar_gen = 1;
static bool g_taskbar_stop = false;
static bool g_taskbar_changed = false;          /* worker-owned: we changed auto-hide */
static bool g_taskbar_orig_was_autohide = false; /* worker-owned: original state already auto-hide */
static UINT_PTR g_taskbar_orig_state = 0;

static bool write_taskbar_state_file(UINT_PTR state) {
    std::wstring tmp = std::wstring(kTaskbarStateFile) + L".tmp";
    FILE* f = _wfopen(tmp.c_str(), L"wb");
    if (!f) return false;
    bool ok = fprintf(f, "%llu\n", (unsigned long long)state) > 0;
    fclose(f);
    if (!ok) { DeleteFileW(tmp.c_str()); return false; }
    if (!MoveFileExW(tmp.c_str(), kTaskbarStateFile, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

static void taskbar_wait_workarea(bool want_full) {
    int sw = GetSystemMetrics(SM_CXSCREEN);
    int sh = GetSystemMetrics(SM_CYSCREEN);
    for (int i = 0; i < 15; i++) {
        RECT wa{};
        if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0)) {
            int ww = wa.right - wa.left, wh = wa.bottom - wa.top;
            bool full = ww >= sw - 1 && wh >= sh - 1;
            if (full == want_full) return;
        }
        Sleep(30);
    }
}

static void taskbar_apply_state(UINT_PTR state, bool log_recover) {
    HWND tb = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (!tb) return;
    APPBARDATA abd{};
    abd.cbSize = sizeof(abd);
    abd.hWnd = tb;
    abd.lParam = (LPARAM)state;
    SHAppBarMessage(ABM_SETSTATE, &abd);
    if (log_recover)
        logmsg("recovered taskbar state=%llu from stale fullscreen session", (unsigned long long)state);
}

static void taskbar_recover_stale_state() {
    FILE* f = _wfopen(kTaskbarStateFile, L"rb");
    if (!f) return;
    unsigned long long state = 0;
    bool have = fscanf(f, "%llu", &state) == 1;
    fclose(f);
    if (have) taskbar_apply_state((UINT_PTR)state, true);
    DeleteFileW(kTaskbarStateFile);
}

static void taskbar_ensure_leases_zoomed(const std::vector<HWND>& leased) {
    RECT wa{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    for (HWND h : leased) {
        bool still = false;
        {
            std::lock_guard<std::mutex> lk(g_taskbar_mu);
            still = g_fullscreen_wins.count(h) != 0;
        }
        if (!still || !IsWindow(h) || !IsWindowVisible(h) || IsIconic(h)) continue;
        /* Never SW_RESTORE here: restoring an already-maximized heavy app (Explorer, IDEs)
         * was the multi-second stall and caused repeated caption-button clicks to bounce.
         * If Windows already auto-resized the maximized frame to the new work area, do not
         * even call ShowWindow (which can block on a busy application UI thread). */
        RECT fb{};
        if (IsZoomed(h) && SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_EXTENDED_FRAME_BOUNDS, &fb, sizeof(fb)))) {
            int fw = fb.right - fb.left, fh = fb.bottom - fb.top;
            int ww = wa.right - wa.left, wh = wa.bottom - wa.top;
            if (fw == ww && fh == wh) continue;
        }
        ShowWindow(h, SW_MAXIMIZE);
    }
}

/* Coalescing taskbar worker: main/watcher threads only update the desired lease map and
 * wake this thread. Slow SHAppBarMessage/ShowWindow work never blocks input, commands or
 * window-event delivery, and rapid maximize/restore clicks collapse to the latest state. */
static void taskbar_worker_thread() {
    LONG seen_gen = 0;
    for (;;) {
        {
            std::unique_lock<std::mutex> lk(g_taskbar_mu);
            g_taskbar_cv.wait(lk, [&] { return g_taskbar_stop || g_taskbar_gen != seen_gen; });
            if (g_taskbar_stop) return;
        }
        Sleep(30); /* debounce rapid toggles before touching the shell work area */
        std::vector<HWND> leased;
        {
            std::lock_guard<std::mutex> lk(g_taskbar_mu);
            if (g_taskbar_stop) return;
            seen_gen = g_taskbar_gen;
            for (const auto& kv : g_fullscreen_wins) leased.push_back(kv.first);
        }
        if (!leased.empty()) {
            if (!g_taskbar_changed && !g_taskbar_orig_was_autohide) {
                HWND tb = FindWindowW(L"Shell_TrayWnd", nullptr);
                if (tb) {
                    APPBARDATA abd{};
                    abd.cbSize = sizeof(abd);
                    abd.hWnd = tb;
                    UINT_PTR orig = (UINT_PTR)SHAppBarMessage(ABM_GETSTATE, &abd);
                    if (!(orig & ABS_AUTOHIDE)) {
                        if (write_taskbar_state_file(orig)) {
                            g_taskbar_orig_state = orig;
                            g_taskbar_changed = true;
                            taskbar_apply_state(orig | ABS_AUTOHIDE, false);
                            logmsg("taskbar auto-hide enabled (leases=%zu orig_state=%llu)",
                                   leased.size(), (unsigned long long)orig);
                            taskbar_wait_workarea(true);
                        } else {
                            logmsg("taskbar auto-hide skipped: cannot persist original state");
                        }
                    } else {
                        g_taskbar_orig_was_autohide = true;
                        taskbar_wait_workarea(true);
                    }
                }
            }
            taskbar_ensure_leases_zoomed(leased);
        } else {
            if (g_taskbar_changed) {
                UINT_PTR orig = g_taskbar_orig_state;
                g_taskbar_changed = false;
                taskbar_apply_state(orig, false);
                DeleteFileW(kTaskbarStateFile);
                logmsg("taskbar auto-hide restored state=%llu", (unsigned long long)orig);
                taskbar_wait_workarea(false);
            }
            g_taskbar_orig_was_autohide = false;
        }
    }
}

static void taskbar_acquire_fullscreen(HWND hwnd, uint32_t owner) {
    std::lock_guard<std::mutex> lk(g_taskbar_mu);
    g_fullscreen_wins[hwnd] = owner;
    g_client_hb[owner] = GetTickCount64();
    ++g_taskbar_gen;
    g_taskbar_cv.notify_all();
}

static void taskbar_release_fullscreen(HWND hwnd, const char* reason) {
    (void)reason;
    std::lock_guard<std::mutex> lk(g_taskbar_mu);
    if (hwnd && g_fullscreen_wins.erase(hwnd) > 0) {
        ++g_taskbar_gen;
        g_taskbar_cv.notify_all();
    }
}

static void taskbar_note_heartbeat(uint32_t owner, ULONGLONG now) {
    std::lock_guard<std::mutex> lk(g_taskbar_mu);
    g_client_hb[owner] = now;
    for (auto it = g_client_hb.begin(); it != g_client_hb.end();) {
        bool owns = false;
        for (const auto& kv : g_fullscreen_wins) if (kv.second == it->first) { owns = true; break; }
        if (!owns && now - it->second > 60000) it = g_client_hb.erase(it);
        else ++it;
    }
}

static void taskbar_check_client_timeout(ULONGLONG now) {
    std::lock_guard<std::mutex> lk(g_taskbar_mu);
    bool removed = false;
    for (auto it = g_fullscreen_wins.begin(); it != g_fullscreen_wins.end();) {
        auto hb = g_client_hb.find(it->second);
        if (hb == g_client_hb.end() || now - hb->second > 5000) {
            logmsg("taskbar zoom owner timeout hwnd=%p owner=%u", (void*)it->first, it->second);
            it = g_fullscreen_wins.erase(it);
            removed = true;
        } else ++it;
    }
    if (removed) {
        ++g_taskbar_gen;
        g_taskbar_cv.notify_all();
    }
}

static void taskbar_release_session(uint32_t owner) {
    std::lock_guard<std::mutex> lk(g_taskbar_mu);
    bool removed = false;
    for (auto it = g_fullscreen_wins.begin(); it != g_fullscreen_wins.end();) {
        if (it->second == owner) { it = g_fullscreen_wins.erase(it); removed = true; }
        else ++it;
    }
    if (removed) {
        ++g_taskbar_gen;
        g_taskbar_cv.notify_all();
    }
}

static int run_taskbar_watchdog(unsigned long pid) {
    /* Detached child of the agent: if the agent dies without restoring the taskbar
     * (TerminateProcess, crash, Stop-Process), restore the persisted original state as
     * soon as the primary process exits. A graceful exit deletes the state file first,
     * so the watchdog then has nothing to do. */
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)pid);
    if (h) {
        WaitForSingleObject(h, INFINITE);
        CloseHandle(h);
    }
    Sleep(100);
    FILE* f = _wfopen(kTaskbarStateFile, L"rb");
    if (!f) return 0;
    unsigned long long state = 0;
    bool have = fscanf(f, "%llu", &state) == 1;
    fclose(f);
    if (have) taskbar_apply_state((UINT_PTR)state, false);
    DeleteFileW(kTaskbarStateFile);
    return 0;
}

static void taskbar_spawn_watchdog() {
    wchar_t exe[MAX_PATH];
    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH)) return;
    wchar_t cmd[MAX_PATH + 64];
    swprintf(cmd, MAX_PATH + 64, L"\"%ls\" --taskbar-watchdog %lu", exe,
             (unsigned long)GetCurrentProcessId());
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    DWORD flags = DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP | CREATE_BREAKAWAY_FROM_JOB;
    BOOL ok = CreateProcessW(exe, cmd, nullptr, nullptr, FALSE, flags, nullptr, nullptr, &si, &pi);
    if (!ok) {
        flags &= ~CREATE_BREAKAWAY_FROM_JOB;
        ok = CreateProcessW(exe, cmd, nullptr, nullptr, FALSE, flags, nullptr, nullptr, &si, &pi);
    }
    if (ok) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        logmsg("taskbar watchdog started for pid=%lu", (unsigned long)GetCurrentProcessId());
    } else {
        logmsg("taskbar watchdog spawn failed err=%lu", (unsigned long)GetLastError());
    }
}

static void taskbar_atexit_cleanup() {
    if (!g_taskbar_changed) return;
    UINT_PTR orig = g_taskbar_orig_state;
    g_taskbar_changed = false;
    taskbar_apply_state(orig, false);
    DeleteFileW(kTaskbarStateFile);
}

/* Shell/desktop chrome and transient composition helpers are not user applications. Console
 * windows (ConsoleWindowClass: cmd/PowerShell) and UWP/UMA hosts (ApplicationFrameWindow) are
 * intentionally allowed; the capture path falls back to single-window PrintWindow when WGC
 * cannot create an item for a console/UWP HWND. */
static bool excluded_class(const std::wstring& cls) {
    static const wchar_t* bad[] = {
        L"Progman", L"Shell_TrayWnd", L"WorkerW", L"Shell_SecondaryTrayWnd",
        L"Windows.UI.Core.CoreWindow", L"TaskListThumbnailWnd",
        L"tooltips_class32", L"ForegroundStaging", L"SysShadow", L"Windows.UI.Composition.DesktopWindowContentBridge"
    };
    for (auto* b : bad) if (wcscmp(cls.c_str(), b) == 0) return true;
    return false;
}

static int query_menu_height(HWND hwnd, const RECT& fb, const POINT& cp) {
    if (!GetMenu(hwnd)) return 0;
    MENUBARINFO mbi{};
    mbi.cbSize = sizeof(mbi);
    if (!GetMenuBarInfo(hwnd, OBJID_MENU, 0, &mbi)) return 0;
    if (mbi.rcBar.bottom <= mbi.rcBar.top) return 0;
    int total = cp.y - fb.top;
    int mh = cp.y - mbi.rcBar.top;
    if (mh <= 0 || total <= 0 || mh > total) return 0;
    return mh;
}

/* Ask the window for its WM_GETMINMAXINFO tracking limits. Fixed windows (no WS_THICKFRAME)
 * are not resizable by the user and need no limits. The message is sent with a short timeout
 * so one hung application cannot stall the watcher thread. Values are outer-window pixels. */
static void query_track_limits(HWND hwnd, bool resizable, WinInfo& wi) {
    wi.min_w = wi.min_h = wi.max_w = wi.max_h = 0;
    if (!resizable) return;
    MINMAXINFO mmi{};
    DWORD_PTR msg_result = 0;
    /* SendMessageTimeoutW's return value reports delivery; the window's message result is
     * commonly 0 for WM_GETMINMAXINFO, so only delivery is checked. */
    if (!SendMessageTimeoutW(hwnd, WM_GETMINMAXINFO, 0, (LPARAM)&mmi,
                             SMTO_ABORTIFHUNG | SMTO_BLOCK, 30, &msg_result))
        return;
    auto to_u16 = [](LONG v) -> uint16_t {
        if (v <= 0 || v > 65535) return 0;
        return (uint16_t)v;
    };
    wi.min_w = to_u16(mmi.ptMinTrackSize.x);
    wi.min_h = to_u16(mmi.ptMinTrackSize.y);
    wi.max_w = to_u16(mmi.ptMaxTrackSize.x);
    wi.max_h = to_u16(mmi.ptMaxTrackSize.y);
}

static bool get_window_info(HWND hwnd, WinInfo& wi) {
    if (!IsWindow(hwnd) || !IsWindowVisible(hwnd)) return false;
    const bool minimized = IsIconic(hwnd) != FALSE;
    wchar_t cls[256] = {0}; GetClassNameW(hwnd, cls, 256);
    std::wstring wcls(cls);
    if (excluded_class(wcls)) return false;
    const bool is_dialog = (wcls == L"#32770"); // modal dialog / message box, often empty title
    LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    bool resizable = (style & WS_THICKFRAME) != 0;
    int tl = GetWindowTextLengthW(hwnd);
    // Popups rendered as transient Gtk.Popover overlays:
    //  - standard Win32 menus (#32768) / ComboBox drop-down lists (ComboLBox)
    //  - custom owner popup menus (e.g. Keil/MFC Afx:* context menus): owned top-level
    //    WS_POPUP windows with no title.
    const bool known_popup = (wcls == L"#32768" || _wcsicmp(wcls.c_str(), L"ComboLBox") == 0);
    const bool owned_popup = (!is_dialog && tl <= 0 && (style & WS_POPUP) && GetWindow(hwnd, GW_OWNER) != nullptr);
    const bool is_menu = (known_popup || owned_popup);
    if (tl <= 0 && !is_menu && !is_dialog) return false;
    wchar_t title[512] = {0}; if (tl > 0) GetWindowTextW(hwnd, title, 512);
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) return false;
    RECT r{}; GetWindowRect(hwnd, &r);
    int rw = r.right - r.left, rh = r.bottom - r.top;
    // Minimized windows live at -32000,-32000 with a tiny icon-sized rect; keep them in the
    // watcher (with cached restored geometry) instead of treating them as removed.
    if (!minimized) {
        // Menu popups can be as small as a single item; regular top-level windows are larger.
        if (rw < (is_menu ? 20 : 80) || rh < (is_menu ? 12 : 60)) return false;
    }
    RECT cr{}; GetClientRect(hwnd, &cr);
    if (!minimized && (cr.right < (is_menu ? 10 : 40) || cr.bottom < (is_menu ? 10 : 40))) return false;
    POINT p{0, 0}; ClientToScreen(hwnd, &p);
    DWORD pid = 0; GetWindowThreadProcessId(hwnd, &pid);
    if (pid == GetCurrentProcessId()) return false;
    if ((ex & WS_EX_TOOLWINDOW) && !is_menu && !is_dialog) return false;
    wi.hwnd = hwnd;
    wi.title = title; wi.cls = wcls; wi.pid = pid;
    RECT fb{};
    if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &fb, sizeof(fb)))) fb = r;
    RECT wa{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    wi.rect = r; wi.frame = fb; wi.workarea = wa;
    wi.frame_origin = {fb.left, fb.top}; wi.client_origin = p; wi.cw = cr.right; wi.ch = cr.bottom;
    wi.menu_h = query_menu_height(hwnd, fb, p);
    // Text caret rect (client coords) for positioning the host IME candidate window.
    // GUITHREADINFO.rcCaret is in client coordinates of gti.hwndCaret (often a child EDIT/RichEdit
    // control), not screen coordinates. Map it to this top-level window's client coordinates.
    wi.caret = {0, 0, 0, 0}; wi.has_caret = false;
    DWORD tid = GetWindowThreadProcessId(hwnd, nullptr);
    GUITHREADINFO gti{}; gti.cbSize = sizeof(gti);
    if (tid && GetGUIThreadInfo(tid, &gti) && gti.hwndCaret &&
        (gti.hwndActive == hwnd || (gti.hwndActive && IsChild(hwnd, gti.hwndActive)) ||
         gti.hwndFocus == hwnd || (gti.hwndFocus && IsChild(hwnd, gti.hwndFocus)))) {
        RECT rc = gti.rcCaret;
        if (rc.bottom > rc.top) {
            if (rc.right <= rc.left) rc.right = rc.left + 1;
            MapWindowPoints(gti.hwndCaret, hwnd, (LPPOINT)&rc, 2);
            if (rc.left < 0) rc.left = 0;
            if (rc.top < 0) rc.top = 0;
            if (rc.right > cr.right) rc.right = cr.right;
            if (rc.bottom > cr.bottom) rc.bottom = cr.bottom;
            if (rc.left < cr.right && rc.top < cr.bottom && rc.right > rc.left && rc.bottom > rc.top) {
                wi.caret = rc;
                wi.has_caret = true;
            }
        }
    }
    if (resizable && !is_menu) {
        query_track_limits(hwnd, true, wi);
        /* Some "fixed" dialogs keep WS_THICKFRAME but pin both tracking axes to one size. */
        if (wi.min_w && wi.max_w && wi.min_w >= wi.max_w &&
            wi.min_h && wi.max_h && wi.min_h >= wi.max_h) {
            wi.min_w = wi.min_h = wi.max_w = wi.max_h = 0;
            resizable = false;
        }
    }
    wi.flags = WF_EVTF_VISIBLE;
    if (is_menu) wi.flags |= WF_EVTF_POPUP;
    if (resizable && !is_menu) wi.flags |= WF_EVTF_RESIZABLE;
    if (IsIconic(hwnd)) wi.flags |= WF_EVTF_MINIMIZED;
    if (IsZoomed(hwnd)) wi.flags |= WF_EVTF_MAXIMIZED;
    wi.dpi = 96;
    typedef UINT (WINAPI *GetDpiForWindow_t)(HWND);
    static auto getdpi = (GetDpiForWindow_t)GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow");
    if (getdpi) wi.dpi = getdpi(hwnd);
    return true;
}

static void fill_event(WfEvent& e, uint32_t type, const WinInfo& w, uint32_t extra_flags = 0) {
    memset(&e, 0, sizeof(e));
    e.type = type;
    e.flags = w.flags | extra_flags;
    e.window_id = (uint64_t)(uintptr_t)w.hwnd;
    e.pid = w.pid;
    e.wx = w.rect.left; e.wy = w.rect.top; e.ww = w.rect.right - w.rect.left; e.wh = w.rect.bottom - w.rect.top;
    e.cx = w.client_origin.x - w.frame_origin.x; e.cy = w.client_origin.y - w.frame_origin.y;
    e.cw = w.cw; e.ch = w.ch;
    e.menu_h = w.menu_h;
    e.min_w = w.min_w; e.min_h = w.min_h;
    e.max_w = w.max_w; e.max_h = w.max_h;
    e.fx = w.frame.left; e.fy = w.frame.top;
    e.fw = w.frame.right - w.frame.left; e.fh = w.frame.bottom - w.frame.top;
    e.work_x = w.workarea.left; e.work_y = w.workarea.top;
    e.work_w = w.workarea.right - w.workarea.left; e.work_h = w.workarea.bottom - w.workarea.top;
    e.dpi = w.dpi;
    if (w.has_caret) {
        e.caret_x = w.caret.left; e.caret_y = w.caret.top;
        e.caret_w = w.caret.right - w.caret.left; e.caret_h = w.caret.bottom - w.caret.top;
    }
    std::string t = to_utf8(w.title); strncpy(e.title, t.c_str(), sizeof(e.title) - 1);
    std::string c = to_utf8(w.cls); strncpy(e.cls, c.c_str(), sizeof(e.cls) - 1);
}

static void push_remove(HWND hwnd, const WinInfo* old) {
    WfEvent e{}; e.type = WF_EVT_WINDOW_REMOVE; e.window_id = (uint64_t)(uintptr_t)hwnd;
    if (old) {
        e.pid = old->pid; e.wx = old->rect.left; e.wy = old->rect.top;
        e.ww = old->rect.right - old->rect.left; e.wh = old->rect.bottom - old->rect.top;
        std::string t = to_utf8(old->title); strncpy(e.title, t.c_str(), sizeof(e.title) - 1);
    }
    evt_push(e);
}


static void winrt_close(IUnknown* obj) {
    if (!obj) return;
    ABI::Windows::Foundation::IClosable* closable = nullptr;
    if (SUCCEEDED(obj->QueryInterface(IID___x_ABI_CWindows_CFoundation_CIClosable, (void**)&closable)) && closable) {
        closable->Close();
        closable->Release();
    }
}

// ------------------------------------------------------------------ capture management
struct CaptureTask {
    HWND hwnd = nullptr;
    std::atomic<bool> stop{false};
    std::atomic<bool> force{true};
};
static std::map<HWND, std::shared_ptr<CaptureTask>> g_caps;
static CRITICAL_SECTION g_caps_cs;

static void capture_thread(HWND hwnd, std::shared_ptr<CaptureTask> task);
static void capture_gdi_fallback(HWND hwnd, std::shared_ptr<CaptureTask> task, bool zoom_only);

static void start_capture(HWND hwnd) {
    EnterCriticalSection(&g_caps_cs);
    auto it = g_caps.find(hwnd);
    bool exists = (it != g_caps.end());
    // A previous capture for a recycled HWND may still be winding down after stop_capture().
    // Let it finish and replace the map entry, otherwise the new request would only set
    // force on the dying task and no frames would ever be produced.
    if (exists && it->second->stop) {
        g_caps.erase(it);
        it = g_caps.end();
        exists = false;
    }
    if (!exists) {
        auto task = std::make_shared<CaptureTask>();
        task->hwnd = hwnd;
        g_caps[hwnd] = task;
        std::thread(capture_thread, hwnd, task).detach();
    } else {
        it->second->force = true; // re-send current frame to a newly connected client
    }
    LeaveCriticalSection(&g_caps_cs);
    logmsg("capture start requested hwnd=%p existing=%d", (void*)hwnd, exists ? 1 : 0);
}

static void stop_capture(HWND hwnd) {
    EnterCriticalSection(&g_caps_cs);
    auto it = g_caps.find(hwnd);
    if (it != g_caps.end()) { it->second->stop = true; }
    LeaveCriticalSection(&g_caps_cs);
}

static void capture_done(HWND hwnd, CaptureTask* task) {
    EnterCriticalSection(&g_caps_cs);
    auto it = g_caps.find(hwnd);
    if (it != g_caps.end() && it->second.get() == task) g_caps.erase(it);
    LeaveCriticalSection(&g_caps_cs);
}

// ------------------------------------------------------------------ input injection
static void force_foreground(HWND hwnd) {
    if (!IsWindow(hwnd)) return;
    if (GetForegroundWindow() == hwnd) return;
    HWND fg = GetForegroundWindow();
    DWORD fg_tid = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
    DWORD my_tid = GetCurrentThreadId();
    bool attach = fg_tid && fg_tid != my_tid && AttachThreadInput(my_tid, fg_tid, TRUE);
    ShowWindow(hwnd, SW_RESTORE);
    BringWindowToTop(hwnd);
    SetForegroundWindow(hwnd);
    SetFocus(hwnd);
    if (attach) AttachThreadInput(my_tid, fg_tid, FALSE);
    // No Sleep here: this runs on the input path; an unconditional 10ms sleep made every
    // click/key feel sluggish when foreground activation was needed.
}

static RECT get_client_screen_rect(HWND hwnd, POINT* origin_out) {
    RECT wr{}; GetWindowRect(hwnd, &wr);
    POINT p{0, 0}; ClientToScreen(hwnd, &p);
    if (origin_out) *origin_out = p;
    return wr;
}

static void send_mouse_abs(HWND hwnd, int x, int y) {
    RECT wr{}; GetWindowRect(hwnd, &wr);
    POINT cp{0, 0}; ClientToScreen(hwnd, &cp);
    int sx = cp.x + x, sy = cp.y + y;
    int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN), vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (vw <= 1 || vh <= 1) return;
    LONG ax = (LONG)(((long long)(sx - vx) * 65535) / (vw - 1));
    LONG ay = (LONG)(((long long)(sy - vy) * 65535) / (vh - 1));
    if (ax < 0) ax = 0; if (ax > 65535) ax = 65535;
    if (ay < 0) ay = 0; if (ay > 65535) ay = 65535;
    INPUT in{}; in.type = INPUT_MOUSE;
    in.mi.dx = ax; in.mi.dy = ay;
    in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
    SendInput(1, &in, sizeof(in));
}

static void inject_key(WORD vk, bool keyup, bool extended) {
    INPUT in{}; in.type = INPUT_KEYBOARD;
    in.ki.wVk = vk;
    in.ki.wScan = (WORD)MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    in.ki.dwFlags = (keyup ? KEYEVENTF_KEYUP : 0) | (extended ? KEYEVENTF_EXTENDEDKEY : 0);
    if (vk == VK_RETURN || vk == VK_TAB) in.ki.wScan = 0;
    SendInput(1, &in, sizeof(in));
}

static void inject_text_chunk(const uint16_t* units, int n) {
    if (n <= 0) return;
    std::vector<INPUT> ins;
    ins.reserve(n * 2);
    for (int i = 0; i < n; ++i) {
        if (units[i] == 0) break;
        INPUT down{}; down.type = INPUT_KEYBOARD; down.ki.wVk = 0; down.ki.wScan = units[i]; down.ki.dwFlags = KEYEVENTF_UNICODE;
        INPUT up = down; up.ki.dwFlags |= KEYEVENTF_KEYUP;
        ins.push_back(down); ins.push_back(up);
    }
    if (!ins.empty()) SendInput((UINT)ins.size(), ins.data(), sizeof(INPUT));
}

static void handle_input(const WfInputEvent& ev) {
    HWND hwnd = (HWND)(uintptr_t)ev.window_id;
    switch (ev.type) {
        case WF_INPUT_FOCUS:
            if (IsWindow(hwnd)) force_foreground(hwnd);
            break;
        case WF_INPUT_TEXT: {
            if (!IsWindow(hwnd)) break;
            const uint16_t* units = (const uint16_t*)&ev.a;
            inject_text_chunk(units, 16);
            break;
        }
        case WF_INPUT_KEY: {
            if (!IsWindow(hwnd)) break;
            inject_key((WORD)ev.a, (ev.flags & WF_INPUTF_KEYUP) != 0, (ev.flags & WF_INPUTF_EXTENDED) != 0);
            break;
        }
        case WF_INPUT_MOUSE_MOVE: {
            if (IsWindow(hwnd)) send_mouse_abs(hwnd, ev.a, ev.b);
            break;
        }
        case WF_INPUT_MOUSE_BUTTON: {
            if (!IsWindow(hwnd)) break;
            DWORD flag = 0;
            if (ev.a == 1) flag = (ev.flags & WF_INPUTF_BUTTON_DOWN) ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
            else if (ev.a == 2) flag = (ev.flags & WF_INPUTF_BUTTON_DOWN) ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP;
            else if (ev.a == 3) flag = (ev.flags & WF_INPUTF_BUTTON_DOWN) ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP;
            if (flag) {
                INPUT in{}; in.type = INPUT_MOUSE; in.mi.dwFlags = flag;
                SendInput(1, &in, sizeof(in));
            }
            break;
        }
        case WF_INPUT_MOUSE_WHEEL: {
            if (!IsWindow(hwnd)) break;
            /* Bracket the wheel with the modifiers held by the Linux pointer event so
             * Ctrl+wheel zoom and Shift/Alt+wheel reach the same application shortcuts as
             * native Windows input. Key events are injected in the same SendInput stream
             * immediately before/after the wheel event. */
            const bool ctrl = (ev.flags & WF_INPUTF_CTRL) != 0;
            const bool shift = (ev.flags & WF_INPUTF_SHIFT) != 0;
            const bool alt = (ev.flags & WF_INPUTF_ALT) != 0;
            if (ctrl) inject_key(VK_CONTROL, false, false);
            if (shift) inject_key(VK_SHIFT, false, false);
            if (alt) inject_key(VK_MENU, false, false);
            INPUT in{}; in.type = INPUT_MOUSE; in.mi.dwFlags = MOUSEEVENTF_WHEEL;
            in.mi.mouseData = (DWORD)ev.a;
            SendInput(1, &in, sizeof(in));
            if (alt) inject_key(VK_MENU, true, false);
            if (shift) inject_key(VK_SHIFT, true, false);
            if (ctrl) inject_key(VK_CONTROL, true, false);
            break;
        }
        default: break;
    }
}

// ------------------------------------------------------------------ single-window GDI fallback (PrintWindow)
// Used for Win32 menu popups (WGC CreateForWindow rejects #32768) and for maximized windows where
// Win10 WGC clips a few rows at the bottom. PrintWindow renders just the target HWND (no screen
// grab, no occlusion / duplicate dialogs) into a WR-sized DIB with the visible frame inset fb-wr.
static void capture_gdi_fallback(HWND hwnd, std::shared_ptr<CaptureTask> task, bool zoom_only = false) {
    HDC ref = GetDC(nullptr);
    HDC mem = CreateCompatibleDC(ref);
    HBITMAP dib = nullptr, old_dib = nullptr; uint8_t* dib_bits = nullptr;
    int width = 0, height = 0;
    std::vector<uint8_t> last_raw, frame;
    RECT last_fb{};
    uint32_t sent = 0, dropped = 0;
    ULONGLONG last_sent = 0, last_change = 0, t_start = GetTickCount64();
    logmsg("capture printwindow start hwnd=%p zoom_only=%d", (void*)hwnd, zoom_only ? 1 : 0);
    while (!task->stop) {
        if (!IsWindow(hwnd) || !IsWindowVisible(hwnd)) break;
        if (zoom_only && !IsZoomed(hwnd)) break;
        RECT wr{}; GetWindowRect(hwnd, &wr);
        RECT fb{};
        if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &fb, sizeof(fb)))) fb = wr;
        int w = wr.right - wr.left, h = wr.bottom - wr.top;
        int vx = fb.left - wr.left, vy = fb.top - wr.top;
        int vw = fb.right - fb.left, vh = fb.bottom - fb.top;
        if (w <= 0 || h <= 0 || vw <= 0 || vh <= 0) { Sleep(40); continue; }
        if (w != width || h != height || !dib) {
            if (dib) {
                if (old_dib) SelectObject(mem, old_dib);
                DeleteObject(dib); dib = nullptr; old_dib = nullptr; dib_bits = nullptr;
            }
            width = w; height = h;
            BITMAPINFO bmi{}; bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bmi.bmiHeader.biWidth = width; bmi.bmiHeader.biHeight = -height;
            bmi.bmiHeader.biPlanes = 1; bmi.bmiHeader.biBitCount = 32; bmi.bmiHeader.biCompression = BI_RGB;
            dib = CreateDIBSection(mem, &bmi, DIB_RGB_COLORS, (void**)&dib_bits, nullptr, 0);
            if (dib) old_dib = (HBITMAP)SelectObject(mem, dib);
            last_raw.clear();
            frame.clear();
        }
        if (!dib || !dib_bits) { Sleep(40); continue; }
        if (!EqualRect(&fb, &last_fb)) {
            last_fb = fb;
            last_raw.clear();
            frame.clear();
        }
        BOOL ok = PrintWindow(hwnd, mem, 2 /* PW_RENDERFULLCONTENT */);
        if (!ok) ok = PrintWindow(hwnd, mem, 0);
        if (ok) {
            const size_t row_bytes = (size_t)width * 4;
            const size_t n = row_bytes * (size_t)height;
            ULONGLONG now = GetTickCount64();
            /* Compare the raw PrintWindow DIB directly. Only rebuild the alpha-masked
             * visible frame when the pixels actually changed, avoiding a full 2M-pixel
             * mask pass every polling iteration. */
            bool changed = last_raw.size() != n || memcmp(dib_bits, last_raw.data(), n) != 0;
            int x0 = vx < 0 ? 0 : vx;
            int y0 = vy < 0 ? 0 : vy;
            int x1 = vx + vw > width ? width : vx + vw;
            int y1 = vy + vh > height ? height : vy + vh;
            if (changed) {
                last_raw.assign(dib_bits, dib_bits + n);
                last_change = now;
                if (frame.size() != n) frame.resize(n);
                for (int y = 0; y < height; ++y) {
                    uint8_t* dst = frame.data() + (size_t)y * row_bytes;
                    if (y < y0 || y >= y1 || x1 <= x0) {
                        memset(dst, 0, row_bytes);
                        continue;
                    }
                    memcpy(dst, dib_bits + (size_t)y * row_bytes, row_bytes);
                    if (x0 > 0) memset(dst, 0, (size_t)x0 * 4);
                    if (x1 < width) memset(dst + (size_t)x1 * 4, 0, (size_t)(width - x1) * 4);
                    for (int x = x0; x < x1; ++x) dst[(size_t)x * 4 + 3] = 255;
                }
            }
            bool force = task->force.load() && !frame.empty();
            if ((changed || force) && now - last_sent >= 16) {
                RECT cr{}; GetClientRect(hwnd, &cr);
                POINT cp{0, 0}; ClientToScreen(hwnd, &cp);
                uint32_t cx = (uint32_t)(cp.x - fb.left), cy = (uint32_t)(cp.y - fb.top);
                int32_t mh = query_menu_height(hwnd, fb, cp);
                uint32_t seq = frame_push((uint64_t)(uintptr_t)hwnd, frame.data(), (uint32_t)width, (uint32_t)height,
                                          x0, y0, (uint32_t)std::max(0, x1 - x0), (uint32_t)std::max(0, y1 - y0),
                                          wr, cr, cx, cy, fb.left, fb.top, mh);
                if (seq) {
                    task->force = false;
                    last_sent = now; ++sent;
                } else {
                    task->force = true; ++dropped;
                }
            }
        }
        /* PrintWindow forces the target UI thread to repaint the whole window. Keep
         * active updates responsive but back off steeply when the window is static,
         * especially for maximized editors/IDEs where 125 Hz polling pinned a CPU core. */
        ULONGLONG now2 = GetTickCount64();
        DWORD sleep_ms = (now2 - last_change < 400) ? 40 : ((now2 - last_change < 1500) ? 100 : 180);
        Sleep(sleep_ms);
    }
    logmsg("capture printwindow stopped hwnd=%p sent=%u dropped=%u elapsed_ms=%llu", (void*)hwnd, sent, dropped,
           (unsigned long long)(GetTickCount64() - t_start));
    if (dib) {
        if (old_dib) SelectObject(mem, old_dib);
        DeleteObject(dib);
    }
    if (mem) DeleteDC(mem);
    if (ref) ReleaseDC(nullptr, ref);
}

// ------------------------------------------------------------------ WGC capture thread
static constexpr INT32 kPoolBuffers = 4; // more than 2 avoids WGC half-rate starvation on Win10
static void capture_thread(HWND hwnd, std::shared_ptr<CaptureTask> task) {
    RoInitialize(RO_INIT_MULTITHREADED);
    if (!task->stop && IsWindow(hwnd) && IsWindowVisible(hwnd) && IsZoomed(hwnd)) {
        capture_gdi_fallback(hwnd, task, true);
        if (!task->stop && IsWindow(hwnd) && IsWindowVisible(hwnd)) {
            capture_thread(hwnd, task);
            return;
        }
        capture_done(hwnd, task.get());
        return;
    }
    {
        wchar_t cls[128] = {0};
        GetClassNameW(hwnd, cls, 128);
        if (!wcscmp(cls, L"ConsoleWindowClass") || !wcscmp(cls, L"#32768") ||
            !_wcsicmp(cls, L"ComboLBox")) {
            /* WGC CreateForWindow rejects these classes; skip D3D device setup entirely. */
            capture_gdi_fallback(hwnd, task);
            capture_done(hwnd, task.get());
            return;
        }
    }
    HRESULT hr = S_OK;
    ID3D11Device* d3d = nullptr; ID3D11DeviceContext* ctx = nullptr; D3D_FEATURE_LEVEL fl{};
    UINT cflags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, cflags, nullptr, 0, D3D11_SDK_VERSION, &d3d, &fl, &ctx);
    if (FAILED(hr)) hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, cflags, nullptr, 0, D3D11_SDK_VERSION, &d3d, &fl, &ctx);
    auto fail = [&](const char* what, HRESULT e) {
        logmsg("capture hwnd=%p FAILED at %s hr=0x%08lx", (void*)hwnd, what, (unsigned long)e);
        WinInfo wi{};
        if (get_window_info(hwnd, wi)) { WfEvent ev; fill_event(ev, WF_EVT_WINDOW_UPDATE, wi, WF_EVTF_CAPTURE_FAIL); evt_push(ev); }
    };
    if (FAILED(hr) || !d3d) { fail("D3D11CreateDevice", hr); capture_done(hwnd, task.get()); return; }

    IDXGIDevice* dxgiDev = nullptr;
    hr = d3d->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgiDev);
    IInspectable* insp = nullptr;
    if (SUCCEEDED(hr)) hr = CreateDirect3D11DeviceFromDXGIDevice(dxgiDev, &insp);
    if (dxgiDev) dxgiDev->Release();
    if (FAILED(hr) || !insp) { fail("CreateRTDevice", hr); ctx->Release(); d3d->Release(); capture_done(hwnd, task.get()); return; }
    IDirect3DDevice* rtDevice = reinterpret_cast<IDirect3DDevice*>(insp);

    const wchar_t* item_cls = L"Windows.Graphics.Capture.GraphicsCaptureItem";
    HSTRING hItem = nullptr; WindowsCreateString(item_cls, (UINT32)wcslen(item_cls), &hItem);
    IGraphicsCaptureItemInterop* interop = nullptr;
    hr = RoGetActivationFactory(hItem, IID_IGraphicsCaptureItemInterop, (void**)&interop);
    WindowsDeleteString(hItem);
    IGraphicsCaptureItem* item = nullptr;
    if (SUCCEEDED(hr) && interop) hr = interop->CreateForWindow(hwnd, IID___x_ABI_CWindows_CGraphics_CCapture_CIGraphicsCaptureItem, (void**)&item);
    if (FAILED(hr) || !item) {
        logmsg("capture hwnd=%p WGC CreateForWindow hr=0x%08lx; using GDI fallback", (void*)hwnd, (unsigned long)hr);
        if (interop) interop->Release();
        insp->Release(); ctx->Release(); d3d->Release();
        capture_gdi_fallback(hwnd, task);
        capture_done(hwnd, task.get());
        return;
    }

    SizeInt32 item_sz{}; item->get_Size(&item_sz);
    SizeInt32 sz = item_sz;
    // Use a monitor-sized fixed frame pool so ordinary window resizes/maximize transitions
    // never need an expensive Direct3D11CaptureFramePool::Recreate per resize step. We only grow
    // the pool if a window item exceeds it.
    {
        int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN), vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
        if (vw > 0 && vh > 0) {
            sz.Width = std::max<INT32>(sz.Width, vw + 64);
            sz.Height = std::max<INT32>(sz.Height, vh + 64);
        }
    }
    const wchar_t* pool_cls = L"Windows.Graphics.Capture.Direct3D11CaptureFramePool";
    HSTRING hPool = nullptr; WindowsCreateString(pool_cls, (UINT32)wcslen(pool_cls), &hPool);
    IInspectable* factory = nullptr;
    IDirect3D11CaptureFramePool* pool = nullptr;
    hr = RoGetActivationFactory(hPool, IID___x_ABI_CWindows_CGraphics_CCapture_CIDirect3D11CaptureFramePoolStatics2, (void**)&factory);
    if (SUCCEEDED(hr) && factory) {
        auto* s2 = reinterpret_cast<IDirect3D11CaptureFramePoolStatics2*>(factory);
        hr = s2->CreateFreeThreaded(rtDevice, DirectXPixelFormat_B8G8R8A8UIntNormalized, kPoolBuffers, sz, &pool);
        factory->Release();
    }
    if (!pool) {
        hr = RoGetActivationFactory(hPool, IID___x_ABI_CWindows_CGraphics_CCapture_CIDirect3D11CaptureFramePoolStatics, (void**)&factory);
        if (SUCCEEDED(hr) && factory) {
            auto* s1 = reinterpret_cast<IDirect3D11CaptureFramePoolStatics*>(factory);
            hr = s1->Create(rtDevice, DirectXPixelFormat_B8G8R8A8UIntNormalized, kPoolBuffers, sz, &pool);
            factory->Release();
        }
    }
    WindowsDeleteString(hPool);
    if (!pool) { fail("CreateFramePool", hr); item->Release(); interop->Release(); insp->Release(); ctx->Release(); d3d->Release(); capture_done(hwnd, task.get()); return; }
    IGraphicsCaptureSession* session = nullptr;
    hr = pool->CreateCaptureSession(item, &session);
    if (SUCCEEDED(hr) && session) {
        // Do not bake the Windows cursor into captured frames; the Linux window shows its own cursor.
        IGraphicsCaptureSession2* s2 = nullptr;
        HRESULT hr2 = session->QueryInterface(IID___x_ABI_CWindows_CGraphics_CCapture_CIGraphicsCaptureSession2, (void**)&s2);
        if (SUCCEEDED(hr2) && s2) {
            hr2 = s2->put_IsCursorCaptureEnabled(0);
            logmsg("cursor capture disabled hwnd=%p hr=0x%08lx", (void*)hwnd, (unsigned long)hr2);
            s2->Release();
        } else {
            logmsg("cursor-capture-disable unsupported hwnd=%p hr=0x%08lx", (void*)hwnd, (unsigned long)hr2);
        }
        // WGC's default minimum update interval can miss every other vsync on a 60 Hz display,
        // yielding ~30 fps. Lower it to 1 ms when IGraphicsCaptureSession5 is available.
        IGraphicsCaptureSession5X* s5 = nullptr;
        HRESULT hr5 = session->QueryInterface(IID_IGraphicsCaptureSession5X, (void**)&s5);
        if (SUCCEEDED(hr5) && s5) {
            ABI::Windows::Foundation::TimeSpan cur{0}, want{0}, after{0};
            HRESULT hg = s5->get_MinUpdateInterval(&cur);
            want.Duration = 10000; // 1 ms in 100 ns units
            HRESULT hp = s5->put_MinUpdateInterval(want);
            HRESULT hg2 = s5->get_MinUpdateInterval(&after);
            logmsg("capture min-update-interval hwnd=%p cur=%lld want=%lld after=%lld get_hr=0x%08lx put_hr=0x%08lx get2_hr=0x%08lx",
                   (void*)hwnd, (long long)cur.Duration, (long long)want.Duration, (long long)after.Duration,
                   (unsigned long)hg, (unsigned long)hp, (unsigned long)hg2);
            s5->Release();
        } else {
            logmsg("capture min-update-interval unsupported hwnd=%p qrh=0x%08lx", (void*)hwnd, (unsigned long)hr5);
        }
        hr = session->StartCapture();
    }
    if (FAILED(hr) || !session) { fail("StartCapture", hr); pool->Release(); item->Release(); interop->Release(); insp->Release(); ctx->Release(); d3d->Release(); capture_done(hwnd, task.get()); return; }
    logmsg("capture started hwnd=%p size=%dx%d", (void*)hwnd, (int)sz.Width, (int)sz.Height);
    SizeInt32 pool_sz = sz;
    SizeInt32 logged_item{-1, -1};

    ID3D11Texture2D* staging = nullptr;
    std::vector<uint8_t> cur, prev;
    int width = 0, height = 0;
    ULONGLONG last_sent = 0;
    uint32_t sent_frames = 0, dropped = 0, seen_frames = 0, changed_frames = 0;
    // Send every changed WGC frame (the old 50 ms throttle capped capture at 20 fps).
    // Raise this only if a future high-refresh desktop floods the shared ring.
    constexpr ULONGLONG kMinFrameIntervalMs = 0;
    ULONGLONG t_start = GetTickCount64();
    ULONGLONG stats_t = t_start;
    uint32_t stats_sent = 0, stats_dropped = 0, stats_seen = 0, stats_changed = 0;

    while (!task->stop) {
        if (!IsWindow(hwnd) || !IsWindowVisible(hwnd)) break;
        if (IsZoomed(hwnd)) break; // maximized windows use single-window PrintWindow (full bottom rows)
        // Window resize changes the item size, but our pool is fixed monitor-sized and stays valid
        // as long as the item fits; only grow/recreate if the window becomes larger than the pool.
        SizeInt32 isz{};
        if (SUCCEEDED(item->get_Size(&isz)) && isz.Width > 0 && isz.Height > 0) {
            (void)logged_item;
            if (isz.Width > pool_sz.Width || isz.Height > pool_sz.Height) {
                SizeInt32 want{std::max<INT32>(pool_sz.Width, isz.Width), std::max<INT32>(pool_sz.Height, isz.Height)};
                HRESULT hrR = pool->Recreate(rtDevice, DirectXPixelFormat_B8G8R8A8UIntNormalized, kPoolBuffers, want);
                logmsg("capture hwnd=%p pool grow %dx%d -> %dx%d hr=0x%08lx", (void*)hwnd,
                       (int)pool_sz.Width, (int)pool_sz.Height, (int)want.Width, (int)want.Height, (unsigned long)hrR);
                if (SUCCEEDED(hrR)) { pool_sz = want; prev.clear(); last_sent = 0; }
            }
        }
        IDirect3D11CaptureFrame* frame = nullptr;
        hr = pool->TryGetNextFrame(&frame);
        if (FAILED(hr) || !frame) { Sleep(1); continue; }
        ++seen_frames;
        SizeInt32 cs{}; frame->get_ContentSize(&cs);
        IDirect3DSurface* surf = nullptr;
        hr = frame->get_Surface(&surf);
        if (SUCCEEDED(hr) && surf) {
            IDirect3DDxgiInterfaceAccess* access = nullptr;
            if (SUCCEEDED(surf->QueryInterface(IID_IDirect3DDxgiInterfaceAccess, (void**)&access)) && access) {
                ID3D11Texture2D* tex = nullptr;
                if (SUCCEEDED(access->GetInterface(__uuidof(ID3D11Texture2D), (void**)&tex)) && tex) {
                    D3D11_TEXTURE2D_DESC d{}; tex->GetDesc(&d);
                    if ((int)d.Width != width || (int)d.Height != height || !staging) {
                        if (staging) { staging->Release(); staging = nullptr; }
                        D3D11_TEXTURE2D_DESC sd = d;
                        sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sd.MiscFlags = 0;
                        if (SUCCEEDED(d3d->CreateTexture2D(&sd, nullptr, &staging)) && staging) {
                            width = (int)d.Width; height = (int)d.Height;
                            cur.resize((size_t)width * height * 4);
                            prev.clear();
                            logmsg("capture hwnd=%p texture %dx%d fmt=%u", (void*)hwnd, width, height, (unsigned)d.Format);
                        }
                    }
                    if (staging && (int)d.Width == width && (int)d.Height == height) {
                        ctx->CopyResource(staging, tex);
                        D3D11_MAPPED_SUBRESOURCE mapped{};
                        hr = ctx->Map(staging, 0, D3D11_MAP_READ, 0, &mapped);
                        if (SUCCEEDED(hr)) {
                            const size_t row_bytes = (size_t)width * 4;
                            const size_t frame_bytes = row_bytes * (size_t)height;
                            const uint8_t* src = (const uint8_t*)mapped.pData;
                            // Compare directly in the mapped staging texture. Unchanged frames then
                            // cost no copy at all; changed frames are copied once into cur and once
                            // into the shared ring (prev/cur swap avoids a third full-frame copy).
                            bool changed = prev.empty();
                            if (!changed) {
                                if (mapped.RowPitch == row_bytes) {
                                    changed = memcmp(src, prev.data(), frame_bytes) != 0;
                                } else {
                                    changed = false;
                                    for (int y = 0; y < height; ++y) {
                                        if (memcmp(src + (size_t)y * mapped.RowPitch,
                                                   prev.data() + (size_t)y * row_bytes, row_bytes) != 0) {
                                            changed = true;
                                            break;
                                        }
                                    }
                                }
                            }
                            ULONGLONG now = GetTickCount64();
                            bool force = task->force.load() && !prev.empty();
                            if (changed || force) ++changed_frames;
                            if ((changed || force) && (kMinFrameIntervalMs == 0 || now - last_sent >= kMinFrameIntervalMs)) {
                                if (cur.size() != frame_bytes) cur.resize(frame_bytes);
                                if (mapped.RowPitch == row_bytes) {
                                    memcpy(cur.data(), src, frame_bytes);
                                } else {
                                    for (int y = 0; y < height; ++y)
                                        memcpy(cur.data() + (size_t)y * row_bytes,
                                               src + (size_t)y * mapped.RowPitch, row_bytes);
                                }
                                RECT wr{}; GetWindowRect(hwnd, &wr);
                                RECT fb{};
                                if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &fb, sizeof(fb)))) fb = wr;
                                POINT cp{0, 0}; ClientToScreen(hwnd, &cp);
                                RECT cr{}; GetClientRect(hwnd, &cr);
                                // The WGC frame surface is outer-rect sized, but the visible window
                                // content is rendered into its top-left corner at (0,0) with size fb;
                                // the unused right/bottom strip can be black. Crop at (0,0) and express
                                // client offset relative to fb so titlebar/default modes align exactly.
                                uint32_t cx = (uint32_t)(cp.x - fb.left), cy = (uint32_t)(cp.y - fb.top);
                                uint32_t cw_vis = (uint32_t)std::max<LONG>(1, fb.right - fb.left);
                                uint32_t ch_vis = (uint32_t)std::max<LONG>(1, fb.bottom - fb.top);
                                if (cw_vis > (uint32_t)width || ch_vis > (uint32_t)height) {
                                    if (cs.Width > 0 && cs.Height > 0) { cw_vis = (uint32_t)cs.Width; ch_vis = (uint32_t)cs.Height; }
                                    else { cw_vis = (uint32_t)width; ch_vis = (uint32_t)height; }
                                }
                                int32_t mh = query_menu_height(hwnd, fb, cp);
                                uint32_t seq = frame_push((uint64_t)(uintptr_t)hwnd, cur.data(), (uint32_t)width, (uint32_t)height,
                                                          0, 0, cw_vis, ch_vis, wr, cr, cx, cy, fb.left, fb.top, mh);
                                if (seq) {
                                    task->force = false;
                                    prev.swap(cur);
                                    last_sent = now; ++sent_frames;
                                } else {
                                    task->force = true;
                                    ++dropped;
                                    if ((dropped & 31) == 1) logmsg("capture hwnd=%p frame dropped (ring full) dropped=%u", (void*)hwnd, dropped);
                                }
                            }
                            ctx->Unmap(staging, 0);
                        }
                    }
                    tex->Release();
                }
                access->Release();
            }
            surf->Release();
        }
        frame->Release();
        ULONGLONG loop_now = GetTickCount64();
        if (loop_now - stats_t >= 5000) {
            uint32_t ds = sent_frames - stats_sent, dd = dropped - stats_dropped;
            uint32_t dseen = seen_frames - stats_seen, dchg = changed_frames - stats_changed;
            if (ds || dd || dseen || dchg) {
                double secs = (double)(loop_now - stats_t) / 1000.0;
                logmsg("capture stats hwnd=%p seen_fps=%.1f changed_fps=%.1f sent_fps=%.1f sent=+%u dropped=+%u total_sent=%u total_dropped=%u",
                       (void*)hwnd, (double)dseen / secs, (double)dchg / secs, (double)ds / secs,
                       ds, dd, sent_frames, dropped);
            }
            stats_t = loop_now; stats_sent = sent_frames; stats_dropped = dropped;
            stats_seen = seen_frames; stats_changed = changed_frames;
        }
        // Do not sleep after consuming a frame: only back off briefly when the pool is empty.
        // This keeps latency at one vsync instead of burning 4 ms per frame (which capped 60 Hz
        // sources at ~30 fps).
    }
    ULONGLONG elapsed = GetTickCount64() - t_start;
    logmsg("capture stopped hwnd=%p sent=%u dropped=%u elapsed_ms=%llu", (void*)hwnd, sent_frames, dropped, (unsigned long long)elapsed);
    if (staging) staging->Release();
    if (session) { winrt_close(session); session->Release(); }
    if (pool) { winrt_close(pool); pool->Release(); }
    if (item) item->Release();
    if (interop) interop->Release();
    if (insp) insp->Release();
    if (ctx) ctx->Release();
    if (d3d) d3d->Release();
    if (!task->stop && IsWindow(hwnd) && IsWindowVisible(hwnd) && IsZoomed(hwnd)) {
        capture_gdi_fallback(hwnd, task, true);
        if (!task->stop && IsWindow(hwnd) && IsWindowVisible(hwnd)) {
            capture_thread(hwnd, task);
            return;
        }
    }
    capture_done(hwnd, task.get());
}

// ------------------------------------------------------------------ watcher / input threads
static BOOL CALLBACK enum_windows_cb(HWND hwnd, LPARAM lp) {
    auto* vec = (std::vector<WinInfo>*)lp;
    WinInfo wi{};
    if (get_window_info(hwnd, wi)) vec->push_back(wi);
    return TRUE;
}

// ------------------------------------------------------------------ per-app identity + icon for Linux desktop
// Writes D:\winferry\run\apps\<pid>.meta (UTF-8 name/id) and <pid>.icon (raw 32-bit BGRA with a tiny
// header). The Linux client reads them via QGA and creates a matching .desktop file + icon so the
// GNOME/Wayland taskbar shows the Windows application's own name and icon (per xdg_toplevel app_id).
static std::mutex g_app_files_mu;
static std::set<DWORD> g_app_files_done;
static std::set<DWORD> g_app_files_pending;

static std::wstring app_exe_path(DWORD pid) {
    HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hp) return L"";
    wchar_t buf[1024]; DWORD n = 1024;
    BOOL ok = QueryFullProcessImageNameW(hp, 0, buf, &n);
    CloseHandle(hp);
    return ok ? std::wstring(buf, n) : L"";
}

static std::wstring path_stem(const std::wstring& path) {
    size_t a = path.find_last_of(L"\\/");
    std::wstring base = (a == std::wstring::npos) ? path : path.substr(a + 1);
    size_t dot = base.find_last_of(L'.');
    if (dot != std::wstring::npos && dot > 0) base = base.substr(0, dot);
    return base;
}

static std::wstring app_file_description(const std::wstring& path, const std::wstring& fallback) {
    DWORD dummy = 0;
    DWORD sz = GetFileVersionInfoSizeW(path.c_str(), &dummy);
    if (!sz) return fallback;
    std::vector<uint8_t> buf(sz);
    if (!GetFileVersionInfoW(path.c_str(), 0, sz, buf.data())) return fallback;
    struct LangCp { WORD lang, cp; };
    LangCp* tr = nullptr; UINT tl = 0;
    if (VerQueryValueW(buf.data(), L"\\VarFileInfo\\Translation", (void**)&tr, &tl) && tr && tl >= sizeof(LangCp)) {
        wchar_t sub[96];
        swprintf(sub, 96, L"\\StringFileInfo\\%04x%04x\\FileDescription", tr[0].lang, tr[0].cp);
        wchar_t* desc = nullptr; UINT dl = 0;
        if (VerQueryValueW(buf.data(), sub, (void**)&desc, &dl) && desc && dl) {
            std::wstring out(desc);
            // trim whitespace/control newlines
            size_t s0 = out.find_first_not_of(L" \t\r\n");
            size_t s1 = out.find_last_not_of(L" \t\r\n");
            if (s0 != std::wstring::npos && s1 >= s0) out = out.substr(s0, s1 - s0 + 1);
            if (!out.empty()) return out;
        }
    }
    return fallback;
}

static bool write_file_atomic(const wchar_t* path, const void* data, size_t len) {
    std::wstring tmp = std::wstring(path) + L".tmp";
    FILE* f = _wfopen(tmp.c_str(), L"wb");
    if (!f) return false;
    bool ok = fwrite(data, 1, len, f) == len;
    fclose(f);
    if (!ok) { DeleteFileW(tmp.c_str()); return false; }
    return MoveFileExW(tmp.c_str(), path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}

static bool write_icon_file(const std::wstring& exe, const std::wstring& out_path) {
    HICON hicon = nullptr;
    UINT got = 0;
    typedef UINT (WINAPI *PrivateExtractIconsW_t)(LPCWSTR, int, int, int, HICON*, UINT*, UINT, UINT);
    static auto priv = (PrivateExtractIconsW_t)GetProcAddress(GetModuleHandleW(L"user32.dll"), "PrivateExtractIconsW");
    if (priv) got = priv(exe.c_str(), 0, 64, 64, &hicon, nullptr, 1, 0);
    if ((!got || !hicon) && ExtractIconExW(exe.c_str(), 0, &hicon, nullptr, 1) > 0) got = 1;
    if (!got || !hicon) return false;
    ICONINFO ii{};
    bool ok = false;
    if (GetIconInfo(hicon, &ii)) {
        HBITMAP hbmColor = ii.hbmColor, hbmMask = ii.hbmMask;
        if (hbmColor) {
            BITMAP bm{};
            GetObjectW(hbmColor, sizeof(bm), &bm);
            int w = bm.bmWidth, h = bm.bmHeight;
            if (w > 0 && h > 0 && w <= 256 && h <= 256) {
                BITMAPINFO bmi{};
                bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                bmi.bmiHeader.biWidth = w; bmi.bmiHeader.biHeight = -h;
                bmi.bmiHeader.biPlanes = 1; bmi.bmiHeader.biBitCount = 32;
                bmi.bmiHeader.biCompression = BI_RGB;
                std::vector<uint8_t> px((size_t)w * h * 4, 0);
                HDC dc = CreateCompatibleDC(nullptr);
                int lines = dc ? GetDIBits(dc, hbmColor, 0, h, px.data(), &bmi, DIB_RGB_COLORS) : 0;
                bool has_alpha = false;
                for (size_t i = 3; i < px.size(); i += 4) if (px[i]) { has_alpha = true; break; }
                if (lines > 0 && !has_alpha) {
                    bool mask_ok = false;
                    if (hbmMask) {
                        size_t stride = (size_t)(((w + 31) / 32) * 4);
                        std::vector<uint8_t> mask(stride * (size_t)h, 0);
                        BITMAPINFO mi{};
                        mi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                        mi.bmiHeader.biWidth = w; mi.bmiHeader.biHeight = -h;
                        mi.bmiHeader.biPlanes = 1; mi.bmiHeader.biBitCount = 1;
                        mi.bmiHeader.biCompression = BI_RGB;
                        if (GetDIBits(dc, hbmMask, 0, h, mask.data(), &mi, DIB_RGB_COLORS) > 0) {
                            mask_ok = true;
                            for (int y = 0; y < h; ++y)
                                for (int x = 0; x < w; ++x) {
                                    int bit = (mask[(size_t)y * stride + (size_t)(x / 8)] >> (7 - (x % 8))) & 1;
                                    px[((size_t)y * w + x) * 4 + 3] = bit ? 0 : 255;
                                }
                        }
                    }
                    if (!mask_ok)
                        for (size_t i = 3; i < px.size(); i += 4) px[i] = 255;
                }
                if (dc) DeleteDC(dc);
                if (lines > 0) {
                    struct IconHdr { char magic[8]; uint32_t w, h; } hdr;
                    memcpy(hdr.magic, "WFICON1", 8); hdr.w = (uint32_t)w; hdr.h = (uint32_t)h;
                    std::vector<uint8_t> file(sizeof(hdr) + px.size());
                    memcpy(file.data(), &hdr, sizeof(hdr));
                    memcpy(file.data() + sizeof(hdr), px.data(), px.size());
                    ok = write_file_atomic(out_path.c_str(), file.data(), file.size());
                }
            }
        }
        if (ii.hbmColor) DeleteObject(ii.hbmColor);
        if (ii.hbmMask) DeleteObject(ii.hbmMask);
    }
    DestroyIcon(hicon);
    return ok;
}

static void ensure_app_files(DWORD pid) {
    if (!pid) return;
    std::wstring exe = app_exe_path(pid);
    if (exe.empty()) return;
    std::wstring stem = path_stem(exe);
    std::wstring disp = app_file_description(exe, stem);
    std::string stem_u = to_utf8(stem), disp_u = to_utf8(disp);
    std::string id = "winferry-";
    for (unsigned char c : stem_u) {
        if (c >= 'A' && c <= 'Z') c = (unsigned char)(c - 'A' + 'a');
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) id.push_back((char)c);
        else if (id.empty() || id.back() != '-') id.push_back('-');
    }
    while (!id.empty() && id.back() == '-') id.pop_back();
    if (id == "winferry-") id += "app";
    for (char& c : disp_u) if ((unsigned char)c < 0x20) c = ' ';
    ensure_dir(kAppsDir);
    wchar_t meta_path[512], icon_path[512];
    swprintf(meta_path, 512, L"%ls\\%lu.meta", kAppsDir, (unsigned long)pid);
    swprintf(icon_path, 512, L"%ls\\%lu.icon", kAppsDir, (unsigned long)pid);
    std::string meta = "name=" + disp_u + "\nid=" + id + "\n";
    /* Write the icon first, metadata last: the metadata file's appearance is the client's
     * signal that both files are ready to read asynchronously. */
    bool icon_ok = write_icon_file(exe, icon_path);
    write_file_atomic(meta_path, meta.data(), meta.size());
    logmsg("app identity pid=%lu exe=%s name=%s id=%s icon=%d", (unsigned long)pid,
           stem_u.c_str(), disp_u.c_str(), id.c_str(), icon_ok ? 1 : 0);
}

// Run shortcut/version/icon extraction off the window-watcher thread so a slow executable on
// a network/FUSE drive cannot delay WINDOW_ADD for this or any other window.
static void schedule_app_files(DWORD pid) {
    if (!pid) return;
    {
        std::lock_guard<std::mutex> lk(g_app_files_mu);
        if (g_app_files_done.count(pid) || g_app_files_pending.count(pid)) return;
        g_app_files_pending.insert(pid);
    }
    std::thread([pid]() {
        ensure_app_files(pid);
        std::lock_guard<std::mutex> lk(g_app_files_mu);
        g_app_files_pending.erase(pid);
        g_app_files_done.insert(pid);
    }).detach();
}

static void watcher_thread() {
    for (;;) {
        LONG gen_before = g_transition_gen;
        std::vector<WinInfo> cur;
        EnumWindows(enum_windows_cb, (LPARAM)&cur);
        EnterCriticalSection(&g_wins_cs);
        if (gen_before != g_transition_gen) {
            LeaveCriticalSection(&g_wins_cs);
            Sleep(20);
            continue;
        }
        // removed
        for (auto it = g_wins.begin(); it != g_wins.end();) {
            bool found = false;
            for (auto& w : cur) if (w.hwnd == it->first) { found = true; break; }
            if (!found) {
                // During ShowWindow(SW_RESTORE) a minimized window can briefly vanish from
                // EnumWindows / IsWindowVisible. Give minimized windows a short grace period so
                // the host window is unminimized in place instead of destroyed and recreated.
                if ((it->second.flags & WF_EVTF_MINIMIZED) && it->second.missing_count < 15) {
                    it->second.missing_count++;
                    ++it;
                    continue;
                }
                WinInfo old = it->second;
                it = g_wins.erase(it);
                push_remove(old.hwnd, &old);
                stop_capture(old.hwnd);
                taskbar_release_fullscreen(old.hwnd, "window removed");
                logmsg("window removed hwnd=%p title=%s", (void*)old.hwnd, to_utf8(old.title).c_str());
            } else ++it;
        }
        // added / updated
        for (auto& w : cur) {
            auto it = g_wins.find(w.hwnd);
            if (it == g_wins.end()) {
                if (w.flags & WF_EVTF_MINIMIZED) continue; // don't create host windows for initially minimized apps
                schedule_app_files(w.pid);
                g_wins[w.hwnd] = w;
                WfEvent e; fill_event(e, WF_EVT_WINDOW_ADD, w);
                evt_push(e);
                logmsg("window add hwnd=%p pid=%lu cls=%s title=%s client=%dx%d at (%d,%d) outer=%dx%d",
                       (void*)w.hwnd, (unsigned long)w.pid, to_utf8(w.cls).c_str(), to_utf8(w.title).c_str(),
                       w.cw, w.ch, (int)w.client_origin.x, (int)w.client_origin.y,
                       (int)(w.rect.right - w.rect.left), (int)(w.rect.bottom - w.rect.top));
            } else {
                WinInfo& o = it->second;
                o.missing_count = 0;
                if (w.flags & WF_EVTF_MINIMIZED) {
                    // Minimized rects are (-32000,-32000,160x28); keep the last valid geometry so
                    // the host window simply iconifies and restores to the right size.
                    w.rect = o.rect; w.frame = o.frame; w.workarea = o.workarea;
                    w.frame_origin = o.frame_origin;
                    w.client_origin = o.client_origin; w.cw = o.cw; w.ch = o.ch;
                    w.caret = o.caret; w.has_caret = o.has_caret; w.dpi = o.dpi; w.menu_h = o.menu_h;
                }
                bool caret_changed = o.has_caret != w.has_caret ||
                    (w.has_caret && memcmp(&o.caret, &w.caret, sizeof(RECT)) != 0);
                bool changed = o.title != w.title || memcmp(&o.rect, &w.rect, sizeof(RECT)) != 0 ||
                               memcmp(&o.frame, &w.frame, sizeof(RECT)) != 0 ||
                               memcmp(&o.workarea, &w.workarea, sizeof(RECT)) != 0 ||
                               o.cw != w.cw || o.ch != w.ch || o.client_origin.x != w.client_origin.x ||
                               o.client_origin.y != w.client_origin.y || o.menu_h != w.menu_h ||
                               o.min_w != w.min_w || o.min_h != w.min_h ||
                               o.max_w != w.max_w || o.max_h != w.max_h ||
                               o.flags != w.flags || caret_changed;
                if (changed) {
                    o = w;
                    WfEvent e; fill_event(e, WF_EVT_WINDOW_UPDATE, w);
                    evt_push(e);
                    if (caret_changed) {
                        logmsg("caret hwnd=%p %s at (%d,%d) %dx%d", (void*)w.hwnd,
                               w.has_caret ? "client" : "none",
                               w.caret.left, w.caret.top,
                               w.caret.right - w.caret.left, w.caret.bottom - w.caret.top);
                    }
                }
            }
        }
        LeaveCriticalSection(&g_wins_cs);
        InterlockedExchange64((volatile LONG64*)&g_ctl->heartbeat_ms, (LONG64)GetTickCount64());
        Sleep(120);
    }
}

static void input_thread() {
    static thread_local WfInputEvent batch[WF_INPUT_CAP];
    for (;;) {
        int n = 0;
        WfInputEvent ev{};
        while (n < (int)WF_INPUT_CAP && input_pop(ev)) batch[n++] = ev;
        for (int i = 0; i < n; i++) {
            // Drop older mouse moves when a newer move is already queued next: avoids
            // pointer-motion floods delaying the following click/key/text event.
            if (batch[i].type == WF_INPUT_MOUSE_MOVE && i + 1 < n &&
                batch[i + 1].type == WF_INPUT_MOUSE_MOVE)
                continue;
            handle_input(batch[i]);
        }
        if (n == 0) Sleep(1);
    }
}

// ------------------------------------------------------------------ clipboard bridge (text)
static std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

static std::wstring read_windows_clipboard() {
    std::wstring out;
    for (int attempt = 0; attempt < 5; ++attempt) {
        if (!OpenClipboard(nullptr)) { Sleep(20); continue; }
        HANDLE h = GetClipboardData(CF_UNICODETEXT);
        if (h) {
            const wchar_t* p = (const wchar_t*)GlobalLock(h);
            if (p) {
                size_t maxc = GlobalSize(h) / sizeof(wchar_t);
                size_t len = 0;
                while (len < maxc && p[len]) ++len;
                out.assign(p, len);
                GlobalUnlock(h);
            }
        }
        CloseClipboard();
        break;
    }
    return out;
}

static bool write_windows_clipboard(const std::wstring& text) {
    for (int attempt = 0; attempt < 5; ++attempt) {
        if (!OpenClipboard(nullptr)) { Sleep(20); continue; }
        EmptyClipboard();
        size_t bytes = (text.size() + 1) * sizeof(wchar_t);
        HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, bytes);
        bool ok = false;
        if (h) {
            void* dst = GlobalLock(h);
            if (dst) {
                memcpy(dst, text.c_str(), bytes);
                GlobalUnlock(h);
                if (SetClipboardData(CF_UNICODETEXT, h)) { ok = true; h = nullptr; }
            }
            if (h) GlobalFree(h);
        }
        CloseClipboard();
        return ok;
    }
    return false;
}

static void clipboard_thread() {
    std::string last_text;
    uint64_t last_seq = g_ctl->clip_seq;
    {
        std::wstring cur = read_windows_clipboard();
        if (!cur.empty()) last_text = to_utf8(cur);
    }
    logmsg("clipboard bridge started seq=%llu initial_len=%zu", (unsigned long long)last_seq, last_text.size());
    for (;;) {
        uint64_t seq = g_ctl->clip_seq;
        if (seq != last_seq) {
            uint32_t src = g_ctl->clip_source;
            if (src == 2) {
                uint64_t len = g_ctl->clip_len;
                if (len > WF_CLIP_SIZE) len = WF_CLIP_SIZE;
                std::string text((size_t)len, '\0');
                memcpy(text.data(), g_buf + WF_CLIP_OFF, (size_t)len);
                if (g_ctl->clip_seq == seq) {
                    if (text != last_text) {
                        if (write_windows_clipboard(utf8_to_wide(text))) {
                            last_text = text;
                            logmsg("clipboard host->guest len=%zu", text.size());
                        }
                    }
                    last_seq = seq;
                }
            } else {
                last_seq = seq;
            }
        }
        std::wstring cur = read_windows_clipboard();
        std::string text = to_utf8(cur);
        if (!text.empty() && text != last_text) {
            size_t stored = std::min<size_t>(text.size(), WF_CLIP_SIZE);
            memcpy(g_buf + WF_CLIP_OFF, text.data(), stored);
            MemoryBarrier();
            g_ctl->clip_len = (uint64_t)stored;
            g_ctl->clip_source = 1; // guest (Windows) clipboard
            MemoryBarrier();
            uint64_t new_seq = seq + 1;
            InterlockedExchange64((volatile LONG64*)&g_ctl->clip_seq, (LONG64)new_seq);
            last_seq = new_seq;
            last_text = text;
            logmsg("clipboard guest->host len=%zu stored=%zu", text.size(), stored);
        } else if (text.empty()) {
            last_text.clear();
        }
        Sleep(100);
    }
}

static bool collect_my_windows_original(HWND hwnd) { (void)hwnd; return false; }

static void launch_shortcut_async(const std::string& path_utf8) {
    std::wstring path = utf8_to_wide(path_utf8);
    if (path.empty()) return;
    std::thread([path, path_utf8]() {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        SHELLEXECUTEINFOW sei{};
        sei.cbSize = sizeof(sei);
        sei.fMask = SEE_MASK_FLAG_NO_UI;
        sei.lpVerb = L"open";
        sei.lpFile = path.c_str();
        sei.nShow = SW_SHOWNORMAL;
        BOOL ok = ShellExecuteExW(&sei);
        DWORD err = ok ? 0 : GetLastError();
        logmsg("launch shortcut path=%s ok=%d err=%lu", path_utf8.c_str(), ok ? 1 : 0, (unsigned long)err);
        if (sei.hProcess) CloseHandle(sei.hProcess);
        CoUninitialize();
    }).detach();
}

int main(int argc, char** argv) {
    if (argc >= 3 && strcmp(argv[1], "--taskbar-watchdog") == 0)
        return run_taskbar_watchdog(strtoul(argv[2], nullptr, 10));
    InitializeCriticalSection(&g_log_cs);
    InitializeCriticalSection(&g_frame_cs);
    InitializeCriticalSection(&g_wins_cs);
    InitializeCriticalSection(&g_caps_cs);
    ensure_dir(L"D:\\winferry");
    ensure_dir(kRunDir);
    ensure_dir(kAppsDir);
    ensure_dir(kLogDir);
    g_log_file = _wfopen(kLogFile, L"ab");
    if (HWND cw = GetConsoleWindow()) ShowWindow(cw, SW_HIDE);
    // Pin Windows.Graphics.Capture implementation DLL for process lifetime: WGC may still have
    // internal callbacks in flight when the last capture object is released; letting COM unload the
    // DLL then causes an access violation in GraphicsCapture.dll_unloaded.
    HMODULE hWgc = LoadLibraryW(L"GraphicsCapture.dll");
    logmsg("=== winferry-agent starting pid=%lu ===", (unsigned long)GetCurrentProcessId());
    logmsg("GraphicsCapture.dll pinned=%d", hWgc ? 1 : 0);
    atexit(taskbar_atexit_cleanup);
    taskbar_recover_stale_state();
    taskbar_spawn_watchdog();
    std::thread(taskbar_worker_thread).detach();

    if (!enable_privilege(SE_LOCK_MEMORY_NAME)) {
        logmsg("ERROR: cannot enable SeLockMemoryPrivilege (err=%lu). Run from admin account with Lock pages in memory right.", (unsigned long)GetLastError());
        return 1;
    }
    SIZE_T npages = WF_AWE_TOTAL_PAGES;
    g_pfns.assign(npages, 0);
    SIZE_T got = npages;
    if (!AllocateUserPhysicalPages(GetCurrentProcess(), &got, g_pfns.data()) || got != npages) {
        logmsg("ERROR: AllocateUserPhysicalPages failed got=%zu/%zu err=%lu", got, npages, (unsigned long)GetLastError());
        return 2;
    }
    g_buf = (uint8_t*)VirtualAlloc(nullptr, WF_AWE_SIZE_BYTES, MEM_RESERVE | MEM_PHYSICAL, PAGE_READWRITE);
    if (!g_buf || !MapUserPhysicalPages(g_buf, npages, g_pfns.data())) {
        logmsg("ERROR: MapUserPhysicalPages failed err=%lu", (unsigned long)GetLastError());
        return 3;
    }
    memset(g_buf, 0, WF_AWE_SIZE_BYTES);
    g_awe_pages = npages;
    g_ctl = (WfControl*)g_buf;
    memcpy(g_ctl->magic, WF_PROTO_MAGIC_CTL, 8);
    g_ctl->version = WF_PROTO_VERSION;
    g_ctl->page_size = WF_PAGE_SIZE;
    g_ctl->total_pages = (uint32_t)npages;
    g_ctl->buffer_id = 1;
    g_ctl->evt_off = WF_EVT_OFF; g_ctl->evt_cap = WF_EVT_CAP;
    g_ctl->cmd_off = WF_CMD_OFF; g_ctl->cmd_cap = WF_CMD_CAP;
    g_ctl->input_off = WF_INPUT_OFF; g_ctl->input_cap = WF_INPUT_CAP;
    g_ctl->frame_off = WF_FRAME_OFF; g_ctl->frame_cap = WF_FRAME_CAP;
    g_ctl->data_off = WF_DATA_OFF; g_ctl->data_size = WF_DATA_SIZE;
    g_ctl->agent_pid = GetCurrentProcessId();
    strncpy(g_ctl->session_name, "win10-phys", sizeof(g_ctl->session_name) - 1);
    g_ctl->heartbeat_ms = GetTickCount64();

    // write PFN file atomically (tmp + MoveFileEx)
    wchar_t tmp_path[512];
    wcscpy(tmp_path, kPfnFile); wcscat(tmp_path, L".tmp");
    FILE* f = _wfopen(tmp_path, L"wb");
    if (!f) { logmsg("ERROR: cannot write PFN file err=%lu", (unsigned long)GetLastError()); return 4; }
    fprintf(f, "magic=%s version=%u buffer_id=%u pages=%zu page_size=%u size_mb=%u pid=%lu\n",
            WF_PROTO_MAGIC_BUF, WF_PROTO_VERSION, 1u, npages, WF_PAGE_SIZE, WF_AWE_SIZE_MB, (unsigned long)GetCurrentProcessId());
    for (SIZE_T i = 0; i < npages; ++i) fprintf(f, "%zu 0x%llx\n", i, (unsigned long long)g_pfns[i]);
    fclose(f);
    MoveFileExW(tmp_path, kPfnFile, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    logmsg("AGENT_READY pid=%lu buffer=%uMiB pages=%zu pfn_file=%ls first_pfn=0x%llx", (unsigned long)GetCurrentProcessId(), WF_AWE_SIZE_MB, npages, kPfnFile, (unsigned long long)g_pfns[0]);

    std::thread(watcher_thread).detach();
    std::thread(input_thread).detach();
    std::thread(clipboard_thread).detach();

    for (;;) {
        // Drain the command ring in a batch and coalesce bursty resize targets: during a live
        // drag the client may enqueue several SET_RECTs while Windows is busy relaying out.
        // Executing every stale intermediate size makes the window visibly chase old sizes;
        // keeping only the newest target per HWND makes it jump straight to the latest geometry.
        std::vector<WfCommand> batch;
        std::map<uint64_t, size_t> last_rect;
        batch.reserve(32);
        WfCommand cmd{};
        while (batch.size() < 256 && cmd_pop(cmd)) {
            if (cmd.type == WF_CMD_WINDOW_SET_RECT) {
                auto it = last_rect.find(cmd.window_id);
                if (it != last_rect.end()) batch[it->second].type = 0; // superseded older target
                last_rect[cmd.window_id] = batch.size();
            }
            batch.push_back(cmd);
        }
        for (auto& cmd : batch) {
            if (cmd.type == 0) continue;
            HWND hwnd = (HWND)(uintptr_t)cmd.window_id;
            switch (cmd.type) {
                case WF_CMD_CAPTURE_START: start_capture(hwnd); break;
                case WF_CMD_CAPTURE_STOP: stop_capture(hwnd); break;
                case WF_CMD_CLIENT_HEARTBEAT:
                    taskbar_note_heartbeat((uint32_t)cmd.a, GetTickCount64());
                    break;
                case WF_CMD_CLIENT_SHUTDOWN:
                    taskbar_release_session((uint32_t)cmd.a);
                    break;
                case WF_CMD_LAUNCH_APP: {
                    char raw[1024];
                    memcpy(raw, g_ctl->launch_path, sizeof(raw));
                    raw[sizeof(raw) - 1] = 0;
                    std::string path(raw);
                    if (!path.empty()) {
                        logmsg("launch request path=%s", path.c_str());
                        launch_shortcut_async(path);
                    }
                    break;
                }
                case WF_CMD_WINDOW_CLOSE: {
                    taskbar_release_fullscreen(hwnd, "window close");
                    if (IsWindow(hwnd)) PostMessageW(hwnd, WM_CLOSE, 0, 0);
                    break;
                }
                case WF_CMD_WINDOW_MINIMIZE: if (IsWindow(hwnd)) ShowWindow(hwnd, SW_MINIMIZE); break;
                case WF_CMD_WINDOW_FOCUS: if (IsWindow(hwnd)) force_foreground(hwnd); break;
                case WF_CMD_WINDOW_RESTORE: {
                    if (!IsWindow(hwnd)) break;
                    EnterCriticalSection(&g_wins_cs);
                    InterlockedIncrement(&g_transition_gen);
                    if (IsIconic(hwnd) || IsZoomed(hwnd)) ShowWindow(hwnd, SW_RESTORE);
                    taskbar_release_fullscreen(hwnd, "restore");
                    logmsg("window restore hwnd=%p iconic=%d zoomed=%d", (void*)hwnd,
                           (int)(IsIconic(hwnd) != FALSE), (int)(IsZoomed(hwnd) != FALSE));
                    WinInfo wi;
                    if (get_window_info(hwnd, wi)) {
                        g_wins[hwnd] = wi;
                        WfEvent ue; fill_event(ue, WF_EVT_WINDOW_UPDATE, wi);
                        evt_push(ue);
                    }
                    InterlockedIncrement(&g_transition_gen);
                    LeaveCriticalSection(&g_wins_cs);
                    break;
                }
                case WF_CMD_WINDOW_MAXIMIZE: {
                    if (!IsWindow(hwnd)) break;
                    bool zoombar = (cmd.flags & WF_CMDF_ZOOM_TASKBAR) != 0;
                    if (zoombar) taskbar_acquire_fullscreen(hwnd, (uint32_t)cmd.a);
                    else taskbar_release_fullscreen(hwnd, "normal maximize");
                    EnterCriticalSection(&g_wins_cs);
                    InterlockedIncrement(&g_transition_gen);
                    if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
                    /* Never SW_RESTORE an already-maximized window: the taskbar worker
                     * re-maximizes leased windows asynchronously after the work area changes. */
                    ShowWindow(hwnd, SW_MAXIMIZE);
                    logmsg("window maximize hwnd=%p taskbar=%s iconic=%d zoomed=%d",
                           (void*)hwnd, zoombar ? "auto-hide" : "normal",
                           (int)(IsIconic(hwnd) != FALSE), (int)(IsZoomed(hwnd) != FALSE));
                    WinInfo wi;
                    if (get_window_info(hwnd, wi)) {
                        g_wins[hwnd] = wi;
                        WfEvent ue; fill_event(ue, WF_EVT_WINDOW_UPDATE, wi);
                        evt_push(ue);
                    }
                    InterlockedIncrement(&g_transition_gen);
                    LeaveCriticalSection(&g_wins_cs);
                    break;
                }
                case WF_CMD_TASKBAR_SYNC: {
                    if (!IsWindow(hwnd)) break;
                    if (cmd.flags & WF_CMDF_ZOOM_TASKBAR)
                        taskbar_acquire_fullscreen(hwnd, (uint32_t)cmd.a);
                    else
                        taskbar_release_fullscreen(hwnd, "taskbar sync release");
                    break;
                }
                case WF_CMD_WINDOW_SET_RECT: {
                    if (!IsWindow(hwnd)) break;
                    LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
                    if (!(style & WS_THICKFRAME)) {
                        logmsg("window set rect ignored fixed-size hwnd=%p req=%dx%d", (void*)hwnd, cmd.c, cmd.d);
                        break;
                    }
                    int nx = cmd.a, ny = cmd.b, nw = cmd.c, nh = cmd.d;
                    WinInfo lim;
                    query_track_limits(hwnd, true, lim);
                    if (lim.min_w && nw < lim.min_w) nw = lim.min_w;
                    if (lim.min_h && nh < lim.min_h) nh = lim.min_h;
                    if (lim.max_w && nw > lim.max_w) nw = lim.max_w;
                    if (lim.max_h && nh > lim.max_h) nh = lim.max_h;
                    if (nw < 120 || nh < 80) { logmsg("window set rect ignored hwnd=%p invalid %dx%d", (void*)hwnd, nw, nh); break; }
                    if (IsIconic(hwnd) || IsZoomed(hwnd)) ShowWindow(hwnd, SW_RESTORE);
                    RECT before{}; GetWindowRect(hwnd, &before);
                    BOOL ok = SetWindowPos(hwnd, nullptr, nx, ny, nw, nh, SWP_NOZORDER | SWP_NOACTIVATE);
                    RECT after{}; GetWindowRect(hwnd, &after);
                    logmsg("window set rect hwnd=%p req=(%d,%d) %dx%d ok=%d before=(%ld,%ld) %ldx%ld after=(%ld,%ld) %ldx%ld",
                           (void*)hwnd, nx, ny, nw, nh, (int)ok,
                           (long)before.left, (long)before.top, (long)(before.right - before.left), (long)(before.bottom - before.top),
                           (long)after.left, (long)after.top, (long)(after.right - after.left), (long)(after.bottom - after.top));
                    // Reply with the fresh geometry immediately: waiting for the 120ms watcher
                    // (or for WGC to recreate its frame pool) made host-driven live resize
                    // acknowledgements lag by hundreds of ms and caused stale drag targets.
                    if (ok) {
                        WinInfo wi;
                        if (get_window_info(hwnd, wi)) {
                            EnterCriticalSection(&g_wins_cs);
                            g_wins[hwnd] = wi;
                            WfEvent ue; fill_event(ue, WF_EVT_WINDOW_UPDATE, wi);
                            evt_push(ue);
                            LeaveCriticalSection(&g_wins_cs);
                        }
                    }
                    break;
                }
                case WF_CMD_HELLO: {
                    size_t n = 0;
                    EnterCriticalSection(&g_wins_cs);
                    n = g_wins.size();
                    for (auto& kv : g_wins) { WfEvent e; fill_event(e, WF_EVT_WINDOW_ADD, kv.second); evt_push(e); }
                    LeaveCriticalSection(&g_wins_cs);
                    logmsg("HELLO snapshot -> re-emitted %zu windows", n);
                    break;
                }
                default: logmsg("unknown cmd type=%u hwnd=%p", cmd.type, (void*)hwnd); break;
            }
        }
        ULONGLONG hb_now = GetTickCount64();
        static ULONGLONG next_taskbar_check = 0;
        if (hb_now >= next_taskbar_check) {
            taskbar_check_client_timeout(hb_now);
            next_taskbar_check = hb_now + 500;
        }
        Sleep(1);
    }
    return 0;
}
