// Phase 3 texture pipeline.
//
// The retail loader is a thin wrapper: LoadImage (0x47193C) fills a small
// struct { IDirect3DTexture8* texture; int width; int height; int group; }
// and calls the statically-linked D3DXCreateTextureFromFileInMemoryEx at
// 0x4CD30E to decode the file at the caller's requested size.
//
// We never touch that struct. Instead:
//   * let the original load the retail texture exactly as before, then
//   * if a replacement file exists, decode it ourselves and create our own
//     IDirect3DTexture8 at the replacement's native size, and
//   * swap the texture at bind time by rewriting SetTexture's argument.
//
// UI_UV_Layout turns a source rectangle in texels into UVs by dividing by the
// ORIGINAL width/height. Because we leave those fields untouched, the same
// normalized UVs address the same fraction of our replacement at any
// resolution. No UV scaling and no dimension mutation are needed -- which is
// exactly what used to corrupt Recemoddar's image structs and exhaust memory.

#include "texture_patch.h"

#include "config.h"
#include "d3d8_min.h"
#include "json_min.h"
#include "log.h"
#include "proxy.h"
#include "runtime_patch.h"
#include "sequence_match.h"
#include "sprite_patch.h"

#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <cstdint>
#include <cstdlib>
#include <cctype>
#include <cstring>
#include <cwctype>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#pragma comment(lib, "windowscodecs.lib")

namespace rec2 {
namespace tex {

namespace {

// ---------------------------------------------------------------------------
// Retail addresses (retail 1.108, image base 0x400000, no ASLR).
// ---------------------------------------------------------------------------

constexpr uintptr_t kImageBase       = 0x400000;
constexpr uintptr_t kLoadImageVa     = 0x47193C;  // LoadImage
constexpr uintptr_t kLoadImageResume = 0x471945;  // after the 9-byte prologue
constexpr uintptr_t kLoadxFileImagesVa     = 0x471B24;  // LoadxFileImages
constexpr uintptr_t kLoadxFileImagesResume = 0x471B2D;  // after the 9-byte prologue
constexpr uintptr_t kReleaseGroupVa  = 0x471905;  // Texture_ReleaseGroup
constexpr uintptr_t kReleaseResume   = 0x47190B;  // after 'push esi; mov esi,..'
constexpr uintptr_t kSlotTableVa     = 0x73A97E8; // 200 texture slots
constexpr uintptr_t kSlotTableEndVa  = 0x73A9B08;
// The .x model loader keeps its textures in a separate registry: LoadxFileImages
// writes a bare IDirect3DTexture8* into `kXTextureTableVa + index * 4`, so those
// textures never appear in the image slots above.  Index 0..count-1 are live;
// the paths for the same indices sit at 0x73BE908 with stride 0x100.
constexpr uintptr_t kXTextureTableVa  = 0x73BE5E8;
constexpr uintptr_t kXTextureCountVa  = 0x73CB108;
constexpr uint32_t  kXTextureMaxCount = 200;
constexpr uintptr_t kDeviceGlobalVa  = 0x73DFCBC; // IDirect3DDevice8*

uintptr_t Va(uintptr_t va) { return patch::Base() + (va - kImageBase); }

// ---------------------------------------------------------------------------
// Device / texture COM calls, taken from the stock vtables.
// ---------------------------------------------------------------------------

using CreateTextureFn = HRESULT (WINAPI*)(void*, UINT, UINT, UINT, DWORD,
                                          DWORD, DWORD, void**);
using LockRectFn      = HRESULT (WINAPI*)(void*, UINT, LockedRect8*,
                                          const RECT*, DWORD);
using UnlockRectFn    = HRESULT (WINAPI*)(void*, UINT);
using ReleaseFn       = ULONG (WINAPI*)(void*);

constexpr int kTexSlotLockRect   = 16;
constexpr int kTexSlotUnlockRect = 17;
constexpr int kTexSlotRelease    = 2;

// ---------------------------------------------------------------------------
// Decoded image data.
// ---------------------------------------------------------------------------

struct Decoded {
    int width = 0;
    int height = 0;
    DWORD format = d3d8::kFmtA8R8G8B8;
    bool compressed = false;
    int blockBytes = 0;
    // Uncompressed: RGBA8, top-down, tight rows.
    // Compressed:   the top mip's blocks, tight block rows.
    std::vector<uint8_t> pixels;
};

// ---------------------------------------------------------------------------
// State.
// ---------------------------------------------------------------------------

using LoadImageFn       = void (__cdecl*)(int, void*, char*, int, int);
// LoadxFileImages(0x471B24) takes the texture out-slot first, then the path.
using LoadxFileImagesFn = void (__cdecl*)(void* outTexture, char* filename);
using ReleaseGroupFn    = void (__cdecl*)(int);

LoadImageFn       g_loadImage = nullptr;
LoadxFileImagesFn g_loadXFileImages = nullptr;
ReleaseGroupFn    g_releaseGroup = nullptr;

void* g_loadImageTarget = nullptr;   // data slot read by the FF 25 patch
void* g_loadXFileTarget = nullptr;
void* g_releaseTarget = nullptr;
void* g_loadResume = nullptr;
void* g_loadXFileResume = nullptr;
void* g_releaseResume = nullptr;

struct Override {
    void* texture = nullptr;         // our IDirect3DTexture8
    int width = 0;
    int height = 0;
    uint64_t born = 0;               // present index at creation
    int retailW = 0;                 // sheet the replacement stands in for
    int retailH = 0;
    std::wstring file;
    bool logged = false;             // first bind has been reported
};

struct GameImage {
    void* texture;
    int width;
    int height;
    int group;
};

std::unordered_map<void*, Override> g_map;   // original texture -> override
std::unordered_map<void*, FilterClass> g_class;  // texture pointer -> filter class
std::unordered_map<void*, std::string> g_paths;  // texture pointer -> LoadImage path
// Live replacement textures. Kept separately from g_map because callers ask
// "is this object ours?" for a pointer that may have been freed and reissued
// to a retail texture: g_map values alone would then misreport the newcomer.
std::unordered_set<void*> g_ours;
// One lookup result per game path. A sequence frame resolves to the sheet plus
// the frame's cell; everything else is a plain whole-file replacement.
struct LookupResult {
    std::wstring file;       // single image, or the sheet for a sequence
    int frame = -1;          // >= 0: index of the cell to crop from `file`
    int cols = 0;
    int rows = 0;
    int frames = 0;          // sequence length (0 for a plain image)
    bool rowMajor = true;    // sequence cell order
    std::string pattern;     // sequence asset pattern, e.g. "bmp/umi/umi_%05d"
};
std::unordered_map<std::string, LookupResult> g_lookup;  // game path -> source
// Sequence manifests, discovered next to the requested asset. Keyed by the
// lower-case asset directory ("bmp/umi"). Parsed once per directory.
struct SequenceRule {
    std::string pattern;     // lower-case asset stem with a %0Nd frame field
    std::wstring sheet;      // absolute path to the authored sheet
    int frames = 0;
    int cols = 0;
    int rows = 0;
    bool rowMajor = true;
};
std::unordered_map<std::wstring, std::vector<SequenceRule>> g_seqRules;
// Decoded sheets, so a 30-frame sequence decodes the sheet once, not 30 times.
std::unordered_map<std::wstring, std::shared_ptr<Decoded>> g_seqSheets;
// Live frame textures per sequence pattern. The engine creates all 30 water
// textures when it loads the stage; recording them here lets a model material
// (`[Models] AnimateMaterials`) show the same animation on replacement
// geometry, which the engine does not draw itself. Entries are dropped with
// their texture in DropOverride.
std::unordered_map<std::string, std::vector<void*>> g_seqFrames;
FilterClass g_boundClass = FilterClass::Other;  // class of stage-0 bound texture
void* g_boundTexture = nullptr;  // final stage-0 texture (after shims/overrides)
CRITICAL_SECTION g_cs;
bool g_csInit = false;
bool g_installed = false;
uint64_t g_present = 0;
Stats g_stats;

// ---------------------------------------------------------------------------
// Small helpers.
// ---------------------------------------------------------------------------

std::wstring AnsiToWide(const char* s) {
    if (!s || !*s) return std::wstring();
    const int n = MultiByteToWideChar(CP_ACP, 0, s, -1, nullptr, 0);
    if (n <= 1) return std::wstring();
    std::wstring w(static_cast<size_t>(n - 1), L'\0');
    MultiByteToWideChar(CP_ACP, 0, s, -1, &w[0], n);
    return w;
}

std::string WideToAnsi(const std::wstring& s) {
    if (s.empty()) return std::string();
    const int n = WideCharToMultiByte(CP_ACP, 0, s.c_str(), -1, nullptr, 0,
                                      nullptr, nullptr);
    if (n <= 1) return std::string();
    std::string a(static_cast<size_t>(n - 1), '\0');
    WideCharToMultiByte(CP_ACP, 0, s.c_str(), -1, &a[0], n, nullptr, nullptr);
    return a;
}

std::wstring Lower(std::wstring s) {
    for (wchar_t& c : s) c = static_cast<wchar_t>(towlower(c));
    return s;
}

bool FileExists(const std::wstring& path) {
    const DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

bool ReadFileBytes(const std::wstring& path, std::vector<uint8_t>& out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER size = {};
    if (!GetFileSizeEx(h, &size) || size.QuadPart <= 0 ||
        size.QuadPart > (256ll * 1024 * 1024)) {
        CloseHandle(h);
        return false;
    }

    out.resize(static_cast<size_t>(size.QuadPart));
    DWORD read = 0;
    const bool ok = ReadFile(h, out.data(), static_cast<DWORD>(out.size()),
                             &read, nullptr) && read == out.size();
    CloseHandle(h);
    if (!ok) out.clear();
    return ok;
}

void ReleaseTexture(void* texture) {
    if (!texture) return;
    void** vt = *reinterpret_cast<void***>(texture);
    if (!vt || !vt[kTexSlotRelease]) return;
    reinterpret_cast<ReleaseFn>(vt[kTexSlotRelease])(texture);
}

// ---------------------------------------------------------------------------
// Decoders. All produce RGBA8 (uncompressed) or raw blocks (DXT).
// ---------------------------------------------------------------------------

bool DecodeWic(const uint8_t* data, size_t size, Decoded& out) {
    using Microsoft::WRL::ComPtr;

    // The loader runs on the game's worker thread; make sure it has an
    // apartment. RPC_E_CHANGED_MODE means it already has one, which is fine.
    struct Apartment {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        ~Apartment() { if (SUCCEEDED(hr)) CoUninitialize(); }
    } apartment;
    (void)apartment;

    ComPtr<IWICImagingFactory> factory;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                  CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(factory.GetAddressOf()));
    if (FAILED(hr)) return false;

    ComPtr<IWICStream> stream;
    if (FAILED(factory->CreateStream(stream.GetAddressOf()))) return false;
    if (FAILED(stream->InitializeFromMemory(const_cast<uint8_t*>(data),
                                            static_cast<DWORD>(size)))) {
        return false;
    }

    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(factory->CreateDecoderFromStream(stream.Get(), nullptr,
                                                WICDecodeMetadataCacheOnLoad,
                                                decoder.GetAddressOf()))) {
        return false;
    }

    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, frame.GetAddressOf()))) return false;

    ComPtr<IWICFormatConverter> converter;
    if (FAILED(factory->CreateFormatConverter(converter.GetAddressOf()))) return false;
    if (FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppRGBA,
                                     WICBitmapDitherTypeNone, nullptr, 0.0f,
                                     WICBitmapPaletteTypeCustom))) {
        return false;
    }

    UINT w = 0, h = 0;
    if (FAILED(converter->GetSize(&w, &h)) || !w || !h) return false;
    if (w > 16384 || h > 16384 ||
        static_cast<uint64_t>(w) * h > (64ull * 1024 * 1024)) {
        return false;
    }

    out.width = static_cast<int>(w);
    out.height = static_cast<int>(h);
    out.format = d3d8::kFmtA8R8G8B8;
    out.compressed = false;
    out.pixels.resize(static_cast<size_t>(w) * h * 4);
    return SUCCEEDED(converter->CopyPixels(nullptr, w * 4,
                                           static_cast<UINT>(out.pixels.size()),
                                           out.pixels.data()));
}

