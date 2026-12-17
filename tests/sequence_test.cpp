// Unit test for the frame-sequence matcher (src/sequence_match.h).
//
// The water animation asks the loader for bmp/umi/umi_00000..umi_00029. A mod
// can ship one sheet plus a *.sequence.json; the runtime must map each requested
// frame number to a grid cell. This exercises the pure mapping without a D3D
// device, so a bad pattern or grid order is caught before a game launch.

#include "sequence_match.h"

#include <cstdio>
#include <string>

namespace {

int g_failures = 0;

void Check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL %s\n", what);
        ++g_failures;
    }
}

void CheckInt(int actual, int expected, const char* what) {
    if (actual != expected) {
        std::printf("FAIL %s: got %d, want %d\n", what, actual, expected);
        ++g_failures;
    }
}

void TestNormalize() {
    using rec2::seq::NormalizeStem;
    Check(NormalizeStem("bmp/umi/umi_00007.bmp") == "bmp/umi/umi_00007",
          "normalize strips .bmp");
    Check(NormalizeStem("BMP\\Umi\\UMI_00007.BMP") == "bmp/umi/umi_00007",
          "normalize lower-cases and unifies slashes");
    Check(NormalizeStem("/bmp/umi/umi_00007.tga") == "bmp/umi/umi_00007",
          "normalize strips a leading slash and .tga");
    Check(NormalizeStem("bmp/item/item40.png") == "bmp/item/item40",
          "normalize keeps a non-frame name intact");
    Check(NormalizeStem("") == "", "normalize empty");
    Check(NormalizeStem(nullptr) == "", "normalize null");
}

void TestMatchPattern() {
    using rec2::seq::MatchPattern;
    const std::string p = "bmp/umi/umi_%05d";
    int frame = -1;

    Check(MatchPattern(p, "bmp/umi/umi_00000", frame), "match frame 0");
    CheckInt(frame, 0, "frame 0 value");

    Check(MatchPattern(p, "bmp/umi/umi_00029", frame), "match frame 29");
    CheckInt(frame, 29, "frame 29 value");

    // The field is a number, not a fixed width: a shorter run still matches.
    Check(MatchPattern(p, "bmp/umi/umi_7", frame), "match unpadded 7");
    CheckInt(frame, 7, "unpadded 7 value");

    // Out-of-range frames are rejected later by the rule's `frames` count.
    Check(MatchPattern(p, "bmp/umi/umi_00030", frame), "match 30 (range checked later)");
    CheckInt(frame, 30, "frame 30 value");

    Check(!MatchPattern(p, "bmp/umi/umi_", frame), "reject missing digits");
    Check(!MatchPattern(p, "bmp/umi/umi_alpha", frame), "reject non-numeric");
    Check(!MatchPattern(p, "bmp/umi/umi_00007_2x", frame), "reject trailing suffix");
    Check(!MatchPattern(p, "bmp/other/umi_00007", frame), "reject wrong directory");
    Check(!MatchPattern(p, "bmp/umi/umi_00007.extra", frame), "reject trailing text");

    // A plain %d field and multiple numeric fields (the first is the frame).
    Check(MatchPattern("water_%d_px", "water_12_px", frame), "match plain %d");
    CheckInt(frame, 12, "plain %d value");
    Check(MatchPattern("w_%d_%d", "w_3_9", frame), "match two fields");
    CheckInt(frame, 3, "first field wins");
}

void TestFrameCell() {
    using rec2::seq::FrameCell;
    int col = -1, row = -1;
    const int cols = 6, rows = 5;

    // Row-major: 30 frames laid out 6 across, 5 down.
    Check(FrameCell(0, cols, rows, true, col, row), "row-major 0 in range");
    CheckInt(col, 0, "row-major 0 col"); CheckInt(row, 0, "row-major 0 row");
    Check(FrameCell(5, cols, rows, true, col, row), "row-major 5 in range");
    CheckInt(col, 5, "row-major 5 col"); CheckInt(row, 0, "row-major 5 row");
    Check(FrameCell(6, cols, rows, true, col, row), "row-major 6 in range");
    CheckInt(col, 0, "row-major 6 col"); CheckInt(row, 1, "row-major 6 row");
    Check(FrameCell(29, cols, rows, true, col, row), "row-major 29 in range");
    CheckInt(col, 5, "row-major 29 col"); CheckInt(row, 4, "row-major 29 row");
    Check(!FrameCell(30, cols, rows, true, col, row), "row-major 30 out of range");

    // Column-major: fill each column top to bottom.
    Check(FrameCell(0, cols, rows, false, col, row), "column-major 0 in range");
    CheckInt(col, 0, "column-major 0 col"); CheckInt(row, 0, "column-major 0 row");
    Check(FrameCell(5, cols, rows, false, col, row), "column-major 5 in range");
    CheckInt(col, 1, "column-major 5 col"); CheckInt(row, 0, "column-major 5 row");
    Check(FrameCell(29, cols, rows, false, col, row), "column-major 29 in range");
    CheckInt(col, 5, "column-major 29 col"); CheckInt(row, 4, "column-major 29 row");

    Check(!FrameCell(-1, cols, rows, true, col, row), "reject negative frame");
    Check(!FrameCell(0, 0, rows, true, col, row), "reject zero columns");
    Check(!FrameCell(0, cols, 0, true, col, row), "reject zero rows");
}

}  // namespace

int main() {
    TestNormalize();
    TestMatchPattern();
    TestFrameCell();
    if (g_failures) {
        std::printf("sequence_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("sequence_test: ok\n");
    return 0;
}
