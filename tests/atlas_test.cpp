// Phase 5 regression test: the character-atlas manifest loader.
//
// Exercises the exact manifest shape `tools/chr_unpack.py` emits (a hand-built
// fixture here, mirroring the real `chr00.json` field names) and checks the
// loader's frame/fragment extraction, the part/src/dst rects the emitter hook
// will consume, and the fallback-to-null path.

#include "../src/chr_atlas.h"
#include "../src/json_min.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <windows.h>

// The loader uses rec2::ExeDir() from config.cpp; provide a stub pointing at
// the test's working directory so the manifest files land next to the exe the
// loader looks in.
namespace rec2 {
const std::wstring& ExeDir() {
    static const std::wstring dir = L".";
    return dir;
}
}  // namespace rec2

#include "../src/chr_atlas.cpp"

namespace {

int g_failures = 0;

void Check(bool cond, const char* what) {
    if (cond) {
        std::printf("ok:   %s\n", what);
    } else {
        std::printf("FAIL: %s\n", what);
        ++g_failures;
    }
}

const char* kManifest = R"json({
  "sheet": "recette.bmp",
  "sheet_size": [512, 1024],
  "cell": [128, 128],
  "tile": 32,
  "side_split": true,
  "atlas_grid": {"cell": [96, 96], "cols": 10, "rows": 5, "size": [960, 480], "align": 16},
  "frames": {
    "16": {
      "atlas": [22, 7, 52, 82],
      "cell_offset": [41, 42],
      "size": [52, 82],
      "flip": false,
      "fragments": [
        {"tile": 96, "part": 4, "src": [0, 192, 32, 32], "dst": [0, 32, 32, 32]},
        {"tile": 97, "part": 5, "src": [32, 192, 32, 32], "dst": [32, 32, 32, 32]},
        {"tile": 98, "part": 6, "src": [64, 192, 32, 32], "dst": [64, 32, 32, 32]},
        {"tile": 99, "part": 8, "src": [96, 192, 32, 32], "dst": [0, 64, 32, 32]},
        {"tile": 100, "part": 9, "src": [128, 192, 32, 32], "dst": [32, 64, 32, 32]},
        {"tile": 101, "part": 10, "src": [160, 192, 32, 32], "dst": [64, 64, 32, 32]}
      ]
    },
    "17": {
      "atlas": [84, 7, 51, 83],
      "cell_offset": [41, 41],
      "size": [51, 83],
      "flip": true,
      "fragments": [
        {"tile": 96, "part": 4, "src": [0, 192, 32, 32], "dst": [0, 32, 32, 32]}
      ]
    }
  },
  "animations": [
    {"name": "\u5f85\u6a5f0\u4e0b", "name_en": "idle 0", "dirs": ["down"],
     "lines": [[16, 0, 8, 0, 8, 10], [17, 1, 9, 1, 9, 10]]}
  ],
  "frame_overrides": {
    "56": {"image": "strip.png", "cell": 0, "like": 16}
  }
})json";

}  // namespace

