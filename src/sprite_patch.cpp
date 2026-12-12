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

    // Retail keys exact pure green to transparent on .bmp sheets
    // (0xFF00FF00).  An atlas exported from the same art is often RGB with
    // that green still opaque, so apply the same rule here.  Pixels that are
    // already transparent (an RGBA export) are left alone.
    for (size_t i = 0; i + 3 < rgba.size(); i += 4) {
        if (rgba[i + 0] == 0 && rgba[i + 1] == 255 && rgba[i + 2] == 0) {
            rgba[i + 3] = 0;
        }
    }

    g_atlasPixels[slot].w = w;
    g_atlasPixels[slot].h = h;
    g_atlasPixels[slot].rgba = std::move(rgba);
    return !g_atlasPixels[slot].rgba.empty();
}

// Decoded override images, keyed by file name (e.g. chr00_run_right.png).
struct OverrideImage {
    int w = 0, h = 0, cellW = 0, cellH = 0;
    std::vector<uint8_t> rgba;
    bool tried = false;
};
std::map<std::string, OverrideImage> g_overrideImages;

OverrideImage& LoadOverrideImage(const FrameOverride& ov, int cellW, int cellH) {
    // One image may be shared by several cells; the key colour is part of the
    // cache identity so a changed key is not silently reused.
    std::string cacheKey = ov.image;
    if (ov.hasKey) {
        cacheKey += "|key:";
        for (int i = 0; i < 3; ++i) {
            cacheKey += std::to_string(ov.key[i]);
            if (i < 2) cacheKey += ',';
        }
    }
    auto it = g_overrideImages.find(cacheKey);
    if (it != g_overrideImages.end()) return it->second;
    OverrideImage& oi = g_overrideImages[cacheKey];
    oi.tried = true;
    oi.cellW = cellW;
    oi.cellH = cellH;

    std::wstring name(ov.image.begin(), ov.image.end());
    std::wstring path = ExeDir() + L"\\overrides\\chr\\" + name;
    if (!tex::DecodeImageFile(path, oi.w, oi.h, oi.rgba)) {
        path = ExeDir() + L"\\mods\\bmp\\chr\\" + name;
        if (!tex::DecodeImageFile(path, oi.w, oi.h, oi.rgba)) {
            oi.rgba.clear();
        }
    }
    // Key the requested background colour to transparent (a lossy re-save may
    // have flattened alpha onto a solid colour).
    if (ov.hasKey && !oi.rgba.empty()) {
        for (size_t i = 0; i + 3 < oi.rgba.size(); i += 4) {
            if (oi.rgba[i + 0] == ov.key[0] && oi.rgba[i + 1] == ov.key[1]
                && oi.rgba[i + 2] == ov.key[2]) {
                oi.rgba[i + 3] = 0;
            }
        }
    }
    return oi;
}

// Non-transparent bounding box of one cell of an override image.
bool OverrideCellBbox(const OverrideImage& oi, int cell, int& x0, int& y0,
                      int& x1, int& y1) {
    if (oi.rgba.empty() || oi.cellW <= 0 || oi.cellH <= 0) return false;
    const int cols = oi.w / oi.cellW;
    if (cols <= 0) return false;
    const int ox = (cell % cols) * oi.cellW;
    const int oy = (cell / cols) * oi.cellH;
    x0 = oi.cellW; y0 = oi.cellH; x1 = -1; y1 = -1;
    for (int y = 0; y < oi.cellH; ++y) {
        const int sy = oy + y;
        if (sy >= oi.h) break;
        for (int x = 0; x < oi.cellW; ++x) {
            const int sx = ox + x;
            if (sx >= oi.w) break;
            const size_t i = (static_cast<size_t>(sy) * oi.w + sx) * 4;
            if (oi.rgba[i + 3] == 0) continue;
            if (x < x0) x0 = x;
            if (y < y0) y0 = y;
            if (x > x1) x1 = x;
            if (y > y1) y1 = y;
        }
    }
    return x1 >= 0;
}

