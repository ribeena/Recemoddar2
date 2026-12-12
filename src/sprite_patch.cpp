// Phase 5: character-sprite atlas overlay - per-slot retail-order sheet.
//
// The retail sprite emitter (0x45A56F) draws frame F from formdata.bin + the
// retail sheet (chrNN.bmp).  Its fragment loop decodes the SOURCE tile from
// the absolute fragment index (`start+j`); `start` is the exact prefix sum of
// fragment counts, so **each frame's tiles are a unique, disjoint range** of
// the sheet (verified for chr00: 0 overlaps across 48 frames).
//
// That makes the whole feature a texture substitution, no code hook:
//   * rebuild ONE retail-sized sheet per slot, placing every frame's
//     fragment j at its manifest `tile` (a retail-order composite);
//   * at SetTexture (the Phase 3 seam), when the retail chrNN.bmp is bound
//     and that slot has an atlas, bind the rebuilt sheet instead.
// Retail's own source decode, placement, facing and scale run untouched.
//
// Appended frames (ids 32..55 the retail .idx already references but formdata
// has no data for) render, because the rebuilt sheet fills tiles retail never
// had art for.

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

namespace rec2 {
namespace sprite {

// ---------------------------------------------------------------------------
// State.
// ---------------------------------------------------------------------------

bool g_installed = false;

struct AtlasPixels {
    int w = 0, h = 0;
    std::vector<uint8_t> rgba;
};
AtlasPixels g_atlasPixels[68];
bool g_pixelsLoaded[68] = {};
void* g_slotSheet[68] = {};
bool g_sheetTried[68] = {};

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

// Build the full retail-order sheet for a slot: every frame's fragment j at
// its manifest `tile` (tiles are disjoint across frames, so no frame can
// overwrite another).  A fragment's pixels are read from its composed atlas
// frame:
//   atlas_x = frame.atlas.x + (dst.x + xx - cell_offset.x)
//   atlas_y = frame.atlas.y + (dst.y + yy - cell_offset.y)
// (validated offline against the retail chr00.bmp: 0 mismatches for frames
// 0/16/17 and the appended frame 32).
void* BuildSlotSheet(int slot) {
    if (slot < 0 || slot >= 68) return nullptr;
    if (g_sheetTried[slot]) return g_slotSheet[slot];
    g_sheetTried[slot] = true;

    const Atlas* atlas = AtlasForSlot(slot);
    if (!atlas) return nullptr;
    if (!LoadAtlasPixels(slot)) return nullptr;

    const int sheetW = atlas->retailW > 0 ? atlas->retailW : 512;
    const int sheetH = atlas->retailH > 0 ? atlas->retailH : 1024;
    const int cols = sheetW / 32;
    if (cols <= 0) return nullptr;

    std::vector<uint8_t> sheet(static_cast<size_t>(sheetW) * sheetH * 4, 0);
    const AtlasPixels& px = g_atlasPixels[slot];

    size_t framesDrawn = 0;
    for (const auto& kv : atlas->frames) {
        const Frame& f = kv.second;
        const int ax0 = f.atlas[0], ay0 = f.atlas[1];
        const int cox = f.cellOffset[0], coy = f.cellOffset[1];
        for (const Fragment& frag : f.fragments) {
            const int tx = (frag.tile % cols) * 32;
            const int ty = (frag.tile / cols) * 32;
            for (int yy = 0; yy < 32; ++yy) {
                const int ay = ay0 + (frag.dst[1] + yy - coy);
                const int dy = ty + yy;
                if (ay < 0 || ay >= px.h || dy < 0 || dy >= sheetH) continue;
                for (int xx = 0; xx < 32; ++xx) {
                    const int ax = ax0 + (frag.dst[0] + xx - cox);
                    const int dx = tx + xx;
                    if (ax < 0 || ax >= px.w || dx < 0 || dx >= sheetW) continue;
                    const size_t si = (static_cast<size_t>(ay) * px.w + ax) * 4;
                    if (px.rgba[si + 3] == 0) continue;
                    const size_t di = (static_cast<size_t>(dy) * sheetW + dx) * 4;
                    sheet[di + 0] = px.rgba[si + 0];
                    sheet[di + 1] = px.rgba[si + 1];
                    sheet[di + 2] = px.rgba[si + 2];
                    sheet[di + 3] = px.rgba[si + 3];
                }
            }
        }
        ++framesDrawn;
    }

    void* tex = tex::CreateTextureFromRgba(sheetW, sheetH, sheet.data());
    g_slotSheet[slot] = tex;
    if (tex) {
        LogAt(1, "sprites: rebuilt retail-order sheet chr%02d (%zu frames, %dx%d)",
              slot, framesDrawn, sheetW, sheetH);
    }
    return tex;
}

}  // namespace

// ---------------------------------------------------------------------------
// Bind swap support.
// ---------------------------------------------------------------------------

// Called from tex::BeforeSetTexture when the retail chrNN.bmp is bound.  If the
// slot has an atlas, returns the rebuilt sheet (swapping the bind), else null.
void* SheetForChrTexture(int slot) {
    if (slot < 0 || slot >= 68) return nullptr;
    if (!Cfg().sprites.enable) return nullptr;
    return BuildSlotSheet(slot);
}

// ---------------------------------------------------------------------------
// Public API.
// ---------------------------------------------------------------------------

bool Install() {
    if (g_installed) return true;
    if (!patch::KnownRetail()) {
        LogAt(0, "sprites: not retail 1.108; sprite overlay disabled");
        return false;
    }
    if (!Cfg().sprites.enable) {
        LogAt(1, "sprites: disabled ([Sprites] Enable=0)");
        return false;
    }

    // No code hook: the feature is a SetTexture substitution (see
    // texture_patch.cpp) keyed on the retail chrNN.bmp bind.  Just report
    // which slots have an atlas.
    int found = 0;
    for (int i = 0; i < 68; ++i) {
        if (AtlasForSlot(i)) {
            LogAt(1, "sprites: atlas manifest chr%02d.json present", i);
            ++found;
        }
    }
    g_installed = true;
    LogAt(1, "sprites: atlas overlay ready (%d slot(s), SetTexture swap)", found);
    return true;
}

bool Enabled() { return g_installed && Cfg().sprites.enable; }

unsigned long long AtlasFramesDrawn() {
    unsigned long long n = 0;
    for (int i = 0; i < 68; ++i) if (g_slotSheet[i]) ++n;
    return n;
}

}  // namespace sprite
}  // namespace rec2