int main(int argc, char** argv) {
    // Build a chr00.json + empty png marker in the current dir so the loader's
    // exe-dir lookup finds it.  atlas_test runs from the build dir.
    {
        if (GetFileAttributesA("overrides") == INVALID_FILE_ATTRIBUTES) {
            CreateDirectoryA("overrides", nullptr);
        }
        if (GetFileAttributesA("overrides\\chr") == INVALID_FILE_ATTRIBUTES) {
            CreateDirectoryA("overrides\\chr", nullptr);
        }
        std::ofstream j("overrides\\chr\\chr00.json", std::ios::binary);
        j.write(kManifest, static_cast<std::streamsize>(std::strlen(kManifest)));
        j.close();
    }

    rec2::sprite::ClearCache();
    const rec2::sprite::Atlas* a = rec2::sprite::AtlasForSlot(0);
    Check(a != nullptr, "chr00 atlas loads");
    if (!a) return 1;

    Check(a->cellW == 128 && a->cellH == 128, "cell size 128x128");
    Check(a->sideSplit, "side_split opt-in parsed");
    Check(a->animations.size() == 1, "animations table parsed");
    if (a->animations.size() == 1) {
        const auto& anim = a->animations[0];
        Check(anim.lines.size() == 2, "animation has two lines");
        if (anim.lines.size() == 2) {
            Check(anim.lines[0][0] == 16 && anim.lines[0][4] == 8 &&
                  anim.lines[0][5] == 10,
                  "animation line 0 frame ids + delay");
            Check(anim.lines[1][0] == 17 && anim.lines[1][4] == 9,
                  "animation line 1 frame ids");
        }
    }
    Check(a->sheetW == 960 && a->sheetH == 480,
          "atlas dims come from atlas_grid.size (960x480), not retail sheet_size");
    Check(a->retailW == 512 && a->retailH == 1024,
          "retail sheet dims kept from sheet_size (512x1024)");
    Check(a->frames.size() == 3, "two frames + one like-derived frame parsed");

    const rec2::sprite::Frame* f16 = nullptr;
    {
        auto it = a->frames.find(16);
        if (it != a->frames.end()) f16 = &it->second;
    }
    Check(f16 != nullptr, "frame 16 present");
    if (f16) {
        Check(f16->atlas[0] == 22 && f16->atlas[1] == 7 &&
              f16->atlas[2] == 52 && f16->atlas[3] == 82,
              "frame 16 atlas rect");
        Check(f16->cellOffset[0] == 41 && f16->cellOffset[1] == 42,
              "frame 16 cell offset");
        Check(!f16->flip, "frame 16 flip false");
        Check(f16->fragments.size() == 6, "frame 16 has 6 fragments");
        if (f16->fragments.size() >= 3) {
            const rec2::sprite::Fragment& f0 = f16->fragments[0];
            const rec2::sprite::Fragment& f2 = f16->fragments[2];
            Check(f0.part == 4 && f0.tile == 96, "fragment 0 part/tile");
            Check(f0.src[0] == 0 && f0.src[1] == 192 && f0.src[2] == 32 &&
                  f0.src[3] == 32, "fragment 0 src rect");
            Check(f0.dst[0] == 0 && f0.dst[1] == 32 && f0.dst[2] == 32 &&
                  f0.dst[3] == 32, "fragment 0 dst rect");
            Check(f2.part == 6 && f2.tile == 98, "fragment 2 part/tile");
        }
    }

    const rec2::sprite::Frame* f17 = nullptr;
    {
        auto it = a->frames.find(17);
        if (it != a->frames.end()) f17 = &it->second;
    }
    Check(f17 != nullptr && f17->flip, "frame 17 present and mirrored");

    // "like" lets an override add a new frame id that reuses another frame's
    // geometry, so the .idx can point at an id retail never used.
    const rec2::sprite::Frame* f56 = nullptr;
    {
        auto it = a->frames.find(56);
        if (it != a->frames.end()) f56 = &it->second;
    }
    Check(f56 != nullptr, "like-derived frame 56 present");
    if (f56 && f16) {
        Check(f56->frame == 56, "like-derived frame keeps its own id");
        Check(f56->atlas[0] == f16->atlas[0] && f56->atlas[1] == f16->atlas[1] &&
              f56->atlas[2] == f16->atlas[2] && f56->atlas[3] == f16->atlas[3],
              "like-derived frame inherits atlas rect");
        Check(f56->cellOffset[0] == f16->cellOffset[0] &&
              f56->cellOffset[1] == f16->cellOffset[1],
              "like-derived frame inherits cell offset");
        Check(f56->fragments.size() == f16->fragments.size(),
              "like-derived frame inherits fragments");
    }
    Check(a->overrides.count(56) == 1 && a->overrides.at(56).cell == 0,
          "frame 56 override registered");

    // A slot with no pair must not crash and must return null.
    rec2::sprite::ClearCache();
    Check(rec2::sprite::AtlasForSlot(63) == nullptr, "empty slot returns null");

    // Bad JSON -> null, not a crash.
    {
        std::ofstream j("overrides\\chr\\chr01.json", std::ios::binary);
        j.write("{ not json", 10);
    }
    rec2::sprite::ClearCache();
    Check(rec2::sprite::AtlasForSlot(1) == nullptr, "bad manifest returns null");

    // Optional: parse a real chr_unpack.py manifest if one is available.
    if (argc > 1) {
        rec2::sprite::Atlas real;
        std::string err;
        std::wstring w;
        for (const char* p = argv[1]; p && *p; ++p) {
            w.push_back(static_cast<wchar_t>(static_cast<unsigned char>(*p)));
        }
        const bool ok = rec2::sprite::LoadManifestFile(w, real, err);
        Check(ok, "real manifest parses");
        if (ok) {
            Check(real.frames.size() >= 40, "real manifest has many frames");
            std::printf("  real: frames=%zu cell=%dx%d atlas=%dx%d\n",
                        real.frames.size(), real.cellW, real.cellH,
                        real.sheetW, real.sheetH);
            auto it = real.frames.find(16);
            if (it != real.frames.end()) {
                const rec2::sprite::Frame& f = it->second;
                std::printf("  frame 16: atlas [%d,%d,%d,%d] offset [%d,%d] "
                            "frags=%zu\n", f.atlas[0], f.atlas[1], f.atlas[2],
                            f.atlas[3], f.cellOffset[0], f.cellOffset[1],
                            f.fragments.size());
            }
        }
    }

    std::printf(g_failures == 0 ? "atlas test passed\n" : "atlas test FAILED (%d)\n",
                g_failures);
    return g_failures == 0 ? 0 : 1;
}
