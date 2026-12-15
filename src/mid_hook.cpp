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

// Build a trampoline that:
//   1. saves the original EBP/ESP into a Context on the stack
//   2. calls the handler(Context&)
//   3. replays the stolen 5 bytes
//   4. jumps back to the instruction after the hook
//
// Stack layout inside the trampoline (after sub esp,40):
//   [esp+0]  = Context.ebp
//   [esp+4]  = Context.esp  (= esp_before_sub + 40)
//   [esp+8]  = Context.eax  (0)
//   ...
//   [esp+36] = Context.eflags (0)
//
// The handler receives a pointer to this Context.  Only ebp and esp are
// meaningful; the handler writes through those pointers to modify the
// original stack frame.  Registers are not saved/restored because no
// ported handler reads or writes them through the context.
uint8_t* BuildTrampoline(uintptr_t resume, Fn handler) {
    uint8_t* mem = static_cast<uint8_t*>(VirtualAlloc(
        nullptr, 128, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!mem) {
        LogAt(0, "mid_hook: VirtualAlloc(trampoline) failed: %lu", GetLastError());
        return nullptr;
    }

    uint8_t* p = mem;

    // sub esp, 40
    *p++ = 0x83; *p++ = 0xEC; *p++ = 40;

    // mov [esp+0], ebp   -- ctx.ebp = original ebp
    *p++ = 0x89; *p++ = 0x2C; *p++ = 0x24;

    // lea eax, [esp+40]  -- original esp = current esp + 40
    *p++ = 0x8D; *p++ = 0x44; *p++ = 0x24; *p++ = 40;
    // mov [esp+4], eax   -- ctx.esp
    *p++ = 0x89; *p++ = 0x44; *p++ = 0x24; *p++ = 0x04;

    // push esp           -- &ctx
    *p++ = 0x54;
    // mov eax, handler
    *p++ = 0xB8;
    *reinterpret_cast<uintptr_t*>(p) = reinterpret_cast<uintptr_t>(handler);
    p += 4;
    // call eax
    *p++ = 0xFF; *p++ = 0xD0;
    // add esp, 4
    *p++ = 0x83; *p++ = 0xC4; *p++ = 0x04;

    // add esp, 40        -- discard context
    *p++ = 0x83; *p++ = 0xC4; *p++ = 40;

    // stolen 5 bytes go here (filled by Install)
    p += 5;

    // jmp rel32 to resume
    *p++ = 0xE9;
    const intptr_t jmpOff = static_cast<intptr_t>(resume) -
                            static_cast<intptr_t>(reinterpret_cast<uintptr_t>(p)) - 4;
    *reinterpret_cast<int32_t*>(p) = static_cast<int32_t>(jmpOff);
    p += 4;

    // Verify we didn't overflow
    if (p - mem > 120) {
        LogAt(0, "mid_hook: trampoline overflow (%d bytes)", static_cast<int>(p - mem));
        VirtualFree(mem, 0, MEM_RELEASE);
        return nullptr;
    }

    return mem;
}

}  // namespace

bool Install(uintptr_t va, const uint8_t* prefix, size_t prefixLen, Fn handler) {
    if (!va || !prefix || prefixLen > 5 || !handler) return false;
    if (!patch::KnownRetail()) {
        LogAt(1, "mid_hook: not retail; skipping 0x%08X", static_cast<unsigned>(va));
        return false;
    }

    const uint8_t* site = reinterpret_cast<const uint8_t*>(va);
    if (std::memcmp(site, prefix, prefixLen) != 0) {
        LogAt(0, "mid_hook: prefix mismatch at 0x%08X", static_cast<unsigned>(va));
        return false;
    }

    // If already installed, skip
    if (g_hooks.find(va) != g_hooks.end()) {
        LogAt(1, "mid_hook: 0x%08X already hooked", static_cast<unsigned>(va));
        return true;
    }

    const uintptr_t resume = va + 5;
    uint8_t* tramp = BuildTrampoline(resume, handler);
    if (!tramp) return false;

    // Stolen bytes go after the prologue code.  BuildTrampoline emits:
    //   sub esp,40    (3)   mov [esp],ebp  (3)   lea eax,[esp+40] (4)
    //   mov [esp+4],eax (4) push esp (1)   mov eax,handler (5)
    //   call eax (2)  add esp,4 (3)  add esp,40 (3)  = 28 bytes
    const size_t stolenOffset = 28;
    std::memcpy(tramp + stolenOffset, site, 5);

    // Build the patch: jmp rel32 to trampoline
    uint8_t patch[5];
    patch[0] = 0xE9;
    const intptr_t jmpOff = static_cast<intptr_t>(reinterpret_cast<uintptr_t>(tramp)) -
                            static_cast<intptr_t>(va) - 5;
    *reinterpret_cast<int32_t*>(patch + 1) = static_cast<int32_t>(jmpOff);

    // Save original bytes and apply patch
    HookSite hs;
    hs.trampoline = tramp;
    std::memcpy(hs.original, site, 5);
    std::memcpy(hs.patch, patch, 5);

    if (!patch::Write(va, patch, 5)) {
        LogAt(0, "mid_hook: Write failed for 0x%08X", static_cast<unsigned>(va));
        VirtualFree(tramp, 0, MEM_RELEASE);
        return false;
    }

    g_hooks[va] = hs;
    LogAt(1, "mid_hook: installed at 0x%08X -> tramp %p", static_cast<unsigned>(va), tramp);
    return true;
}

void Uninstall(uintptr_t va) {
    auto it = g_hooks.find(va);
    if (it == g_hooks.end()) return;

    patch::Write(va, it->second.original, 5);
    VirtualFree(it->second.trampoline, 0, MEM_RELEASE);
    g_hooks.erase(it);
    LogAt(1, "mid_hook: uninstalled 0x%08X", static_cast<unsigned>(va));
}

}  // namespace midhook
}  // namespace rec2
