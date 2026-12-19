// WinFerry Windows agent — Phase 1 vertical slice
// Build: x86_64-w64-mingw32-g++ -std=c++20 -O2 -DUNICODE -D_UNICODE -DINITGUID -static
//        -I <fixinc> -I <protocol> winferry_agent.cpp -o winferry-agent.exe
//        -ld3d11 -ldxgi -lruntimeobject -lole32 -loleaut32 -luuid -luser32 -lgdi32 -lpsapi -ldwmapi
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <dwmapi.h>
#include <psapi.h>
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
#include <cstdarg>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <map>
#include <memory>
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

static const wchar_t* kRunDir = L"D:\\winferry\\run";
static const wchar_t* kLogDir = L"D:\\winferry\\logs";
static const wchar_t* kPfnFile = L"D:\\winferry\\run\\shm.txt";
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
                           const RECT& wrext, const RECT& crect, uint32_t cx, uint32_t cy) {
    EnterCriticalSection(&g_frame_cs);
    uint32_t seq = 0;
    uint32_t len = w * h * 4;
    uint64_t fh = g_ctl->frame_head, ft = g_ctl->frame_tail;
    uint64_t dh = g_ctl->data_head, dt = g_ctl->data_tail;
    uint64_t data_free = (uint64_t)WF_DATA_SIZE - (dh - dt);
    if ((fh - ft) < WF_FRAME_CAP && data_free >= len) {
        uint32_t off = (uint32_t)(dh % WF_DATA_SIZE);
        uint32_t first = (uint32_t)std::min<uint64_t>(len, WF_DATA_SIZE - off);
        memcpy(g_buf + WF_DATA_OFF + off, pixels, first);
        if (first < len) memcpy(g_buf + WF_DATA_OFF, pixels + first, len - first);
        MemoryBarrier();
        InterlockedExchange64((volatile LONG64*)&g_ctl->data_head, (LONG64)(dh + len));
        WfFrameDesc d{};
        d.type = WF_FRAME_FULL; d.format = WF_FMT_BGRA8; d.window_id = hwnd;
        d.seq = (uint32_t)(fh + 1); d.width = w; d.height = h;
        d.data_off = off; d.data_len = len;
        d.wx = wrext.left; d.wy = wrext.top; d.ww = wrext.right - wrext.left; d.wh = wrext.bottom - wrext.top;
        d.cx = (int32_t)cx; d.cy = (int32_t)cy; d.cw = (int32_t)crect.right; d.ch = (int32_t)crect.bottom;
        d.timestamp_ms = GetTickCount64();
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
    POINT frame_origin{0, 0};   /* DWM extended frame bounds origin (WGC capture frame origin) */
    POINT client_origin{};
    int cw = 0, ch = 0;
    uint32_t flags = 0;
    UINT dpi = 96;
    RECT caret{0, 0, 0, 0};   /* text caret rect in client coords */
    bool has_caret = false;
};

static std::map<HWND, WinInfo> g_wins;
static CRITICAL_SECTION g_wins_cs;

static bool excluded_class(const std::wstring& cls) {
    static const wchar_t* bad[] = {
        L"Progman", L"Shell_TrayWnd", L"WorkerW", L"Shell_SecondaryTrayWnd",
        L"ApplicationFrameWindow", L"Windows.UI.Core.CoreWindow", L"TaskListThumbnailWnd",
        L"ConsoleWindowClass", L"tooltips_class32", L"#32768", L"ForegroundStaging", L"SysShadow", L"Windows.UI.Composition.DesktopWindowContentBridge"
    };
    for (auto* b : bad) if (wcscmp(cls.c_str(), b) == 0) return true;
    return false;
}

static bool get_window_info(HWND hwnd, WinInfo& wi) {
    if (!IsWindow(hwnd) || !IsWindowVisible(hwnd)) return false;
    int tl = GetWindowTextLengthW(hwnd);
    if (tl <= 0) return false;
    wchar_t title[512] = {0}; GetWindowTextW(hwnd, title, 512);
    wchar_t cls[256] = {0}; GetClassNameW(hwnd, cls, 256);
    std::wstring wcls(cls);
    if (excluded_class(wcls)) return false;
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) return false;
    RECT r{}; GetWindowRect(hwnd, &r);
    int rw = r.right - r.left, rh = r.bottom - r.top;
    if (rw < 80 || rh < 60) return false;
    RECT cr{}; GetClientRect(hwnd, &cr);
    if (cr.right < 40 || cr.bottom < 40) return false;
    POINT p{0, 0}; ClientToScreen(hwnd, &p);
    DWORD pid = 0; GetWindowThreadProcessId(hwnd, &pid);
    if (pid == GetCurrentProcessId()) return false;
    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (ex & WS_EX_TOOLWINDOW) return false;
    wi.hwnd = hwnd;
    wi.title = title; wi.cls = wcls; wi.pid = pid;
    RECT fb{};
    if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &fb, sizeof(fb)))) fb = r;
    wi.rect = r; wi.frame_origin = {fb.left, fb.top}; wi.client_origin = p; wi.cw = cr.right; wi.ch = cr.bottom;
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
    wi.flags = WF_EVTF_VISIBLE;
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