// TGA header shape check (no magic number).
bool LooksLikeTga(const uint8_t* data, size_t size) {
    if (!data || size < 18) return false;
    const uint8_t map_type   = data[1];
    const uint8_t image_type = data[2];
    const uint8_t bpp        = data[16];
    if (map_type != 0) return false;
    if (image_type != 2 && image_type != 10) return false;
    if (bpp != 24 && bpp != 32) return false;
    const uint16_t w = static_cast<uint16_t>(data[12] | (data[13] << 8));
    const uint16_t h = static_cast<uint16_t>(data[14] | (data[15] << 8));
    if (!w || !h) return false;
    return static_cast<uint32_t>(w) * h <= 16u * 1024u * 1024u;
}

bool DecodeTga(const uint8_t* data, size_t size, Decoded& out) {
    if (!LooksLikeTga(data, size)) return false;

    const uint8_t  id_length  = data[0];
    const uint8_t  image_type = data[2];
    const uint16_t w = static_cast<uint16_t>(data[12] | (data[13] << 8));
    const uint16_t h = static_cast<uint16_t>(data[14] | (data[15] << 8));
    const uint8_t  bpp = data[16];
    const uint8_t  descriptor = data[17];

    const bool rle = (image_type == 10);
    const int  pixel_bytes = bpp / 8;
    const bool top_down = (descriptor & 0x20) != 0;
    const bool right_to_left = (descriptor & 0x10) != 0;

    size_t pos = 18 + id_length;
    const size_t pixel_count = static_cast<size_t>(w) * h;
    std::vector<uint8_t> src(pixel_count * static_cast<size_t>(pixel_bytes));

    if (!rle) {
        if (pos + src.size() > size) return false;
        std::memcpy(src.data(), data + pos, src.size());
    } else {
        size_t written = 0;
        while (written < src.size()) {
            if (pos >= size) return false;
            const uint8_t header = data[pos++];
            const size_t count = static_cast<size_t>(header & 0x7F) + 1;
            if (header & 0x80) {
                if (pos + static_cast<size_t>(pixel_bytes) > size) return false;
                const size_t bytes = count * static_cast<size_t>(pixel_bytes);
                if (written + bytes > src.size()) return false;
                for (size_t i = 0; i < count; ++i) {
                    std::memcpy(src.data() + written, data + pos,
                                static_cast<size_t>(pixel_bytes));
                    written += static_cast<size_t>(pixel_bytes);
                }
                pos += static_cast<size_t>(pixel_bytes);
            } else {
                const size_t bytes = count * static_cast<size_t>(pixel_bytes);
                if (pos + bytes > size || written + bytes > src.size()) return false;
                std::memcpy(src.data() + written, data + pos, bytes);
                written += bytes;
                pos += bytes;
            }
        }
    }

    out.width = static_cast<int>(w);
    out.height = static_cast<int>(h);
    out.format = d3d8::kFmtA8R8G8B8;
    out.compressed = false;
    out.pixels.assign(pixel_count * 4, 0xFF);

    for (int y = 0; y < static_cast<int>(h); ++y) {
        const int src_row = top_down ? y : (static_cast<int>(h) - 1 - y);
        for (int x = 0; x < static_cast<int>(w); ++x) {
            const int src_col = right_to_left ? (static_cast<int>(w) - 1 - x) : x;
            const size_t si = (static_cast<size_t>(src_row) * w + src_col) *
                              static_cast<size_t>(pixel_bytes);
            const size_t di = (static_cast<size_t>(y) * w + x) * 4;
            out.pixels[di + 0] = src[si + 2];  // BGR -> RGB
            out.pixels[di + 1] = src[si + 1];
            out.pixels[di + 2] = src[si + 0];
            out.pixels[di + 3] = (bpp == 32) ? src[si + 3] : 0xFF;
        }
    }
    return true;
}

