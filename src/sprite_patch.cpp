// Phase 5: character-sprite atlas overlay - emitter hook + proxy twin.
//
// The retail sprite emitter (0x45A56F) computes a frame number F from the
// character slot, animation block and line, then draws frame F from
// formdata.bin + the retail sheet (chrNN.bmp).  When a character slot has an
// atlas pair (overrides/chr/chrNN.png + .json), we draw frame F from the
// manifest instead:
//
//   * the atlas PNG is the art source (source UVs come from the manifest's
//     per-fragment src rect, not from retail's part-derived tile math, because
//     the atlas uses its own 32-px grid);
//   * appended frames - ids the retail .idx never references, so formdata has
//     no data for them - render, because the manifest carries their fragments;
//   * every other slot/frame keeps the retail emitter byte-for-byte unchanged.
//
// The hook is a real entry-point inline hook (same mechanism as
// texture_patch.cpp's LoadImage hook): patch 0x45A56F's prologue with an
// indirect jump to a naked stub.  The stub runs with the caller's frame (the
// prologue never executed), reads the slot, computes F, and routes: atlas
// frame -> proxy twin draw + `ret` (retail body skipped); otherwise -> jump to
// the trampoline that replays the prologue and runs retail untouched.
//
// The emitter is __cdecl with 5 args (callers `add esp, 0x14` after the call),
// so the skip path is a plain `ret` - the caller pops its own arguments.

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

// The naked dispatch stub (global scope so it can be __declspec(naked)).  Runs
// with the caller's frame and routes to the retail trampoline or a plain
// return.  Defined at the bottom of this file.
extern "C" void SpriteDispatchStub();

