// Phase 5: character-sprite atlas overlay - UV override.
//
// The retail sprite emitter (0x45A56F) computes a frame number F from the
// character slot, animation block and line, then draws frame F from
// formdata.bin + the retail sheet (chrNN.bmp).  The fragment loop decodes the
// *source* tile from the fragment index (0x45A73E-0x45A780) and the *dest*
// cell from the part id (0x45A6A9-0x45A6C2) - two independent decodes.
//
// When a character slot has an atlas pair (overrides/chr/chrNN.png + .json),
// the atlas carries per-fragment source rects (`src`) and the retail sheet
// does not.  We let retail do ALL placement (dest cell, facing, world scale)
// and only redirect the *source*: for an atlas frame, the fragment UVs come
// from the manifest's src rect + the atlas sheet dims instead of retail's
// fragment-index tile math.  Appended frames (ids the retail .idx never
// references) therefore render with retail's exact placement.
//
// Two inline hooks:
//   * entry (0x45A56F): compute F as retail does, record the active atlas
//     frame (or none), then always run retail via the trampoline.
//   * fragment source (0x45A73E): when an atlas frame is active, write the
//     manifest src rect + atlas sheet dims into the loop's UV inputs and skip
//     retail's source-tile decode; otherwise run it unchanged.
//
// The stubs are __declspec(naked) with only fixed stores and `jmp [slot]`s;
// all real logic lives in C++ writing a small global, so there is no register
// marshalling to get wrong.

#include "sprite_patch.h"

#include "chr_atlas.h"
#include "config.h"
#include "d3d8_min.h"
#include "log.h"
#include "proxy.h"
#include "runtime_patch.h"
#include "texture_patch.h"

#include <windows.h>

#include <cstdint>
#include <cstring>
#include <vector>

// The naked stubs (global scope, __declspec(naked), defined at the bottom).
extern "C" void SpriteEntryStub();
extern "C" void SpriteSourceStub();

