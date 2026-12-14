#pragma once

// Phase 5: character-sprite atlas overlay.
//
// The retail sprite emitter (0x45A56F) turns (character slot, animation block,
// line) into a frame number F and then draws the frame from formdata.bin +
// bmp/chr/chrNN.bmp.  `tools/chr_unpack.py` already converts each sheet into a
// legible atlas PNG + JSON manifest (extracted/chr_atlas/, or a modder's
// overrides/chr/chrNN.png + .json), and the manifest's per-frame `fragments`
// keep the same part ids / source tiles / destination rects the retail emitter
// expects - so an atlas frame needs no re-derivation of the packing math.
//
// This module loads that pair at runtime (keyed by character slot) and answers
// "does this slot have an atlas, and what are frame F's fragments?"  The
// emitter hook in sprite_patch.cpp consults it: when a frame has atlas
// fragments it draws from the atlas instead of formdata, and for appended
// frames (ids the retail .idx never references) it supplies the geometry that
// formdata has no data for.
//
// The atlas pair is a modder's *authoring surface*, never a rebuild: a PNG +
// JSON next to the exe overrides the packed retail sheet for that character.

#include <array>
#include <map>
#include <string>
#include <vector>

namespace rec2 {
namespace sprite {

struct Fragment {
    int tile = 0;       // source tile index on the atlas sheet (32-px grid)
    int part = 0;       // destination cell in the frame's cell grid
    int src[4] = {0, 0, 0, 0};   // source rect [x, y, w, h] in the atlas
    int dst[4] = {0, 0, 0, 0};   // destination rect inside the cell [x, y, w, h]
};

struct Frame {
    int frame = -1;
    int atlas[4] = {0, 0, 0, 0};      // composed rect in the atlas [x, y, w, h]
    int cellOffset[2] = {0, 0};       // where the rect sits inside the cell
    bool flip = false;                // mirrored draw (retail mirrors facing)
    std::vector<Fragment> fragments;  // the packing, same shape as formdata
};

// A modder-supplied replacement for one frame's art: an image (e.g. a strip of
// 96x96 cells) and which cell of it to use.  The frame keeps its retail
// fragments (placement); only the pixels change, aligned bottom-centre on the
// frame's composed rect.
struct FrameOverride {
    std::string image;   // file name, resolved next to the atlas
    int cell = 0;        // 0-based cell index in the image strip
    // Optional background colour to key to transparent (e.g. a flatten-to-
    // white re-save).  Only pixels of that colour connected to the image
    // border are cleared, so enclosed same-colour details (eye whites) stay.
    // hasKey=false leaves the image's own alpha alone.
    bool hasKey = false;
    int key[3] = {0, 0, 0};
};

// One `.idx` animation block, copied from the manifest's `animations` array.
// Each row is the retail data line: five frame ids in the file's own column
// order (see the .idx header) plus the delay.  The runtime treats this as the
// authoritative animation table, so a modder edits only the JSON: there is no
// need to keep a loose idx/recette.idx in sync.
struct Animation {
    std::string name;                        // block name from the .idx
    std::vector<std::array<int, 6>> lines;   // [c0..c4, delay] per row
};

// One character slot's atlas (chr00..chr67).
struct Atlas {
    // The atlas PNG dimensions (atlas_grid.size) - the src rects live in this
    // space.  `retailW/retailH` are the RETAIL sheet dims (sheet_size) - the
    // repack target, so retail's own UV math is unchanged.
    int sheetW = 0;    // atlas PNG width
    int sheetH = 0;    // atlas PNG height
    int retailW = 0;   // retail sheet width  (512 for chr00)
    int retailH = 0;   // retail sheet height (1024 for chr00)
    int cellW = 0;    // retail cell width  (128 for recette.idx)
    int cellH = 0;
    // The authoring cell size (`atlas_grid.cell`, 96 for chr00).  A modder's
    // override strip is a row of cells this size, NOT the retail 128 cell, so
    // bbox/alignment must use it while destination cells use the retail grid.
    int gridCellW = 0;
    int gridCellH = 0;
    // Opt-in per-facing split (manifest "side_split": true).  Retail maps both
    // horizontal facings to the same .idx side column and mirrors one; this
    // makes the unmirrored facing read the diagonal-down column instead, so a
    // mod can keep retail art on one facing and new frames on the other.
    bool sideSplit = false;
    std::map<int, Frame> frames;   // frame id -> composed frame
    std::map<int, FrameOverride> overrides;  // frame id -> replacement art
    // The .idx block table.  Empty in a manifest that only overrides art; when
    // present it replaces the archive's animation table in memory at first
    // draw, so the JSON is the single source of truth for which frame ids play.
    std::vector<Animation> animations;
    bool valid = false;
};

// Returns the atlas for a character slot, loading and caching it from
// `<exe>\overrides\chr\chr%02d.png` + `chr%02d.json` (the authoring pair), or
// `<exe>\chr_atlas\...` as a fallback.  Nullptr when neither exists or the
// manifest fails to parse.
const Atlas* AtlasForSlot(int slot);

// True when a slot has a usable atlas (so the emitter hook can defer to it).
bool HasAtlas(int slot);

// Parses a manifest file directly into an Atlas (used by tests/tooling; does
// not touch the slot cache).  Returns false and fills `error` on failure.
bool LoadManifestFile(const std::wstring& path, Atlas& out, std::string& error);

// Clears the cache (called when the mod config changes at runtime).
void ClearCache();

}  // namespace sprite
}  // namespace rec2