namespace rec2 {
namespace sprite {

// ---------------------------------------------------------------------------
// Retail anchors (retail 1.108, image base 0x400000, no ASLR).
// ---------------------------------------------------------------------------

constexpr uintptr_t kImageBase   = 0x400000;
constexpr uintptr_t kEmitterVa   = 0x45A56F;   // sprite emitter entry
constexpr uintptr_t kEmitterResume = 0x45A578; // after the 9-byte prologue

uintptr_t Va(uintptr_t va) { return patch::Base() + (va - kImageBase); }

// Frame-index record base (the .idx int array). 0x438CEE0 = 0x438CEA8 + 0x38.
constexpr uintptr_t kIdxRecordVa = 0x438CEE0;
// sheetTable[block]: the emitter does `eax = sheetTable[state[0x18]]`.
constexpr uintptr_t kSheetTableVa = 0x5C5A54;

// ---------------------------------------------------------------------------
// Draw helpers (stock D3D8 device vtable offsets).
// ---------------------------------------------------------------------------

using SetFvfFn        = HRESULT (WINAPI*)(void*, DWORD);
using DrawUpFn        = HRESULT (WINAPI*)(void*, DWORD, UINT, UINT, UINT,
                                          const void*, DWORD, const void*, DWORD);
using SetTextureFn    = HRESULT (WINAPI*)(void*, DWORD, void*);
using GetTextureFn    = HRESULT (WINAPI*)(void*, DWORD, void**);
using SetTssFn        = HRESULT (WINAPI*)(void*, DWORD, DWORD, DWORD);
using GetTssFn        = HRESULT (WINAPI*)(void*, DWORD, DWORD, DWORD*);

// FVF 0x142 = D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX1 (24 bytes).
constexpr DWORD kSpriteFvf    = 0x142;
constexpr UINT  kSpriteStride = 24;

// Retail placement constants (read from .data).
constexpr float kTile32    = 32.0f;   // 0x519474
constexpr float kHalfTexel = 0.5f;    // 0x51935C

// ---------------------------------------------------------------------------
// Hook state.
// ---------------------------------------------------------------------------

bool  g_installed = false;
void* g_emitterTrampoline = nullptr;
void* g_dispatchTarget = nullptr;   // the naked stub
void* g_dispatchResume = nullptr;   // where the trampoline resumes retail
unsigned long long g_atlasDraws = 0;

void* g_atlasTexture[68] = {};

// ---------------------------------------------------------------------------
// Atlas texture (Phase 3 pipeline).
// ---------------------------------------------------------------------------

namespace {

void* LoadAtlasTexture(int slot) {
    if (slot < 0 || slot >= 68) return nullptr;
    if (g_atlasTexture[slot]) return g_atlasTexture[slot];
    if (!AtlasForSlot(slot)) return nullptr;

    wchar_t png[64];
    std::swprintf(png, 64, L"%ls\\overrides\\chr\\chr%02d.png",
                  ExeDir().c_str(), slot);
    void* t = tex::CreateTextureFromFile(png);
    if (!t) {
        std::swprintf(png, 64, L"%ls\\chr_atlas\\chr%02d.png",
                      ExeDir().c_str(), slot);
        t = tex::CreateTextureFromFile(png);
    }
    g_atlasTexture[slot] = t;
    if (t) LogAt(1, "sprites: atlas chr%02d texture loaded", slot);
    return t;
}

struct SpriteVertex {
    float x, y, z;
    DWORD diffuse;
    float u, v;
};

void DrawAtlasFrame(int slot, int frame) {
    const Atlas* atlas = AtlasForSlot(slot);
    if (!atlas) return;
    auto it = atlas->frames.find(frame);
    if (it == atlas->frames.end()) return;
    const Frame& f = it->second;

    void* texture = LoadAtlasTexture(slot);
    if (!texture) return;

    void* device = Device();
    if (!device) return;

    auto setFvf = reinterpret_cast<SetFvfFn>(
        RealDeviceSlot(d3d8::kSlotSetVertexShader));
    auto drawUp = reinterpret_cast<DrawUpFn>(
        RealDeviceSlot(d3d8::kSlotDrawPrimitiveUP));
    auto setTex = reinterpret_cast<SetTextureFn>(
        RealDeviceSlot(d3d8::kSlotSetTexture));
    auto getTex = reinterpret_cast<GetTextureFn>(
        RealDeviceSlot(d3d8::kSlotGetTexture));
    auto setTss = reinterpret_cast<SetTssFn>(
        RealDeviceSlot(d3d8::kSlotSetTextureStageState));
    auto getTss = reinterpret_cast<GetTssFn>(
        RealDeviceSlot(d3d8::kSlotGetTextureStageState));
    if (!setFvf || !drawUp || !setTex || !getTex || !setTss || !getTss) return;

    const int cellW32 = (atlas->cellW > 0) ? atlas->cellW / 32 : 4;
    if (cellW32 <= 0) return;

    // Save the caller's stage-0 state so the twin restores it.
    void* prevTex = nullptr;
    getTex(device, 0, &prevTex);
    DWORD prevColorOp = 0, prevArg1 = 0, prevArg2 = 0;
    getTss(device, 0, d3d8::kTsColorOp, &prevColorOp);
    getTss(device, 0, d3d8::kTsColorArg1, &prevArg1);
    getTss(device, 0, d3d8::kTsColorArg2, &prevArg2);

    setTex(device, 0, texture);
    setTss(device, 0, d3d8::kTsColorOp, 4);     // MODULATE
    setTss(device, 0, d3d8::kTsColorArg1, 2);   // TEXTURE
    setTss(device, 0, d3d8::kTsColorArg2, 0);   // DIFFUSE
    setFvf(device, kSpriteFvf);

    const float atlasW = static_cast<float>(atlas->sheetW > 0 ? atlas->sheetW : 512);
    const float atlasH = static_cast<float>(atlas->sheetH > 0 ? atlas->sheetH : 1024);

    std::vector<SpriteVertex> verts;
    verts.reserve(f.fragments.size() * 6);

    for (const Fragment& frag : f.fragments) {
        const int col = frag.part % cellW32;
        const int row = frag.part / cellW32;
        const float cellX = static_cast<float>(col) * kTile32;
        const float cellY = static_cast<float>(row) * kTile32;
        const float dstX = cellX + static_cast<float>(frag.dst[0]);
        const float dstY = cellY + static_cast<float>(frag.dst[1]);
        const float dstW = static_cast<float>(frag.dst[2]);
        const float dstH = static_cast<float>(frag.dst[3]);

        const float u0 = (static_cast<float>(frag.src[0]) + kHalfTexel) / atlasW;
        const float v0 = (static_cast<float>(frag.src[1]) + kHalfTexel) / atlasH;
        const float u1 = (static_cast<float>(frag.src[0] + frag.src[2]) - kHalfTexel) / atlasW;
        const float v1 = (static_cast<float>(frag.src[1] + frag.src[3]) - kHalfTexel) / atlasH;

        const DWORD c = 0xFFFFFFFF;
        const float z = 0.0f;
        const SpriteVertex q[6] = {
            {dstX,      dstY,      z, c, u0, v0},
            {dstX+dstW, dstY,      z, c, u1, v0},
            {dstX,      dstY+dstH, z, c, u0, v1},
            {dstX+dstW, dstY,      z, c, u1, v0},
            {dstX+dstW, dstY+dstH, z, c, u1, v1},
            {dstX,      dstY+dstH, z, c, u0, v1},
        };
        verts.insert(verts.end(), q, q + 6);
    }

    if (!verts.empty()) {
        drawUp(device, d3d8::kPtTriangleList, 0,
               static_cast<UINT>(verts.size()),
               static_cast<UINT>(verts.size() / 3),
               verts.data(), kSpriteStride,
               nullptr, 0);
        ++g_atlasDraws;
    }

    setTex(device, 0, prevTex);
    setTss(device, 0, d3d8::kTsColorOp, prevColorOp);
    setTss(device, 0, d3d8::kTsColorArg1, prevArg1);
    setTss(device, 0, d3d8::kTsColorArg2, prevArg2);
}

}  // namespace

// ---------------------------------------------------------------------------
// The dispatch (file scope so the naked stub can call it).  Computes the
// frame number exactly as the retail emitter does, then routes.
// ---------------------------------------------------------------------------

DWORD DispatchDraw(void* state, int slot) {
    if (!state || !Cfg().sprites.enable) return 0;
    const Atlas* atlas = AtlasForSlot(slot);
    if (!atlas) return 0;

    const int line    = *reinterpret_cast<int*>(static_cast<char*>(state) + 0x10);
    const int block   = *reinterpret_cast<int*>(static_cast<char*>(state) + 0x18);
    const int frameHi = *reinterpret_cast<int*>(static_cast<char*>(state) + 0x00);
    const int sheetSel = *reinterpret_cast<const int*>(
        reinterpret_cast<const char*>(Va(kSheetTableVa)) + block * 4);

    const int idx = 3 * (slot * 0x359 + line) + sheetSel * 2 + (frameHi << 8);
    const int F = *reinterpret_cast<const int*>(
        reinterpret_cast<const char*>(Va(kIdxRecordVa)) + idx * 4);

    if (atlas->frames.find(F) == atlas->frames.end()) return 0;
    DrawAtlasFrame(slot, F);
    return 1;
}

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

