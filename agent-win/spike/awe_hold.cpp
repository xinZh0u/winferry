// WinFerry Phase-0 spike: hold an AWE-locked buffer, stamp discovery headers, write PFN list, sleep.
// Usage: awe_hold.exe [size_mb=64] [seconds=15] [out_file=D:\winferry\spike\awe_hold.txt]
#include <windows.h>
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
    uint32_t page_size;
    uint32_t total_pages;
    uint32_t flags;
    uint64_t host_tag;
    uint8_t  reserved[48];
};
#pragma pack(pop)

static bool enable_privilege(const wchar_t* name) {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok)) return false;
    LUID luid{}; bool ok = false;
    if (LookupPrivilegeValueW(nullptr, name, &luid)) {
        TOKEN_PRIVILEGES tp{};
        tp.PrivilegeCount = 1; tp.Privileges[0].Luid = luid; tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        ok = AdjustTokenPrivileges(tok, FALSE, &tp, sizeof(tp), nullptr, nullptr) && GetLastError() == ERROR_SUCCESS;
    }
    CloseHandle(tok); return ok;
}

int main(int argc, char** argv) {
    uint32_t mb = argc > 1 ? (uint32_t)atoi(argv[1]) : 64;
    int secs = argc > 2 ? atoi(argv[2]) : 15;
    const char* out = argc > 3 ? argv[3] : "D:\\winferry\\spike\\awe_hold.txt";
    printf("AWE_HOLD start mb=%u secs=%d out=%s\n", mb, secs, out);
    printf("priv_enabled=%d\n", enable_privilege(SE_LOCK_MEMORY_NAME) ? 1 : 0);
    SYSTEM_INFO si{}; GetSystemInfo(&si);
    SIZE_T page = si.dwPageSize, total = (SIZE_T)mb * 1024 * 1024, npages = total / page;
    std::vector<ULONG_PTR> pfns(npages, 0);
    SIZE_T got = npages;
    if (!AllocateUserPhysicalPages(GetCurrentProcess(), &got, pfns.data())) {
        printf("AllocateUserPhysicalPages failed err=%lu\n", (unsigned long)GetLastError()); return 1;
    }
    uint8_t* buf = (uint8_t*)VirtualAlloc(nullptr, total, MEM_RESERVE | MEM_PHYSICAL, PAGE_READWRITE);
    if (!buf || !MapUserPhysicalPages(buf, npages, pfns.data())) {
        printf("map failed err=%lu\n", (unsigned long)GetLastError()); return 2;
    }
    for (uint32_t i = 0; i < npages; ++i) {
        PageHeader* h = (PageHeader*)(buf + (SIZE_T)i * page);
        memcpy(h->magic, "WFBUF001", 8);
        h->version = 1; h->buffer_id = 77; h->page_index = i;
        h->page_size = (uint32_t)page; h->total_pages = (uint32_t)npages; h->flags = 0;
        h->host_tag = 0x57494e4645525259ULL; h->reserved[0] = (uint8_t)(i * 31 + 7);
        memset(h->reserved + 1, (int)(i & 0xff), sizeof(h->reserved) - 1);
    }
    FILE* f = fopen(out, "wb");
    if (f) {
        fprintf(f, "magic=WFBUF001 version=1 buffer_id=77 pages=%zu page_size=%zu size_mb=%u\n", npages, page, mb);
        for (SIZE_T i = 0; i < npages; ++i) fprintf(f, "%zu 0x%llx\n", i, (unsigned long long)pfns[i]);
        fclose(f);
        printf("PFN_FILE %s pages=%zu first_pfn=0x%llx\n", out, npages, (unsigned long long)pfns[0]);
        fflush(stdout);
    } else printf("cannot write %s\n", out);
    Sleep((DWORD)secs * 1000);
    FreeUserPhysicalPages(GetCurrentProcess(), &got, pfns.data());
    printf("AWE_HOLD done\n");
    return 0;
}
