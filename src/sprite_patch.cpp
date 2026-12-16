// Phase 5: character-sprite atlas overlay - per-slot retail-order sheet.
//
// The retail sprite emitter (0x45A56F) draws frame F from formdata.bin + the
// retail sheet (chrNN.bmp).  Its fragment loop decodes the SOURCE tile from
// the absolute fragment index (`start+j`); `start` is the exact prefix sum of
// fragment counts, so **each frame's tiles are a unique, disjoint range** of
// the sheet (verified for chr00: 0 overlaps across 48 frames).
//
// That makes the whole feature a texture substitution:
//   * rebuild ONE retail-sized sheet per slot, placing every frame's
//     fragment j at its manifest `tile` (a retail-order composite);
//   * at SetTexture (the Phase 3 seam), when the retail chrNN.bmp is bound
//     and that slot has an atlas, bind the rebuilt sheet instead.
// Retail's own source decode, placement, facing and scale run untouched.
// The one exception is the optional per-slot facing split below: retail gives
// both horizontal facings the same .idx side column, so keeping one facing on
// retail art needs a tiny emitter hook (opt-in via "side_split" in the
// manifest).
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
#include <cstdlib>
#include <cstring>
#include <array>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace rec2 {
namespace sprite {

// ---------------------------------------------------------------------------
// Retail anchors (retail 1.108, image base 0x400000, no ASLR).
// ---------------------------------------------------------------------------

constexpr uintptr_t kImageBase = 0x400000;
uintptr_t Va(uintptr_t va) { return patch::Base() + (va - kImageBase); }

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

// Source-tile start the patched formdata gives each frame.  Set by
// EnsureFormdataPatched, read by BuildSlotSheet.  Recorded for EVERY frame of
// a patched slot, because inserting fragments for override frames shifts every
// later frame's start.
std::map<std::pair<int, int>, int> g_frameStart;

namespace {

// ---------------------------------------------------------------------------
// In-memory formdata extension.
//
// The emitter reads the decoded formdata through the global pointer at
// 0x438ABE0 on every fragment (0x45A5BD), and the slot's table entry likewise
// (0x45A5CA-0x45A5DD).  For an override slot we relocate that slot's block to
// the end of a patched copy and repoint the table, giving each override frame
// a full 3x3 cell list - no code hook, no file regeneration.
//
// The slot's arrays are copied verbatim first (other slots' blocks interleave
// into the counts/starts regions), then only the valid frames are rewritten.
// ---------------------------------------------------------------------------

constexpr uintptr_t kFormdataPtrVa = 0x438ABE0;
constexpr uintptr_t kGameMallocVa  = 0x50381C;  // the game's own allocator
constexpr int kFormdataSlots = 68;

uint16_t Be16(const uint8_t* p) {
    return static_cast<uint16_t>((p[0] << 8) | p[1]);
}
void PutBe16(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v >> 8);
    p[1] = static_cast<uint8_t>(v);
}
uint32_t Be32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16)
         | (static_cast<uint32_t>(p[2]) << 8) | p[3];
}
void PutBe32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v >> 24); p[1] = static_cast<uint8_t>(v >> 16);
    p[2] = static_cast<uint8_t>(v >> 8);  p[3] = static_cast<uint8_t>(v);
}

uint8_t* Formdata() {
    return *reinterpret_cast<uint8_t**>(Va(kFormdataPtrVa));
}

// Highest byte a slot's arrays reach, using the prefix-sum model.
int SlotExtent(const uint8_t* fd, uint32_t V) {
    int prefix = 0;
    for (int F = 0; F < 0x100; ++F) {
        const int cnt = Be16(fd + V + 0x400 + 2 * F);
        const int start = Be16(fd + V + 0x600 + 2 * F);
        if (start != prefix || cnt > 0x1000) break;
        prefix += cnt;
    }
    return static_cast<int>(V) + 0x800 + 2 * prefix;
}

uint8_t* g_patchedFormdata = nullptr;
bool g_formdataTried = false;

// One override frame's layout: where the art sits in the cell (ovX/ovY) and
// which 32x32 cells it occupies, in row-major order.  Derived once and shared
// by the formdata patch (parts list) and the sheet build (tile placement).
struct OverrideLayout {
    int ovX = 0, ovY = 0;
    int cellW = 128, cellH = 128;
    std::vector<std::pair<int, int>> cells;   // (col, row)
};
std::map<std::pair<int, int>, OverrideLayout> g_overrideLayout;