uint8_t UnpackChannel(uint32_t v, uint32_t mask) {
    if (!mask) return 0xFF;
    int shift = 0;
    while (shift < 32 && ((mask >> shift) & 1u) == 0) ++shift;
    if (shift >= 32) return 0xFF;
    const uint32_t m = mask >> shift;
    const uint32_t value = (v & mask) >> shift;
    if (m == 0xFFu) return static_cast<uint8_t>(value);
    return static_cast<uint8_t>((value * 255u + m / 2u) / m);
}

// DDS: magic "DDS ", then a 124-byte header, then the top mip at +128.
bool DecodeDds(const uint8_t* data, size_t size, Decoded& out) {
    if (size < 128 || std::memcmp(data, "DDS ", 4) != 0) return false;

    const uint8_t* h = data + 4;
    auto u32 = [h](size_t off) -> uint32_t {
        uint32_t v = 0;
        std::memcpy(&v, h + off, 4);
        return v;
    };

    const uint32_t height   = u32(8);
    const uint32_t width    = u32(12);
    const uint32_t pfFlags  = u32(76);
    const uint32_t fourCC   = u32(80);
    const uint32_t rgbBits  = u32(84);
    const uint32_t rMask    = u32(88);
    const uint32_t gMask    = u32(92);
    const uint32_t bMask    = u32(96);
    const uint32_t aMask    = u32(100);

    if (!width || !height || width > 16384 || height > 16384) return false;
    if (static_cast<uint64_t>(width) * height > (64ull * 1024 * 1024)) return false;

    constexpr uint32_t kDdpfFourCC = 0x00000004u;
    constexpr uint32_t kDdpfRgb    = 0x00000040u;

    out.width = static_cast<int>(width);
    out.height = static_cast<int>(height);

    if (pfFlags & kDdpfFourCC) {
        int block_bytes = 0;
        DWORD format = 0;
        if (fourCC == d3d8::kFmtDxt1) {
            block_bytes = 8;
            format = d3d8::kFmtDxt1;
        } else if (fourCC == d3d8::kFmtDxt3) {
            block_bytes = 16;
            format = d3d8::kFmtDxt3;
        } else if (fourCC == d3d8::kFmtDxt5) {
            block_bytes = 16;
            format = d3d8::kFmtDxt5;
        } else {
            return false;  // DX10 and the like are out of scope
        }

        const size_t blocks_x = (width + 3) / 4;
        const size_t blocks_y = (height + 3) / 4;
        const size_t bytes = blocks_x * blocks_y * static_cast<size_t>(block_bytes);
        if (size < 128 + bytes) return false;

        out.format = format;
        out.compressed = true;
        out.blockBytes = block_bytes;
        out.pixels.assign(data + 128, data + 128 + bytes);
        return true;
    }

    if ((pfFlags & kDdpfRgb) && (rgbBits == 32 || rgbBits == 24)) {
        const uint32_t flags = u32(4);
        const uint32_t pitchOrLinear = u32(16);
        const size_t bytes_per_pixel = rgbBits / 8;
        const size_t tight_pitch = static_cast<size_t>(width) * bytes_per_pixel;
        // DDSD_PITCH (0x8) carries the source row pitch, which may be padded
        // up to a 4-byte boundary.
        const size_t src_pitch =
            ((flags & 0x8u) && pitchOrLinear >= tight_pitch)
                ? static_cast<size_t>(pitchOrLinear)
                : tight_pitch;
        if (size < 128 + src_pitch * (height - 1) + tight_pitch) return false;

        out.format = d3d8::kFmtA8R8G8B8;
        out.compressed = false;
        out.pixels.resize(static_cast<size_t>(width) * height * 4);

        const uint8_t* src = data + 128;
        for (uint32_t y = 0; y < height; ++y) {
            for (uint32_t x = 0; x < width; ++x) {
                uint32_t v = 0;
                std::memcpy(&v, src + y * src_pitch + x * bytes_per_pixel,
                            bytes_per_pixel);
                const size_t di = (static_cast<size_t>(y) * width + x) * 4;
                out.pixels[di + 0] = UnpackChannel(v, rMask);
                out.pixels[di + 1] = UnpackChannel(v, gMask);
                out.pixels[di + 2] = UnpackChannel(v, bMask);
                out.pixels[di + 3] = aMask ? UnpackChannel(v, aMask) : 0xFF;
            }
        }
        return true;
    }

    return false;
}

bool DecodeBytes(const std::string& extLower, const std::vector<uint8_t>& data,
                 Decoded& out) {
    if (data.size() >= 4 && std::memcmp(data.data(), "DDS ", 4) == 0) {
        return DecodeDds(data.data(), data.size(), out);
    }
    if (extLower == ".tga" && DecodeTga(data.data(), data.size(), out)) return true;
    if (DecodeWic(data.data(), data.size(), out)) return true;
    return DecodeTga(data.data(), data.size(), out);
}

// ---------------------------------------------------------------------------
// Green color key (retail BMP transparency).
// ---------------------------------------------------------------------------

// LoadImage (0x47193C) scans the first 256 bytes of the asset path for ".b" or
// ".B" (i.e. a .bmp) and, when found, passes ColorKey=0xFF00FF00 to D3DX. D3DX
// turns every pure-green pixel into alpha 0. A replacement PNG/TGA/DDS may
// still carry that green background, so reproduce the rule on our own decode.
bool PathUsesGreenKey(const char* path) {
    if (!path) return false;
    for (int i = 0; i < 255 && path[i]; ++i) {
        if (path[i] != '.') continue;
        const char next = path[i + 1];
        if (next == 'b' || next == 'B') return true;
    }
    return false;
}

// Exact match only, like the D3DX color key. Compressed replacements (DXT) are
// left untouched: keying them would require a decode/re-encode, so the log asks
// for an uncompressed format instead.
void ApplyGreenKey(Decoded& decoded) {
    if (decoded.compressed || decoded.pixels.empty()) return;
    for (size_t i = 0; i + 3 < decoded.pixels.size(); i += 4) {
        if (decoded.pixels[i + 0] == 0 &&
            decoded.pixels[i + 1] == 255 &&
            decoded.pixels[i + 2] == 0) {
            decoded.pixels[i + 3] = 0;
        }
    }
}

// ---------------------------------------------------------------------------
// Per-texture filtering class.
// ---------------------------------------------------------------------------

// Texture classes the filter overrides can target separately. This is a
// path-based split at the loader seam: it separates art classes that were all
// "3D" by FVF. Character sprites (bmp/chr, bmp/en) and item art (bmp/item) are
// flat billboards that look sharp with point sampling; xfile/xfile2 textures
// wrap real 3D meshes and usually want linear/aniso.
FilterClass ClassifyPath(const char* path) {
    if (!path || !*path) return FilterClass::Other;
    char p[256];
    int n = 0;
    for (; path[n] && n < 255; ++n) {
        char c = path[n];
        if (c == '\\') c = '/';
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        p[n] = c;
    }
    p[n] = 0;

    const auto has = [&p](const char* needle) {
        return std::strstr(p, needle) != nullptr;
    };
    if (has("bmp/chr/") || has("bmp/en/")) return FilterClass::Character;
    if (has("bmp/item/")) return FilterClass::Item;
    if (has("xfile/") || has("xfile2/")) return FilterClass::Mesh;
    return FilterClass::Other;
}

// ---------------------------------------------------------------------------
// Override lookup.
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Texture sequences.
//
// Some retail art is a numbered frame series rather than one image: the water
// animation asks LoadImage for bmp/umi/umi_00000..umi_00029 (stage `waterfile:`
// plus `wateranimnum:`), 30 separate 64x64 files. A mod can ship one authored
// sheet instead, described by a `*.sequence.json` beside it:
//
//   { "pattern": "bmp/umi/umi_%05d", "sheet": "umi_sheet.png",
//     "frames": 30, "grid": [6, 5] }
//
// `pattern` is the extensionless asset stem, with one printf-style decimal
// field for the frame index. `sheet` is relative to the manifest's directory;
// `grid` is [columns, rows] and defaults to row-major, `order: "column"` flips
// it. The loader crops each cell and builds the normal mip chain, so the game
// still receives 30 ordinary textures at the retail path. Matching lives in
// sequence_match.h so it can be unit-tested without a device.
// ---------------------------------------------------------------------------

