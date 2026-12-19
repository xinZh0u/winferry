// WinFerry Phase-0 spike: allocate + lock a guest buffer and stamp per-page discovery headers.
// Usage: shm_spike.exe [size_mb ...]
#include <windows.h>
#include <psapi.h>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <vector>

#pragma pack(push, 1)
struct PageHeader {
    char magic[8];      // "WFBUF001"
    uint32_t version;   // 1
    uint32_t buffer_id;
    uint32_t page_index;
    uint32_t page_size; // 4096
    uint32_t total_pages;
    uint32_t flags;
    uint64_t host_tag;  // 0x57494e4645525259 ("WINFERRY")
    uint8_t  reserved[48];
};
#pragma pack(pop)

static bool enable_privilege(const wchar_t* name) {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok)) return false;
    LUID luid{};
    bool ok = false;
    if (LookupPrivilegeValueW(nullptr, name, &luid)) {
        TOKEN_PRIVILEGES tp{};
        tp.PrivilegeCount = 1;
        tp.Privileges[0].Luid = luid;
        tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        ok = AdjustTokenPrivileges(tok, FALSE, &tp, sizeof(tp), nullptr, nullptr) && GetLastError() == ERROR_SUCCESS;
    }
    CloseHandle(tok);
    return ok;
}

static bool try_buffer(uint32_t mb, uint32_t buffer_id) {
    SIZE_T size = (SIZE_T)mb * 1024 * 1024;
    SIZE_T page = 4096, pages = size / page;
    printf("--- buffer %u MiB ---\n", mb);
    printf("SeLockMemoryPrivilege enabled=%d\n", enable_privilege(SE_LOCK_MEMORY_NAME) ? 1 : 0);

    SIZE_T cur_min = 0, cur_max = 0;
    if (GetProcessWorkingSetSize(GetCurrentProcess(), &cur_min, &cur_max))
        printf("working_set before: min=%zu MB max=%zu MB\n", cur_min >> 20, cur_max >> 20);
    BOOL ws_ok = SetProcessWorkingSetSize(GetCurrentProcess(), size, size * 2 + 64 * 1024 * 1024);
    printf("SetProcessWorkingSetSize(%u MB, %u MB) ok=%d err=%lu\n", mb, mb * 2 + 64,
           ws_ok ? 1 : 0, (unsigned long)GetLastError());

    uint8_t* buf = (uint8_t*)VirtualAlloc(nullptr, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!buf) { printf("VirtualAlloc failed err=%lu\n", (unsigned long)GetLastError()); return false; }
    // touch every page and stamp header
    for (uint32_t i = 0; i < pages; ++i) {
        PageHeader* h = (PageHeader*)(buf + (SIZE_T)i * page);
        memcpy(h->magic, "WFBUF001", 8);
        h->version = 1; h->buffer_id = buffer_id; h->page_index = i;
        h->page_size = (uint32_t)page; h->total_pages = (uint32_t)pages; h->flags = 0;
        h->host_tag = 0x57494e4645525259ULL;
        h->reserved[0] = (uint8_t)(i * 31 + 7); // content marker
    }
    SetLastError(0);
    BOOL lock_ok = VirtualLock(buf, size);
    DWORD lock_err = GetLastError();
    printf("VirtualLock(%u MB) ok=%d err=%lu\n", mb, lock_ok ? 1 : 0, (unsigned long)lock_err);

    PROCESS_MEMORY_COUNTERS_EX pmc{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pmc, sizeof(pmc)))
        printf("working_set=%zu MB peak=%zu MB pagefile=%zu MB\n",
               pmc.WorkingSetSize >> 20, pmc.PeakWorkingSetSize >> 20, pmc.PrivateUsage >> 20);
    printf("buffer_addr=%p first_page_index=%u last_page_index=%u marker=%u\n",
           buf, ((PageHeader*)buf)->page_index, ((PageHeader*)(buf + size - page))->page_index,
           ((PageHeader*)buf)->reserved[0]);
    printf("LOCK_RESULT size_mb=%u locked=%d err=%lu\n", mb, lock_ok ? 1 : 0, (unsigned long)lock_err);
    if (lock_ok) {
        // keep buffer alive briefly so host-side scanner could be tested manually
        Sleep(800);
        VirtualUnlock(buf, size);
        printf("VirtualUnlock done err=%lu\n", (unsigned long)GetLastError());
    }
    VirtualFree(buf, 0, MEM_RELEASE);
    return lock_ok != 0;
}


