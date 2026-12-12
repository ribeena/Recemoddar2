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

// ---------------------------------------------------------------------------
// Inline hook installation.
//
// Steals `stolenLen` bytes at `runtimeVa` into an executable trampoline and
// patches the site with `jmp [targetSlot]` (+ NOP filler).  The trampoline is
// the stolen bytes followed by `jmp [resumeSlot]`, so a hooked call that is not
// handled by the hook can continue the original exactly.
//
// `targetSlot` and `resumeSlot` are pointer variables the caller owns; the
// hook emits `FF 25 <abs32>` (indirect jmp through a slot) so the target may
// live anywhere in the 32-bit address space.
// ---------------------------------------------------------------------------

namespace {
void EmitIndirectJmp(uint8_t* p, void** slot) {
    p[0] = 0xFF;
    p[1] = 0x25;
    const uint32_t addr = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(slot));
    std::memcpy(p + 2, &addr, 4);
}
}  // namespace

bool InstallInline(uintptr_t runtimeVa, const uint8_t* prefix, size_t prefixLen,
                   size_t stolenLen, void** targetSlot, void** resumeSlot,
                   void** trampolineOut) {
    if (!prefix || prefixLen > stolenLen) return false;

    const uint8_t* original = reinterpret_cast<const uint8_t*>(runtimeVa);
    if (std::memcmp(original, prefix, prefixLen) != 0) {
        LogAt(0, "patch mismatch at 0x%08X", static_cast<unsigned>(runtimeVa));
        return false;
    }

    auto* code = static_cast<uint8_t*>(VirtualAlloc(
        nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!code) {
        LogAt(0, "VirtualAlloc(trampoline) failed: %lu", GetLastError());
        return false;
    }
    std::memcpy(code, original, stolenLen);
    EmitIndirectJmp(code + stolenLen, resumeSlot);

    uint8_t replacement[16] = {};
    EmitIndirectJmp(replacement, targetSlot);
    for (size_t i = 6; i < stolenLen; ++i) replacement[i] = 0x90;

    if (!Write(runtimeVa, replacement, stolenLen)) {
        VirtualFree(code, 0, MEM_RELEASE);
        return false;
    }

    *trampolineOut = code;
    return true;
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