static void start_capture(HWND hwnd) {
    EnterCriticalSection(&g_caps_cs);
    auto it = g_caps.find(hwnd);
    bool exists = (it != g_caps.end());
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
    Sleep(10);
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
            force_foreground(hwnd);
            const uint16_t* units = (const uint16_t*)&ev.a;
            inject_text_chunk(units, 16);
            break;
        }
        case WF_INPUT_KEY: {
            if (!IsWindow(hwnd)) break;
            force_foreground(hwnd);
            inject_key((WORD)ev.a, (ev.flags & WF_INPUTF_KEYUP) != 0, (ev.flags & WF_INPUTF_EXTENDED) != 0);
            break;
        }
        case WF_INPUT_MOUSE_MOVE: {
            if (IsWindow(hwnd)) send_mouse_abs(hwnd, ev.a, ev.b);
            break;
        }
        case WF_INPUT_MOUSE_BUTTON: {
            if (!IsWindow(hwnd)) break;
            force_foreground(hwnd);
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
            INPUT in{}; in.type = INPUT_MOUSE; in.mi.dwFlags = MOUSEEVENTF_WHEEL;
            in.mi.mouseData = (DWORD)ev.a;
            SendInput(1, &in, sizeof(in));
            break;
        }
        default: break;
    }
}