    // The emitter prologue (9 bytes): push ebp; mov ebp,esp; mov eax,0x24054;
    // call 0x5038d0.
    static const uint8_t kEmitterHead[9] =
        {0x55, 0x8B, 0xEC, 0xB8, 0x54, 0x40, 0x02, 0x00, 0xE8};

    g_dispatchTarget = reinterpret_cast<void*>(&::SpriteDispatchStub);
    g_dispatchResume = reinterpret_cast<void*>(Va(kEmitterResume));

    if (!patch::InstallInline(Va(kEmitterVa), kEmitterHead, sizeof(kEmitterHead),
                              sizeof(kEmitterHead), &g_dispatchTarget,
                              &g_dispatchResume, &g_emitterTrampoline)) {
        LogAt(0, "sprites: could not install emitter hook");
        return false;
    }
    g_installed = true;
    LogAt(1, "sprites: emitter hook installed at 0x%08X", kEmitterVa);
    return true;
}

bool Enabled() { return g_installed && Cfg().sprites.enable; }
unsigned long long AtlasFramesDrawn() { return g_atlasDraws; }

}  // namespace sprite
}  // namespace rec2

// The naked stub (MSVC x86).  Runs with the caller's frame: the prologue was
// not executed, so [esp+4]=state, [esp+8]=slot.  Volatile registers are saved
// because the C++ call clobbers them.  On an atlas frame drawn, `ret`; else
// jump to the trampoline that replays the prologue and continues retail.
#if defined(_MSC_VER) && !defined(_WIN64)
extern "C" __declspec(naked) void SpriteDispatchStub(void) {
    __asm {
        push ebx
        push esi
        push edi
        mov eax, dword ptr [esp + 0x10]      // state (arg1)
        mov ecx, dword ptr [esp + 0x14]      // slot  (arg2)
        push ecx                              // right arg first (cdecl)
        push eax                              // then the left arg
        call rec2::sprite::DispatchDraw
        add esp, 8
        test eax, eax
        pop edi
        pop esi
        pop ebx
        jnz atlas_drawn
        jmp dword ptr [rec2::sprite::g_emitterTrampoline]
    atlas_drawn:
        ret
    }
}
#endif
