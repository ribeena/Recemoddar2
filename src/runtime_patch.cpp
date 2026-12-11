#include "runtime_patch.h"
#include "log.h"

#include <windows.h>
#include <cstring>

namespace rec2 {
namespace patch {

static uintptr_t g_base = 0;
static bool      g_knownChecked = false;
static bool      g_known = false;

uintptr_t Base() {
    if (!g_base) g_base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    return g_base;
}

bool KnownRetail() {
    if (g_knownChecked) return g_known;
    g_knownChecked = true;

    wchar_t path[MAX_PATH] = {};
    if (!GetModuleFileNameW(nullptr, path, MAX_PATH)) return false;

    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER size = {};
    const BOOL ok = GetFileSizeEx(h, &size);
    CloseHandle(h);
    if (!ok) return false;

    // Retail 1.108 English: 5,268,554 bytes. See recettear-re/original/README.md.
    g_known = (size.QuadPart == 5268554LL);
    return g_known;
}

static bool ProtectRange(uintptr_t va, size_t n, DWORD newProtect,
                         DWORD* oldProtect, uintptr_t* start, size_t* length) {
    SYSTEM_INFO si = {};
    GetSystemInfo(&si);
    const size_t page = si.dwPageSize ? si.dwPageSize : 4096;
    const uintptr_t s = va & ~static_cast<uintptr_t>(page - 1);
    const uintptr_t e = (va + n + page - 1) & ~static_cast<uintptr_t>(page - 1);
    *start = s;
    *length = static_cast<size_t>(e - s);
    return VirtualProtect(reinterpret_cast<void*>(s), *length, newProtect, oldProtect) != 0;
}

bool Verify(uintptr_t va, const void* expected, size_t n) {
    if (!va || !expected) return false;
    return std::memcmp(reinterpret_cast<const void*>(va), expected, n) == 0;
}

bool Write(uintptr_t va, const void* bytes, size_t n) {
    if (!va || !bytes || !n) return false;
    DWORD oldProtect = 0;
    uintptr_t start = 0;
    size_t length = 0;
    if (!ProtectRange(va, n, PAGE_EXECUTE_READWRITE, &oldProtect, &start, &length)) {
        LogAt(0, "VirtualProtect(RWX) failed for 0x%08X", static_cast<unsigned>(va));
        return false;
    }
    std::memcpy(reinterpret_cast<void*>(va), bytes, n);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(va), n);
    DWORD ignored = 0;
    VirtualProtect(reinterpret_cast<void*>(start), length, oldProtect, &ignored);
    return true;
}

bool Replace(uintptr_t va, const void* expected, const void* replacement, size_t n) {
    if (!Verify(va, expected, n)) {
        LogAt(0, "patch mismatch at 0x%08X (wrong exe version or already patched)",
               static_cast<unsigned>(va));
        return false;
    }
    return Write(va, replacement, n);
}

bool Dword(uintptr_t va, uint32_t expected, uint32_t value) {
    return Replace(va, &expected, &value, sizeof(value));
}

bool Float(uintptr_t va, float expected, float value) {
    return Replace(va, &expected, &value, sizeof(value));
}

void ApplyPhase1() {
    LogAt(1, "exe base 0x%08X; known retail 1.108: %s",
          static_cast<unsigned>(Base()), KnownRetail() ? "yes" : "NO");
    if (!KnownRetail()) {
        LogAt(0, "this is not the retail 1.108 image; runtime patches stay disabled");
    }
    // Phase 1 is the proxy/telemetry milestone: no exe patches are applied yet.
}

} // namespace patch
} // namespace rec2