// Defined after OverrideCellBbox (it needs the override image helpers).
const OverrideLayout* GetOverrideLayout(int slot, int frame, const Atlas* atlas);

using MallocFn = void* (__cdecl*)(size_t);

bool EnsureFormdataPatched() {
    if (g_formdataTried) return g_patchedFormdata != nullptr;
    g_formdataTried = true;

    uint8_t* fd = Formdata();
    if (!fd) return false;

    // Buffer extent over all slots' used regions.
    int extent = 0;
    for (int slot = 0; slot < kFormdataSlots; ++slot) {
        const uint32_t V = Be32(fd + slot * 4);
        if (V == 0xCDCDCDCDu) break;
        const int end = SlotExtent(fd, V);
        if (end > extent) extent = end;
    }
    if (extent <= 0) return false;

    auto gameMalloc = reinterpret_cast<MallocFn>(Va(kGameMallocVa));
    if (!gameMalloc) return false;

    const int slack = 0x10000;
    auto* buf = static_cast<uint8_t*>(gameMalloc(static_cast<size_t>(extent) + slack));
    if (!buf) return false;
    std::memcpy(buf, fd, static_cast<size_t>(extent));

    int write = extent;
    bool any = false;
    for (int slot = 0; slot < kFormdataSlots; ++slot) {
        const uint32_t V = Be32(fd + slot * 4);
        if (V == 0xCDCDCDCDu) break;
        const Atlas* atlas = AtlasForSlot(slot);
        if (!atlas || atlas->overrides.empty()) continue;

        const int newV = write;
        // Copy counts + starts verbatim (shared byte ranges with other slots).
        std::memcpy(buf + newV + 0x400, fd + V + 0x400, 0x200);
        std::memcpy(buf + newV + 0x600, fd + V + 0x600, 0x200);

        // The file only defines a prefix-sum chain up to the slot's last used
        // frame (64 for chr00); beyond that the arrays hold 0xCDCD filler.
        // Find the end of the valid chain so new frames can be added past it.
        int validFrames = 0;
        int chainPrefix = 0;
        for (int F = 0; F < 0x100; ++F) {
            const int cnt = Be16(fd + V + 0x400 + 2 * F);
            const int start = Be16(fd + V + 0x600 + 2 * F);
            if (start != chainPrefix || cnt > 0x1000) break;
            chainPrefix += cnt;
            validFrames = F + 1;
        }

        // Walk all 256 frame slots.  Valid frames keep their fragments; an
        // override (including a brand-new frame id past the retail chain) gets
        // a cell list; unused frames become explicit empties.  The relocated
        // block is a private copy, so filling every entry cannot clobber the
        // other slots that interleave in the original buffer.
        int oldPrefix = 0;
        int newPrefix = 0;
        for (int F = 0; F < 0x100; ++F) {
            const int cnt = (F < validFrames)
                ? Be16(fd + V + 0x400 + 2 * F) : 0;

            std::vector<uint16_t> parts;
            auto ov = atlas->overrides.find(F);
            if (ov != atlas->overrides.end()) {
                const OverrideLayout* lo = GetOverrideLayout(slot, F, atlas);
                const int c32 = atlas->cellW > 0 ? atlas->cellW / 32 : 4;
                if (lo) {
                    for (const auto& cell : lo->cells) {
                        parts.push_back(static_cast<uint16_t>(cell.second * c32 + cell.first));
                    }
                }
            } else if (F < validFrames) {
                for (int i = oldPrefix; i < oldPrefix + cnt; ++i) {
                    parts.push_back(Be16(fd + V + 0x800 + 2 * i));
                }
            }
            const size_t cap = static_cast<size_t>(extent) + static_cast<size_t>(slack);
            if (static_cast<size_t>(newV) + 0x800
                    + 2 * (static_cast<size_t>(newPrefix) + parts.size()) > cap) {
                LogAt(0, "sprites: formdata patch overflow at slot %d frame %d; "
                         "frame left empty", slot, F);
                parts.clear();
            }
            g_frameStart[std::make_pair(slot, F)] = newPrefix;
            PutBe16(buf + newV + 0x400 + 2 * F,
                    static_cast<uint16_t>(parts.size()));
            PutBe16(buf + newV + 0x600 + 2 * F,
                    static_cast<uint16_t>(newPrefix));
            for (size_t k = 0; k < parts.size(); ++k) {
                PutBe16(buf + newV + 0x800 + 2 * (newPrefix + static_cast<int>(k)),
                        parts[k]);
            }
            newPrefix += static_cast<int>(parts.size());
            oldPrefix += cnt;
        }
        if (Cfg().sprites.debug && slot == 0) {
            static const int probe[] = {40, 41, 42, 43, 56, 57, 58, 59};
            for (int F : probe) {
                LogAt(2, "sprites: patched frame %d count %d start %d", F,
                      Be16(buf + newV + 0x400 + 2 * F),
                      Be16(buf + newV + 0x600 + 2 * F));
            }
        }
        write = newV + 0x800 + 2 * newPrefix;
        if (write & 1) ++write;
        PutBe32(buf + slot * 4, static_cast<uint32_t>(newV));
        any = true;
    }

    if (!any) return false;

    // Swap the global.  The original buffer is left as the game owns it; our
    // copy is allocated with the game's allocator so a later free stays valid.
    *reinterpret_cast<uint8_t**>(Va(kFormdataPtrVa)) = buf;
    g_patchedFormdata = buf;
    LogAt(1, "sprites: formdata patched in memory (%d bytes used of %d)",
          write, extent + slack);
    return true;
}

