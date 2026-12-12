// Phase 5: character-sprite atlas overlay - per-frame retail-order sheet
// repack.
//
// The retail sprite emitter (0x45A56F) draws frame F from formdata.bin + the
// retail sheet (chrNN.bmp).  Its fragment loop decodes the SOURCE tile from
// the absolute fragment index (`start+j`) and the DEST cell from the part id.
//
// When a character slot has an atlas pair (overrides/chr/chrNN.png + .json),
// we rebuild, per frame, a sheet laid out exactly like the retail one (same
// dims, tile i = the atlas pixels of that frame's fragment whose manifest
// `tile` is i).  Retail's own source decode then samples the atlas pixels
// through retail's own UV math - no mid-function patching, no register or x87
// surgery.  A SetTexture-time bind swap (through the Phase 3 seam) substitutes
// the rebuilt sheet for the retail chrNN texture while an atlas frame is
// active.
//
// Appended frames (ids 32..55 the retail .idx already references but formdata
// has no data for) render, because the atlas supplies their fragments and the
// repack gives retail a sheet to sample.

#include "sprite_patch.h"

#include "chr_atlas.h"
#include "config.h"
#include "d3d8_min.h"
#include "log.h"
#include "proxy.h"
#include "runtime_patch.h"
#include "texture_patch.h"

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <map>
#include <vector>

// The naked entry stub (global scope, defined at the bottom of the file).
extern "C" void SpriteEntryStub();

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
// Hook state.
// ---------------------------------------------------------------------------

bool  g_installed = false;
void* g_emitterTrampoline = nullptr;

// Set by the entry hook: the atlas frame currently being drawn, or -1.
int g_activeFrame = -1;
int g_activeSlot  = -1;

// Per-slot decoded atlas PNG (RGBA), so each frame's repack blits from it.
struct AtlasPixels {
    int w = 0, h = 0;
    std::vector<uint8_t> rgba;
};
AtlasPixels g_atlasPixels[68];
bool g_pixelsLoaded[68] = {};

// Per-(slot,frame) rebuilt retail-order sheets.
std::map<std::pair<int, int>, void*> g_sheets;

// ---------------------------------------------------------------------------
// C++ logic (called by the entry stub).
// ---------------------------------------------------------------------------