// Parse every `*.sequence.json` in one directory (once) into the rule cache.
void LoadSequenceRules(const std::wstring& diskDir) {
    const std::wstring key = Lower(diskDir);
    {
        EnterCriticalSection(&g_cs);
        const bool known = g_seqRules.find(key) != g_seqRules.end();
        LeaveCriticalSection(&g_cs);
        if (known) return;
    }

    std::vector<SequenceRule> rules;
    WIN32_FIND_DATAW fd{};
    const std::wstring wildcard = diskDir + L"\\*.sequence.json";
    HANDLE h = FindFirstFileW(wildcard.c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        int scanned = 0;
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            if (++scanned > 64) break;
            const std::wstring path = diskDir + L"\\" + fd.cFileName;
            std::vector<uint8_t> bytes;
            if (!ReadFileBytes(path, bytes)) continue;
            // Editors often save a UTF-8 BOM; the parser is strict.
            size_t start = 0;
            if (bytes.size() >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB &&
                bytes[2] == 0xBF) {
                start = 3;
            }
            JsonParser parser(std::string(bytes.begin() + start, bytes.end()));
            const JsonValue root = parser.parse();
            if (!parser.ok() || root.type != JsonValue::Object) {
                LogAt(0, "sequence: %ls: %s", path.c_str(), parser.error().c_str());
                continue;
            }

            SequenceRule rule;
            rule.pattern = root.string("pattern");
            for (char& c : rule.pattern) {
                if (c == '\\') c = '/';
                if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            }
            const std::string sheet = root.string("sheet");
            rule.frames = static_cast<int>(root.num("frames", 0));
            const JsonValue* grid = root.find("grid");
            if (grid && grid->type == JsonValue::Array &&
                grid->arrayValue.size() >= 2) {
                rule.cols = static_cast<int>(grid->arrayValue[0].numberValue);
                rule.rows = static_cast<int>(grid->arrayValue[1].numberValue);
            }
            const std::string order = root.string("order", "row");
            rule.rowMajor = order != "column" && order != "col";

            if (rule.pattern.empty() || sheet.empty() || rule.frames <= 0 ||
                rule.cols <= 0 || rule.rows <= 0 ||
                rule.cols * rule.rows < rule.frames) {
                LogAt(0, "sequence: %ls: needs pattern, sheet, frames and grid "
                         "[cols,rows]", path.c_str());
                continue;
            }

            std::wstring sheetPath = AnsiToWide(sheet.c_str());
            for (wchar_t& c : sheetPath) if (c == L'/') c = L'\\';
            while (!sheetPath.empty() && sheetPath.front() == L'\\') {
                sheetPath.erase(sheetPath.begin());
            }
            sheetPath = diskDir + L"\\" + sheetPath;
            if (!FileExists(sheetPath)) {
                LogAt(0, "sequence: %ls: sheet %ls not found", path.c_str(),
                      sheetPath.c_str());
                continue;
            }
            rule.sheet = sheetPath;
            LogAt(1, "sequence: %ls: %s frames=%d grid=%dx%d%s", path.c_str(),
                  rule.pattern.c_str(), rule.frames, rule.cols, rule.rows,
                  rule.rowMajor ? "" : " column-major");
            rules.push_back(std::move(rule));
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }

    EnterCriticalSection(&g_cs);
    g_seqRules[key] = std::move(rules);
    LeaveCriticalSection(&g_cs);
}

// Resolve an asset stem through the sequence manifests in its directory.
bool MatchSequence(const std::string& stem, LookupResult& out) {
    const size_t slash = stem.find_last_of('/');
    const std::string assetDir = (slash == std::string::npos)
                                     ? std::string()
                                     : stem.substr(0, slash);
    std::wstring dir = AnsiToWide(assetDir.c_str());
    for (wchar_t& c : dir) if (c == L'/') c = L'\\';
    const std::wstring diskDir = ExeDir() + L"\\" + Cfg().textures.overrideDir +
                                 (dir.empty() ? L"" : L"\\" + dir);
    LoadSequenceRules(diskDir);

    const std::wstring key = Lower(diskDir);
    EnterCriticalSection(&g_cs);
    auto it = g_seqRules.find(key);
    if (it != g_seqRules.end()) {
        for (const SequenceRule& rule : it->second) {
            int frame = -1;
            if (!seq::MatchPattern(rule.pattern, stem, frame)) continue;
            if (frame < 0 || frame >= rule.frames) continue;
            out.file = rule.sheet;
            out.frame = frame;
            out.cols = rule.cols;
            out.rows = rule.rows;
            out.frames = rule.frames;
            out.rowMajor = rule.rowMajor;
            out.pattern = rule.pattern;
            LeaveCriticalSection(&g_cs);
            return true;
        }
    }
    LeaveCriticalSection(&g_cs);
    return false;
}

// Decode a sequence sheet once and keep it; frame loads crop from the cache.
std::shared_ptr<Decoded> GetSequenceSheet(const std::wstring& path) {
    {
        EnterCriticalSection(&g_cs);
        auto it = g_seqSheets.find(path);
        if (it != g_seqSheets.end()) {
            auto sheet = it->second;
            LeaveCriticalSection(&g_cs);
            return sheet;
        }
        LeaveCriticalSection(&g_cs);
    }

    std::vector<uint8_t> bytes;
    if (!ReadFileBytes(path, bytes)) return nullptr;
    std::wstring ext = path;
    const size_t dot = ext.find_last_of(L'.');
    ext = (dot == std::wstring::npos) ? std::wstring() : Lower(ext.substr(dot));
    auto sheet = std::make_shared<Decoded>();
    if (!DecodeBytes(WideToAnsi(ext), bytes, *sheet)) return nullptr;

    EnterCriticalSection(&g_cs);
    if (g_seqSheets.size() > 32) g_seqSheets.clear();
    g_seqSheets[path] = sheet;
    LeaveCriticalSection(&g_cs);
    return sheet;
}

// Copy one grid cell out of a decoded sheet. Sequence sheets are uncompressed
// (PNG/TGA/BMP); a DDS sheet would need block-aware cropping.
bool CropFrame(const Decoded& sheet, const LookupResult& r, Decoded& out) {
    if (sheet.compressed) return false;
    const int cw = sheet.width / r.cols;
    const int ch = sheet.height / r.rows;
    if (cw <= 0 || ch <= 0) return false;
    int col = 0, row = 0;
    if (!seq::FrameCell(r.frame, r.cols, r.rows, r.rowMajor, col, row)) return false;

    const int x0 = col * cw;
    const int y0 = row * ch;
    out.width = cw;
    out.height = ch;
    out.format = sheet.format;
    out.compressed = false;
    out.blockBytes = 0;
    out.pixels.resize(static_cast<size_t>(cw) * ch * 4);
    for (int y = 0; y < ch; ++y) {
        const uint8_t* src =
            sheet.pixels.data() + (static_cast<size_t>(y0 + y) * sheet.width + x0) * 4;
        std::memcpy(out.pixels.data() + static_cast<size_t>(y) * cw * 4, src,
                    static_cast<size_t>(cw) * 4);
    }
    return true;
}

