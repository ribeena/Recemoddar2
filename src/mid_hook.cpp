#include "mid_hook.h"
#include "log.h"
#include "runtime_patch.h"

#include <windows.h>
#include <cstring>
#include <map>

namespace rec2 {
namespace midhook {

namespace {

struct HookSite {
    uint8_t* trampoline;
    uint8_t  original[5];
    uint8_t  patch[5];
};

std::map<uintptr_t, HookSite> g_hooks;

// Trampoline layout (see Install for the site requirements):
//
//   pushfd                       ; 9C
//   pushad                       ; 60      save every GP register
//   sub esp, 32                  ; 83 EC 20   room for Context
//   xor eax, eax                 ; 31 C0
//   mov [esp+8..+28], eax        ; zero the unused Context fields
//   mov [esp+0], ebp             ; ctx.ebp  = the game's frame pointer
//   lea eax, [esp+68]            ; ctx.esp  = the real esp before any of the
//   mov [esp+4], eax             ;            above pushes
//   push esp                     ; &ctx
//   mov eax, handler             ; B8
//   call eax                     ; FF D0
//   add esp, 4                   ; pop &ctx
//   add esp, 32                  ; drop Context
//   popad                        ; 61
//   popfd                        ; 9D      restore flags too: the stolen
//                                          ; instruction may consume them
//   call rel32 (relocated)       ; E8 xx xx xx xx
//   jmp rel32 back to resume     ; E9 xx xx xx xx
//
// The call is *relocated*, not copied: every supported site starts with a
// `call rel32`, and a byte-for-byte copy would call a garbage address once it
// lives at a different VA. Install() rewrites the rel32 to point at the same
// absolute target.
constexpr size_t kCallOffset = 58;
constexpr size_t kTrampolineSize = 68;

uint8_t* BuildTrampoline(uintptr_t resume, Fn handler, size_t* callOffset) {
    uint8_t* mem = static_cast<uint8_t*>(VirtualAlloc(
        nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!mem) {
        LogAt(0, "mid_hook: VirtualAlloc(trampoline) failed: %lu", GetLastError());
        return nullptr;
    }

    uint8_t* p = mem;

    // pushfd / pushad
    *p++ = 0x9C;
    *p++ = 0x60;

    // sub esp, 32
    *p++ = 0x83; *p++ = 0xEC; *p++ = 32;

    // Zero the unused Context fields (eax/ebx/ecx/edx/esi/edi at +8..+28).
    *p++ = 0x31; *p++ = 0xC0;                       // xor eax, eax
    for (int off = 8; off <= 28; off += 4) {
        *p++ = 0x89; *p++ = 0x44; *p++ = 0x24;
        *p++ = static_cast<uint8_t>(off);
    }

    // mov [esp+0], ebp
    *p++ = 0x89; *p++ = 0x2C; *p++ = 0x24;

    // lea eax, [esp+68]; mov [esp+4], eax
    *p++ = 0x8D; *p++ = 0x44; *p++ = 0x24; *p++ = 68;
    *p++ = 0x89; *p++ = 0x44; *p++ = 0x24; *p++ = 4;

    // push esp; mov eax, handler; call eax
    *p++ = 0x54;
    *p++ = 0xB8;
    *reinterpret_cast<uintptr_t*>(p) = reinterpret_cast<uintptr_t>(handler);
    p += 4;
    *p++ = 0xFF; *p++ = 0xD0;

    // add esp, 4; add esp, 32
    *p++ = 0x83; *p++ = 0xC4; *p++ = 4;
    *p++ = 0x83; *p++ = 0xC4; *p++ = 32;

    // popad; popfd
    *p++ = 0x61;
    *p++ = 0x9D;

    *callOffset = static_cast<size_t>(p - mem);
    if (*callOffset != kCallOffset) {
        LogAt(0, "mid_hook: trampoline prologue is %u bytes, expected %u",
              static_cast<unsigned>(*callOffset), static_cast<unsigned>(kCallOffset));
        VirtualFree(mem, 0, MEM_RELEASE);
        return nullptr;
    }

    // Placeholder call, rewritten by Install once the trampoline address is knonw.
    *p++ = 0xE8;
    p += 4;

    // jmp rel32 to resume
    *p++ = 0xE9;
    const intptr_t jmpOff = static_cast<intptr_t>(resume) -
                            static_cast<intptr_t>(reinterpret_cast<uintptr_t>(p)) - 4;
    *reinterpret_cast<int32_t*>(p) = static_cast<int32_t>(jmpOff);
    p += 4;

    if (static_cast<size_t>(p - mem) > kTrampolineSize) {
        LogAt(0, "mid_hook: trampoline overflow (%d bytes)",
              static_cast<int>(p - mem));
        VirtualFree(mem, 0, MEM_RELEASE);
        return nullptr;
    }

    return mem;
}

}  // namespace

bool Install(uintptr_t va, const uint8_t* prefix, size_t prefixLen, Fn handler) {
    if (!va || !prefix || prefixLen != 5 || !handler) return false;
    if (!patch::KnownRetail()) {
        LogAt(1, "mid_hook: not retail; skipping 0x%08X", static_cast<unsigned>(va));
        return false;
    }

    const uint8_t* site = reinterpret_cast<const uint8_t*>(va);
    if (std::memcmp(site, prefix, prefixLen) != 0) {
        LogAt(0, "mid_hook: prefix mismatch at 0x%08X", static_cast<unsigned>(va));
        return false;
    }

    // Every supported site is `call rel32`: the hook runs before the call, so
    // the handler can rewrite the callee's arguments in place. Anything else
    // would need a length disassembler to relocate, so refuse it loudly.
    if (site[0] != 0xE8) {
        LogAt(0, "mid_hook: 0x%08X is not a call rel32 (0x%02X); not hooking",
              static_cast<unsigned>(va), site[0]);
        return false;
    }

    if (g_hooks.find(va) != g_hooks.end()) {
        LogAt(1, "mid_hook: 0x%08X already hooked", static_cast<unsigned>(va));
        return true;
    }

    int32_t rel32 = 0;
    std::memcpy(&rel32, site + 1, sizeof(rel32));
    const uintptr_t target = va + 5 + static_cast<int32_t>(rel32);

    size_t callOffset = 0;
    uint8_t* tramp = BuildTrampoline(va + 5, handler, &callOffset);
    if (!tramp) return false;

    // Relocate the call: same absolute target, new relative offset.
    const uintptr_t callVa = reinterpret_cast<uintptr_t>(tramp) + callOffset;
    const intptr_t newRel = static_cast<intptr_t>(target) -
                            static_cast<intptr_t>(callVa + 5);
    const int64_t range = newRel;
    if (range < INT32_MIN || range > INT32_MAX) {
        LogAt(0, "mid_hook: 0x%08X call target %p out of rel32 range",
              static_cast<unsigned>(va), reinterpret_cast<void*>(target));
        VirtualFree(tramp, 0, MEM_RELEASE);
        return false;
    }
    std::memcpy(tramp + callOffset + 1, &newRel, sizeof(int32_t));

    // Build the patch: jmp rel32 to the trampoline.
    uint8_t patch[5];
    patch[0] = 0xE9;
    const intptr_t jmpOff = static_cast<intptr_t>(reinterpret_cast<uintptr_t>(tramp)) -
                            static_cast<intptr_t>(va) - 5;
    *reinterpret_cast<int32_t*>(patch + 1) = static_cast<int32_t>(jmpOff);

    HookSite hs;
    hs.trampoline = tramp;
    std::memcpy(hs.original, site, 5);
    std::memcpy(hs.patch, patch, 5);

    if (!patch::Write(va, patch, 5)) {
        LogAt(0, "mid_hook: Write failed for 0x%08X", static_cast<unsigned>(va));
        VirtualFree(tramp, 0, MEM_RELEASE);
        return false;
    }

    FlushInstructionCache(GetCurrentProcess(), tramp, kTrampolineSize);
    g_hooks[va] = hs;
    LogAt(1, "mid_hook: installed at 0x%08X -> tramp %p (call %p)",
          static_cast<unsigned>(va), tramp, reinterpret_cast<void*>(target));
    return true;
}

void Uninstall(uintptr_t va) {
    auto it = g_hooks.find(va);
    if (it == g_hooks.end()) return;

    patch::Write(va, it->second.original, 5);
    FlushInstructionCache(GetCurrentProcess(),
                          reinterpret_cast<void*>(va), 5);
    VirtualFree(it->second.trampoline, 0, MEM_RELEASE);
    g_hooks.erase(it);
    LogAt(1, "mid_hook: uninstalled 0x%08X", static_cast<unsigned>(va));
}

}  // namespace midhook
}  // namespace rec2
