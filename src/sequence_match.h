#pragma once

// Frame-sequence matching, shared by the texture seam and its unit test.
//
// A retail animation can be a numbered file series (the water layer is
// bmp/umi/umi_00000..umi_00029: `waterfile:` plus `wateranimnum:`). A mod may
// replace the series with one sheet, described by a `*.sequence.json`:
//
//   { "pattern": "bmp/umi/umi_%05d", "sheet": "umi_sheet.png",
//     "frames": 30, "grid": [6, 5] }
//
// `pattern` is the extensionless, slash-normalized asset stem with one
// printf-style decimal field for the frame. These helpers are deliberately
// dependency-free so they can be exercised without a D3D device.

#include <cctype>
#include <cstddef>
#include <cstdlib>
#include <string>

namespace rec2 {
namespace seq {

// Lower-case, slash-normalized asset path with an image extension removed.
inline std::string NormalizeStem(const char* gamePath) {
    std::string s;
    if (!gamePath) return s;
    for (const char* p = gamePath; *p; ++p) {
        char c = *p;
        if (c == '\\') c = '/';
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        s += c;
    }
    const size_t slash = s.find_last_of('/');
    const size_t dot = s.find_last_of('.');
    if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) {
        const std::string ext = s.substr(dot);
        if (ext == ".bmp" || ext == ".tga" || ext == ".t" || ext == ".png" ||
            ext == ".dds" || ext == ".jpg" || ext == ".jpeg") {
            s.erase(dot);
        }
    }
    while (!s.empty() && s.front() == '/') s.erase(s.begin());
    return s;
}

// Match one `%0Nd` field in `pattern` against `text`, returning the field value.
// Only the first numeric field is captured; further fields must match but are
// not interpreted. Both strings are expected to be lower-case.
inline bool MatchPattern(const std::string& pattern, const std::string& text,
                         int& frame) {
    size_t pi = 0, ti = 0;
    bool haveFrame = false;
    while (pi < pattern.size()) {
        if (pattern[pi] == '%') {
            size_t pj = pi + 1;
            while (pj < pattern.size() &&
                   (std::isdigit(static_cast<unsigned char>(pattern[pj])) ||
                    pattern[pj] == '-' || pattern[pj] == '+' ||
                    pattern[pj] == '.')) {
                ++pj;
            }
            if (pj >= pattern.size() ||
                (pattern[pj] != 'd' && pattern[pj] != 'i' && pattern[pj] != 'u')) {
                return false;
            }
            const size_t start = ti;
            while (ti < text.size() &&
                   std::isdigit(static_cast<unsigned char>(text[ti]))) {
                ++ti;
            }
            if (ti == start) return false;
            if (!haveFrame) {
                frame = std::atoi(text.substr(start, ti - start).c_str());
                haveFrame = true;
            }
            pi = pj + 1;
        } else {
            if (ti >= text.size() || pattern[pi] != text[ti]) return false;
            ++pi;
            ++ti;
        }
    }
    return haveFrame && ti == text.size();
}

// Grid cell for a frame index. Row-major (the default) fills left to right,
// top to bottom; column-major fills top to bottom, left to right.
inline bool FrameCell(int frame, int cols, int rows, bool rowMajor, int& col,
                      int& row) {
    if (frame < 0 || cols <= 0 || rows <= 0) return false;
    col = rowMajor ? (frame % cols) : (frame / rows);
    row = rowMajor ? (frame / cols) : (frame % rows);
    return col >= 0 && row >= 0 && col < cols && row < rows;
}

}  // namespace seq
}  // namespace rec2