bool FindOverride(const char* gamePath, LookupResult& out) {
    out = LookupResult();
    if (!gamePath || !*gamePath) return false;

    // Cache positive and negative lookups: the same asset is loaded on every
    // screen transition.
    {
        EnterCriticalSection(&g_cs);
        auto it = g_lookup.find(gamePath);
        if (it != g_lookup.end()) {
            out = it->second;
            LeaveCriticalSection(&g_cs);
            return !out.file.empty();
        }
        LeaveCriticalSection(&g_cs);
    }

    std::wstring rel = AnsiToWide(gamePath);
    for (wchar_t& c : rel) if (c == L'/') c = L'\\';
    while (!rel.empty() && (rel.front() == L'\\' || rel.front() == L'/')) {
        rel.erase(rel.begin());
    }

    const std::wstring base =
        ExeDir() + L"\\" + Cfg().textures.overrideDir + L"\\" + rel;

    size_t dot = base.find_last_of(L'.');
    const size_t slash = base.find_last_of(L"\\/");
    std::wstring stem = base;
    std::wstring ext;
    if (dot != std::wstring::npos && (slash == std::wstring::npos || dot > slash)) {
        stem = base.substr(0, dot);
        ext = base.substr(dot);
    }

    // Prefer the richest container first and the retail .bmp last: mods that
    // keep a .bmp next to newer .png/.dds art are usually holding an extracted
    // retail copy, and picking it hides the real replacement.
    std::vector<std::wstring> exts;
    for (const wchar_t* e : {L".dds", L".png", L".tga", L".bmp"}) {
        if (Lower(e) != Lower(ext)) exts.push_back(e);
    }
    if (!ext.empty()) exts.push_back(ext);

    auto tryPath = [&](const std::wstring& p) -> bool {
        if (FileExists(p)) { out.file = p; return true; }
        return false;
    };

    // Highest-resolution conventions first (Recemoddar-compatible), then the
    // same-size file under any supported extension.
    bool chosen = false;
    for (const wchar_t* suffix : {L"_4x", L"_2x"}) {
        for (const std::wstring& e : exts) {
            if (tryPath(stem + suffix + e)) { chosen = true; break; }
        }
        if (chosen) break;
    }
    if (!chosen) {
        for (const std::wstring& e : exts) {
            if (tryPath(stem + e)) { chosen = true; break; }
        }
    }

    // A numbered frame series resolves to one authored sheet when the direct
    // files are absent. The cache above keeps the frame->cell mapping stable.
    if (out.file.empty()) {
        const std::string norm = seq::NormalizeStem(gamePath);
        MatchSequence(norm, out);
    }

    {
        EnterCriticalSection(&g_cs);
        g_lookup[gamePath] = out;
        LeaveCriticalSection(&g_cs);
    }
    return !out.file.empty();
}

// ---------------------------------------------------------------------------
// Texture creation.
// ---------------------------------------------------------------------------

void* GameDevice() {
    void* device = Device();
    if (device) return device;
    return *reinterpret_cast<void**>(Va(kDeviceGlobalVa));
}

// Retail textures are created with a full mip chain: the engine's own image
// loader asks for log2(max(w,h)) + 1 levels (9 for a 256x256 dungeon tile).
// A replacement with level 0 only is sampled at full resolution however far
// away the surface is, which shimmers and thrashes the texture cache on the
// 1024x1024 and larger mod art.  Build the same chain; a box filter preserves
// mean brightness, so this changes sampling, not colour.
int MipCount(int width, int height) {
    int levels = 1;
    int m = width > height ? width : height;
    while (m > 1) {
        m >>= 1;
        ++levels;
    }
    return levels;
}

std::vector<uint8_t> DownsampleHalf(const std::vector<uint8_t>& src, int width,
                                    int height, int* outWidth, int* outHeight) {
    const int w = width > 1 ? width / 2 : 1;
    const int h = height > 1 ? height / 2 : 1;
    std::vector<uint8_t> dst(static_cast<size_t>(w) * h * 4);
    for (int y = 0; y < h; ++y) {
        const int y0 = (y * 2 < height) ? y * 2 : height - 1;
        const int y1 = (y * 2 + 1 < height) ? y * 2 + 1 : height - 1;
        for (int x = 0; x < w; ++x) {
            const int x0 = (x * 2 < width) ? x * 2 : width - 1;
            const int x1 = (x * 2 + 1 < width) ? x * 2 + 1 : width - 1;
            const uint8_t* p00 = &src[(static_cast<size_t>(y0) * width + x0) * 4];
            const uint8_t* p01 = &src[(static_cast<size_t>(y0) * width + x1) * 4];
            const uint8_t* p10 = &src[(static_cast<size_t>(y1) * width + x0) * 4];
            const uint8_t* p11 = &src[(static_cast<size_t>(y1) * width + x1) * 4];
            uint8_t* d = &dst[(static_cast<size_t>(y) * w + x) * 4];
            for (int c = 0; c < 4; ++c) {
                d[c] = static_cast<uint8_t>(
                    (p00[c] + p01[c] + p10[c] + p11[c] + 2) / 4);
            }
        }
    }
    *outWidth = w;
    *outHeight = h;
    return dst;
}

void* CreateTextureFromDecoded(void* device, const Decoded& d) {
    if (!device || d.width <= 0 || d.height <= 0) return nullptr;

    const int maxSize = Cfg().textures.maxSize;
    if (maxSize > 0 && (d.width > maxSize || d.height > maxSize)) {
        LogAt(0, "textures: replacement %dx%d exceeds MaxSize=%d; skipped",
              d.width, d.height, maxSize);
        return nullptr;
    }

    auto create = reinterpret_cast<CreateTextureFn>(RealDeviceSlot(20));
    if (!create) return nullptr;

    // Compressed art carries its own blocks for level 0 only, and encoding a
    // DXT chain here would need a compressor, so those stay single-level.
    const int levels = d.compressed ? 1 : MipCount(d.width, d.height);

    void* texture = nullptr;
    const HRESULT hr = create(device, static_cast<UINT>(d.width),
                              static_cast<UINT>(d.height),
                              static_cast<UINT>(levels), 0, d.format,
                              d3d8::kPoolManaged, &texture);
    if (FAILED(hr) || !texture) {
        LogAt(0, "textures: CreateTexture(%dx%d fmt=0x%08X levels=%d) failed 0x%08lX",
              d.width, d.height, d.format, levels,
              static_cast<unsigned long>(hr));
        return nullptr;
    }

    void** vt = *reinterpret_cast<void***>(texture);
    if (!vt || !vt[kTexSlotLockRect] || !vt[kTexSlotUnlockRect]) {
        ReleaseTexture(texture);
        return nullptr;
    }
    auto lock = reinterpret_cast<LockRectFn>(vt[kTexSlotLockRect]);
    auto unlock = reinterpret_cast<UnlockRectFn>(vt[kTexSlotUnlockRect]);

    // Upload an RGBA8 level, swizzling to the BGRA the format expects.
    const auto upload = [&](UINT index, const uint8_t* src, int w, int h) {
        LockedRect8 lr = {};
        if (FAILED(lock(texture, index, &lr, nullptr, 0))) return false;
        for (int y = 0; y < h; ++y) {
            uint8_t* dst = static_cast<uint8_t*>(lr.pBits) +
                           static_cast<size_t>(y) * lr.Pitch;
            const uint8_t* row = src + static_cast<size_t>(y) * w * 4;
            for (int x = 0; x < w; ++x) {
                dst[x * 4 + 0] = row[x * 4 + 2];  // B
                dst[x * 4 + 1] = row[x * 4 + 1];  // G
                dst[x * 4 + 2] = row[x * 4 + 0];  // R
                dst[x * 4 + 3] = row[x * 4 + 3];  // A
            }
        }
        unlock(texture, index);
        return true;
    };

    if (d.compressed) {
        LockedRect8 lr = {};
        if (FAILED(lock(texture, 0, &lr, nullptr, 0))) {
            LogAt(0, "textures: LockRect failed for %dx%d", d.width, d.height);
            ReleaseTexture(texture);
            return nullptr;
        }
        const int blocks_x = (d.width + 3) / 4;
        const int blocks_y = (d.height + 3) / 4;
        const size_t row_bytes = static_cast<size_t>(blocks_x) * d.blockBytes;
        for (int y = 0; y < blocks_y; ++y) {
            std::memcpy(static_cast<uint8_t*>(lr.pBits) +
                            static_cast<size_t>(y) * lr.Pitch,
                        d.pixels.data() + static_cast<size_t>(y) * row_bytes,
                        row_bytes);
        }
        unlock(texture, 0);
    } else {
        std::vector<uint8_t> level = d.pixels;
        int w = d.width;
        int h = d.height;
        for (UINT mip = 0; mip < static_cast<UINT>(levels); ++mip) {
            if (!upload(mip, level.data(), w, h)) {
                LogAt(0, "textures: LockRect failed for %dx%d level %u",
                      d.width, d.height, mip);
                ReleaseTexture(texture);
                return nullptr;
            }
            if (mip + 1 < static_cast<UINT>(levels)) {
                level = DownsampleHalf(level, w, h, &w, &h);
            }
        }
    }

    return texture;
}