static bool try_awe(uint32_t mb, uint32_t buffer_id) {
    SYSTEM_INFO si{}; GetSystemInfo(&si);
    SIZE_T page = si.dwPageSize;
    SIZE_T total = (SIZE_T)mb * 1024 * 1024;
    SIZE_T npages = total / page;
    printf("--- AWE buffer %u MiB (%zu pages of %zu) ---\n", mb, npages, page);
    printf("SeLockMemoryPrivilege enabled=%d\n", enable_privilege(SE_LOCK_MEMORY_NAME) ? 1 : 0);
    std::vector<ULONG_PTR> pages(npages, 0);
    SIZE_T got = npages;
    SetLastError(0);
    BOOL ok = AllocateUserPhysicalPages(GetCurrentProcess(), &got, pages.data());
    DWORD err = GetLastError();
    printf("AllocateUserPhysicalPages ok=%d err=%lu got=%zu/%zu\n", ok ? 1 : 0, (unsigned long)err, got, npages);
    if (!ok) return false;
    uint8_t* buf = (uint8_t*)VirtualAlloc(nullptr, total, MEM_RESERVE | MEM_PHYSICAL, PAGE_READWRITE);
    if (!buf) { printf("VirtualAlloc(MEM_PHYSICAL) failed err=%lu\n", (unsigned long)GetLastError()); FreeUserPhysicalPages(GetCurrentProcess(), &got, pages.data()); return false; }
    SetLastError(0);
    ok = MapUserPhysicalPages(buf, npages, pages.data());
    err = GetLastError();
    printf("MapUserPhysicalPages ok=%d err=%lu addr=%p\n", ok ? 1 : 0, (unsigned long)err, buf);
    if (!ok) { VirtualFree(buf, 0, MEM_RELEASE); FreeUserPhysicalPages(GetCurrentProcess(), &got, pages.data()); return false; }
    for (uint32_t i = 0; i < npages; ++i) {
        PageHeader* h = (PageHeader*)(buf + (SIZE_T)i * page);
        memcpy(h->magic, "WFBUF001", 8);
        h->version = 1; h->buffer_id = buffer_id; h->page_index = i;
        h->page_size = (uint32_t)page; h->total_pages = (uint32_t)npages; h->flags = 0;
        h->host_tag = 0x57494e4645525259ULL; h->reserved[0] = (uint8_t)(i * 31 + 7);
    }
    printf("AWE_READY buffer_id=%u size_mb=%u pages=%zu addr=%p marker=%u\n", buffer_id, mb, npages, buf, ((PageHeader*)buf)->reserved[0]);
    Sleep(500);
    ULONG_PTR a0 = pages[0], a1 = pages[npages - 1];
    printf("AWE_PFN first=%llx last=%llx (unique_regions_unknown)\n", (unsigned long long)a0, (unsigned long long)a1);
    UnmapViewOfFile(buf); // unmaps physical pages (buf reserved?) then free
    VirtualFree(buf, 0, MEM_RELEASE);
    FreeUserPhysicalPages(GetCurrentProcess(), &got, pages.data());
    printf("AWE_FREED buffer_id=%u\n", buffer_id);
    return true;
}

int main(int argc, char** argv) {
    printf("SHM_SPIKE_START\n");
    bool ok64 = try_buffer(64, 1);
    bool ok256 = try_buffer(256, 2);
    bool awe64 = try_awe(64, 101);
    bool awe256 = try_awe(256, 102);
    printf("SHM_SPIKE_DONE vlock64=%d vlock256=%d awe64=%d awe256=%d\n", ok64 ? 1 : 0, ok256 ? 1 : 0, awe64 ? 1 : 0, awe256 ? 1 : 0);
    return 0;
}
