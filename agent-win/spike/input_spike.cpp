// WinFerry Phase-0 spike: focus Notepad and inject Unicode text via SendInput; read back via WM_GETTEXT.
#include <windows.h>
#include <cstdio>
#include <cstdint>
#include <string>

static std::string utf8(const wchar_t* w) {
    if (!w) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string s(n - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}

static HWND g_child = nullptr;
static wchar_t g_child_cls[128] = {0};

static BOOL CALLBACK enum_child(HWND h, LPARAM) {
    wchar_t cls[128] = {0};
    GetClassNameW(h, cls, 128);
    printf("  child hwnd=%p class=%ls\n", (void*)h, cls);
    if (!g_child) {
        if (wcscmp(cls, L"Edit") == 0 || wcsstr(cls, L"RichEdit") || wcsstr(cls, L"RICHEDIT")) {
            g_child = h;
            wcscpy(g_child_cls, cls);
        }
    }
    return TRUE;
}

static void send_unicode_char(wchar_t ch) {
    INPUT in[2] = {};
    in[0].type = INPUT_KEYBOARD;
    in[0].ki.wVk = 0;
    in[0].ki.wScan = ch;
    in[0].ki.dwFlags = KEYEVENTF_UNICODE;
    in[1] = in[0];
    in[1].ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
    SendInput(2, in, sizeof(INPUT));
    Sleep(15);
}

static void send_vk(WORD vk) {
    INPUT in[2] = {};
    in[0].type = INPUT_KEYBOARD; in[0].ki.wVk = vk;
    in[1] = in[0]; in[1].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(2, in, sizeof(INPUT));
    Sleep(20);
}

int main() {
    HWND hwnd = nullptr;
    for (int i = 0; i < 50 && !hwnd; ++i) {
        HWND h = FindWindowW(L"Notepad", nullptr);
        if (!h) {
            // fallback: enumerate windows by title/class
            struct Ctx { HWND* out; } ctx{&hwnd};
            EnumWindows([](HWND w, LPARAM lp) -> BOOL {
                if (!IsWindowVisible(w)) return TRUE;
                wchar_t cls[64] = {0}; GetClassNameW(w, cls, 64);
                if (wcscmp(cls, L"Notepad") == 0) { *(HWND*)lp = w; return FALSE; }
                return TRUE;
            }, (LPARAM)&hwnd);
        } else hwnd = h;
        if (!hwnd) Sleep(100);
    }
    if (!hwnd) { printf("ERROR: Notepad window not found\n"); return 1; }
    wchar_t title[256] = {0}; GetWindowTextW(hwnd, title, 256);
    printf("notepad hwnd=%p title=%s\n", (void*)hwnd, utf8(title).c_str());
    printf("children:\n");
    EnumChildWindows(hwnd, enum_child, 0);
    if (!g_child) { printf("ERROR: no edit child found\n"); return 2; }
    printf("chosen child class=%ls hwnd=%p\n", g_child_cls, (void*)g_child);

    ShowWindow(hwnd, SW_RESTORE);
    SetForegroundWindow(hwnd);
    BringWindowToTop(hwnd);
    Sleep(200);
    HWND fg = GetForegroundWindow();
    DWORD fgpid = 0; if (fg) GetWindowThreadProcessId(fg, &fgpid);
    DWORD mypid = GetCurrentProcessId();
    bool is_fg = (fg == hwnd || fg == g_child);
    printf("foreground hwnd=%p pid=%lu mypid=%lu is_notepad=%d\n", (void*)fg, (unsigned long)fgpid,
           (unsigned long)mypid, is_fg ? 1 : 0);
    if (!is_fg) {
        // Attach input queues and retry
        DWORD tid_fg = GetWindowThreadProcessId(fg, nullptr);
        DWORD tid_me = GetCurrentThreadId();
        AttachThreadInput(tid_me, tid_fg, TRUE);
        SetForegroundWindow(hwnd);
        SetFocus(g_child);
        AttachThreadInput(tid_me, tid_fg, FALSE);
        Sleep(150);
        fg = GetForegroundWindow();
        printf("retry foreground hwnd=%p is_notepad=%d\n", (void*)fg, (fg == hwnd || fg == g_child) ? 1 : 0);
    }

    // clear existing edit text via EM_SETSEL + WM_CLEAR
    SendMessageW(g_child, EM_SETSEL, 0, -1);
    SendMessageW(g_child, WM_CLEAR, 0, 0);
    Sleep(80);

    const wchar_t* text = L"WinFerry 中文输入测试 ABC 123";
    for (const wchar_t* p = text; *p; ++p) send_unicode_char(*p);
    Sleep(250);

    wchar_t buf[512] = {0};
    LRESULT n = SendMessageW(g_child, WM_GETTEXT, 511, (LPARAM)buf);
    printf("edit_text_len=%ld text=%s\n", (long)n, utf8(buf).c_str());
    std::wstring got(buf), want(text);
    bool ok = (got == want);
    printf("INPUT_RESULT %s (matched=%d)\n", ok ? "PASS" : "FAIL", ok ? 1 : 0);
    return ok ? 0 : 3;
}