// ---------------------------------------------------------------------------
// Hook bodies.
// ---------------------------------------------------------------------------

void DropOverride(void* originalTexture) {
    if (!originalTexture || !g_csInit) return;
    EnterCriticalSection(&g_cs);
    auto it = g_map.find(originalTexture);
    if (it != g_map.end()) {
        g_class.erase(it->second.texture);
        g_class.erase(originalTexture);
        g_paths.erase(it->second.texture);
        g_ours.erase(it->second.texture);
        for (auto& entry : g_seqFrames) {
            for (void*& frame : entry.second) {
                if (frame == it->second.texture) frame = nullptr;
            }
        }
        ReleaseTexture(it->second.texture);
        g_map.erase(it);
        ++g_stats.released;
    }
    g_paths.erase(originalTexture);
    LeaveCriticalSection(&g_cs);
}

// Shared by the two loaders below: remember the retail path of `original` and,
// when the mods folder has a replacement, bind that instead.
void ApplyOverride(const char* path, void* previous, void* original,
                   int retailW, int retailH, bool greenKey) {
    if (!original) return;

    const FilterClass cls = ClassifyPath(path);

    // The struct was reloaded in place, or the address was reused by a new
    // texture: either way the old override is no longer reachable.
    if (previous && previous != original) DropOverride(previous);
    DropOverride(original);

    EnterCriticalSection(&g_cs);
    // `original` is a retail texture slot. If its address was previously used
    // by one of our replacements, that object has been freed and this load
    // owns the address now, so the replacement can no longer be live.
    g_ours.erase(original);
    g_class[original] = cls;
    if (path && *path) g_paths[original] = path;
    LeaveCriticalSection(&g_cs);

    if (!path || !*path) return;

    // Character sheets are tile-atlas art: the game indexes them with fixed
    // retail rectangles, so swapping in a whole different sheet just scrambles
    // every frame.  Phase 5 rebuilds those sheets from the sprite manifests;
    // never take a raw image override for one.
    {
        char low[256];
        int n = 0;
        for (; path[n] && n < 255; ++n) {
            char c = path[n];
            if (c == '\\') c = '/';
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            low[n] = c;
        }
        low[n] = 0;
        if (std::strstr(low, "bmp/chr/")) {
            LogAt(2, "textures: %s is a character sheet; using the sprite atlas",
                  path);
            return;
        }
    }

    LookupResult source;
    if (!FindOverride(path, source)) {
        LogAt(3, "textures: no override for %s", path);
        return;
    }
    ++g_stats.matched;

    Decoded decoded;
    if (source.frame >= 0) {
        // A numbered frame series resolved to one authored sheet: crop the
        // frame's cell from the shared decode, so the sheet is read once.
        auto sheet = GetSequenceSheet(source.file);
        if (!sheet || !CropFrame(*sheet, source, decoded)) {
            LogAt(0, "textures: %s: cannot crop frame %d from %ls", path,
                  source.frame, source.file.c_str());
            ++g_stats.failed;
            return;
        }
    } else {
        std::vector<uint8_t> bytes;
        if (!ReadFileBytes(source.file, bytes)) {
            LogAt(0, "textures: could not read %ls", source.file.c_str());
            ++g_stats.failed;
            return;
        }

        std::wstring ext = source.file;
        const size_t dot = ext.find_last_of(L'.');
        ext = (dot == std::wstring::npos) ? std::wstring() : Lower(ext.substr(dot));

        if (!DecodeBytes(WideToAnsi(ext), bytes, decoded)) {
            LogAt(0, "textures: unsupported image %ls", source.file.c_str());
            ++g_stats.failed;
            return;
        }
    }

    // Retail asks D3DX for a green color key on .bmp assets, and the .x loader
    // always does. Replacement art that still uses the green screen must get
    // the same treatment, otherwise it renders as a solid green panel.
    if (greenKey || PathUsesGreenKey(path)) {
        if (decoded.compressed) {
            LogAt(1, "textures: %s uses a green key but %ls is compressed; "
                     "green pixels will stay opaque (use a PNG with alpha)",
                  path, source.file.c_str());
        } else {
            ApplyGreenKey(decoded);
        }
    }

    void* ours = CreateTextureFromDecoded(GameDevice(), decoded);
    if (!ours) {
        LogAt(0, "textures: failed to create replacement for %s", path);
        ++g_stats.failed;
        return;
    }

    EnterCriticalSection(&g_cs);
    g_map[original] = Override{ours, decoded.width, decoded.height, g_present,
                               retailW, retailH, source.file};
    g_ours.insert(ours);
    g_class[ours] = cls;
    g_paths[ours] = path;
    if (source.frame >= 0 && !source.pattern.empty() && source.frames > 0) {
        auto& frames = g_seqFrames[source.pattern];
        if (frames.size() < static_cast<size_t>(source.frames)) {
            frames.resize(static_cast<size_t>(source.frames), nullptr);
        }
        if (source.frame < source.frames) frames[source.frame] = ours;
    }
    LeaveCriticalSection(&g_cs);

    ++g_stats.replaced;
    const int mips = decoded.compressed ? 1 : MipCount(decoded.width, decoded.height);
    if (source.frame >= 0) {
        LogAt(1, "textures: %s -> %ls frame %d/%dx%d (%dx%d, %d mip(s)) ours=%p",
              path, source.file.c_str(), source.frame, source.cols, source.rows,
              decoded.width, decoded.height, mips, ours);
    } else {
        LogAt(1, "textures: %s -> %ls (%dx%d, %d mip(s), retail %dx%d) ours=%p",
              path, source.file.c_str(), decoded.width, decoded.height, mips,
              retailW, retailH, ours);
    }
}

// LoadxFileImages (0x471B24): every texture referenced by a retail .x mesh.
// The shop preloads its xfile art through LoadImage, but dungeons load it here,
// from inside the mesh, with the path kept only in a local buffer.  There is no
// registry to hook, so we take the path straight from the argument and the
// finished texture from the caller's out-parameter: both are known the moment
// the original returns.
void __cdecl Hook_LoadxFileImages(void* outTexture, char* filename) {
    const std::string path =
        (filename && *filename) ? std::string(filename) : std::string();
    void* previous =
        outTexture ? *reinterpret_cast<void**>(outTexture) : nullptr;

    if (g_loadXFileImages) g_loadXFileImages(outTexture, filename);

    if (!outTexture || path.empty()) return;
    void* original = *reinterpret_cast<void**>(outTexture);
    if (!original) return;

    ++g_stats.loaded;
    LogAt(2, "textures: LoadxFileImages %s -> %p", path.c_str(), original);

    // The loader is handed a .t name, rewrites the caller's buffer to .bmp for
    // the archive lookup, and always colour-keys green.
    ApplyOverride(path.c_str(), previous, original, 0, 0, true);
}

void __cdecl Hook_LoadImage(int group, void* image, char* path, int width,
                            int height) {
    void* previous = image ? *reinterpret_cast<void**>(image) : nullptr;

    LogAt(2, "textures: LoadImage %s (%dx%d, group %d)",
          path ? path : "?", width, height, group);

    if (g_loadImage) g_loadImage(group, image, path, width, height);

    ++g_stats.loaded;
    if (!image) return;
    void* original = *reinterpret_cast<void**>(image);

    ApplyOverride(path, previous, original, width, height, false);
}