// Build the full retail-order sheet for a slot: every frame's fragment j at
// its manifest `tile` (tiles are disjoint across frames, so no frame can
// overwrite another).  Pixels come from the frame's override image when it has
// one, else from its composed atlas rect:
//   atlas_x = frame.atlas.x + (dst.x + xx - cell_offset.x)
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
    const int cellW = atlas->cellW > 0 ? atlas->cellW : 128;
    const int cellH = atlas->cellH > 0 ? atlas->cellH : 128;

    size_t framesDrawn = 0;
    for (const auto& kv : atlas->frames) {
        const Frame& f = kv.second;
        const int ax0 = f.atlas[0], ay0 = f.atlas[1];
        const int cox = f.cellOffset[0], coy = f.cellOffset[1];

        // Override art: align the cell's bbox bottom-centre on the composed
        // rect's bottom-centre, then source pixels from the override.
        const OverrideImage* oi = nullptr;
        int ovX = 0, ovY = 0;
        auto ov = atlas->overrides.find(kv.first);
        if (ov != atlas->overrides.end()) {
            OverrideImage& img = LoadOverrideImage(ov->second, cellW, cellH);
            int bx0 = 0, by0 = 0, bx1 = 0, by1 = 0;
            if (!img.rgba.empty()
                && OverrideCellBbox(img, ov->second.cell, bx0, by0, bx1, by1)) {
                const int oldCx = cox + f.atlas[2] / 2;
                const int oldBottom = coy + f.atlas[3];
                const int newCx = (bx0 + bx1) / 2;
                const int newBottom = by1;
                ovX = oldCx - newCx;
                ovY = oldBottom - newBottom;
                oi = &img;
            }
        }

        for (const Fragment& frag : f.fragments) {
            const int tx = (frag.tile % cols) * 32;
            const int ty = (frag.tile / cols) * 32;
            for (int yy = 0; yy < 32; ++yy) {
                const int dy = ty + yy;
                if (dy < 0 || dy >= sheetH) continue;
                for (int xx = 0; xx < 32; ++xx) {
                    const int dx = tx + xx;
                    if (dx < 0 || dx >= sheetW) continue;
                    uint8_t r = 0, g = 0, b = 0, a = 0;
                    if (oi) {
                        // Override cell pixel at this cell coordinate.
                        const int cx = frag.dst[0] + xx;
                        const int cy = frag.dst[1] + yy;
                        const int sx = cx - ovX;
                        const int sy = cy - ovY;
                        if (sx < 0 || sy < 0 || sx >= oi->cellW || sy >= oi->cellH)
                            continue;
                        const int cols2 = oi->w / oi->cellW;
                        const int ox = (ov->second.cell % (cols2 > 0 ? cols2 : 1)) * oi->cellW;
                        const int oy = (ov->second.cell / (cols2 > 0 ? cols2 : 1)) * oi->cellH;
                        const size_t si = (static_cast<size_t>(oy + sy) * oi->w + ox + sx) * 4;
                        if (si + 3 >= oi->rgba.size()) continue;
                        r = oi->rgba[si + 0]; g = oi->rgba[si + 1];
                        b = oi->rgba[si + 2]; a = oi->rgba[si + 3];
                    } else {
                        const int ay = ay0 + (frag.dst[1] + yy - coy);
                        const int ax = ax0 + (frag.dst[0] + xx - cox);
                        if (ax < 0 || ax >= px.w || ay < 0 || ay >= px.h) continue;
                        const size_t si = (static_cast<size_t>(ay) * px.w + ax) * 4;
                        r = px.rgba[si + 0]; g = px.rgba[si + 1];
                        b = px.rgba[si + 2]; a = px.rgba[si + 3];
                    }
                    if (a == 0) continue;
                    const size_t di = (static_cast<size_t>(dy) * sheetW + dx) * 4;
                    sheet[di + 0] = r;
                    sheet[di + 1] = g;
                    sheet[di + 2] = b;
                    sheet[di + 3] = a;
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
