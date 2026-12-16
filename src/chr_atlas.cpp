// Phase 5: character-sprite atlas overlay - manifest + sheet loader.
//
// Parses the manifest that `tools/chr_unpack.py --override/--atlas` writes:
//   {
//     "sheet": "recette.bmp", "sheet_size": [512, 1024], "cell": [128, 128],
//     "atlas_grid": {"cell": [96, 96], "cols": 10, "rows": 5, "size": [960, 480]},
//     "frames": {
//       "16": { "atlas": [x,y,w,h], "cell_offset": [cx,cy],
//               "size": [w,h], "flip": false,
//               "fragments": [ {"tile":96,"part":5,"src":[..],"dst":[..]}, ... ] }
//     },
//     "frame_overrides": { "56": {"image":"strip.png","cell":0,"like":40} },
//     "animations": [ ... ]   // the .idx block table (authoritative when present)
//   }
//
// Only the fields the emitter needs are kept.  The atlas PNG itself is loaded
// lazily at draw time by the sprite_patch module (through the Phase 3 texture
// pipeline), so this loader is pure parsing + caching of the frame table.

#include "chr_atlas.h"

#include "config.h"
#include "json_min.h"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <memory>

namespace rec2 {
namespace sprite {

namespace {

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return std::string();
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0,
                                      nullptr, nullptr);
    if (n <= 1) return std::string();
    std::string s(static_cast<size_t>(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, &s[0], n, nullptr, nullptr);
    return s;
}

bool ReadTextFileUtf8(const std::wstring& path, std::string& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return true;
}

void ReadInts(const JsonValue* v, int* out, int n) {
    if (!v || v->type != JsonValue::Array) return;
    for (int i = 0; i < n && static_cast<size_t>(i) < v->arrayValue.size(); ++i) {
        if (v->arrayValue[static_cast<size_t>(i)].type == JsonValue::Number) {
            out[i] = static_cast<int>(v->arrayValue[static_cast<size_t>(i)].numberValue);
        }
    }
}

// ---------------------------------------------------------------------------
// Every field below is per-frame or per-sheet and required to place the quad,
// so the whole parse must succeed before an atlas counts as usable.
// ---------------------------------------------------------------------------

bool ParseManifest(const std::string& text, Atlas& out, std::string& error) {
    JsonParser parser(text);
    const JsonValue root = parser.parse();
    if (!parser.ok()) {
        error = parser.error();
        return false;
    }
    if (root.type != JsonValue::Object) {
        error = "manifest root is not an object";
        return false;
    }

    const JsonValue* cell = root.find("cell");
    if (!cell || cell->type != JsonValue::Array || cell->arrayValue.size() < 2) {
        error = "manifest has no cell size";
        return false;
    }
    out.cellW = static_cast<int>(cell->arrayValue[0].numberValue);
    out.cellH = static_cast<int>(cell->arrayValue[1].numberValue);
    // The atlas PNG dimensions.  `sheet_size` is the RETAIL sheet (512x1024 for
    // chr00); the atlas PNG the modder ships is `atlas_grid.size` (960x480),
    // and the src rects are in THAT space.  Keep both: the repack builds a
    // retail-order sheet sized `sheet_size` from pixels in atlas_grid.size.
    const JsonValue* grid = root.find("atlas_grid");
    const JsonValue* size = (grid && grid->type == JsonValue::Object)
        ? grid->find("size") : nullptr;
    if (size && size->type == JsonValue::Array && size->arrayValue.size() >= 2) {
        out.sheetW = static_cast<int>(size->arrayValue[0].numberValue);
        out.sheetH = static_cast<int>(size->arrayValue[1].numberValue);
    }
    const JsonValue* gridCell = (grid && grid->type == JsonValue::Object)
        ? grid->find("cell") : nullptr;
    if (gridCell && gridCell->type == JsonValue::Array
        && gridCell->arrayValue.size() >= 2) {
        out.gridCellW = static_cast<int>(gridCell->arrayValue[0].numberValue);
        out.gridCellH = static_cast<int>(gridCell->arrayValue[1].numberValue);
    }
    const JsonValue* sheet = root.find("sheet_size");
    if (sheet && sheet->type == JsonValue::Array && sheet->arrayValue.size() >= 2) {
        out.retailW = static_cast<int>(sheet->arrayValue[0].numberValue);
        out.retailH = static_cast<int>(sheet->arrayValue[1].numberValue);
        if (!out.sheetW || !out.sheetH) {
            out.sheetW = out.retailW;
            out.sheetH = out.retailH;
        }
    }
    // Optional: split the two horizontal facings across .idx columns 2 and 4
    // (see the hook in sprite_patch.cpp).  Off unless a manifest asks for it,
    // because many retail .idx files put a distinct diagonal animation in
    // column 2.
    out.sideSplit = root.boolean("side_split", false);

    const JsonValue* frames = root.find("frames");
    if (!frames || frames->type != JsonValue::Object) {
        error = "manifest has no frames";
        return false;
    }
    for (const auto& kv : frames->objectValue) {
        const int id = std::atoi(kv.first.c_str());
        const JsonValue& f = kv.second;
        Frame frame;
        frame.frame = id;
        ReadInts(f.find("atlas"), frame.atlas, 4);
        ReadInts(f.find("cell_offset"), frame.cellOffset, 2);
        frame.flip = f.boolean("flip", false);
        if (const JsonValue* frags = f.find("fragments");
            frags && frags->type == JsonValue::Array) {
            for (const JsonValue& frag : frags->arrayValue) {
                Fragment fr;
                fr.tile = static_cast<int>(frag.num("tile", 0));
                fr.part = static_cast<int>(frag.num("part", 0));
                ReadInts(frag.find("src"), fr.src, 4);
                ReadInts(frag.find("dst"), fr.dst, 4);
                frame.fragments.push_back(fr);
            }
        }
        out.frames[id] = std::move(frame);
    }

    // Optional per-frame art overrides, e.g.
    //   "frame_overrides": { "40": {"image": "chr00_run_right.png", "cell": 0} }
    // The frame keeps its retail fragments; only the pixels change.
    if (const JsonValue* ov = root.find("frame_overrides");
        ov && ov->type == JsonValue::Object) {
        for (const auto& kv : ov->objectValue) {
            const int id = std::atoi(kv.first.c_str());
            FrameOverride fo;
            fo.image = kv.second.string("image", "");
            fo.cell = static_cast<int>(kv.second.num("cell", 0));
            if (const JsonValue* key = kv.second.find("key");
                key && key->type == JsonValue::Array && key->arrayValue.size() >= 3) {
                fo.hasKey = true;
                for (int i = 0; i < 3; ++i) {
                    fo.key[i] = static_cast<int>(key->arrayValue[static_cast<size_t>(i)].numberValue);
                }
            }
            // Optional: inherit an existing frame's geometry (atlas rect,
            // cell offset, fragments).  This is how a modder adds a brand-new
            // frame id (e.g. 56) for the .idx to reference without hand-
            // writing the packing:  "56": {"image":"strip.png","cell":0,"like":40}
            const int like = static_cast<int>(kv.second.num("like", -1));
            if (like >= 0 && out.frames.find(id) == out.frames.end()) {
                auto src = out.frames.find(like);
                if (src != out.frames.end()) {
                    Frame frame = src->second;
                    frame.frame = id;
                    out.frames[id] = std::move(frame);
                }
            }
            if (!fo.image.empty() && fo.cell >= 0) out.overrides[id] = fo;
        }
    }

    // The `.idx` block table, verbatim.  The original converter already wrote
    // this from the retail idx; the runtime applies it in memory so a modder
    // never has to edit idx/recette.idx alongside the manifest.  Blocks are
    // positional: animations[i] is .idx block i, and each row is one data line
    // ([down, up, diag-down, diag-up, side, delay] in the file's column order).
    if (const JsonValue* anims = root.find("animations");
        anims && anims->type == JsonValue::Array) {
        for (const JsonValue& a : anims->arrayValue) {
            if (a.type != JsonValue::Object) continue;
            Animation anim;
            anim.name = a.string("name", "");
            const JsonValue* lines = a.find("lines");
            if (lines && lines->type == JsonValue::Array) {
                for (const JsonValue& row : lines->arrayValue) {
                    if (row.type != JsonValue::Array
                        || row.arrayValue.size() < 6) {
                        continue;
                    }
                    std::array<int, 6> v{};
                    for (int i = 0; i < 6; ++i) {
                        v[static_cast<size_t>(i)] =
                            static_cast<int>(row.arrayValue[static_cast<size_t>(i)]
                                                 .numberValue);
                    }
                    anim.lines.push_back(v);
                }
            }
            out.animations.push_back(std::move(anim));
        }
    }

    if (out.frames.empty()) {
        error = "manifest has no usable frames";
        return false;
    }
    out.valid = true;
    return true;
}

}  // namespace

std::map<int, std::shared_ptr<const Atlas>> g_cache;

const Atlas* AtlasForSlot(int slot) {
    if (slot < 0) return nullptr;

    // Fast path: already loaded (including a cached miss).
    {
        auto it = g_cache.find(slot);
        if (it != g_cache.end()) return it->second.get();
    }

    // The authoring surface is the overrides/chr pair; the mods/chr pair is
    // the shipped alternative (same files under the [Textures] OverrideDir,
    // so the whole atlas ships in one tree).
    struct Candidate { std::wstring prefix; const wchar_t* sub; };
    const Candidate candidates[] = {
        {rec2::ExeDir(), L"\\overrides\\chr\\chr%02d.json"},
        {rec2::ExeDir(), L"\\mods\\chr\\chr%02d.json"},
    };

    std::string text;
    for (const Candidate& c : candidates) {
        // MAX_PATH, not a short fixed buffer: the exe directory is part of this
        // and a deep mod folder (Documents\...\original) overruns 64 wchars,
        // which truncated the path and silently found no manifest.
        wchar_t buf[MAX_PATH];
        std::swprintf(buf, MAX_PATH, L"%ls%ls", c.prefix.c_str(), c.sub);
        std::wstring path(buf);
        // Patch in the slot number.
        const size_t pct = path.find(L"%02d");
        if (pct == std::wstring::npos) continue;
        wchar_t num[4];
        std::swprintf(num, 4, L"%02d", slot);
        path.replace(pct, 4, num);
        if (ReadTextFileUtf8(path, text)) break;
        text.clear();
    }
    if (text.empty()) {
        g_cache[slot] = nullptr;
        return nullptr;
    }

    auto atlas = std::make_shared<Atlas>();
    std::string error;
    if (!ParseManifest(text, *atlas, error)) {
        g_cache[slot] = nullptr;
        return nullptr;
    }
    g_cache[slot] = atlas;
    return atlas.get();
}

bool HasAtlas(int slot) { return AtlasForSlot(slot) != nullptr; }

bool LoadManifestFile(const std::wstring& path, Atlas& out, std::string& error) {
    std::string text;
    if (!ReadTextFileUtf8(path, text)) {
        error = "cannot read file";
        return false;
    }
    return ParseManifest(text, out, error);
}

void ClearCache() { g_cache.clear(); }

}  // namespace sprite
}  // namespace rec2