namespace rec2 {
namespace sprite {

// ---------------------------------------------------------------------------
// Retail anchors (retail 1.108, image base 0x400000, no ASLR).
// ---------------------------------------------------------------------------

constexpr uintptr_t kImageBase   = 0x400000;
constexpr uintptr_t kEmitterVa   = 0x45A56F;   // sprite emitter entry
constexpr uintptr_t kEmitterResume = 0x45A578; // after the 9-byte prologue
constexpr uintptr_t kSourceVa    = 0x45A73E;   // source tile decode start
constexpr uintptr_t kSourceResume = 0x45A741;  // next instruction (cdq)
constexpr uintptr_t kSourceSkip  = 0x45A783;   // after source decode (dest continues)

uintptr_t Va(uintptr_t va) { return patch::Base() + (va - kImageBase); }

// Frame-index record base (the .idx int array). 0x438CEE0 = 0x438CEA8 + 0x38.
constexpr uintptr_t kIdxRecordVa = 0x438CEE0;
// sheetTable[block]: the emitter does `eax = sheetTable[state[0x18]]`.
constexpr uintptr_t kSheetTableVa = 0x5C5A54;

// ---------------------------------------------------------------------------
// Hook state.
// ---------------------------------------------------------------------------

bool  g_installed = false;
void* g_emitterTrampoline = nullptr;   // retail entry trampoline
void* g_sourceTrampoline  = nullptr;   // retail source-decode trampoline
void* g_sourceSkipAddr    = nullptr;   // data slot for the source stub to jmp through
void* g_sourceTarget      = nullptr;   // the per-fragment source stub
void* g_sourceResume      = nullptr;   // where the source trampoline resumes

// Set by the entry hook: the atlas frame currently being drawn, or -1.
int g_activeFrame = -1;
int g_activeSlot  = -1;

// Values the C++ side computes and the source stub stores into the emitter's
// frame locals.
struct SourceOverrideValue {
    float u0, u1, v0, v1;   // src rect in atlas pixels (u0=src[0], etc.)
    float sheetW, sheetH;   // atlas sheet dims
};
SourceOverrideValue g_override = {};

// ---------------------------------------------------------------------------
// C++ logic (called by the naked stubs).
// ---------------------------------------------------------------------------

namespace {

int ComputeFrame(void* state, int slot) {
    if (!state) return -1;
    const int line    = *reinterpret_cast<int*>(static_cast<char*>(state) + 0x10);
    const int block   = *reinterpret_cast<int*>(static_cast<char*>(state) + 0x18);
    const int frameHi = *reinterpret_cast<int*>(static_cast<char*>(state) + 0x00);
    const int sheetSel = *reinterpret_cast<const int*>(
        reinterpret_cast<const char*>(Va(kSheetTableVa)) + block * 4);
    const int idx = 3 * (slot * 0x359 + line) + sheetSel * 2 + (frameHi << 8);
    return *reinterpret_cast<const int*>(
        reinterpret_cast<const char*>(Va(kIdxRecordVa)) + idx * 4);
}

// C++ side of the entry hook.
int EntryDispatch(void* state, int slot) {
    const int F = ComputeFrame(state, slot);
    if (!Cfg().sprites.enable) { g_activeFrame = -1; g_activeSlot = -1; return 0; }
    if (slot >= 0 && slot < 68 && AtlasForSlot(slot)) {
        const Atlas* atlas = AtlasForSlot(slot);
        if (atlas->frames.find(F) != atlas->frames.end()) {
            g_activeFrame = F;
            g_activeSlot = slot;
            if (Cfg().sprites.debug) {
                static unsigned long long n = 0;
                if (n++ < 60) {
                    LogAt(2, "sprites: chr%02d selects frame %d (atlas)", slot, F);
                }
            }
            return 1;
        }
    }
    if (Cfg().sprites.debug) {
        static unsigned long long n = 0;
        if (n++ < 20) {
            LogAt(2, "sprites: chr%02d selects frame %d (retail, no atlas)", slot, F);
        }
    }
    g_activeFrame = -1;
    g_activeSlot = -1;
    return 0;
}

// C++ side of the source override.  Computes g_override for the current
// fragment when an atlas frame is active; returns nonzero when overridden.
int SourceDispatch(int slot, int frame, int fragmentIndex, int start) {
    if (frame < 0 || slot < 0 || slot >= 68) return 0;
    const Atlas* atlas = AtlasForSlot(slot);
    if (!atlas) return 0;
    auto it = atlas->frames.find(frame);
    if (it == atlas->frames.end()) return 0;
    const Frame& f = it->second;

    const int j = fragmentIndex - start;
    if (j < 0 || static_cast<size_t>(j) >= f.fragments.size()) return 0;
    const Fragment& frag = f.fragments[static_cast<size_t>(j)];

    // The pixels come from the Phase 3 texture override: shipping
    // mods/bmp/chr/chrNN.png makes retail's chrNN.bmp bind resolve to the
    // atlas.  We only redirect the source UVs here; no texture work needed.

    if (Cfg().sprites.debug) {
        static unsigned long long n = 0;
        if (n++ < 60) {
            LogAt(2, "sprites: override source for chr%02d frame %d fragment %d "
                  "(src %d,%d %dx%d, atlas %dx%d)",
                  slot, frame, j, frag.src[0], frag.src[1], frag.src[2],
                  frag.src[3], atlas->sheetW, atlas->sheetH);
        }
    }

    g_override.u0 = static_cast<float>(frag.src[0]);
    g_override.u1 = static_cast<float>(frag.src[0] + frag.src[2]);
    g_override.v0 = static_cast<float>(frag.src[1]);
    g_override.v1 = static_cast<float>(frag.src[1] + frag.src[3]);
    g_override.sheetW = static_cast<float>(atlas->sheetW > 0 ? atlas->sheetW : 512);
    g_override.sheetH = static_cast<float>(atlas->sheetH > 0 ? atlas->sheetH : 1024);
    return 1;
}

}  // namespace

// ---------------------------------------------------------------------------
// Public API.
// ---------------------------------------------------------------------------

bool Install() {
    if (g_installed) return true;
    if (!patch::KnownRetail()) {
        LogAt(0, "sprites: not retail 1.108; sprite hooks disabled");
        return false;
    }
    if (!Cfg().sprites.enable) {
        LogAt(1, "sprites: disabled ([Sprites] Enable=0)");
        return false;
    }

    for (int i = 0; i < 68; ++i) {
        if (AtlasForSlot(i)) {
            LogAt(1, "sprites: atlas manifest chr%02d.json present", i);
        }
    }

    // Entry: the emitter prologue (9 bytes): push ebp; mov ebp,esp; mov
    // eax,0x24054; call 0x5038d0.
    static const uint8_t kEmitterHead[9] =
        {0x55, 0x8B, 0xEC, 0xB8, 0x54, 0x40, 0x02, 0x00, 0xE8};
    void* entryTarget = reinterpret_cast<void*>(&::SpriteEntryStub);
    void* entryResume = reinterpret_cast<void*>(Va(kEmitterResume));
    if (!patch::InstallInline(Va(kEmitterVa), kEmitterHead, sizeof(kEmitterHead),
                              sizeof(kEmitterHead), &entryTarget,
                              &entryResume, &g_emitterTrampoline)) {
        LogAt(0, "sprites: could not install emitter entry hook");
        return false;
    }

    // Source: `mov eax,[ebp-0x18]` (3 bytes) + `cdq` (1) + `idiv ecx` first
    // byte (1) = 5 bytes stolen.
    static const uint8_t kSourceHead[5] = {0x8B, 0x45, 0xE8, 0x99, 0xF7};
    g_sourceTarget = reinterpret_cast<void*>(&::SpriteSourceStub);
    g_sourceResume = reinterpret_cast<void*>(Va(kSourceResume));
    g_sourceSkipAddr = reinterpret_cast<void*>(Va(kSourceSkip));
    if (!patch::InstallInline(Va(kSourceVa), kSourceHead, sizeof(kSourceHead),
                              sizeof(kSourceHead), &g_sourceTarget,
                              &g_sourceResume, &g_sourceTrampoline)) {
        LogAt(0, "sprites: could not install source override hook");
        return false;
    }

    g_installed = true;
    LogAt(1, "sprites: emitter UV override installed (entry 0x%08X, source 0x%08X)",
          kEmitterVa, kSourceVa);
    return true;
}

bool Enabled() { return g_installed && Cfg().sprites.enable; }
unsigned long long AtlasFramesDrawn() { return 0; }  // drawn by retail

}  // namespace sprite
}  // namespace rec2