bool LoadAtlasPixels(int slot) {
    if (slot < 0 || slot >= 68) return false;
    if (g_pixelsLoaded[slot]) return !g_atlasPixels[slot].rgba.empty();
    g_pixelsLoaded[slot] = true;

    // MAX_PATH: the exe directory is long enough that a 64-wchar buffer
    // truncated the path and the sheet was "not found".
    wchar_t png[MAX_PATH];
    std::swprintf(png, MAX_PATH, L"%ls\\overrides\\chr\\chr%02d.png",
                  ExeDir().c_str(), slot);
    int w = 0, h = 0;
    std::vector<uint8_t> rgba;
    if (!tex::DecodeImageFile(png, w, h, rgba)) {
        std::swprintf(png, MAX_PATH, L"%ls\\mods\\bmp\\chr\\chr%02d.png",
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

    std::wstring name(ov.image.begin(), ov.image.end());
    std::wstring path = ExeDir() + L"\\overrides\\chr\\" + name;
    if (!tex::DecodeImageFile(path, oi.w, oi.h, oi.rgba)) {
        path = ExeDir() + L"\\mods\\bmp\\chr\\" + name;
        if (!tex::DecodeImageFile(path, oi.w, oi.h, oi.rgba)) {
            oi.rgba.clear();
        }
    }
    // The strip's cell size comes from the manifest's authoring grid.  When a
    // manifest has no `atlas_grid.cell`, assume a single row of square cells
    // (the documented authoring shape: e.g. 384x96 = four 96x96 cells).
    if (cellW <= 0 || cellH <= 0) {
        if (oi.h > 0 && oi.w > 0 && oi.w % oi.h == 0) {
            cellW = oi.h;
            cellH = oi.h;
        } else {
            cellW = oi.w > 0 ? oi.w : cellW;
            cellH = oi.h > 0 ? oi.h : cellH;
        }
    }
    oi.cellW = cellW > 0 ? cellW : 96;
    oi.cellH = cellH > 0 ? cellH : 96;
    LogAt(2, "sprites: override image %s %dx%d, cell %dx%d (%d cols)",
          ov.image.c_str(), oi.w, oi.h, oi.cellW, oi.cellH,
          oi.cellW > 0 ? oi.w / oi.cellW : 0);
    // Key the requested background colour to transparent.  Only pixels that
    // match AND are reachable from the image border are cleared: a flat
    // background is border-connected, but same-colour pixels enclosed by the
    // sprite (white eye highlights, for example) stay opaque.  Clearing every
    // matching pixel made the eyes vanish whenever a white key was used.
    if (ov.hasKey && !oi.rgba.empty()) {
        const int w = oi.w;
        const int h = oi.h;
        auto matches = [&](int x, int y) {
            const size_t i = (static_cast<size_t>(y) * w + x) * 4;
            return oi.rgba[i + 3] != 0 && oi.rgba[i + 0] == ov.key[0]
                && oi.rgba[i + 1] == ov.key[1] && oi.rgba[i + 2] == ov.key[2];
        };
        std::vector<uint8_t> seen(static_cast<size_t>(w) * h, 0);
        std::vector<std::pair<int, int>> stack;
        for (int x = 0; x < w; ++x) {
            stack.emplace_back(x, 0);
            stack.emplace_back(x, h - 1);
        }
        for (int y = 0; y < h; ++y) {
            stack.emplace_back(0, y);
            stack.emplace_back(w - 1, y);
        }
        while (!stack.empty()) {
            const int x = stack.back().first;
            const int y = stack.back().second;
            stack.pop_back();
            if (x < 0 || y < 0 || x >= w || y >= h) continue;
            const size_t p = static_cast<size_t>(y) * w + x;
            if (seen[p] || !matches(x, y)) continue;
            seen[p] = 1;
            oi.rgba[p * 4 + 3] = 0;
            stack.emplace_back(x - 1, y);
            stack.emplace_back(x + 1, y);
            stack.emplace_back(x, y - 1);
            stack.emplace_back(x, y + 1);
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

// Computes (and caches) the layout for one override frame: place the art
// cell in the retail cell, then list every 32x32 cell that contains
// non-transparent art (row-major).
const OverrideLayout* GetOverrideLayout(int slot, int frame, const Atlas* atlas) {
    const auto key = std::make_pair(slot, frame);
    auto cached = g_overrideLayout.find(key);
    if (cached != g_overrideLayout.end()) return &cached->second;

    auto fit = atlas->frames.find(frame);
    auto ov = atlas->overrides.find(frame);
    if (fit == atlas->frames.end() || ov == atlas->overrides.end()) return nullptr;

    // Destination cells are on the RETAIL cell grid (128 for chr00), but the
    // override strip's cells are the authoring grid (96).  Mixing these up
    // slices a 384x96 strip as three 128-wide cells and bleeds frame N+1 into
    // frame N (and leaves the last cell empty) - exactly the "missing panels,
    // cycling" symptom.
    const int cellW = atlas->cellW > 0 ? atlas->cellW : 128;
    const int cellH = atlas->cellH > 0 ? atlas->cellH : 128;
    const int ovCellW = atlas->gridCellW > 0 ? atlas->gridCellW : 0;
    const int ovCellH = atlas->gridCellH > 0 ? atlas->gridCellH : 0;
    OverrideImage& img = LoadOverrideImage(ov->second, ovCellW, ovCellH);
    int bx0 = 0, by0 = 0, bx1 = 0, by1 = 0;
    if (img.rgba.empty()
        || !OverrideCellBbox(img, ov->second.cell, bx0, by0, bx1, by1)) {
        return nullptr;
    }

    OverrideLayout lo;
    lo.cellW = img.cellW;
    lo.cellH = img.cellH;

    // Place the authoring cell in the retail cell: centred horizontally,
    // bottom-aligned.  The retail cell (not the frame's trimmed rect) is the
    // world anchor, and this mapping is identical for every frame and every
    // strip of a character - so poses don't jitter and run -> idle doesn't
    // jump.  Aligning to each frame's own rect made both happen, because the
    // rect (and the art's bbox) change with the pose.
    lo.ovX = (cellW - img.cellW) / 2;
    lo.ovY = cellH - img.cellH;

    const int c32 = cellW / 32;
    const int r32 = cellH / 32;
    const int cols2 = img.w / img.cellW;
    const int ox = (ov->second.cell % (cols2 > 0 ? cols2 : 1)) * img.cellW;
    const int oy = (ov->second.cell / (cols2 > 0 ? cols2 : 1)) * img.cellH;
    for (int row = 0; row < r32; ++row) {
        for (int col = 0; col < c32; ++col) {
            bool any = false;
            for (int yy = 0; yy < 32 && !any; ++yy) {
                const int sy = (row * 32 + yy) - lo.ovY;
                if (sy < 0 || sy >= img.cellH) continue;
                for (int xx = 0; xx < 32; ++xx) {
                    const int sx = (col * 32 + xx) - lo.ovX;
                    if (sx < 0 || sx >= img.cellW) continue;
                    const size_t si =
                        (static_cast<size_t>(oy + sy) * img.w + ox + sx) * 4;
                    if (si + 3 < img.rgba.size() && img.rgba[si + 3] != 0) {
                        any = true;
                        break;
                    }
                }
            }
            if (any) lo.cells.emplace_back(col, row);
        }
    }
    LogAt(2, "sprites: frame %d cell %d bbox %d,%d..%d,%d -> ov %d,%d, "
             "%zu cell(s) in %dx%d retail grid",
          frame, ov->second.cell, bx0, by0, bx1, by1, lo.ovX, lo.ovY,
          lo.cells.size(), cellW, cellH);
    g_overrideLayout[key] = std::move(lo);
    return &g_overrideLayout[key];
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

    // Override frames need patched formdata (they may grow beyond retail's
    // fragment count).  Whole-sheet swaps have no overrides; their manifest
    // tile positions are already the retail layout, so placing tiles by the
    // manifest's own `tile` value is both simpler and correct - no prefix-sum
    // mismatch, no patching needed.
    if (!atlas->overrides.empty()) EnsureFormdataPatched();

    size_t framesDrawn = 0;
    for (const auto& kv : atlas->frames) {
        const Frame& f = kv.second;
        const int ax0 = f.atlas[0], ay0 = f.atlas[1];
        const int cox = f.cellOffset[0], coy = f.cellOffset[1];

        auto ov = atlas->overrides.find(kv.first);
        if (ov != atlas->overrides.end()) {
            // Override frame: formdata now lists exactly the occupied cells;
            // place each cell's art at source tile (newStart + j), j in the
            // layout's row-major order.
            auto st = g_frameStart.find(std::make_pair(slot, kv.first));
            const OverrideLayout* lo = GetOverrideLayout(slot, kv.first, atlas);
            OverrideImage& img = lo
                ? LoadOverrideImage(ov->second, lo->cellW, lo->cellH)
                : LoadOverrideImage(ov->second, 0, 0);
            if (st == g_frameStart.end() || !lo || img.rgba.empty()) {
                ++framesDrawn;
                continue;
            }
            const int ovX = lo->ovX, ovY = lo->ovY;
            const int newStart = st->second;
            const int cols2 = img.w / img.cellW;
            const int ox = (ov->second.cell % (cols2 > 0 ? cols2 : 1)) * img.cellW;
            const int oy = (ov->second.cell / (cols2 > 0 ? cols2 : 1)) * img.cellH;
            for (size_t j = 0; j < lo->cells.size(); ++j) {
                const int col = lo->cells[j].first;
                const int row = lo->cells[j].second;
                {
                    const int tile = newStart + static_cast<int>(j);
                    const int tx = (tile % cols) * 32;
                    const int ty = (tile / cols) * 32;
                    for (int yy = 0; yy < 32; ++yy) {
                        const int dy = ty + yy;
                        if (dy < 0 || dy >= sheetH) continue;
                        const int sy = (row * 32 + yy) - ovY;
                        if (sy < 0 || sy >= img.cellH) continue;
                        for (int xx = 0; xx < 32; ++xx) {
                            const int dx = tx + xx;
                            if (dx < 0 || dx >= sheetW) continue;
                            const int sx = (col * 32 + xx) - ovX;
                            if (sx < 0 || sx >= img.cellW) continue;
                            const size_t si =
                                (static_cast<size_t>(oy + sy) * img.w + ox + sx) * 4;
                            if (si + 3 >= img.rgba.size()) continue;
                            if (img.rgba[si + 3] == 0) continue;
                            const size_t di = (static_cast<size_t>(dy) * sheetW + dx) * 4;
                            sheet[di + 0] = img.rgba[si + 0];
                            sheet[di + 1] = img.rgba[si + 1];
                            sheet[di + 2] = img.rgba[si + 2];
                            sheet[di + 3] = img.rgba[si + 3];
                        }
                    }
                }
            }
            ++framesDrawn;
            continue;
        }

        // Non-override frame: place the fragment at its manifest tile.
        // For a whole-sheet swap with no overrides the manifest was generated
        // from the same retail layout, so the tile values are the correct
        // source positions.  No prefix-sum patching needed.
        for (size_t j = 0; j < f.fragments.size(); ++j) {
            const Fragment& frag = f.fragments[j];
            const int tile = frag.tile;
            const int tx = (tile % cols) * 32;
            const int ty = (tile / cols) * 32;
            for (int yy = 0; yy < 32; ++yy) {
                const int dy = ty + yy;
                if (dy < 0 || dy >= sheetH) continue;
                for (int xx = 0; xx < 32; ++xx) {
                    const int dx = tx + xx;
                    if (dx < 0 || dx >= sheetW) continue;
                    const int ay = ay0 + (frag.dst[1] + yy - coy);
                    const int ax = ax0 + (frag.dst[0] + xx - cox);
                    // Clip to the frame's atlas rect: a fragment's dst cell
                    // can extend beyond the frame's content area (common when
                    // the frame is not perfectly aligned to the 32-px grid),
                    // and without this clamp the source read lands in an
                    // adjacent frame's rect — parts of other sprites appear.
                    if (ax < ax0 || ax >= ax0 + f.atlas[2] ||
                        ay < ay0 || ay >= ay0 + f.atlas[3]) continue;
                    if (ax < 0 || ax >= px.w || ay < 0 || ay >= px.h) continue;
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
        size_t overrideCount = 0;
        for (const auto& kv : atlas->frames) {
            if (atlas->overrides.count(kv.first)) ++overrideCount;
        }
        LogAt(1, "sprites: rebuilt retail-order sheet chr%02d (%zu frames, "
              "%zu override(s), %dx%d)", slot, framesDrawn, overrideCount,
              sheetW, sheetH);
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
    void* sheet = BuildSlotSheet(slot);
    static bool logged[68] = {};
    if (!logged[slot]) {
        logged[slot] = true;
        LogAt(1, "sprites: chr sheet bound for slot %d -> %s", slot,
              sheet ? "rebuilt sheet" : "no sheet");
    }
    return sheet;
}

// ---------------------------------------------------------------------------
// Per-facing side split (opt-in, per manifest).
//
// Retail maps both horizontal facings to the same .idx "side" column (4) and
// mirrors one of them:
//
//   direction : 0  1  2  3  4  5  6  7
//   .idx col  : 0  2  4  3  1  3  4  2      (0x5C5A54)
//   mirrored  : 1  1  1  1  1  0  0  0      (0x5C5A74)
//
// Direction 6 is the unmirrored side facing (retail's side art is authored
// left-facing), so it is the run-left direction.  An .idx edit to column 4
// therefore changes left and right together - which is why a plain override
// hits both.  For a manifest with "side_split": true this hook rewrites the
// facing in the actor state for the duration of the emitter call: 6 -> 7,
// whose entry is the same column 2 with the same unmirrored draw.  Left plays
// column 2 (retail frames) and the mirrored side still plays column 4 (the
// new frames).
//
// It is per slot, so no other character is touched, and opt-in because many
// retail .idx files use column 2 for a distinct diagonal animation.
// ---------------------------------------------------------------------------

constexpr uintptr_t kEmitterVa = 0x45A56F;
constexpr uintptr_t kEmitterResumeVa = 0x45A577;
constexpr uintptr_t kDirTableVa = 0x5C5A54;
constexpr uintptr_t kMirrorTableVa = 0x5C5A74;
constexpr uintptr_t kIdxFieldsVa = 0x438CEE0;  // .idx field array (record+0x38)
constexpr size_t kStateBlockOffset = 0x00;
constexpr size_t kStateLineOffset = 0x10;
constexpr size_t kStateDirOffset = 0x18;
constexpr int kSlotStride = 0x359;

bool g_splitSlot[68] = {};

// Debug-only: report the .idx column and frame the emitter is about to draw,
// for the two horizontal facings.  This is how we tell "the edited .idx is in
// use" apart from "left/right maps to the other direction".
void LogEmitFrame(void* state, int slot, int col) {
    const int block = *reinterpret_cast<const int*>(
        static_cast<uint8_t*>(state) + kStateBlockOffset);
    const int line = *reinterpret_cast<const int*>(
        static_cast<uint8_t*>(state) + kStateLineOffset);
    const int index = (block << 8) + col + 6 * (slot * kSlotStride + line);
    const int frame =
        reinterpret_cast<const int*>(Va(kIdxFieldsVa))[index];
    static int seen[192] = {};
    static int seenCount = 0;
    const int dir = *reinterpret_cast<const int*>(
        static_cast<uint8_t*>(state) + kStateDirOffset);
    const int key = (dir << 16) | ((line & 0xff) << 8) | (frame & 0xff);
    for (int i = 0; i < seenCount; ++i) {
        if (seen[i] == key) return;
    }
    if (seenCount >= 192) return;
    seen[seenCount++] = key;
    LogAt(2, "sprites: emit slot %d dir %d block %d line %d col %d -> frame %d",
          slot, dir, block, line, col, frame);
}

// ---------------------------------------------------------------------------
// Loose .idx application (archive-only parser workaround).
//
// The retail .idx parser (0x479F78) calls GetFileSizeFromArchive /
// FetchArchiveFile directly - unlike textures it has no loose-file check, so
// an edited idx/recette.idx on disk is ignored.  Once the game has parsed the
// archive idx into the record array (0x438CEE0, slot stride 6*0x359 ints),
// rewrite that slot's data fields from the loose file using the parser's own
// layout:
//
//   index = block*256 + field + 6*slot*0x359
//
// `field` advances by the number of comma fields on each data line (6 for the
// normal lines; HALT fills six 0x3FF entries).  Header lines before the first
// "/" keep the archive's values (they are the sheet/cell sizes).
// ---------------------------------------------------------------------------

constexpr uintptr_t kIdxTableVa = 0x5C80C4;   // char* idx path, one per slot
constexpr int kIdxBlockStride = 0x100;

bool g_atlasSlot[68] = {};   // slot has a manifest (art and/or animations)
bool g_animTried[68] = {};
bool g_animApplied[68] = {};

// ---------------------------------------------------------------------------
// Manifest animation table (preferred source).
//
// The manifest's `animations` array is the `.idx` block table verbatim - the
// converter generated it from the retail idx - so it can replace the archive
// table in memory.  This is what makes the JSON the single source of truth: a
// modder edits frame ids in `animations` and never touches idx/recette.idx.
//
// Only the fields of existing rows are rewritten; an animation's line count is
// taken from elsewhere by the game, so rows are neither added nor removed.
// Blocks are positional: animations[i] -> .idx block i.
// ---------------------------------------------------------------------------

bool ApplyAtlasAnimations(int slot) {
    if (slot < 0 || slot >= 68) return false;
    if (g_animTried[slot]) return g_animApplied[slot];
    g_animTried[slot] = true;

    const Atlas* atlas = AtlasForSlot(slot);
    if (!atlas || atlas->animations.empty()) return false;

    int* fields = reinterpret_cast<int*>(Va(kIdxFieldsVa));
    const int slotBase = 6 * slot * kSlotStride;
    const int maxBlocks = (6 * kSlotStride) / kIdxBlockStride;
    int blocks = 0;
    int rows = 0;
    for (const Animation& anim : atlas->animations) {
        if (blocks >= maxBlocks) break;
        int field = 0;
        for (const std::array<int, 6>& row : anim.lines) {
            if (field + 6 > kIdxBlockStride) break;
            for (int i = 0; i < 6; ++i) {
                fields[slotBase + blocks * kIdxBlockStride + field + i] =
                    row[static_cast<size_t>(i)];
            }
            field += 6;
            ++rows;
        }
        ++blocks;
    }
    g_animApplied[slot] = blocks > 0;
    LogAt(1,
          "sprites: applied manifest animations slot %d (%d block(s), %d "
          "line(s)); idx/ not needed",
          slot, blocks, rows);
    return g_animApplied[slot];
}

bool g_looseIdxTried[68] = {};
bool g_looseIdxApplied[68] = {};

bool ApplyLooseIdx(int slot) {
    if (slot < 0 || slot >= 68) return false;
    if (g_looseIdxTried[slot]) return g_looseIdxApplied[slot];
    g_looseIdxTried[slot] = true;

    const char* rel = reinterpret_cast<const char**>(Va(kIdxTableVa))[slot];
    if (!rel || !*rel) return false;

    const std::wstring wrel(rel, rel + std::strlen(rel));
    std::ifstream in;
    in.open((ExeDir() + L"\\" + wrel).c_str(), std::ios::binary);
    if (!in) {
        LogAt(2, "sprites: loose %s not present; archive idx kept", rel);
        return false;
    }
    const std::string text((std::istreambuf_iterator<char>(in)),
                           std::istreambuf_iterator<char>());
    if (text.empty()) return false;

    int* fields = reinterpret_cast<int*>(Va(kIdxFieldsVa));
    const int slotBase = 6 * slot * kSlotStride;
    int block = -1;
    int field = 0;
    int values = 0;
    int lines = 0;

    size_t pos = 0;
    while (pos < text.size()) {
        size_t end = text.find_first_of("\r\n", pos);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(pos, end - pos);
        pos = end;
        while (pos < text.size() && (text[pos] == '\r' || text[pos] == '\n')) ++pos;
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) {
            line.erase(0, 1);
        }
        while (!line.empty() && (line.back() == ' ' || line.back() == '\t')) {
            line.pop_back();
        }
        if (line.empty()) continue;
        if (line[0] == '/' || line[0] == '[') {
            ++block;
            field = 0;
            continue;
        }
        if (block < 0) continue;
        if (line.size() >= 4 && line.compare(0, 4, "HALT") == 0) {
            for (int k = 0; k < 6; ++k) {
                fields[slotBase + block * kIdxBlockStride + field + k] = 0x3ff;
            }
            field += 6;
            ++lines;
            continue;
        }
        const char* p = line.c_str();
        while (*p) {
            char* q = nullptr;
            const long v = std::strtol(p, &q, 10);
            if (q == p) break;
            fields[slotBase + block * kIdxBlockStride + field] =
                static_cast<int>(v);
            ++field;
            ++values;
            p = q;
            while (*p == ',' || *p == ' ' || *p == '\t') ++p;
        }
        ++lines;
    }

    g_looseIdxApplied[slot] = values > 0;
    LogAt(1, "sprites: applied loose idx %s (%d value(s), %d line(s))",
          rel, values, lines);
    return g_looseIdxApplied[slot];
}

// ---------------------------------------------------------------------------
// Matches the emitter's own cdecl signature.  It takes FIVE arguments: state,
// character slot, position slot, a float handed to a device call, and the
// packed vertex colour at [ebp+0x18] (the emitter rewrites that colour with
// `or 0xffffff` / `and 0xff9f209f`).  Dropping the fifth made every sprite
// invisible.  The emitter reads the facing once at entry and saves dir*4 for
// the mirror test, so rewriting state+0x18 before the call controls both the
// column and the mirror.
using EmitFn = int(__cdecl*)(void* state, int slot, int posSlot,
                             unsigned value, unsigned colour);
EmitFn g_emitTrampoline = nullptr;
void* g_emitTarget = nullptr;
void* g_emitResume = nullptr;

int __cdecl Hook_Emit(void* state, int slot, int posSlot, unsigned value,
                      unsigned colour) {
    if (!g_emitTrampoline) return 0;
    int* dir = nullptr;
    int saved = -1;
    if (state && slot >= 0 && slot < 68 && g_atlasSlot[slot]) {
        // Prefer the manifest's `animations` table; fall back to a loose
        // idx/<name> file only for a manifest that has no animation table.
        if (!ApplyAtlasAnimations(slot)) ApplyLooseIdx(slot);
        if (g_splitSlot[slot]) {
            dir = reinterpret_cast<int*>(static_cast<uint8_t*>(state)
                                         + kStateDirOffset);
            if (*dir == 6) {
                saved = *dir;
                *dir = 7;  // column 2, unmirrored
            }
            // Log the facing actually drawn (after the reroute): dir 2 reads
            // the side column, dir 7 reads column 2 through the same mirror
            // rule.
            if (Cfg().sprites.debug && (*dir == 2 || *dir == 7)) {
                const auto* dirTable =
                    reinterpret_cast<const uint32_t*>(Va(kDirTableVa));
                LogEmitFrame(state, slot, static_cast<int>(dirTable[*dir]));
            }
        }
    }
    const int result = g_emitTrampoline(state, slot, posSlot, value, colour);
    if (saved >= 0) *dir = saved;
    return result;
}

void InstallEmitterHook(int atlasSlots, int splitSlots) {
    if (atlasSlots <= 0) return;

    const auto* dirTable = reinterpret_cast<const uint32_t*>(Va(kDirTableVa));
    const auto* flipTable = reinterpret_cast<const uint32_t*>(Va(kMirrorTableVa));
    if (splitSlots > 0 &&
        (dirTable[6] != 4 || flipTable[6] != 0 ||
         dirTable[7] != 2 || flipTable[7] != 0)) {
        LogAt(0, "sprites: side split unsupported (dir 6=%u/%u, 7=%u/%u)",
              dirTable[6], flipTable[6], dirTable[7], flipTable[7]);
        return;
    }

    g_emitTarget = reinterpret_cast<void*>(&Hook_Emit);
    g_emitResume = reinterpret_cast<void*>(Va(kEmitterResumeVa));
    static const uint8_t kHead[8] =
        {0x55, 0x8B, 0xEC, 0xB8, 0x54, 0x40, 0x02, 0x00};
    void* trampoline = nullptr;
    if (!patch::InstallInline(Va(kEmitterVa), kHead, sizeof(kHead),
                              sizeof(kHead), &g_emitTarget, &g_emitResume,
                              &trampoline)) {
        LogAt(0, "sprites: side split hook install failed");
        return;
    }
    g_emitTrampoline = reinterpret_cast<EmitFn>(trampoline);
    LogAt(1, "sprites: emitter hook ready (%d atlas slot(s), %d side split)",
          atlasSlots, splitSlots);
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

    // The overlay itself is a SetTexture substitution (see texture_patch.cpp)
    // keyed on the retail chrNN.bmp bind; only the optional per-facing split
    // needs an emitter hook.  Report which slots have an atlas.
    int found = 0;
    int split = 0;
    for (int i = 0; i < 68; ++i) {
        const Atlas* atlas = AtlasForSlot(i);
        if (!atlas) continue;
        LogAt(1, "sprites: atlas manifest chr%02d.json present", i);
        ++found;
        g_atlasSlot[i] = true;
        if (atlas->sideSplit) {
            g_splitSlot[i] = true;
            ++split;
        }
    }
    InstallEmitterHook(found, split);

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