namespace {

bool LoadAtlasPixels(int slot) {
    if (slot < 0 || slot >= 68) return false;
    if (g_pixelsLoaded[slot]) return !g_atlasPixels[slot].rgba.empty();
    g_pixelsLoaded[slot] = true;

    wchar_t png[64];
    std::swprintf(png, 64, L"%ls\\overrides\\chr\\chr%02d.png",
                  ExeDir().c_str(), slot);
    int w = 0, h = 0;
    std::vector<uint8_t> rgba;
    if (!tex::DecodeImageFile(png, w, h, rgba)) {
        std::swprintf(png, 64, L"%ls\\mods\\bmp\\chr\\chr%02d.png",
                      ExeDir().c_str(), slot);
        if (!tex::DecodeImageFile(png, w, h, rgba)) return false;
    }
    g_atlasPixels[slot].w = w;
    g_atlasPixels[slot].h = h;
    g_atlasPixels[slot].rgba = std::move(rgba);
    return !g_atlasPixels[slot].rgba.empty();
}

// Build the retail-order sheet for (slot, frame): a retail-sized RGBA buffer
// with each fragment's pixels placed at its manifest `tile`.  The atlas holds
// COMPOSED frames (frames[F].atlas + cell_offset), so a fragment's pixels are
// read from the composed frame at its destination cell:
//   atlas_x = frame.atlas.x + (dst.x + xx - cell_offset.x)
//   atlas_y = frame.atlas.y + (dst.y + yy - cell_offset.y)
// (validated offline against the retail chr00.bmp: 0 mismatches for frames
// 0/16/17 and the appended frame 32).  Returns the sheet texture (cached).
void* BuildFrameSheet(int slot, int frame) {
    const auto key = std::make_pair(slot, frame);
    auto it = g_sheets.find(key);
    if (it != g_sheets.end()) return it->second;

    const Atlas* atlas = AtlasForSlot(slot);
    if (!atlas) return nullptr;
    auto fit = atlas->frames.find(frame);
    if (fit == atlas->frames.end()) return nullptr;
    const Frame& f = fit->second;
    if (!LoadAtlasPixels(slot)) return nullptr;

    const int sheetW = atlas->retailW > 0 ? atlas->retailW : 512;
    const int sheetH = atlas->retailH > 0 ? atlas->retailH : 1024;
    const int cols = sheetW / 32;
    if (cols <= 0 || f.fragments.empty()) return nullptr;

    std::vector<uint8_t> sheet(static_cast<size_t>(sheetW) * sheetH * 4, 0);

    const AtlasPixels& px = g_atlasPixels[slot];
    const int ax0 = f.atlas[0], ay0 = f.atlas[1];
    const int cox = f.cellOffset[0], coy = f.cellOffset[1];

    for (const Fragment& frag : f.fragments) {
        const int tile = frag.tile;
        const int tx = (tile % cols) * 32;
        const int ty = (tile / cols) * 32;
        for (int yy = 0; yy < 32; ++yy) {
            const int ay = ay0 + (frag.dst[1] + yy - coy);
            const int dy = ty + yy;
            if (ay < 0 || ay >= px.h || dy < 0 || dy >= sheetH) continue;
            for (int xx = 0; xx < 32; ++xx) {
                const int ax = ax0 + (frag.dst[0] + xx - cox);
                const int dx = tx + xx;
                if (ax < 0 || ax >= px.w || dx < 0 || dx >= sheetW) continue;
                const size_t si = (static_cast<size_t>(ay) * px.w + ax) * 4;
                if (px.rgba[si + 3] == 0) continue;   // transparent -> leave
                const size_t di = (static_cast<size_t>(dy) * sheetW + dx) * 4;
                sheet[di + 0] = px.rgba[si + 0];
                sheet[di + 1] = px.rgba[si + 1];
                sheet[di + 2] = px.rgba[si + 2];
                sheet[di + 3] = px.rgba[si + 3];
            }
        }
    }

    void* tex = tex::CreateTextureFromRgba(sheetW, sheetH, sheet.data());
    g_sheets[key] = tex;
    if (tex) {
        LogAt(1, "sprites: rebuilt retail-order sheet chr%02d frame %d (%dx%d)",
              slot, frame, sheetW, sheetH);
    }
    return tex;
}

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

// C++ side of the entry hook: compute F as retail does, and when it is an
// atlas frame, rebuild (cache) the retail-order sheet for it.
int EntryDispatch(void* state, int slot) {
    const int F = ComputeFrame(state, slot);
    g_activeFrame = -1;
    g_activeSlot = -1;
    if (!state || !Cfg().sprites.enable) return 0;
    if (slot < 0 || slot >= 68) return 0;

    const Atlas* atlas = AtlasForSlot(slot);
    if (!atlas) return 0;
    if (atlas->frames.find(F) == atlas->frames.end()) return 0;

    // Build the retail-order sheet now so the bind swap has it ready.
    if (!BuildFrameSheet(slot, F)) return 0;
    g_activeFrame = F;
    g_activeSlot = slot;
    if (Cfg().sprites.debug) {
        LogAt(2, "sprites: chr%02d frame %d (atlas, sheet rebuilt)", slot, F);
    }
    return 1;
}

}  // namespace

// ---------------------------------------------------------------------------
// Bind swap (called from tex::BeforeSetTexture).
// ---------------------------------------------------------------------------

// Returns the rebuilt sheet for the active atlas frame, or nullptr.
void* ActiveSheet() {
    if (g_activeSlot < 0 || g_activeFrame < 0) return nullptr;
    const auto key = std::make_pair(g_activeSlot, g_activeFrame);
    auto it = g_sheets.find(key);
    return (it != g_sheets.end()) ? it->second : nullptr;
}

// The active slot, or -1.  BeforeSetTexture uses it to decide whether the
// texture being bound is that slot's retail chr sheet.
int ActiveSlot() { return g_activeSlot; }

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
    g_installed = true;
    LogAt(1, "sprites: emitter entry hook installed (repack mode) at 0x%08X",
          kEmitterVa);
    return true;
}

bool Enabled() { return g_installed && Cfg().sprites.enable; }
unsigned long long AtlasFramesDrawn() { return static_cast<unsigned long long>(g_sheets.size()); }

}  // namespace sprite
}  // namespace rec2

// The naked entry stub (global scope, __declspec(naked), MSVC x86).  Runs
// with the caller's frame: [esp+4]=state, [esp+8]=slot.  Calls EntryDispatch
// (which builds the sheet + sets the active frame) then runs retail via the
// trampoline.
extern "C" __declspec(naked) void SpriteEntryStub(void) {
    __asm {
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
