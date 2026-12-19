// WinFerry Phase-0 spike: Windows Graphics Capture per-window capture (C++20, MinGW-w64).
// Usage: wgc_spike.exe <out.bmp> [process-substring]
// Enumerates visible top-level windows of the matching process, captures the first one via WGC,
// copies BGRA frames to a D3D11 staging texture, prints stats and writes the last frame as BMP.

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <roapi.h>
#include <winstring.h>
#include <inspectable.h>
#include <windows.graphics.h>
#include <windows.graphics.directx.h>
#include <windows.graphics.directx.direct3d11.h>
#include <windows.graphics.capture.h>
#include <windows.graphics.capture.interop.h>

#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <string>
#include <vector>
#include <algorithm>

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

static std::string to_utf8(const wchar_t* w) {
    if (!w) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string s(n - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}

static std::wstring lower(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t c) { return towlower(c); });
    return s;
}

static std::wstring process_name(DWORD pid) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return {};
    wchar_t buf[MAX_PATH] = {0};
    DWORD n = MAX_PATH;
    std::wstring res;
    if (QueryFullProcessImageNameW(h, 0, buf, &n)) res = buf;
    CloseHandle(h);
    return res;
}

struct Candidate {
    HWND hwnd;
    DWORD pid;
    std::wstring title;
    std::wstring cls;
    std::wstring exe;
    RECT rect;
};

static std::vector<Candidate> g_cands;

static BOOL CALLBACK enum_proc(HWND hwnd, LPARAM) {
    if (!IsWindowVisible(hwnd)) return TRUE;
    int tlen = GetWindowTextLengthW(hwnd);
    if (tlen <= 0) return TRUE;
    wchar_t title[512] = {0};
    GetWindowTextW(hwnd, title, 512);
    wchar_t cls[256] = {0};
    GetClassNameW(hwnd, cls, 256);
    RECT r{};
    GetWindowRect(hwnd, &r);
    if (r.right - r.left < 16 || r.bottom - r.top < 16) return TRUE;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    Candidate c{hwnd, pid, title, cls, process_name(pid), r};
    g_cands.push_back(c);
    return TRUE;
}