// ------------------------------------------------------------------ WGC capture thread
static void capture_thread(HWND hwnd, std::shared_ptr<CaptureTask> task) {
    RoInitialize(RO_INIT_MULTITHREADED);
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
    if (FAILED(hr) || !item) { fail("CreateForWindow", hr); if (interop) interop->Release(); insp->Release(); ctx->Release(); d3d->Release(); capture_done(hwnd, task.get()); return; }

    SizeInt32 sz{}; item->get_Size(&sz);
    const wchar_t* pool_cls = L"Windows.Graphics.Capture.Direct3D11CaptureFramePool";
    HSTRING hPool = nullptr; WindowsCreateString(pool_cls, (UINT32)wcslen(pool_cls), &hPool);
    IInspectable* factory = nullptr;
    IDirect3D11CaptureFramePool* pool = nullptr;
    hr = RoGetActivationFactory(hPool, IID___x_ABI_CWindows_CGraphics_CCapture_CIDirect3D11CaptureFramePoolStatics2, (void**)&factory);
    if (SUCCEEDED(hr) && factory) {
        auto* s2 = reinterpret_cast<IDirect3D11CaptureFramePoolStatics2*>(factory);
        hr = s2->CreateFreeThreaded(rtDevice, DirectXPixelFormat_B8G8R8A8UIntNormalized, 2, sz, &pool);
        factory->Release();
    }
    if (!pool) {
        hr = RoGetActivationFactory(hPool, IID___x_ABI_CWindows_CGraphics_CCapture_CIDirect3D11CaptureFramePoolStatics, (void**)&factory);
        if (SUCCEEDED(hr) && factory) {
            auto* s1 = reinterpret_cast<IDirect3D11CaptureFramePoolStatics*>(factory);
            hr = s1->Create(rtDevice, DirectXPixelFormat_B8G8R8A8UIntNormalized, 2, sz, &pool);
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
        hr = session->StartCapture();
    }
    if (FAILED(hr) || !session) { fail("StartCapture", hr); pool->Release(); item->Release(); interop->Release(); insp->Release(); ctx->Release(); d3d->Release(); capture_done(hwnd, task.get()); return; }
    logmsg("capture started hwnd=%p size=%dx%d", (void*)hwnd, (int)sz.Width, (int)sz.Height);
    SizeInt32 pool_sz = sz;

    ID3D11Texture2D* staging = nullptr;
    std::vector<uint8_t> cur, prev;
    int width = 0, height = 0;
    ULONGLONG last_sent = 0;
    uint32_t sent_frames = 0, dropped = 0;
    ULONGLONG t_start = GetTickCount64();

    while (!task->stop) {
        if (!IsWindow(hwnd) || !IsWindowVisible(hwnd)) break;
        // A window resize changes the WGC item size. The existing frame pool keeps its old
        // dimensions (and stops delivering usable frames) until Recreate() is called.
        SizeInt32 isz{};
        if (SUCCEEDED(item->get_Size(&isz)) && isz.Width > 0 && isz.Height > 0 &&
            (isz.Width != pool_sz.Width || isz.Height != pool_sz.Height)) {
            HRESULT hrR = pool->Recreate(rtDevice, DirectXPixelFormat_B8G8R8A8UIntNormalized, 2, isz);
            logmsg("capture hwnd=%p pool recreate %dx%d -> %dx%d hr=0x%08lx", (void*)hwnd,
                   (int)pool_sz.Width, (int)pool_sz.Height, (int)isz.Width, (int)isz.Height, (unsigned long)hrR);
            if (SUCCEEDED(hrR)) {
                pool_sz = isz;
                prev.clear();
                last_sent = 0;
            }
        }
        IDirect3D11CaptureFrame* frame = nullptr;
        hr = pool->TryGetNextFrame(&frame);
        if (FAILED(hr) || !frame) { Sleep(4); continue; }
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
                            for (int y = 0; y < height; ++y)
                                memcpy(cur.data() + (size_t)y * width * 4,
                                       (const uint8_t*)mapped.pData + (size_t)y * mapped.RowPitch,
                                       (size_t)width * 4);
                            ctx->Unmap(staging, 0);
                            ULONGLONG now = GetTickCount64();
                            bool changed = prev.empty() || memcmp(cur.data(), prev.data(), cur.size()) != 0;
                            bool force = task->force.load() && !prev.empty();
                            if ((changed || force) && now - last_sent >= 50) {
                                RECT wr{}; GetWindowRect(hwnd, &wr);
                                RECT fb{};
                                if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &fb, sizeof(fb)))) fb = wr;
                                POINT cp{0, 0}; ClientToScreen(hwnd, &cp);
                                RECT cr{}; GetClientRect(hwnd, &cr);
                                uint32_t cx = (uint32_t)(cp.x - fb.left), cy = (uint32_t)(cp.y - fb.top);
                                uint32_t seq = frame_push((uint64_t)(uintptr_t)hwnd, cur.data(), (uint32_t)width, (uint32_t)height, wr, cr, cx, cy);
                                if (seq) {
                                    task->force = false;
                                    prev = cur;
                                    last_sent = now; ++sent_frames;
                                } else {
                                    task->force = true;
                                    ++dropped;
                                    if ((dropped & 31) == 1) logmsg("capture hwnd=%p frame dropped (ring full) dropped=%u", (void*)hwnd, dropped);
                                }
                            }
                        }
                    }
                    tex->Release();
                }
                access->Release();
            }
            surf->Release();
        }
        frame->Release();
        Sleep(4);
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
    capture_done(hwnd, task.get());
}

// ------------------------------------------------------------------ watcher / input threads
static BOOL CALLBACK enum_windows_cb(HWND hwnd, LPARAM lp) {
    auto* vec = (std::vector<WinInfo>*)lp;
    WinInfo wi{};
    if (get_window_info(hwnd, wi)) vec->push_back(wi);
    return TRUE;
}