// ---------------------------------------------------------------------------
// The naked stubs (MSVC x86).  Defined after the C++ side so the names
// resolve.  Only fixed stores and `jmp [slot]`s; all logic is in C++.
// ---------------------------------------------------------------------------

#if defined(_MSC_VER) && !defined(_WIN64)

extern "C" __declspec(naked) void SpriteEntryStub(void) {
    __asm {
        // [esp+4] = state, [esp+8] = slot (caller's frame; prologue not run).
        push ebx
        push esi
        push edi
        mov eax, dword ptr [esp + 0x10]      // slot
        push eax
        mov eax, dword ptr [esp + 0x14]      // state
        push eax
        call rec2::sprite::EntryDispatch
        add esp, 8
        pop edi
        pop esi
        pop ebx
        jmp dword ptr [rec2::sprite::g_emitterTrampoline]
    }
}

extern "C" __declspec(naked) void SpriteSourceStub(void) {
    __asm {
        // Runs inside the fragment loop with the emitter's frame live.
        // [ebp-0x18] = fragment index (absolute), [ebp-0x34] = start.
        push ebx
        push esi
        push edi
        mov eax, dword ptr [ebp - 0x18]
        push eax
        mov eax, dword ptr [ebp - 0x34]
        push eax
        mov eax, dword ptr [rec2::sprite::g_activeFrame]
        push eax
        mov eax, dword ptr [rec2::sprite::g_activeSlot]
        push eax
        call rec2::sprite::SourceDispatch
        add esp, 16
        pop edi
        pop esi
        pop ebx
        test eax, eax
        jz run_retail_source

        // Atlas frame: write the manifest src + atlas dims into the loop
        // locals, then skip retail's source-tile decode.
        fld dword ptr [rec2::sprite::g_override.u0]
        fstp dword ptr [ebp - 0x4C]
        fld dword ptr [rec2::sprite::g_override.u1]
        fstp dword ptr [ebp - 0x44]
        fld dword ptr [rec2::sprite::g_override.v0]
        fstp dword ptr [ebp - 0x50]
        fld dword ptr [rec2::sprite::g_override.v1]
        fstp dword ptr [ebp - 0x48]
        fld dword ptr [rec2::sprite::g_override.sheetH]
        fstp dword ptr [ebp - 0x04]
        fld dword ptr [rec2::sprite::g_override.sheetW]
        fstp dword ptr [ebp + 0x14]
        jmp dword ptr [rec2::sprite::g_sourceSkipAddr]

    run_retail_source:
        // Replay retail's source decode start and continue.
        jmp dword ptr [rec2::sprite::g_sourceTrampoline]
    }
}

#endif