static bool write_bmp(const char* path, const uint8_t* bgra_topdown, int w, int h, int pitch) {
    FILE* f = fopen(path, "wb");
    if (!f) return false;
    BITMAPFILEHEADER bf{};
    BITMAPINFOHEADER bi{};
    bf.bfType = 0x4d42;
    bf.bfOffBits = sizeof(bf) + sizeof(bi);
    bi.biSize = sizeof(bi);
    bi.biWidth = w;
    bi.biHeight = -h; // top-down rows
    bi.biPlanes = 1;
    bi.biBitCount = 32;
    bi.biCompression = BI_RGB;
    bi.biSizeImage = (DWORD)w * h * 4;
    bf.bfSize = bf.bfOffBits + bi.biSizeImage;
    fwrite(&bf, sizeof(bf), 1, f);
    fwrite(&bi, sizeof(bi), 1, f);
    for (int y = 0; y < h; ++y) fwrite(bgra_topdown + (size_t)y * pitch, 1, (size_t)w * 4, f);
    fclose(f);
    return true;
}

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <out.bmp> [process-substring]\n", argv[0]);
        return 2;
    }
    const char* out_path = argv[1];
    std::wstring want = L"notepad.exe";
    if (argc >= 3) {
        std::string s = argv[2];
        want.assign(s.begin(), s.end());
    }
    want = lower(want);

    HRESULT hr = RoInitialize(RO_INIT_MULTITHREADED);
    if (FAILED(hr)) {
        fprintf(stderr, "RoInitialize failed 0x%08lx\n", (unsigned long)hr);
        return 3;
    }

    EnumWindows(enum_proc, 0);
    printf("--- visible windows (%zu) ---\n", g_cands.size());
    for (auto& c : g_cands) {
        std::wstring exe = c.exe;
        auto pos = exe.find_last_of(L"\\/");
        std::wstring base = (pos == std::wstring::npos) ? exe : exe.substr(pos + 1);
        printf("hwnd=0x%p pid=%lu exe=%s class=%s rect=%ldx%ld title=%s\n",
               (void*)c.hwnd, (unsigned long)c.pid, to_utf8(base.c_str()).c_str(),
               to_utf8(c.cls.c_str()).c_str(),
               (long)(c.rect.right - c.rect.left), (long)(c.rect.bottom - c.rect.top),
               to_utf8(c.title.c_str()).c_str());
    }

    Candidate* chosen = nullptr;
    for (auto& c : g_cands) {
        std::wstring exe = lower(c.exe);
        std::wstring cls = lower(c.cls);
        if ((!want.empty() && exe.find(want) != std::wstring::npos) ||
            (want == L"notepad" && cls.find(L"notepad") != std::wstring::npos)) {
            chosen = &c;
            break;
        }
    }
    if (!chosen) {
        fprintf(stderr, "no matching window for process '%ls'\n", want.c_str());
        return 4;
    }
    printf("chosen hwnd=0x%p pid=%lu class=%s title=%s\n", (void*)chosen->hwnd,
           (unsigned long)chosen->pid, to_utf8(chosen->cls.c_str()).c_str(),
           to_utf8(chosen->title.c_str()).c_str());

    // D3D11 device (BGRA support). Try hardware, then WARP.
    ID3D11Device* d3d = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    D3D_FEATURE_LEVEL fl{};
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, nullptr, 0,
                           D3D11_SDK_VERSION, &d3d, &fl, &ctx);
    if (FAILED(hr)) {
        printf("hardware D3D11 failed 0x%08lx, trying WARP\n", (unsigned long)hr);
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, nullptr, 0,
                               D3D11_SDK_VERSION, &d3d, &fl, &ctx);
    }
    if (FAILED(hr)) {
        fprintf(stderr, "D3D11CreateDevice failed 0x%08lx\n", (unsigned long)hr);
        return 5;
    }
    printf("d3d11 feature_level=0x%x\n", (unsigned)fl);

    IDXGIDevice* dxgiDev = nullptr;
    hr = d3d->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgiDev);
    if (FAILED(hr)) { fprintf(stderr, "QI IDXGIDevice 0x%08lx\n", (unsigned long)hr); return 6; }
    IInspectable* insp = nullptr;
    hr = CreateDirect3D11DeviceFromDXGIDevice(dxgiDev, &insp);
    dxgiDev->Release();
    if (FAILED(hr) || !insp) { fprintf(stderr, "CreateDirect3D11DeviceFromDXGIDevice 0x%08lx\n", (unsigned long)hr); return 7; }
    IDirect3DDevice* rtDevice = reinterpret_cast<IDirect3DDevice*>(insp);

    // Capture item interop factory
    HSTRING hItemClass = nullptr;
    const wchar_t* item_cls = L"Windows.Graphics.Capture.GraphicsCaptureItem";
    WindowsCreateString(item_cls, (UINT32)wcslen(item_cls), &hItemClass);
    IGraphicsCaptureItemInterop* interop = nullptr;
    hr = RoGetActivationFactory(hItemClass, IID_IGraphicsCaptureItemInterop, (void**)&interop);
    WindowsDeleteString(hItemClass);
    if (FAILED(hr) || !interop) { fprintf(stderr, "RoGetActivationFactory(item) 0x%08lx\n", (unsigned long)hr); return 8; }
    IGraphicsCaptureItem* item = nullptr;
    hr = interop->CreateForWindow(chosen->hwnd, IID___x_ABI_CWindows_CGraphics_CCapture_CIGraphicsCaptureItem, (void**)&item);
    if (FAILED(hr) || !item) { fprintf(stderr, "CreateForWindow hwnd=0x%p 0x%08lx\n", (void*)chosen->hwnd, (unsigned long)hr); return 9; }
    SizeInt32 sz{};
    item->get_Size(&sz);
    printf("item size=%dx%d\n", (int)sz.Width, (int)sz.Height);
    if (sz.Width <= 0 || sz.Height <= 0) { fprintf(stderr, "bad item size\n"); return 10; }

    // Frame pool: prefer FreeThreaded (Statics2), fallback Create (Statics).
    HSTRING hPoolClass = nullptr;
    const wchar_t* pool_cls = L"Windows.Graphics.Capture.Direct3D11CaptureFramePool";
    WindowsCreateString(pool_cls, (UINT32)wcslen(pool_cls), &hPoolClass);
    IDirect3D11CaptureFramePool* pool = nullptr;
    IInspectable* factory = nullptr;
    hr = RoGetActivationFactory(hPoolClass, IID___x_ABI_CWindows_CGraphics_CCapture_CIDirect3D11CaptureFramePoolStatics2, (void**)&factory);
    if (SUCCEEDED(hr) && factory) {
        auto* s2 = reinterpret_cast<IDirect3D11CaptureFramePoolStatics2*>(factory);
        hr = s2->CreateFreeThreaded(rtDevice, DirectXPixelFormat_B8G8R8A8UIntNormalized, 2, sz, &pool);
        printf("CreateFreeThreaded hr=0x%08lx\n", (unsigned long)hr);
        factory->Release();
    }
    if (!pool) {
        hr = RoGetActivationFactory(hPoolClass, IID___x_ABI_CWindows_CGraphics_CCapture_CIDirect3D11CaptureFramePoolStatics, (void**)&factory);
        if (SUCCEEDED(hr) && factory) {
            auto* s1 = reinterpret_cast<IDirect3D11CaptureFramePoolStatics*>(factory);
            hr = s1->Create(rtDevice, DirectXPixelFormat_B8G8R8A8UIntNormalized, 2, sz, &pool);
            printf("Create hr=0x%08lx\n", (unsigned long)hr);
            factory->Release();
        }
    }
    WindowsDeleteString(hPoolClass);
    if (!pool) { fprintf(stderr, "CreateFramePool failed 0x%08lx\n", (unsigned long)hr); return 11; }

    IGraphicsCaptureSession* session = nullptr;
    hr = pool->CreateCaptureSession(item, &session);
    if (FAILED(hr) || !session) { fprintf(stderr, "CreateCaptureSession 0x%08lx\n", (unsigned long)hr); return 12; }
    hr = session->StartCapture();
    if (FAILED(hr)) { fprintf(stderr, "StartCapture 0x%08lx\n", (unsigned long)hr); return 13; }
    printf("capture started\n");

    ID3D11Texture2D* staging = nullptr;
    std::vector<uint8_t> frame_buf;
    int width = 0, height = 0, pitch = 0;
    int frames = 0;
    LARGE_INTEGER freq{}, t0{}, t1{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);

    // Poll frames for up to ~4 seconds or 30 frames.
    while (frames < 30) {
        QueryPerformanceCounter(&t1);
        double elapsed = double(t1.QuadPart - t0.QuadPart) / double(freq.QuadPart);
        if (elapsed > 4.0) break;

        IDirect3D11CaptureFrame* frame = nullptr;
        hr = pool->TryGetNextFrame(&frame);
        if (SUCCEEDED(hr) && frame) {
            SizeInt32 cs{};
            frame->get_ContentSize(&cs);
            IDirect3DSurface* surf = nullptr;
            hr = frame->get_Surface(&surf);
            if (SUCCEEDED(hr) && surf) {
                IDirect3DDxgiInterfaceAccess* access = nullptr;
                hr = surf->QueryInterface(IID_IDirect3DDxgiInterfaceAccess, (void**)&access);
                if (SUCCEEDED(hr) && access) {
                    ID3D11Texture2D* tex = nullptr;
                    hr = access->GetInterface(__uuidof(ID3D11Texture2D), (void**)&tex);
                    if (SUCCEEDED(hr) && tex) {
                        D3D11_TEXTURE2D_DESC d{};
                        tex->GetDesc(&d);
                        printf("  frame tex %ux%u fmt=%u cs=%dx%d\n", d.Width, d.Height, (unsigned)d.Format, (int)cs.Width, (int)cs.Height);
                        if (!staging) {
                            width = (int)d.Width; height = (int)d.Height;
                            D3D11_TEXTURE2D_DESC sd = d;
                            sd.Usage = D3D11_USAGE_STAGING;
                            sd.BindFlags = 0;
                            sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                            sd.MiscFlags = 0;
                            hr = d3d->CreateTexture2D(&sd, nullptr, &staging);
                            printf("staging %dx%d fmt=%u hr=0x%08lx\n", width, height, (unsigned)d.Format, (unsigned long)hr);
                            if (SUCCEEDED(hr) && staging) { pitch = width * 4; frame_buf.resize((size_t)width * height * 4); }
                        }
                        if (staging && (int)d.Width == width && (int)d.Height == height) {
                            ctx->CopyResource(staging, tex); ctx->Flush();
                            D3D11_MAPPED_SUBRESOURCE mapped{};
                            hr = ctx->Map(staging, 0, D3D11_MAP_READ, 0, &mapped);
                            if (SUCCEEDED(hr)) {
                                for (int y = 0; y < height; ++y)
                                    memcpy(frame_buf.data() + (size_t)y * pitch,
                                           (const uint8_t*)mapped.pData + (size_t)y * mapped.RowPitch,
                                           (size_t)width * 4);
                                ctx->Unmap(staging, 0);
                                ++frames;
                                printf("frame #%d size=%dx%d t=%.3fs px0=%02x%02x%02x%02x\n", frames, width, height, elapsed,
                                       frame_buf[0], frame_buf[1], frame_buf[2], frame_buf[3]);
                            } else {
                                printf("Map failed 0x%08lx\n", (unsigned long)hr);
                            }
                        }
                        tex->Release();
                    } else {
                        printf("GetInterface(ID3D11Texture2D) failed 0x%08lx\n", (unsigned long)hr);
                    }
                    access->Release();
                } else {
                    printf("QI IDirect3DDxgiInterfaceAccess failed 0x%08lx\n", (unsigned long)hr);
                }
                surf->Release();
            }
            frame->Release();
        }
        if (frames == 0) Sleep(5);
    }

    QueryPerformanceCounter(&t1);
    double elapsed = double(t1.QuadPart - t0.QuadPart) / double(freq.QuadPart);
    bool saved = false;
    if (frames > 0 && !frame_buf.empty()) saved = write_bmp(out_path, frame_buf.data(), width, height, pitch);
    printf("CAPTURE_RESULT frames=%d elapsed=%.3fs fps=%.1f saved=%d bmp=%s size=%dx%d\n",
           frames, elapsed, elapsed > 0 ? frames / elapsed : 0.0, saved ? 1 : 0, out_path, width, height);

    if (staging) staging->Release();
    session->Release();
    pool->Release();
    item->Release();
    interop->Release();
    insp->Release();
    ctx->Release();
    d3d->Release();
    RoUninitialize();
    return (frames > 0 && saved) ? 0 : 1;
}