static void watcher_thread() {
    for (;;) {
        std::vector<WinInfo> cur;
        EnumWindows(enum_windows_cb, (LPARAM)&cur);
        EnterCriticalSection(&g_wins_cs);
        // removed
        for (auto it = g_wins.begin(); it != g_wins.end();) {
            bool found = false;
            for (auto& w : cur) if (w.hwnd == it->first) { found = true; break; }
            if (!found) {
                WinInfo old = it->second;
                it = g_wins.erase(it);
                push_remove(old.hwnd, &old);
                stop_capture(old.hwnd);
                logmsg("window removed hwnd=%p title=%s", (void*)old.hwnd, to_utf8(old.title).c_str());
            } else ++it;
        }
        // added / updated
        for (auto& w : cur) {
            auto it = g_wins.find(w.hwnd);
            if (it == g_wins.end()) {
                g_wins[w.hwnd] = w;
                WfEvent e; fill_event(e, WF_EVT_WINDOW_ADD, w);
                evt_push(e);
                logmsg("window add hwnd=%p pid=%lu cls=%s title=%s client=%dx%d at (%d,%d) outer=%dx%d",
                       (void*)w.hwnd, (unsigned long)w.pid, to_utf8(w.cls).c_str(), to_utf8(w.title).c_str(),
                       w.cw, w.ch, (int)w.client_origin.x, (int)w.client_origin.y,
                       (int)(w.rect.right - w.rect.left), (int)(w.rect.bottom - w.rect.top));
            } else {
                WinInfo& o = it->second;
                bool caret_changed = o.has_caret != w.has_caret ||
                    (w.has_caret && memcmp(&o.caret, &w.caret, sizeof(RECT)) != 0);
                bool changed = o.title != w.title || memcmp(&o.rect, &w.rect, sizeof(RECT)) != 0 ||
                               o.cw != w.cw || o.ch != w.ch || o.client_origin.x != w.client_origin.x ||
                               o.client_origin.y != w.client_origin.y || o.flags != w.flags || caret_changed;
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
    WfInputEvent ev{};
    for (;;) {
        while (input_pop(ev)) handle_input(ev);
        Sleep(3);
    }
}

static bool collect_my_windows_original(HWND hwnd) { (void)hwnd; return false; }

int main(int argc, char** argv) {
    InitializeCriticalSection(&g_log_cs);
    InitializeCriticalSection(&g_frame_cs);
    InitializeCriticalSection(&g_wins_cs);
    InitializeCriticalSection(&g_caps_cs);
    ensure_dir(L"D:\\winferry");
    ensure_dir(kRunDir);
    ensure_dir(kLogDir);
    g_log_file = _wfopen(kLogFile, L"ab");
    if (HWND cw = GetConsoleWindow()) ShowWindow(cw, SW_HIDE);
    // Pin Windows.Graphics.Capture implementation DLL for process lifetime: WGC may still have
    // internal callbacks in flight when the last capture object is released; letting COM unload the
    // DLL then causes an access violation in GraphicsCapture.dll_unloaded.
    HMODULE hWgc = LoadLibraryW(L"GraphicsCapture.dll");
    logmsg("=== winferry-agent starting pid=%lu ===", (unsigned long)GetCurrentProcessId());
    logmsg("GraphicsCapture.dll pinned=%d", hWgc ? 1 : 0);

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

    for (;;) {
        WfCommand cmd{};
        while (cmd_pop(cmd)) {
            HWND hwnd = (HWND)(uintptr_t)cmd.window_id;
            switch (cmd.type) {
                case WF_CMD_CAPTURE_START: start_capture(hwnd); break;
                case WF_CMD_CAPTURE_STOP: stop_capture(hwnd); break;
                case WF_CMD_WINDOW_CLOSE: if (IsWindow(hwnd)) PostMessageW(hwnd, WM_CLOSE, 0, 0); break;
                case WF_CMD_WINDOW_MINIMIZE: if (IsWindow(hwnd)) ShowWindow(hwnd, SW_MINIMIZE); break;
                case WF_CMD_WINDOW_FOCUS: if (IsWindow(hwnd)) force_foreground(hwnd); break;
                case WF_CMD_WINDOW_SET_RECT: {
                    if (!IsWindow(hwnd)) break;
                    int nx = cmd.a, ny = cmd.b, nw = cmd.c, nh = cmd.d;
                    if (nw < 120 || nh < 80) { logmsg("window set rect ignored hwnd=%p invalid %dx%d", (void*)hwnd, nw, nh); break; }
                    if (IsIconic(hwnd) || IsZoomed(hwnd)) ShowWindow(hwnd, SW_RESTORE);
                    RECT before{}; GetWindowRect(hwnd, &before);
                    BOOL ok = SetWindowPos(hwnd, nullptr, nx, ny, nw, nh, SWP_NOZORDER | SWP_NOACTIVATE);
                    RECT after{}; GetWindowRect(hwnd, &after);
                    logmsg("window set rect hwnd=%p req=(%d,%d) %dx%d ok=%d before=(%ld,%ld) %ldx%ld after=(%ld,%ld) %ldx%ld",
                           (void*)hwnd, nx, ny, nw, nh, (int)ok,
                           (long)before.left, (long)before.top, (long)(before.right - before.left), (long)(before.bottom - before.top),
                           (long)after.left, (long)after.top, (long)(after.right - after.left), (long)(after.bottom - after.top));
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
        Sleep(4);
    }
    return 0;
}