void __cdecl Hook_ReleaseGroup(int group) {
    // Release our overrides for this screen's textures before the original
    // clears the slots (which would lose the keys).
    if (g_csInit) {
        auto** slot = reinterpret_cast<void**>(Va(kSlotTableVa));
        auto** end = reinterpret_cast<void**>(Va(kSlotTableEndVa));
        EnterCriticalSection(&g_cs);
        for (; slot < end; ++slot) {
            auto* image = reinterpret_cast<GameImage*>(*slot);
            if (!image || image->group != group) continue;
            auto it = g_map.find(image->texture);
            if (it != g_map.end()) {
                g_class.erase(it->second.texture);
                g_paths.erase(it->second.texture);
                g_ours.erase(it->second.texture);
                ReleaseTexture(it->second.texture);
                g_map.erase(it);
                ++g_stats.released;
            }
            g_class.erase(image->texture);
            g_paths.erase(image->texture);
        }
        LeaveCriticalSection(&g_cs);
    }
    if (g_releaseGroup) g_releaseGroup(group);
}

// ---------------------------------------------------------------------------
// Inline hook plumbing.
// ---------------------------------------------------------------------------

// FF 25 <abs32>: jmp dword ptr [absolute slot]. The operand is the address of a
// pointer variable, so the target may live anywhere in the 32-bit address
// space (unlike a rel32 jmp).
void EmitIndirectJmp(uint8_t* p, void** slot) {
    p[0] = 0xFF;
    p[1] = 0x25;
    const uint32_t addr = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(slot));
    std::memcpy(p + 2, &addr, 4);
}

bool InstallInline(uintptr_t runtimeVa, const uint8_t* prefix, size_t prefixLen,
                   size_t stolenLen, void** targetSlot, void** resumeSlot,
                   void** trampolineOut) {
    if (!prefix || prefixLen > stolenLen) return false;

    const uint8_t* original = reinterpret_cast<const uint8_t*>(runtimeVa);
    if (std::memcmp(original, prefix, prefixLen) != 0) {
        LogAt(0, "textures: patch mismatch at 0x%08X", static_cast<unsigned>(runtimeVa));
        return false;
    }

    // Trampoline: the stolen prologue, then jump to the instruction after it.
    auto* code = static_cast<uint8_t*>(VirtualAlloc(
        nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!code) {
        LogAt(0, "textures: VirtualAlloc(trampoline) failed: %lu", GetLastError());
        return false;
    }
    std::memcpy(code, original, stolenLen);
    EmitIndirectJmp(code + stolenLen, resumeSlot);

    // Patch site: absolute jump through our target slot, then filler.
    uint8_t replacement[16] = {};
    EmitIndirectJmp(replacement, targetSlot);
    for (size_t i = 6; i < stolenLen; ++i) replacement[i] = 0x90;

    if (!patch::Write(runtimeVa, replacement, stolenLen)) {
        VirtualFree(code, 0, MEM_RELEASE);
        return false;
    }

    *trampolineOut = code;
    return true;
}

} // namespace

bool Enabled() { return g_installed; }

const Stats& GetStats() { return g_stats; }

void* CreateTextureFromImage(const std::vector<uint8_t>& data,
                             const std::string& extension) {
    if (data.empty()) return nullptr;
    Decoded decoded;
    if (!DecodeBytes(extension, data, decoded)) return nullptr;
    return CreateTextureFromDecoded(GameDevice(), decoded);
}

void* CreateTextureFromFile(const std::wstring& path) {
    std::vector<uint8_t> bytes;
    if (!ReadFileBytes(path, bytes)) return nullptr;
    const size_t dot = path.find_last_of(L'.');
    const std::wstring ext = (dot == std::wstring::npos)
        ? std::wstring() : Lower(path.substr(dot));
    return CreateTextureFromImage(bytes, WideToAnsi(ext));
}

void* CreateTextureFromRgba(int width, int height, const uint8_t* rgba) {
    if (!rgba || width <= 0 || height <= 0) return nullptr;
    Decoded decoded;
    decoded.width = width;
    decoded.height = height;
    decoded.format = d3d8::kFmtA8R8G8B8;
    decoded.compressed = false;
    decoded.pixels.assign(rgba, rgba + static_cast<size_t>(width) * height * 4);
    return CreateTextureFromDecoded(GameDevice(), decoded);
}

bool DecodeImageFile(const std::wstring& path, int& width, int& height,
                     std::vector<uint8_t>& rgba) {
    std::vector<uint8_t> bytes;
    if (!ReadFileBytes(path, bytes)) return false;
    Decoded decoded;
    if (!DecodeBytes("", bytes, decoded)) return false;
    if (decoded.compressed) return false;  // atlas sheets are RGBA8
    width = decoded.width;
    height = decoded.height;
    rgba = std::move(decoded.pixels);
    return true;
}

void ReleaseOwnedTexture(void* texture) { ReleaseTexture(texture); }

bool Install() {
    if (g_installed) return true;
    if (!Cfg().textures.enable) {
        LogAt(1, "textures: disabled ([Textures] Enable=0)");
        return false;
    }
    if (!patch::KnownRetail()) {
        LogAt(0, "textures: not retail 1.108; texture hooks disabled");
        return false;
    }

    InitializeCriticalSection(&g_cs);
    g_csInit = true;

    g_loadImageTarget = reinterpret_cast<void*>(&Hook_LoadImage);
    g_loadXFileTarget = reinterpret_cast<void*>(&Hook_LoadxFileImages);
    g_releaseTarget = reinterpret_cast<void*>(&Hook_ReleaseGroup);
    g_loadResume = reinterpret_cast<void*>(Va(kLoadImageResume));
    g_loadXFileResume = reinterpret_cast<void*>(Va(kLoadxFileImagesResume));
    g_releaseResume = reinterpret_cast<void*>(Va(kReleaseResume));

    static const uint8_t kLoadHead[9] =
        {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0x04, 0x02, 0x00, 0x00};
    static const uint8_t kLoadXFileHead[9] =
        {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0x0C, 0x01, 0x00, 0x00};
    static const uint8_t kReleasePrefix[2] = {0x56, 0xBE};  // push esi; mov esi,..

    const bool loadOk = InstallInline(
        Va(kLoadImageVa), kLoadHead, sizeof(kLoadHead), sizeof(kLoadHead),
        &g_loadImageTarget, &g_loadResume, reinterpret_cast<void**>(&g_loadImage));

    const bool loadXFileOk = InstallInline(
        Va(kLoadxFileImagesVa), kLoadXFileHead, sizeof(kLoadXFileHead),
        sizeof(kLoadXFileHead),
        &g_loadXFileTarget, &g_loadXFileResume,
        reinterpret_cast<void**>(&g_loadXFileImages));

    const bool releaseOk = InstallInline(
        Va(kReleaseGroupVa), kReleasePrefix, sizeof(kReleasePrefix), 6,
        &g_releaseTarget, &g_releaseResume,
        reinterpret_cast<void**>(&g_releaseGroup));

    g_installed = loadOk && loadXFileOk && releaseOk;
    if (g_installed) {
        LogAt(1, "textures: LoadImage 0x%08X + LoadxFileImages 0x%08X + "
                 "ReleaseGroup 0x%08X hooked (overrides from %ls\\%ls)",
              static_cast<unsigned>(kLoadImageVa),
              static_cast<unsigned>(kLoadxFileImagesVa),
              static_cast<unsigned>(kReleaseGroupVa),
              ExeDir().c_str(), Cfg().textures.overrideDir.c_str());
    } else {
        LogAt(0, "textures: hook install failed (load=%d xfile=%d release=%d)",
              loadOk ? 1 : 0, loadXFileOk ? 1 : 0, releaseOk ? 1 : 0);
    }
    return g_installed;
}

std::string TexturePath(void* texture) {
    if (!texture || !g_csInit) return std::string();
    EnterCriticalSection(&g_cs);
    auto it = g_paths.find(texture);
    const std::string path = (it != g_paths.end()) ? it->second : std::string();
    LeaveCriticalSection(&g_cs);
    return path;
}

