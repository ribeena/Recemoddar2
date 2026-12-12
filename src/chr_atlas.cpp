// Phase 5: character-sprite atlas overlay - manifest + sheet loader.
//
// Parses the manifest that `tools/chr_unpack.py --override/--atlas` writes:
//   {
//     "sheet": "recette.bmp", "sheet_size": [512, 1024], "cell": [128, 128],
//     "front_column": 1,
//     "frames": {
//       "16": { "frame": 16, "atlas": [x,y,w,h], "cell_offset": [cx,cy],
//               "size": [w,h], "flip": false,
//               "fragments": [ {"tile":96,"part":5,"src":[..],"dst":[..]}, ... ] }
//     },
//     "animations": [ ... ]   // not needed by the runtime draw path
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

// A valid path is `<exe>\overrides\chr\chr%02d.{png,json}` (authoring pair).
// The manifest names the sheet; the loader just needs the two files.
std::wstring SlotPath(int slot, const wchar_t* ext) {
    wchar_t buf[64];
    std::swprintf(buf, 64, L"\\overrides\\chr\\chr%02d.%s", slot, ext);
    return rec2::ExeDir() + buf;
}

// Read just the root "front_column" / "cell" hints? No: every field below is
// per-frame or per-sheet and required to place the quad, so the whole parse
// must succeed before an atlas counts as usable.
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
    const JsonValue* sheet = root.find("sheet_size");
    if (sheet && sheet->type == JsonValue::Array && sheet->arrayValue.size() >= 2) {
        out.sheetW = static_cast<int>(sheet->arrayValue[0].numberValue);
        out.sheetH = static_cast<int>(sheet->arrayValue[1].numberValue);
    }
    out.frontColumn = static_cast<int>(root.num("front_column", 0));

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

    const std::wstring jsonPath = SlotPath(slot, L"json");
    std::string text;
    std::wstring used = jsonPath;
    if (!ReadTextFileUtf8(jsonPath, text)) {
        // Fall back to the converted-atlas folder next to the exe.
        wchar_t buf[64];
        std::swprintf(buf, 64, L"%ls\\chr_atlas\\chr%02d.json",
                      rec2::ExeDir().c_str(), slot);
        used = buf;
        if (!ReadTextFileUtf8(buf, text)) {
            g_cache[slot] = nullptr;
            return nullptr;
        }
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