void BeforeSetTexture(DWORD* frame) {
    if (!frame) return;
    if (!g_csInit || !g_installed) {
        if (frame[2] == 0) g_boundClass = FilterClass::Other;
        return;
    }

    void* texture = reinterpret_cast<void*>(frame[3]);
    if (!texture) { g_boundClass = FilterClass::Other; return; }
    FilterClass cls = FilterClass::Other;

    {
        EnterCriticalSection(&g_cs);
        auto it = g_map.find(texture);
        if (it != g_map.end() && it->second.texture) {
            if (!it->second.logged) {
                it->second.logged = true;
                LogAt(1, "textures: bind %p -> %p (%ls)", texture,
                      it->second.texture, it->second.file.c_str());
            }
            texture = it->second.texture;
            frame[3] = reinterpret_cast<DWORD>(texture);
        }
        auto ct = g_class.find(texture);
        if (ct != g_class.end()) cls = ct->second;
        LeaveCriticalSection(&g_cs);
    }

    // Phase 5: when the texture being bound is a retail chrNN.bmp and that
    // slot has an atlas, bind the rebuilt retail-order sheet instead (the
    // atlas pixels in retail's own tile layout).  Keyed on the path, so it
    // works for every draw of that character without any code hook.
    {
        const std::string path = TexturePath(texture);
        const size_t slash = path.find_last_of("/\\");
        const std::string base =
            (slash == std::string::npos) ? path : path.substr(slash + 1);
        // "chrNN.bmp" -> NN.
        if (base.size() > 7 && base.compare(0, 3, "chr") == 0
            && base.compare(base.size() - 4, 4, ".bmp") == 0) {
            const int slot = std::atoi(base.c_str() + 3);
            if (void* sheet = sprite::SheetForChrTexture(slot)) {
                frame[3] = reinterpret_cast<DWORD>(sheet);
                texture = sheet;
                cls = FilterClass::Character;
            }
        }
    }

    if (frame[2] == 0) {
        g_boundClass = cls;
        g_boundTexture = texture;
    }
}

FilterClass BoundFilterClass() { return g_boundClass; }

void* BoundTexture() { return g_boundTexture; }

namespace {

// True when the engine still holds this texture in its 200-slot registry. A
// texture that has left the registry was released, possibly without going
// through Texture_ReleaseGroup (e.g. the back-buffer texture helper).
bool LiveInSlotTable(void* texture) {
    auto** slot = reinterpret_cast<void**>(Va(kSlotTableVa));
    auto** end = reinterpret_cast<void**>(Va(kSlotTableEndVa));
    for (; slot < end; ++slot) {
        auto* image = reinterpret_cast<GameImage*>(*slot);
        if (image && image->texture == texture) return true;
    }
    return false;
}

// True when the .x model loader still lists this texture in its own registry.
// Dungeon props live here and never enter the image slots above, so scanning
// only the image slots made the sweep below treat every dungeon override as
// dead and drop it about ten seconds after the scene loaded.
bool LiveInXTextureTable(void* texture) {
    auto** base = reinterpret_cast<void**>(Va(kXTextureTableVa));
    uint32_t count = *reinterpret_cast<uint32_t*>(Va(kXTextureCountVa));
    if (count > kXTextureMaxCount) count = kXTextureMaxCount;
    for (uint32_t i = 0; i < count; ++i) {
        if (base[i] == texture) return true;
    }
    return false;
}

// A Phase 3 override replaces the retail texture at bind time, so the device
// holds ours while the slot entry still points at the original. Overrides are
// released through g_map, so being a current value there is the liveness test.
bool LiveOverrideTexture(void* texture) {
    for (const auto& entry : g_map) {
        if (entry.second.texture == texture) return true;
    }
    return false;
}

} // namespace

bool IsLiveTexture(void* texture) {
    return texture && (LiveInSlotTable(texture) || LiveInXTextureTable(texture)
                       || LiveOverrideTexture(texture));
}

bool IsReplacementTexture(void* texture) {
    if (!texture || !g_csInit) return false;
    EnterCriticalSection(&g_cs);
    const bool ours = g_ours.find(texture) != g_ours.end();
    LeaveCriticalSection(&g_cs);
    return ours;
}

namespace {

std::string LowerAsciiHint(const wchar_t* hint) {
    if (!hint || !*hint) return std::string();
    std::string h = WideToAnsi(hint);
    for (char& c : h) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return h;
}

}  // namespace

int SequenceFrameCount(const wchar_t* hint) {
    if (!g_csInit) return 0;
    const std::string h = LowerAsciiHint(hint);
    int best = 0;
    EnterCriticalSection(&g_cs);
    for (const auto& entry : g_seqFrames) {
        if (!h.empty() && entry.first.find(h) == std::string::npos) continue;
        const int count = static_cast<int>(entry.second.size());
        if (count > best) best = count;
    }
    LeaveCriticalSection(&g_cs);
    return best;
}

void* SequenceFrameTexture(const wchar_t* hint, int frame) {
    if (!g_csInit || frame < 0) return nullptr;
    const std::string h = LowerAsciiHint(hint);
    void* out = nullptr;
    EnterCriticalSection(&g_cs);
    const std::vector<void*>* best = nullptr;
    for (const auto& entry : g_seqFrames) {
        if (!h.empty() && entry.first.find(h) == std::string::npos) continue;
        if (!best || entry.second.size() > best->size()) best = &entry.second;
    }
    if (best && static_cast<size_t>(frame) < best->size()) {
        void* texture = (*best)[static_cast<size_t>(frame)];
        if (texture && g_ours.find(texture) != g_ours.end()) out = texture;
    }
    LeaveCriticalSection(&g_cs);
    return out;
}

bool TextureSize(void* texture, int& width, int& height) {
    width = 0;
    height = 0;
    if (!texture) return false;

    // IDirect3DTexture8: GetLevelDesc is the 15th method (vtable index 14,
    // after the 11 IUnknown/Resource/BaseTexture entries).
    using GetLevelDescFn = HRESULT (STDMETHODCALLTYPE*)(void*, UINT,
                                                       SurfaceDesc8*);
    void** vt = *reinterpret_cast<void***>(texture);
    if (!vt || !vt[14]) return false;

    SurfaceDesc8 desc = {};
    const HRESULT hr = reinterpret_cast<GetLevelDescFn>(vt[14])(texture, 0, &desc);
    if (FAILED(hr) || !desc.Width || !desc.Height) return false;
    width = static_cast<int>(desc.Width);
    height = static_cast<int>(desc.Height);
    return true;
}

bool ReplacementRetailSize(void* texture, int& width, int& height) {
    width = 0;
    height = 0;
    if (!texture || !g_csInit) return false;
    EnterCriticalSection(&g_cs);
    bool found = false;
    for (const auto& entry : g_map) {
        if (entry.second.texture != texture) continue;
        width = entry.second.retailW;
        height = entry.second.retailH;
        found = width > 0 && height > 0;
        break;
    }
    LeaveCriticalSection(&g_cs);
    return found;
}

void OnPresent() {
    if (!g_installed || !g_csInit) return;
    ++g_present;
    if (g_present % 120 != 0) return;

    // Safety net for textures released outside Texture_ReleaseGroup. Only
    // entries older than 600 frames are considered, so a texture that is
    // still being registered cannot be swept out from under the loader.
    EnterCriticalSection(&g_cs);
    for (auto it = g_map.begin(); it != g_map.end();) {
        const bool live = LiveInSlotTable(it->first)
                          || LiveInXTextureTable(it->first);
        if (g_present > it->second.born + 600 && !live) {
            const auto path = g_paths.find(it->first);
            LogAt(1, "textures: dropped override for %s (%p, retail texture gone)",
                  path != g_paths.end() ? path->second.c_str() : "?", it->first);
            g_class.erase(it->second.texture);
            g_class.erase(it->first);
            g_paths.erase(it->second.texture);
            g_paths.erase(it->first);
            g_ours.erase(it->second.texture);
            ReleaseTexture(it->second.texture);
            it = g_map.erase(it);
            ++g_stats.swept;
        } else {
            ++it;
        }
    }
    LeaveCriticalSection(&g_cs);
}

} // namespace tex
} // namespace rec2
