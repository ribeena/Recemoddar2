// Recemoddar2 shader lab.
//
// A standalone window for iterating the ps_1_4 effects the mod will inject
// (glass/refraction, floor sheen, water, time-of-day grade) without launching
// Recettear.
//
// Why ps_1_4: Recettear is a D3D8 game, which caps at vs_1_1 / ps_1_1-1_4.
// D3D9 can create those same shader models, so the token stream and the
// instruction/texture-read budget are identical to what the device layer will
// run. Only the API wrapper differs.
//
// Why no D3DX: modern fxc.exe refuses ps_1_x, but d3dcompiler_47.dll still
// exports D3DAssemble, which accepts ps_1_4 text at runtime. That is what lets
// this tool hot-reload .psh files (F5) with no legacy SDK.
//
// Controls:
//   1-4 or Tab   glass / floor / water / tint
//   drag LMB     move the active quad
//   wheel        distortion (glass) or reflection strength (floor, water)
//   M            toggle the reflection mask
//   N            cycle the time-of-day preset (tint)
//   Space        pause the clock
//   R            reset the quad
//   F5           reload shaders
//   F12          capture shot_<variant>.bmp
//   Esc          quit
//
// Selftest:
//   shaderlab.exe --selftest [outdir]
// renders each variant, writes <variant>.bmp plus backdrop.bmp, and exits.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d9.h>
#include <windowsx.h>
#include <wincodec.h>
#include <cstdio>
#include <cstdarg>
#include <cstdint>
#include <cstring>
#include <cctype>
#include <cmath>
#include <algorithm>
#include <string>
#include <vector>

// The shared glTF/OBJ loader. It is self-contained (json_min + DirectXMath),
// so the lab renders exactly the geometry the injected build will draw.
#include "model_loader.h"

#pragma comment(lib, "d3d9.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "windowscodecs.lib")

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------

static const int kWidth = 960;
static const int kHeight = 540;
static const float kHorizon = 340.0f / kHeight;

static void Log(const char* fmt, ...) {
    char text[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    printf("%s\n", text);
    OutputDebugStringA(text);
    OutputDebugStringA("\n");

    static FILE* log = nullptr;
    if (!log) {
        char path[MAX_PATH];
        GetModuleFileNameA(nullptr, path, MAX_PATH);
        char* slash = strrchr(path, '\\');
        if (slash) slash[1] = 0;
        strcat_s(path, "shaderlab.log");
        fopen_s(&log, path, "w");
    }
    if (log) {
        fprintf(log, "%s\n", text);
        fflush(log);
    }
}

static std::string ExeDir() {
    char path[MAX_PATH];
    GetModuleFileNameA(nullptr, path, MAX_PATH);
    char* slash = strrchr(path, '\\');
    if (slash) slash[1] = 0;
    return path;
}

static float Clamp(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static uint32_t PackBGRA(int b, int g, int r, int a = 255) {
    return (uint32_t(a) << 24) | (uint32_t(r) << 16) | (uint32_t(g) << 8) | uint32_t(b);
}

// ---------------------------------------------------------------------------
// Runtime ps_1_4 assembler (d3dcompiler_47!D3DAssemble)
// ---------------------------------------------------------------------------

typedef HRESULT(WINAPI* D3DAssembleFn)(const void* src, SIZE_T size, LPCSTR file,
                                       const void* defines, void* include, DWORD flags,
                                       void** shader, void** errors);

static D3DAssembleFn g_assemble = nullptr;
static HMODULE g_compiler = nullptr;

static bool LoadAssembler() {
    g_compiler = LoadLibraryA("d3dcompiler_47.dll");
    if (!g_compiler) {
        Log("shaderlab: d3dcompiler_47.dll not found");
        return false;
    }
    g_assemble = (D3DAssembleFn)GetProcAddress(g_compiler, "D3DAssemble");
    if (!g_assemble) {
        Log("shaderlab: D3DAssemble not exported by d3dcompiler_47.dll");
        return false;
    }
    return true;
}

// Minimal ID3DBlob access (GetBufferPointer/GetBufferSize/Release).
static const void* BlobData(void* blob, SIZE_T* size) {
    void** vt = *(void***)blob;
    auto getPtr = (void*(__stdcall*)(void*))vt[3];
    auto getSize = (SIZE_T(__stdcall*)(void*))vt[4];
    *size = getSize(blob);
    return getPtr(blob);
}

static void BlobRelease(void* blob) {
    if (!blob) return;
    void** vt = *(void***)blob;
    ((ULONG(__stdcall*)(void*))vt[2])(blob);
}

// ---------------------------------------------------------------------------
// Textures
// ---------------------------------------------------------------------------

struct Bitmap {
    int width = 0;
    int height = 0;
    std::vector<uint32_t> pixels;  // top-down BGRA
};

static IDirect3DTexture9* MakeTexture(IDirect3DDevice9* dev, int w, int h,
                                      const uint32_t* bgra) {
    IDirect3DTexture9* tex = nullptr;
    if (FAILED(dev->CreateTexture(w, h, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &tex, nullptr)))
        return nullptr;
    D3DLOCKED_RECT locked{};
    if (FAILED(tex->LockRect(0, &locked, nullptr, 0))) {
        tex->Release();
        return nullptr;
    }
    for (int y = 0; y < h; ++y) {
        auto* dst = (uint32_t*)((uint8_t*)locked.pBits + y * locked.Pitch);
        memcpy(dst, bgra + size_t(y) * w, size_t(w) * 4);
    }
    tex->UnlockRect(0);
    return tex;
}

static bool LoadBMP(const std::string& path, Bitmap* out) {
    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "rb") != 0 || !f) return false;
    BITMAPFILEHEADER bf{};
    BITMAPINFOHEADER bi{};
    bool ok = fread(&bf, sizeof(bf), 1, f) == 1 &&
              bf.bfType == 0x4D42 &&
              fread(&bi, sizeof(bi), 1, f) == 1 &&
              bi.biSize == sizeof(BITMAPINFOHEADER) &&
              bi.biCompression == BI_RGB &&
              (bi.biBitCount == 24 || bi.biBitCount == 32) &&
              bi.biWidth > 0 && bi.biHeight != 0;
    if (!ok) {
        fclose(f);
        return false;
    }
    const int w = bi.biWidth;
    const int h = bi.biHeight < 0 ? -bi.biHeight : bi.biHeight;
    const bool topDown = bi.biHeight < 0;
    const int bytes = bi.biBitCount / 8;
    const int rowSize = ((w * bytes + 3) / 4) * 4;
    std::vector<uint8_t> row(rowSize);
    out->width = w;
    out->height = h;
    out->pixels.assign(size_t(w) * h, 0);
    fseek(f, bf.bfOffBits, SEEK_SET);
    for (int y = 0; y < h; ++y) {
        if (fread(row.data(), rowSize, 1, f) != 1) {
            fclose(f);
            return false;
        }
        const int dstY = topDown ? y : (h - 1 - y);
        uint32_t* dst = out->pixels.data() + size_t(dstY) * w;
        for (int x = 0; x < w; ++x) {
            const uint8_t* p = row.data() + x * bytes;
            dst[x] = PackBGRA(p[0], p[1], p[2], bytes == 4 ? p[3] : 255);
        }
    }
    fclose(f);
    return true;
}

// ---------------------------------------------------------------------------
// WIC (PNG/JPEG) - the packed images in a .glb and the retail pane/sprite art.
// ---------------------------------------------------------------------------

static IWICImagingFactory* g_wic = nullptr;

static IWICImagingFactory* WicFactory() {
    if (g_wic) return g_wic;
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_IWICImagingFactory, (void**)&g_wic))) {
        g_wic = nullptr;
    }
    return g_wic;
}

// Decodes any WIC-supported image (PNG/JPEG/BMP) to top-down BGRA.
static bool DecodeImageBytes(const void* data, size_t size, Bitmap* out,
                             std::string* error) {
    out->width = out->height = 0;
    out->pixels.clear();
    IWICImagingFactory* wic = WicFactory();
    if (!wic) {
        if (error) *error = "WIC unavailable";
        return false;
    }
    HGLOBAL mem = GlobalAlloc(GHND, size);
    if (!mem) {
        if (error) *error = "out of memory";
        return false;
    }
    if (void* p = GlobalLock(mem)) {
        memcpy(p, data, size);
        GlobalUnlock(mem);
    }
    IStream* stream = nullptr;
    bool ok = false;
    if (SUCCEEDED(CreateStreamOnHGlobal(mem, TRUE, &stream)) && stream) {
        IWICBitmapDecoder* decoder = nullptr;
        IWICBitmapFrameDecode* frame = nullptr;
        IWICFormatConverter* convert = nullptr;
        if (SUCCEEDED(wic->CreateDecoderFromStream(stream, nullptr,
                                                   WICDecodeMetadataCacheOnDemand,
                                                   &decoder)) &&
            SUCCEEDED(decoder->GetFrame(0, &frame)) &&
            SUCCEEDED(wic->CreateFormatConverter(&convert)) &&
            SUCCEEDED(convert->Initialize(frame, GUID_WICPixelFormat32bppBGRA,
                                          WICBitmapDitherTypeNone, nullptr, 0.0,
                                          WICBitmapPaletteTypeCustom))) {
            UINT w = 0, h = 0;
            if (SUCCEEDED(convert->GetSize(&w, &h)) && w && h && w <= 8192 && h <= 8192) {
                out->width = int(w);
                out->height = int(h);
                out->pixels.resize(size_t(w) * h);
                const UINT stride = w * 4;
                if (SUCCEEDED(convert->CopyPixels(nullptr, stride, stride * h,
                                                  (BYTE*)out->pixels.data()))) {
                    ok = true;
                }
            }
        }
        if (convert) convert->Release();
        if (frame) frame->Release();
        if (decoder) decoder->Release();
        stream->Release();
    } else {
        GlobalFree(mem);
    }
    if (!ok) {
        out->width = out->height = 0;
        out->pixels.clear();
        if (error) *error = "decode failed";
    }
    return ok;
}

static bool DecodeImageFile(const std::string& path, Bitmap* out, std::string* error) {
    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "rb") != 0 || !f) {
        if (error) *error = "missing " + path;
        return false;
    }
    fseek(f, 0, SEEK_END);
    const long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    std::vector<uint8_t> bytes(size > 0 ? size_t(size) : 0);
    const bool read = size > 0 && fread(bytes.data(), size_t(size), 1, f) == 1;
    fclose(f);
    if (!read) {
        if (error) *error = "empty " + path;
        return false;
    }
    return DecodeImageBytes(bytes.data(), bytes.size(), out, error);
}

// Copies a rectangular region. `src` is top-down BGRA.
static Bitmap CropBitmap(const Bitmap& src, int x, int y, int w, int h) {
    Bitmap out;
    if (w <= 0 || h <= 0 || x < 0 || y < 0 || x + w > src.width || y + h > src.height)
        return out;
    out.width = w;
    out.height = h;
    out.pixels.resize(size_t(w) * h);
    for (int row = 0; row < h; ++row) {
        memcpy(out.pixels.data() + size_t(row) * w,
               src.pixels.data() + size_t(y + row) * src.width + x, size_t(w) * 4);
    }
    return out;
}

static void MakeNoise(std::vector<uint32_t>& px, int w, int h) {
    px.resize(size_t(w) * h);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const float u = 6.2831853f * x / w;
            const float v = 6.2831853f * y / h;
            const float dx = sinf(3 * u + v) * 0.5f + sinf(5 * u - 2 * v + 1.3f) * 0.3f +
                             sinf(7 * u + 3 * v + 2.1f) * 0.2f;
            const float dy = cosf(2 * u + 3 * v) * 0.5f + cosf(4 * u - 5 * v + 0.7f) * 0.3f +
                             cosf(6 * u + 7 * v + 3.4f) * 0.2f;
            const int r = int(Clamp(128 + dx * 45, 0, 255));
            const int g = int(Clamp(128 + dy * 45, 0, 255));
            px[size_t(y) * w + x] = PackBGRA(128, g, r);
        }
    }
}

static void MakeEnv(std::vector<uint32_t>& px, int w, int h) {
    px.resize(size_t(w) * h);
    for (int y = 0; y < h; ++y) {
        const float t = float(y) / (h - 1);
        int b, g, r;
        if (t < 0.55f) {
            const float k = t / 0.55f;
            b = int(210 - 30 * k);
            g = int(170 + 40 * k);
            r = int(120 + 90 * k);
        } else {
            const float k = (t - 0.55f) / 0.45f;
            b = int(60 - 30 * k);
            g = int(55 - 25 * k);
            r = int(45 - 20 * k);
        }
        for (int x = 0; x < w; ++x) {
            const float du = (x - w * 0.7f) / (w * 0.18f);
            const float dv = (y - h * 0.18f) / (h * 0.12f);
            const float sun = expf(-(du * du + dv * dv) * 2.0f);
            px[size_t(y) * w + x] = PackBGRA(
                int(Clamp(b + 255 * sun, 0, 255)),
                int(Clamp(g + 240 * sun, 0, 255)),
                int(Clamp(r + 210 * sun, 0, 255)));
        }
    }
}

static void MakeWater(std::vector<uint32_t>& px, int w, int h, float phase) {
    px.resize(size_t(w) * h);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const float u = 6.2831853f * x / w;
            const float v = 6.2831853f * y / h;
            float a = sinf(4 * u + 2 * v + phase) + sinf(3 * u - 5 * v - phase * 1.3f) * 0.8f;
            a = 0.5f + 0.5f * sinf(a * 2.2f + phase);
            const int c = int(Clamp(35 + a * 95, 0, 255));
            px[size_t(y) * w + x] = PackBGRA(c, int(c * 0.85f), int(c * 0.55f));
        }
    }
}

static void MakeMask(std::vector<uint32_t>& px, int w, int h) {
    px.resize(size_t(w) * h);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const float u = 6.2831853f * x / w;
            const float v = 6.2831853f * y / h;
            float m = sinf(3 * u + 2 * v) * sinf(5 * v - 4 * u) * 0.5f + 0.5f;
            m = powf(Clamp((m - 0.45f) * 1.8f, 0, 1), 1.4f);
            const int c = int(m * 255);
            px[size_t(y) * w + x] = PackBGRA(c, c, c);
        }
    }
}

static void MakeFloor(std::vector<uint32_t>& px, int w, int h) {
    px.resize(size_t(w) * h);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const int plank = y / 32;
            const bool seam = (y % 32) < 2;
            const float grain = sinf(x * 0.11f + plank * 1.7f) * 0.5f +
                                sinf(x * 0.037f + y * 0.013f) * 0.5f;
            int r = 118 + plank % 2 * 18 + int(grain * 14);
            int g = 78 + plank % 2 * 10 + int(grain * 10);
            int b = 48 + plank % 2 * 6 + int(grain * 6);
            if (seam) { r = 55; g = 36; b = 24; }
            px[size_t(y) * w + x] = PackBGRA(b, g, r);
        }
    }
}

// A stand-in shop frame, so the lab runs without a capture.
static void BuildScene(std::vector<uint32_t>& px, int w, int h) {
    px.resize(size_t(w) * h);
    const int floorY = int(kHorizon * h);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            uint32_t c;
            if (y < floorY) {
                const float k = float(y) / floorY;
                int r = int(198 - 26 * k), g = int(182 - 24 * k), b = int(156 - 22 * k);
                if (x % 160 < 7) { r -= 38; g -= 34; b -= 30; }  // beams
                if (y > floorY - 42) { r = 120; g = 88; b = 62; }  // skirting
                c = PackBGRA(b, g, r);
            } else {
                const int plank = (y - floorY) / 34;
                const bool seam = ((y - floorY) % 34) < 2;
                const float grain = sinf(x * 0.09f + plank) * 10;
                int r = 112 + plank % 2 * 16 + int(grain);
                int g = 74 + plank % 2 * 10 + int(grain * 0.7f);
                int b = 46 + plank % 2 * 6;
                if (seam) { r = 52; g = 34; b = 22; }
                c = PackBGRA(b, g, r);
            }
            px[size_t(y) * w + x] = c;
        }
    }

    // Window: the street view the glass sits over.
    const int wx0 = 600, wy0 = 100, wx1 = 880, wy1 = 360;
    for (int y = wy0; y < wy1; ++y) {
        for (int x = wx0; x < wx1; ++x) {
            const float t = float(y - wy0) / (wy1 - wy0);
            int r = int(150 + 80 * t), g = int(190 + 50 * t), b = int(235 - 40 * t);
            // Distant buildings.
            const int roof = wy0 + 120 + int(28 * sinf(x * 0.021f) + 16 * sinf(x * 0.007f));
            if (y > roof) { r = 105; g = 100; b = 108; }
            const bool frame = (x - wx0 < 10) || (wx1 - x < 10) ||
                               (x > (wx0 + wx1) / 2 - 6 && x < (wx0 + wx1) / 2 + 6) ||
                               (y > (wy0 + wy1) / 2 - 5 && y < (wy0 + wy1) / 2 + 5);
            if (frame) { r = 88; g = 62; b = 44; }
            px[size_t(y) * w + x] = PackBGRA(b, g, r);
        }
    }

    // Counter (bottom-left) and shelves (right).
    for (int y = 382; y < 500; ++y) {
        for (int x = 70; x < 390 && x < w; ++x) {
            const bool top = y < 398;
            px[size_t(y) * w + x] = top ? PackBGRA(96, 120, 150) : PackBGRA(52, 64, 88);
        }
    }
    for (int y = 240; y < 470; ++y) {
        for (int x = 868; x < 944 && x < w; ++x) {
            int r = 90, g = 74, b = 56;
            if ((y / 46) % 2 == 0) { r = 120; g = 90; b = 60; }
            if ((y % 46) < 3) { r = 60; g = 44; b = 30; }
            if (x > 880 && x < 930 && (y % 46) > 12 && (y % 46) < 34)
                { r = 160 + (x * 7) % 60; g = 70; b = 60; }
            px[size_t(y) * w + x] = PackBGRA(b, g, r);
        }
    }

    // Vignette.
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const float dx = (x - w * 0.5f) / (w * 0.5f);
            const float dy = (y - h * 0.5f) / (h * 0.5f);
            const float v = Clamp(1.0f - 0.28f * (dx * dx + dy * dy), 0.6f, 1.0f);
            uint32_t c = px[size_t(y) * w + x];
            int b = int((c & 0xFF) * v), g = int(((c >> 8) & 0xFF) * v), r = int(((c >> 16) & 0xFF) * v);
            px[size_t(y) * w + x] = PackBGRA(b, g, r, 255);
        }
    }
}

// ---------------------------------------------------------------------------
// glTF scene backdrop
// ---------------------------------------------------------------------------
//
// The overlays are only meaningful over the surfaces they will sit on, so the
// lab can render a real converted stage: the shop mesh for glass/floor, the
// dungeon mesh for water. Geometry is drawn into an off-screen target and that
// target becomes t0, which is the stand-in for the in-game CopyRects snapshot.

// How a part is shaded.  The names in `kRoutes` below come from the converted
// stages (see the scene dump in the log); a `#tag` on the material overrides
// them, which is the authoring channel the engine will use.
enum SceneRole {
    kRoleOpaque = 0,   // drawn in the first pass, fixed function
    kRoleGlass,        // transmissive window/lamp/jar glass
    kRoleFloor,        // masked reflection
    kRoleWaterSurface, // the water plane itself (wave refraction)
    kRoleShadow,       // retail shadow decal (multiply onto what is below)
    kRoleAdditive,     // godrays, dust, caustic shimmer (vertex alpha)
    kRoleHidden,       // retail helper planes that should not draw
    kRoleCount
};

static const char* RoleName(SceneRole role) {
    switch (role) {
    case kRoleGlass: return "glass";
    case kRoleFloor: return "floor";
    case kRoleWaterSurface: return "surface";
    case kRoleShadow: return "shadow";
    case kRoleAdditive: return "additive";
    case kRoleHidden: return "hidden";
    default: return "opaque";
    }
}

struct ScenePart {
    UINT verts = 0;
    int material = -1;
    std::string node;          // glTF node that instances the mesh
    std::string materialName;  // base name (tag already stripped)
    std::string tag;           // author tag from the material name (`#glass`)
    std::string effect;        // matched route's effect name (godray/shimmer/...)
    SceneRole role = kRoleOpaque;
    float uvLo[2] = { 0, 0 };   // UV bounds of the part, for atlas remapping
    float uvHi[2] = { 1, 1 };
};

// node / material / tag -> role.  Matching is case-insensitive; a node entry
// also matches a `Frame_<name>` parent, since that is how the retail
// hierarchy names the empty around each object.
struct Route {
    SceneRole role;
    const char* node;
    const char* material;
    const char* tag;
};

static const Route kRoutes[] = {
    // The shop's real glass: street window, lamp, jars.
    { kRoleGlass, "Box86", "Material__sub___188_0", "glass" },
    { kRoleGlass, "Box114", "Material__80_0", "glass" },
    { kRoleGlass, "Box39", "Material__72_0", "glass" },
    // The shop floor.
    { kRoleFloor, "Box03", "Material__sub___38_0", "floor" },
    // Light shafts / dust: additive, vertex-colour alpha.
    { kRoleAdditive, "aI_u_W_F_N_g10", nullptr, "godray" },
    { kRoleAdditive, "aI_u_W_F_N_g09", nullptr, "godray" },
    { kRoleAdditive, "nohit", nullptr, "godray" },
    { kRoleAdditive, "aI_u_W_F_N_g15", nullptr, "godray" },
    { kRoleAdditive, "aI_u_W_F_N_g14", nullptr, "godray" },
    // Dungeon: invisible helper planes, the shimmer sprite and the surface.
    { kRoleHidden, "Plane174", nullptr, "hidden" },
    { kRoleHidden, "Plane07", nullptr, "hidden" },
    { kRoleShadow, nullptr, "nohit__sub___2_0", "shadow" },
    { kRoleAdditive, "Plane180", "mizu", "shimmer" },
    { kRoleWaterSurface, "Plane117", "Material__159_0", "surface" },
};

static bool EqualsNoCase(const std::string& a, const char* b) {
    if (!b) return false;
    size_t i = 0;
    for (; i < a.size() && b[i]; ++i) {
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) return false;
    }
    return i == a.size() && b[i] == '\0';
}

// The converter keeps the retail hierarchy in the node name
// (`Frame_World/Frame_Box03/Box03`), so match the leaf and also accept the
// `Frame_<name>` empty around it.
static std::string LeafName(const std::string& name) {
    const size_t slash = name.find_last_of("/\\");
    return slash == std::string::npos ? name : name.substr(slash + 1);
}

static bool NameMatches(const std::string& name, const char* pattern) {
    if (!pattern) return false;
    const std::string leaf = LeafName(name);
    if (EqualsNoCase(leaf, pattern)) return true;
    const std::string suffix = std::string("_") + pattern;
    if (leaf.size() <= suffix.size()) return false;
    return EqualsNoCase(leaf.substr(leaf.size() - suffix.size()), suffix.c_str());
}

static bool MaterialMatches(const std::string& name, const char* pattern) {
    if (!pattern) return false;
    const std::string leaf = LeafName(name);
    if (EqualsNoCase(leaf, pattern)) return true;
    // Blender appends `.001` to a duplicate material: `Material__80_0.001` is
    // still the lamp glass the route names.
    const size_t n = strlen(pattern);
    return leaf.size() > n && leaf[n] == '.' &&
           EqualsNoCase(leaf.substr(0, n), pattern);
}

static SceneRole RoleForPart(const std::string& node, const std::string& material,
                             const std::string& tag, std::string* effect = nullptr) {
    auto picked = [effect](const Route& route) {
        if (effect) *effect = route.tag ? route.tag : "";
        return route.role;
    };
    if (!tag.empty()) {
        for (const Route& route : kRoutes) {
            if (route.tag && EqualsNoCase(tag, route.tag)) return picked(route);
        }
    }
    // A material route is the precise rule: the floor node also carries trim
    // subsets, and only one of them is the reflective floor.
    for (const Route& route : kRoutes) {
        if (route.material && MaterialMatches(material, route.material))
            return picked(route);
    }
    // Node routes without a material cover whole objects (light shafts).
    for (const Route& route : kRoutes) {
        if (!route.material && NameMatches(node, route.node)) return picked(route);
    }
    return kRoleOpaque;
}

static void SetBlend(IDirect3DDevice9* dev, bool enabled,
                     DWORD src = D3DBLEND_SRCALPHA, DWORD dst = D3DBLEND_INVSRCALPHA);

struct Scene {
    rec2::model::Mesh mesh;
    std::vector<ScenePart> parts;
    std::vector<IDirect3DTexture9*> textures;  // one per material, may be null
    std::string path;
    bool loaded = false;
    float center[3] = { 0, 0, 0 };
    float radius = 10.0f;
};

static Scene g_shop;
static Scene g_dungeon;
static bool g_flipZ = false;  // compare the glb's own handedness with retail's
static DWORD g_cullMode = D3DCULL_CW;  // the converted stages are CCW-front

static std::wstring WidenPath(const std::string& text) {
    if (text.empty()) return std::wstring();
    const int n = MultiByteToWideChar(CP_ACP, 0, text.c_str(), -1, nullptr, 0);
    std::wstring out(size_t(n > 0 ? n - 1 : 0), L'\0');
    if (n > 0) MultiByteToWideChar(CP_ACP, 0, text.c_str(), -1, &out[0], n);
    return out;
}

static std::string NarrowPath(const std::wstring& text) {
    if (text.empty()) return std::string();
    const int n = WideCharToMultiByte(CP_ACP, 0, text.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string out(size_t(n > 0 ? n - 1 : 0), '\0');
    if (n > 0) WideCharToMultiByte(CP_ACP, 0, text.c_str(), -1, &out[0], n, nullptr, nullptr);
    return out;
}

static void ReleaseScene(Scene& scene) {
    for (IDirect3DTexture9* t : scene.textures)
        if (t) t->Release();
    scene.parts.clear();
    scene.textures.clear();
    scene.mesh = rec2::model::Mesh();
    scene.loaded = false;
}

// Loads the mesh, uploads one vertex buffer per primitive and decodes the
// packed base-colour images. Returns false (with the previous scene released)
// when the file is absent or unreadable, so the procedural backdrop takes over.
static bool LoadScene(IDirect3DDevice9* dev, const std::string& path, Scene& scene) {
    ReleaseScene(scene);
    const std::wstring wide = WidenPath(path);
    std::string error;
    if (!rec2::model::Load(wide, scene.mesh, error)) {
        Log("shaderlab: scene %s not loaded: %s", path.c_str(), error.c_str());
        return false;
    }
    scene.path = path;
    if (g_flipZ) {
        for (rec2::model::Part& part : scene.mesh.parts) {
            for (rec2::model::Vertex& v : part.vertices) {
                v.z = -v.z;
                v.nz = -v.nz;
            }
        }
    }

    for (const rec2::model::Part& part : scene.mesh.parts) {
        ScenePart gpu;
        gpu.verts = UINT(part.vertices.size());
        gpu.material = int(part.materialIndex);
        gpu.node = part.name;
        if (part.materialIndex < scene.mesh.materials.size()) {
            const rec2::model::Material& mat = scene.mesh.materials[part.materialIndex];
            gpu.materialName = mat.name;
            gpu.tag = mat.tag;
        }
        gpu.role = RoleForPart(gpu.node, gpu.materialName, gpu.tag, &gpu.effect);
        if (!part.vertices.empty()) {
            const rec2::model::Vertex& v0 = part.vertices[0];
            gpu.uvLo[0] = gpu.uvHi[0] = v0.u;
            gpu.uvLo[1] = gpu.uvHi[1] = v0.v;
            for (const rec2::model::Vertex& v : part.vertices) {
                if (v.u < gpu.uvLo[0]) gpu.uvLo[0] = v.u;
                if (v.u > gpu.uvHi[0]) gpu.uvHi[0] = v.u;
                if (v.v < gpu.uvLo[1]) gpu.uvLo[1] = v.v;
                if (v.v > gpu.uvHi[1]) gpu.uvHi[1] = v.v;
            }
        }
        Log("shaderlab: %-40s %-24s -> %s%s%s", gpu.node.c_str(),
            gpu.materialName.c_str(), RoleName(gpu.role),
            gpu.tag.empty() ? "" : " #", gpu.tag.c_str());
        if (gpu.role != kRoleOpaque && !part.vertices.empty()) {
            const rec2::model::Vertex& v0 = part.vertices[0];
            float lo[3] = { v0.x, v0.y, v0.z }, hi[3] = { v0.x, v0.y, v0.z };
            float n[3] = { 0, 0, 0 };
            for (const rec2::model::Vertex& v : part.vertices) {
                const float p[3] = { v.x, v.y, v.z };
                for (int k = 0; k < 3; ++k) {
                    if (p[k] < lo[k]) lo[k] = p[k];
                    if (p[k] > hi[k]) hi[k] = p[k];
                }
                n[0] += v.nx; n[1] += v.ny; n[2] += v.nz;
            }
            const float nl = sqrtf(n[0]*n[0] + n[1]*n[1] + n[2]*n[2]);
            if (nl > 1e-4f) { n[0] /= nl; n[1] /= nl; n[2] /= nl; }
            Log("shaderlab:   bounds (%.1f, %.1f, %.1f)-(%.1f, %.1f, %.1f) n (%.2f, %.2f, %.2f)",
                lo[0], lo[1], lo[2], hi[0], hi[1], hi[2], n[0], n[1], n[2]);
        }
        scene.parts.push_back(gpu);
    }

    scene.textures.resize(scene.mesh.materials.size(), nullptr);
    for (size_t m = 0; m < scene.mesh.materials.size(); ++m) {
        const rec2::model::Material& mat = scene.mesh.materials[m];
        if (mat.image < 0 || size_t(mat.image) >= scene.mesh.images.size()) continue;
        const rec2::model::Image& img = scene.mesh.images[size_t(mat.image)];
        Bitmap bmp;
        std::string imageError;
        bool ok = false;
        if (!img.data.empty()) {
            ok = DecodeImageBytes(img.data.data(), img.data.size(), &bmp, &imageError);
        } else if (!img.uri.empty()) {
            std::wstring dir = scene.mesh.baseDir;
            std::wstring file = WidenPath(img.uri);
            for (wchar_t& c : file) if (c == L'/') c = L'\\';
            ok = DecodeImageFile(NarrowPath(dir + L"\\" + file), &bmp, &imageError);
        }
        if (ok) {
            scene.textures[m] = MakeTexture(dev, bmp.width, bmp.height, bmp.pixels.data());
        } else {
            Log("shaderlab: %s image %s: %s", path.c_str(), img.name.c_str(),
                imageError.c_str());
        }
    }

    // Bounds from the vertices. Converted stages keep the retail coords, but
    // also carry huge backdrop planes; those would swamp the auto camera, so a
    // "focus" box ignores any part whose extent is over 60 units.
    bool first = true, focusAny = false;
    float lo[3] = { 0, 0, 0 }, hi[3] = { 0, 0, 0 };
    float flo[3] = { 0, 0, 0 }, fhi[3] = { 0, 0, 0 };
    for (const rec2::model::Part& part : scene.mesh.parts) {
        float plo[3] = { 0, 0, 0 }, phi[3] = { 0, 0, 0 };
        bool partAny = false;
        for (const rec2::model::Vertex& v : part.vertices) {
            const float p[3] = { v.x, v.y, v.z };
            for (int i = 0; i < 3; ++i) {
                if (!partAny) { plo[i] = phi[i] = p[i]; }
                else { if (p[i] < plo[i]) plo[i] = p[i]; if (p[i] > phi[i]) phi[i] = p[i]; }
            }
            partAny = true;
        }
        if (!partAny) continue;
        for (int i = 0; i < 3; ++i) {
            if (first) { lo[i] = hi[i] = plo[i]; }
            else { if (plo[i] < lo[i]) lo[i] = plo[i]; if (phi[i] > hi[i]) hi[i] = phi[i]; }
        }
        first = false;
        const float ex = phi[0] - plo[0], ey = phi[1] - plo[1], ez = phi[2] - plo[2];
        if (std::max(ex, std::max(ey, ez)) > 60.0f) continue;
        for (int i = 0; i < 3; ++i) {
            if (!focusAny) { flo[i] = plo[i]; fhi[i] = phi[i]; }
            else { if (plo[i] < flo[i]) flo[i] = plo[i]; if (phi[i] > fhi[i]) fhi[i] = phi[i]; }
        }
        focusAny = true;
    }
    if (!first) {
        const float* boxLo = focusAny ? flo : lo;
        const float* boxHi = focusAny ? fhi : hi;
        for (int i = 0; i < 3; ++i) scene.center[i] = (boxLo[i] + boxHi[i]) * 0.5f;
        const float dx = boxHi[0] - boxLo[0], dy = boxHi[1] - boxLo[1],
                    dz = boxHi[2] - boxLo[2];
        scene.radius = 0.5f * sqrtf(dx * dx + dy * dy + dz * dz);
        if (scene.radius < 0.5f) scene.radius = 5.0f;
    }
    scene.loaded = true;

    int roles[kRoleCount] = {};
    for (const ScenePart& p : scene.parts) ++roles[p.role];
    Log("shaderlab: scene %s: %zu parts, %zu materials, radius %.1f"
        " (glass %d, floor %d, additive %d, surface %d, shadow %d, hidden %d)",
        path.c_str(), scene.parts.size(), scene.mesh.materials.size(), scene.radius,
        roles[kRoleGlass], roles[kRoleFloor], roles[kRoleAdditive],
        roles[kRoleWaterSurface], roles[kRoleShadow], roles[kRoleHidden]);
    return true;
}

// --- 4x4 matrices (row-vector, Direct3D convention, no D3DX) ---------------

static void MatrixIdentity(float m[16]) {
    memset(m, 0, sizeof(float) * 16);
    m[0] = m[5] = m[10] = m[15] = 1.0f;
}

// Right-handed look-at, matching the engine's w = -z projection.
static void MatrixLookAtRH(float m[16], const float eye[3], const float at[3],
                           const float up[3]) {
    float z[3] = { eye[0] - at[0], eye[1] - at[1], eye[2] - at[2] };
    float len = sqrtf(z[0] * z[0] + z[1] * z[1] + z[2] * z[2]);
    if (len < 1e-6f) { MatrixIdentity(m); return; }
    for (float& v : z) v /= len;
    float x[3] = { up[1] * z[2] - up[2] * z[1], up[2] * z[0] - up[0] * z[2],
                   up[0] * z[1] - up[1] * z[0] };
    len = sqrtf(x[0] * x[0] + x[1] * x[1] + x[2] * x[2]);
    if (len < 1e-6f) { MatrixIdentity(m); return; }
    for (float& v : x) v /= len;
    const float y[3] = { z[1] * x[2] - z[2] * x[1], z[2] * x[0] - z[0] * x[2],
                         z[0] * x[1] - z[1] * x[0] };
    // Direct3D row-vector layout (the same memory layout D3DXMatrixLookAtRH
    // produces): rows are the camera axes, the fourth row is the translation.
    m[0] = x[0]; m[1] = y[0]; m[2] = z[0]; m[3] = 0.0f;
    m[4] = x[1]; m[5] = y[1]; m[6] = z[1]; m[7] = 0.0f;
    m[8] = x[2]; m[9] = y[2]; m[10] = z[2]; m[11] = 0.0f;
    m[12] = -(x[0] * eye[0] + x[1] * eye[1] + x[2] * eye[2]);
    m[13] = -(y[0] * eye[0] + y[1] * eye[1] + y[2] * eye[2]);
    m[14] = -(z[0] * eye[0] + z[1] * eye[1] + z[2] * eye[2]);
    m[15] = 1.0f;
}

static void MatrixPerspectiveRH(float m[16], float fovY, float aspect, float zn, float zf) {
    const float s = 1.0f / tanf(fovY * 0.5f);
    memset(m, 0, sizeof(float) * 16);
    m[0] = s / aspect;
    m[5] = s;
    m[10] = zf / (zn - zf);
    m[11] = -1.0f;
    m[14] = (zn * zf) / (zn - zf);
}

static void MatrixMultiply(float out[16], const float a[16], const float b[16]) {
    float r[16];
    for (int row = 0; row < 4; ++row) {
        for (int col = 0; col < 4; ++col) {
            r[row * 4 + col] = a[row * 4 + 0] * b[0 * 4 + col] +
                               a[row * 4 + 1] * b[1 * 4 + col] +
                               a[row * 4 + 2] * b[2 * 4 + col] +
                               a[row * 4 + 3] * b[3 * 4 + col];
        }
    }
    memcpy(out, r, sizeof(r));
}

// The retail shop/dungeon camera: eye (-1, 13.001, 19), forward
// (0, -0.5483, -0.8363), 45 degree vertical FOV (docs/STATE.md).
static void ShopCamera(float view[16], float proj[16]) {
    const float eye[3] = { -1.0f, 13.001f, 19.0f };
    const float at[3] = { eye[0], eye[1] - 0.5483f, eye[2] - 0.8363f };
    const float up[3] = { 0, 1, 0 };
    MatrixLookAtRH(view, eye, at, up);
    MatrixPerspectiveRH(proj, 45.0f * 3.14159265f / 180.0f, float(kWidth) / kHeight,
                        0.2f, 600.0f);
}

// A framing camera for a stage that is not the shop (the dungeon).
static void OrbitCamera(const Scene& scene, float view[16], float proj[16]) {
    const float r = scene.radius;
    const float eye[3] = { scene.center[0] + 0.18f * r,
                           scene.center[1] + 1.05f * r,
                           scene.center[2] + 1.45f * r };
    const float at[3] = { scene.center[0], scene.center[1] - 0.10f * r,
                          scene.center[2] };
    const float up[3] = { 0, 1, 0 };
    MatrixLookAtRH(view, eye, at, up);
    MatrixPerspectiveRH(proj, 45.0f * 3.14159265f / 180.0f, float(kWidth) / kHeight,
                        r * 0.02f, r * 40.0f);
}

// Free camera: yaw 0 looks down -Z, positive yaw turns right, positive pitch
// looks up.  Starting from the retail pose means a capture can be compared
// without moving, and `I` prints the pose as a reusable preset.
static void CameraDir(float yaw, float pitch, float dir[3]) {
    const float cp = cosf(pitch);
    dir[0] = sinf(yaw) * cp;
    dir[1] = sinf(pitch);
    dir[2] = -cosf(yaw) * cp;
}

static void CameraAngles(const float dir[3], float* yaw, float* pitch) {
    *yaw = atan2f(dir[0], -dir[2]);
    *pitch = asinf(Clamp(dir[1], -1.0f, 1.0f));
}

static void DrawSceneMesh(IDirect3DDevice9* dev, const Scene& scene,
                          const float view[16], const float proj[16]) {
    float world[16];
    MatrixIdentity(world);
    // The stage is fixed-function: the effect quad's pixel shader is still bound
    // from the previous frame, and would otherwise shade the whole scene.
    dev->SetPixelShader(nullptr);
    dev->SetTexture(1, nullptr);
    dev->SetTexture(2, nullptr);
    for (DWORD stage = 1; stage <= 2; ++stage) {
        dev->SetTextureStageState(stage, D3DTSS_COLOROP, D3DTOP_DISABLE);
        dev->SetTextureStageState(stage, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
    }
    dev->SetTransform(D3DTS_WORLD, (const D3DMATRIX*)world);
    dev->SetTransform(D3DTS_VIEW, (const D3DMATRIX*)view);
    dev->SetTransform(D3DTS_PROJECTION, (const D3DMATRIX*)proj);
    dev->SetFVF(rec2::model::kVertexFvf);
    dev->SetRenderState(D3DRS_LIGHTING, FALSE);
    // The converted stages carry the retail winding. Which side is "front"
    // decides whether the room reads as an interior or as a sealed box, so the
    // mode is a command-line knob while we compare against the game.
    dev->SetRenderState(D3DRS_CULLMODE, g_cullMode);
    dev->SetRenderState(D3DRS_ZENABLE, TRUE);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
    dev->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
    dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
    dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
    dev->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);

    for (int pass = 0; pass < 2; ++pass) {
        const bool blended = pass == 1;
        SetBlend(dev, blended);
        dev->SetRenderState(D3DRS_ZWRITEENABLE, blended ? FALSE : TRUE);
        dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
        for (size_t i = 0; i < scene.parts.size(); ++i) {
            const ScenePart& part = scene.parts[i];
            if (!part.verts || part.role != kRoleOpaque) continue;
            const rec2::model::Part& src = scene.mesh.parts[i];
            const rec2::model::Material* mat = nullptr;
            if (part.material >= 0 && size_t(part.material) < scene.mesh.materials.size())
                mat = &scene.mesh.materials[size_t(part.material)];
            const bool blendMat = mat && mat->blend;
            if (blendMat != blended) continue;

            IDirect3DTexture9* tex = nullptr;
            if (part.material >= 0 && size_t(part.material) < scene.textures.size())
                tex = scene.textures[size_t(part.material)];
            dev->SetTexture(0, tex);
            dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP);
            dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP);
            dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
            dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
            dev->SetTextureStageState(0, D3DTSS_COLOROP,
                                      tex ? D3DTOP_MODULATE : D3DTOP_SELECTARG1);
            dev->SetTextureStageState(0, D3DTSS_ALPHAOP,
                                      tex ? D3DTOP_SELECTARG1 : D3DTOP_SELECTARG1);
            // Cut-out art (muntins, foliage, frames) relies on alpha test.
            dev->SetRenderState(D3DRS_ALPHATESTENABLE, tex ? TRUE : FALSE);
            dev->SetRenderState(D3DRS_ALPHAFUNC, D3DCMP_GREATER);
            dev->SetRenderState(D3DRS_ALPHAREF, 0x40);
            if (!src.indices.empty()) {
                dev->DrawIndexedPrimitiveUP(D3DPT_TRIANGLELIST, 0, part.verts,
                                            UINT(src.indices.size() / 3),
                                            src.indices.data(), D3DFMT_INDEX32,
                                            src.vertices.data(),
                                            sizeof(rec2::model::Vertex));
            }
        }
    }
    dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    dev->SetTexture(0, nullptr);
}

// ---------------------------------------------------------------------------
// Shaders
// ---------------------------------------------------------------------------

// Mirrors the D3D8 inheritance of the effects.
enum Variant { kGlass = 0, kFloor, kWater, kTint, kVariantCount };
static const char* kVariantName[kVariantCount] = { "glass", "floor", "water", "tint" };
static const char* kShaderFile[kVariantCount] = { "glass.psh", "floor.psh", "water.psh", "tint.psh" };

struct Effect {
    IDirect3DPixelShader9* shader = nullptr;
    std::string error;
};

static Effect g_effects[kVariantCount];

// The same files compiled again for the routed 3D parts.  Keeping them
// separate from the screen-space previews means the preview can be toggled or
// recompiled without disturbing the scene pass.
enum SceneFx { kFxGlass = 0, kFxFloor, kFxAdditive, kFxSurface, kFxCount };
static const char* kSceneFxFile[kFxCount] = { "glass.psh", "floor.psh",
                                              "additive.psh", "surface.psh" };
static Effect g_sceneFx[kFxCount];

static IDirect3DPixelShader9* AssembleFile(IDirect3DDevice9* dev, const std::string& path,
                                           std::string* error) {
    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "rb") != 0 || !f) {
        *error = "missing " + path;
        return nullptr;
    }
    fseek(f, 0, SEEK_END);
    const long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    std::vector<char> text(size_t(size) + 1, 0);
    if (size <= 0 || fread(text.data(), size_t(size), 1, f) != 1) {
        fclose(f);
        *error = "empty " + path;
        return nullptr;
    }
    fclose(f);

    void* blob = nullptr;
    void* errors = nullptr;
    const HRESULT hr = g_assemble(text.data(), size_t(size), path.c_str(), nullptr, nullptr, 0,
                                  &blob, &errors);
    if (FAILED(hr)) {
        if (errors) {
            SIZE_T n = 0;
            const char* msg = (const char*)BlobData(errors, &n);
            *error = std::string(msg ? msg : "assemble failed");
            BlobRelease(errors);
        } else {
            *error = "assemble failed";
        }
        return nullptr;
    }
    SIZE_T n = 0;
    const DWORD* tokens = (const DWORD*)BlobData(blob, &n);
    IDirect3DPixelShader9* ps = nullptr;
    if (FAILED(dev->CreatePixelShader(tokens, &ps))) {
        *error = "CreatePixelShader failed";
        ps = nullptr;
    } else {
        char buf[128];
        snprintf(buf, sizeof(buf), "%u tokens", unsigned(n / 4));
        *error = buf;
    }
    BlobRelease(blob);
    return ps;
}

static void LoadShaders(IDirect3DDevice9* dev) {
    const std::string dir = ExeDir() + "shaders\\";
    for (int i = 0; i < kVariantCount; ++i) {
        if (g_effects[i].shader) {
            g_effects[i].shader->Release();
            g_effects[i].shader = nullptr;
        }
        g_effects[i].error.clear();
        g_effects[i].shader = AssembleFile(dev, dir + kShaderFile[i], &g_effects[i].error);
        if (g_effects[i].shader)
            Log("shaderlab: %s loaded (%s)", kShaderFile[i], g_effects[i].error.c_str());
        else
            Log("shaderlab: %s FAILED: %s", kShaderFile[i], g_effects[i].error.c_str());
    }
    for (int i = 0; i < kFxCount; ++i) {
        if (g_sceneFx[i].shader) {
            g_sceneFx[i].shader->Release();
            g_sceneFx[i].shader = nullptr;
        }
        g_sceneFx[i].error.clear();
        g_sceneFx[i].shader = AssembleFile(dev, dir + kSceneFxFile[i], &g_sceneFx[i].error);
        if (g_sceneFx[i].shader)
            Log("shaderlab: scene %s loaded (%s)", kSceneFxFile[i], g_sceneFx[i].error.c_str());
        else
            Log("shaderlab: scene %s FAILED: %s", kSceneFxFile[i],
                g_sceneFx[i].error.c_str());
    }
}

// ---------------------------------------------------------------------------
// Geometry
// ---------------------------------------------------------------------------

struct V {
    float x, y, z, w;
    DWORD color;
    float u0, v0, u1, v1, u2, v2;
};
static const DWORD kFvf = D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX3;

struct Rect {
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
};

static void QuadVerts(V out[4], const Rect& r) {
    // UV sets are filled by the caller for the three samplers.
    const float z = 0.0f, w = 1.0f;
    out[0] = { r.x0, r.y0, z, w, 0xFFFFFFFF, 0, 0, 0, 0, 0, 0 };
    out[1] = { r.x1, r.y0, z, w, 0xFFFFFFFF, 0, 0, 0, 0, 0, 0 };
    out[2] = { r.x0, r.y1, z, w, 0xFFFFFFFF, 0, 0, 0, 0, 0, 0 };
    out[3] = { r.x1, r.y1, z, w, 0xFFFFFFFF, 0, 0, 0, 0, 0, 0 };
}

static void SetTextureStage(IDirect3DDevice9* dev, DWORD stage, IDirect3DTexture9* tex,
                            D3DTEXTUREADDRESS address) {
    dev->SetTexture(stage, tex);
    dev->SetSamplerState(stage, D3DSAMP_ADDRESSU, address);
    dev->SetSamplerState(stage, D3DSAMP_ADDRESSV, address);
    dev->SetSamplerState(stage, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
    dev->SetSamplerState(stage, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
    dev->SetSamplerState(stage, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
}

// ---------------------------------------------------------------------------
// App state
// ---------------------------------------------------------------------------

struct App {
    HWND window = nullptr;
    IDirect3D9* d3d = nullptr;
    IDirect3DDevice9* dev = nullptr;
    IDirect3DTexture9* scene = nullptr;
    IDirect3DTexture9* noise = nullptr;
    IDirect3DTexture9* env = nullptr;
    IDirect3DTexture9* waterA = nullptr;
    IDirect3DTexture9* waterB = nullptr;
    IDirect3DTexture9* mask = nullptr;
    IDirect3DTexture9* floor = nullptr;
    IDirect3DTexture9* pane = nullptr;   // retail window atlas (glass t2)
    IDirect3DTexture9* chr = nullptr;    // character billboard
    IDirect3DTexture9* white = nullptr;  // 1x1 white for untextured layers
    std::vector<IDirect3DTexture9*> umi; // live 30-frame water sequence

    // Scene render target: the 3D backdrop, and the t0 stand-in for the
    // in-game CopyRects snapshot.
    IDirect3DTexture9* sceneRT = nullptr;
    IDirect3DSurface9* sceneRTSurf = nullptr;
    // The snapshot the transparent pass samples.  Retail CopyRects the frame
    // before drawing glass/water, so the effects read the opaque scene while
    // the depth buffer keeps them from painting over what is in front.
    IDirect3DTexture9* sceneCopy = nullptr;
    IDirect3DSurface9* sceneCopySurf = nullptr;
    IDirect3DSurface9* sceneDepth = nullptr;
    IDirect3DSurface9* backbuffer = nullptr;
    bool sceneDrawn = false;

    int variant = kGlass;
    Rect glass{ 470, 120, 770, 400 };
    Rect floorRect{ 0, 380, 960, 540 };
    Rect waterRect{ 560, 400, 900, 520 };

    double time = 0.0;
    bool paused = false;
    bool maskOn = true;
    bool sceneOn = true;   // 3D backdrop instead of the bitmap
    bool chOn = true;      // draw the character billboard in the scene
    bool freeCam = false;  // WASD + mouse look instead of the retail camera
    bool camFixed = false; // --cameye/--camat pins the pose across variants
    bool looking = false;  // right button held
    POINT lookLast{};
    float camEye[3] = { -1.0f, 13.001f, 19.0f };
    float camYaw = 0.0f;
    float camPitch = -0.5827f;  // retail forward (0, -0.5483, -0.8363)
    const Scene* camScene = nullptr;  // scene the free camera was framed for
    int tintPreset = 0;
    float distortion = 0.035f;
    float reflection = 0.35f;
    bool capture = false;
    bool quit = false;
    bool dragging = false;
    POINT dragStart{};
    Rect dragRectStart{};
    double titleClock = 0.0;
    int frames = 0;
    double fpsClock = 0.0;
    int fps = 0;
};

static App g_app;

// Asset paths, filled from the command line (see --recette in main).
static std::string g_scenePath, g_waterPath, g_charPath, g_panePath, g_sheetPath;

static std::string JoinDir(const std::string& dir, const std::string& name) {
    if (dir.empty()) return name;
    const char last = dir.back();
    return dir + (last == '\\' || last == '/' ? "" : "\\") + name;
}

static bool FileExists(const std::string& path) {
    const DWORD attrs = GetFileAttributesA(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY);
}

// `--recette` may point at the folder that holds `mods\`, or at `mods\` itself.
static std::string AssetUnder(const std::string& root, const std::string& rel) {
    const std::string withMods = JoinDir(root, "mods\\" + rel);
    if (FileExists(withMods)) return withMods;
    const std::string plain = JoinDir(root, rel);
    if (FileExists(plain)) return plain;
    return withMods;  // report the canonical location in the log
}

// The retail shop window: bright warm panes, dark muntins, a soft inner
// gradient. Used when the retail atlas is not on disk.
static void MakePane(std::vector<uint32_t>& px, int w, int h) {
    px.resize(size_t(w) * h);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const float u = float(x) / (w - 1), v = float(y) / (h - 1);
            // Outer frame and muntins.
            const bool frame = x < w / 12 || x > w - w / 12 || y < h / 16 || y > h - h / 16;
            const bool muntinX = fabsf(u - 0.5f) < 0.018f;
            const bool muntinY = fabsf(fmodf(v * 3.0f, 1.0f) - 0.5f) > 0.47f;
            if (frame || muntinX || muntinY) {
                const float grain = 0.9f + 0.1f * sinf(x * 0.3f + y * 0.17f);
                px[size_t(y) * w + x] = PackBGRA(int(46 * grain), int(78 * grain),
                                                 int(104 * grain));
            } else {
                // Warm white, brighter toward the pane centre.
                const float dx = (u - 0.5f) * 2.0f, dy = (v - 0.5f) * 2.0f;
                const float k = Clamp(1.0f - 0.10f * (dx * dx + dy * dy), 0, 1);
                px[size_t(y) * w + x] = PackBGRA(int(238 * k), int(244 * k), int(250 * k));
            }
        }
    }
}

// A soft standing silhouette, for judging pane distortion and floor reflections
// when no character sheet is available.
static void MakeChar(std::vector<uint32_t>& px, int w, int h) {
    px.assign(size_t(w) * h, 0);
    const float cx = w * 0.5f;
    for (int y = 0; y < h; ++y) {
        const float t = float(y) / (h - 1);            // 0 = head, 1 = feet
        float halfW = 0;
        if (t < 0.26f) halfW = 12.0f * sqrtf(Clamp(1.0f - powf((t - 0.13f) / 0.13f, 2), 0, 1));
        else if (t < 0.55f) halfW = 14.0f;
        else if (t < 0.9f) halfW = 11.0f;
        else halfW = 13.0f;
        for (int x = 0; x < w; ++x) {
            if (fabsf(x - cx) <= halfW) {
                const int r = int(120 + 60 * (1 - t)), g = int(70 + 30 * (1 - t)),
                          b = int(50 + 30 * (1 - t));
                px[size_t(y) * w + x] = PackBGRA(b, g, r, 255);
            }
        }
    }
}

// The texture every overlay samples as the "frame behind it".
static IDirect3DTexture9* BackdropTexture() {
    if (g_app.sceneDrawn && g_app.sceneRT) return g_app.sceneRT;
    return g_app.scene;
}

// Which stage the 3D backdrop draws: shop for glass/floor/tint, dungeon water
// when that variant is active.
static const Scene* ActiveScene() {
    if (!g_app.sceneOn) return nullptr;
    if (g_app.variant == kWater) return g_dungeon.loaded ? &g_dungeon : nullptr;
    return g_shop.loaded ? &g_shop : nullptr;
}

// Put the free camera on the scene's default framing (retail shop pose, or the
// whole-stage view for the dungeon).  Called when the camera is enabled and
// when the active scene changes.
static void SyncFreeCamera(const Scene& scene) {
    if (&scene == &g_dungeon) {
        const float r = scene.radius;
        g_app.camEye[0] = scene.center[0] + 0.18f * r;
        g_app.camEye[1] = scene.center[1] + 1.05f * r;
        g_app.camEye[2] = scene.center[2] + 1.45f * r;
        float dir[3] = { -0.18f * r, -1.15f * r, -1.45f * r };
        CameraAngles(dir, &g_app.camYaw, &g_app.camPitch);
    } else {
        g_app.camEye[0] = -1.0f;
        g_app.camEye[1] = 13.001f;
        g_app.camEye[2] = 19.0f;
        const float dir[3] = { 0.0f, -0.5483f, -0.8363f };
        CameraAngles(dir, &g_app.camYaw, &g_app.camPitch);
    }
    g_app.camScene = &scene;
}

static void FreeCamera(const Scene& scene, float view[16], float proj[16]) {
    float dir[3];
    CameraDir(g_app.camYaw, g_app.camPitch, dir);
    const float at[3] = { g_app.camEye[0] + dir[0], g_app.camEye[1] + dir[1],
                          g_app.camEye[2] + dir[2] };
    const float up[3] = { 0, 1, 0 };
    MatrixLookAtRH(view, g_app.camEye, at, up);
    MatrixPerspectiveRH(proj, 45.0f * 3.14159265f / 180.0f, float(kWidth) / kHeight,
                        0.05f, std::max(600.0f, scene.radius * 80.0f));
}

// WASD + QE, Shift for a sprint.  The speed follows the stage size so the same
// keys work in a 66-unit shop and a 175-unit dungeon.
static void UpdateFreeCamera(float dt) {
    if (!g_app.freeCam || dt <= 0.0f) return;
    const Scene* scene = ActiveScene();
    if (!scene) return;
    float speed = std::max(6.0f, scene->radius * 0.12f);
    if (GetAsyncKeyState(VK_SHIFT) & 0x8000) speed *= 3.0f;

    float dir[3], right[3];
    CameraDir(g_app.camYaw, g_app.camPitch, dir);
    right[0] = -dir[2];
    right[1] = 0.0f;
    right[2] = dir[0];
    const float rlen = sqrtf(right[0] * right[0] + right[2] * right[2]);
    if (rlen > 1e-4f) { right[0] /= rlen; right[2] /= rlen; }

    float fwd = 0.0f, strafe = 0.0f, lift = 0.0f;
    if (GetAsyncKeyState('W') & 0x8000) fwd += 1.0f;
    if (GetAsyncKeyState('S') & 0x8000) fwd -= 1.0f;
    if (GetAsyncKeyState('D') & 0x8000) strafe += 1.0f;
    if (GetAsyncKeyState('A') & 0x8000) strafe -= 1.0f;
    if (GetAsyncKeyState('E') & 0x8000) lift += 1.0f;
    if (GetAsyncKeyState('Q') & 0x8000) lift -= 1.0f;
    if (fwd == 0.0f && strafe == 0.0f && lift == 0.0f) return;

    const float step = speed * dt;
    for (int i = 0; i < 3; ++i)
        g_app.camEye[i] += (dir[i] * fwd + right[i] * strafe) * step;
    g_app.camEye[1] += lift * step;
}

// ---------------------------------------------------------------------------
// Rendering
// ---------------------------------------------------------------------------

static void SetBlend(IDirect3DDevice9* dev, bool enabled, DWORD src,
                     DWORD dst) {
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, enabled ? TRUE : FALSE);
    dev->SetRenderState(D3DRS_SRCBLEND, src);
    dev->SetRenderState(D3DRS_DESTBLEND, dst);
}

static void DrawBackdrop(IDirect3DDevice9* dev) {
    dev->SetPixelShader(nullptr);
    dev->SetFVF(kFvf);
    // A full-screen copy must not inherit culling, depth or blend from the
    // effect that ran on the previous frame.
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_ZENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    SetTextureStage(dev, 0, BackdropTexture(), D3DTADDRESS_CLAMP);
    for (DWORD stage = 1; stage <= 2; ++stage) {
        dev->SetTexture(stage, nullptr);
        dev->SetTextureStageState(stage, D3DTSS_COLOROP, D3DTOP_DISABLE);
        dev->SetTextureStageState(stage, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
    }
    dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
    SetBlend(dev, false);

    V v[4];
    QuadVerts(v, Rect{ 0, 0, float(kWidth), float(kHeight) });
    v[0].u0 = 0; v[0].v0 = 0;
    v[1].u0 = 1; v[1].v0 = 0;
    v[2].u0 = 0; v[2].v0 = 1;
    v[3].u0 = 1; v[3].v0 = 1;
    dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(V));
}

static void DrawGlass(IDirect3DDevice9* dev) {
    dev->SetPixelShader(g_effects[kGlass].shader);
    dev->SetFVF(kFvf);
    // ps_1_4 samples the stage named by the destination register, so the
    // ripple is bound to stage 2 (r2) and the pane to stage 3 (r3).
    SetTextureStage(dev, 0, BackdropTexture(), D3DTADDRESS_CLAMP);
    dev->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    dev->SetTexture(1, nullptr);
    SetTextureStage(dev, 2, g_app.noise, D3DTADDRESS_WRAP);
    SetTextureStage(dev, 3, g_app.pane, D3DTADDRESS_CLAMP);
    SetBlend(dev, true);

    // c0 = (time, distortion, alpha, pane brightness)
    // c1 = (1, mask toggle, aspect, ripple bias)
    // c2 = (pane tint, sheen, 0, 0)
    const float c0[4] = { float(g_app.time), g_app.distortion, 0.92f,
                          g_app.maskOn ? 0.16f : 0.06f };
    const float c1[4] = { 1.0f, g_app.maskOn ? 1.0f : 0.0f, float(kWidth) / kHeight, 0.5f };
    const float c2[4] = { 0.80f, 0.10f, 0.0f, 0.0f };
    dev->SetPixelShaderConstantF(0, c0, 1);
    dev->SetPixelShaderConstantF(1, c1, 1);
    dev->SetPixelShaderConstantF(2, c2, 1);

    const Rect& r = g_app.glass;
    V v[4];
    QuadVerts(v, r);
    const float w = r.x1 - r.x0, h = r.y1 - r.y0;
    const float uvs[4][2] = { { r.x0, r.y0 }, { r.x1, r.y0 }, { r.x0, r.y1 }, { r.x1, r.y1 } };
    for (int i = 0; i < 4; ++i) {
        const float x = uvs[i][0], y = uvs[i][1];
        v[i].u0 = x / kWidth;              // frame UV (screen aligned)
        v[i].v0 = y / kHeight;
        v[i].u1 = (x - r.x0) / 64.0f;       // tiling ripple
        v[i].v1 = (y - r.y0) / 64.0f;
        v[i].u2 = (x - r.x0) / w;           // retail pane atlas
        v[i].v2 = (y - r.y0) / h;
    }
    dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(V));
}

static void DrawFloor(IDirect3DDevice9* dev) {
    dev->SetPixelShader(g_effects[kFloor].shader);
    dev->SetFVF(kFvf);
    SetTextureStage(dev, 0, g_app.floor, D3DTADDRESS_WRAP);
    SetTextureStage(dev, 1, BackdropTexture(), D3DTADDRESS_CLAMP);
    SetTextureStage(dev, 2, g_app.mask, D3DTADDRESS_WRAP);
    SetBlend(dev, false);

    const float c0[4] = { float(g_app.time), 0, 0,
                          g_app.maskOn ? g_app.reflection : 0.0f };
    dev->SetPixelShaderConstantF(0, c0, 1);

    const Rect& r = g_app.floorRect;
    V v[4];
    QuadVerts(v, r);
    const float uvs[4][2] = { { r.x0, r.y0 }, { r.x1, r.y0 }, { r.x0, r.y1 }, { r.x1, r.y1 } };
    for (int i = 0; i < 4; ++i) {
        const float x = uvs[i][0], y = uvs[i][1];
        v[i].u0 = (x - r.x0) / 160.0f;      // floor tiling
        v[i].v0 = (y - r.y0) / 160.0f;
        v[i].u1 = x / kWidth;               // mirrored frame
        v[i].v1 = Clamp(2 * r.y0 - y, 0, kHeight) / kHeight;
        v[i].u2 = (x - r.x0) / 128.0f;      // mask
        v[i].v2 = (y - r.y0) / 128.0f;
    }
    dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(V));
}

static void DrawWater(IDirect3DDevice9* dev) {
    // With a dungeon loaded the water parts are shaded in the scene pass
    // (DrawWaterParts); this is only the procedural stand-in.
    if (g_dungeon.loaded) return;
    dev->SetPixelShader(g_effects[kWater].shader);
    dev->SetFVF(kFvf);
    // Retail drives the animation with the 30 waterfile frames; here they come
    // from the packed sheet, and the two layers are frames a few steps apart.
    IDirect3DTexture9* frameA = g_app.waterA;
    IDirect3DTexture9* frameB = g_app.waterB;
    if (!g_app.umi.empty()) {
        const int n = int(g_app.umi.size());
        const int base = int(g_app.time * 20.0) % n;
        frameA = g_app.umi[size_t(base)];
        frameB = g_app.umi[size_t((base + 7) % n)];
    }
    SetTextureStage(dev, 0, frameA, D3DTADDRESS_WRAP);
    SetTextureStage(dev, 1, frameB, D3DTADDRESS_WRAP);
    SetTextureStage(dev, 2, g_app.env, D3DTADDRESS_WRAP);
    SetBlend(dev, true);

    const float t = float(g_app.time);
    const float c0[4] = { 0.80f, 0, 0.92f, g_app.maskOn ? g_app.reflection : 0.0f };
    dev->SetPixelShaderConstantF(0, c0, 1);

    const Rect r = g_app.waterRect;
    V v[4];
    QuadVerts(v, r);
    for (int i = 0; i < 4; ++i) {
        const float x = v[i].x, y = v[i].y;
        v[i].u0 = (x - r.x0) / 190.0f + t * 0.020f;
        v[i].v0 = (y - r.y0) / 190.0f + t * 0.055f;
        v[i].u1 = (x - r.x0) / 150.0f - t * 0.033f;
        v[i].v1 = (y - r.y0) / 150.0f + t * 0.041f;
        v[i].u2 = (x - r.x0) / (r.x1 - r.x0);
        v[i].v2 = (y - r.y0) / (r.y1 - r.y0);
    }
    dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(V));
}

static void DrawTint(IDirect3DDevice9* dev) {
    dev->SetPixelShader(g_effects[kTint].shader);
    dev->SetFVF(kFvf);
    // Tint draws straight over the frame, so it needs the overlay states that
    // DrawBackdrop normally leaves behind (cull none, no depth test).
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_ZENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
    for (DWORD stage = 1; stage <= 2; ++stage) {
        dev->SetTextureStageState(stage, D3DTSS_COLOROP, D3DTOP_DISABLE);
        dev->SetTextureStageState(stage, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
    }
    SetTextureStage(dev, 0, BackdropTexture(), D3DTADDRESS_CLAMP);
    dev->SetTexture(1, nullptr);
    dev->SetTexture(2, nullptr);
    SetBlend(dev, false);

    static const float presets[3][8] = {
        // multiply r,g,b,a        add r,g,b,a
        { 1.00f, 1.00f, 1.00f, 1.0f,  0.00f, 0.00f, 0.00f, 0.0f },
        { 1.06f, 0.90f, 0.76f, 1.0f,  0.02f, 0.01f, 0.00f, 0.0f },
        { 0.68f, 0.78f, 1.00f, 1.0f,  0.00f, 0.00f, 0.02f, 0.0f },
    };
    const float* p = presets[g_app.tintPreset % 3];
    dev->SetPixelShaderConstantF(0, p, 1);
    dev->SetPixelShaderConstantF(1, p + 4, 1);

    V v[4];
    const Rect r{ 0, 0, float(kWidth), float(kHeight) };
    QuadVerts(v, r);
    v[0].u0 = 0; v[0].v0 = 0;
    v[1].u0 = 1; v[1].v0 = 0;
    v[2].u0 = 0; v[2].v0 = 1;
    v[3].u0 = 1; v[3].v0 = 1;
    dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(V));
}

// ---------------------------------------------------------------------------
// Scene target and the character stand-in
// ---------------------------------------------------------------------------

// One-line-per-part projection report, so the log says what a camera actually
// looks at (useful when a stage has huge backdrop planes).
static void LogSceneView(const Scene& scene, const char* tag, const float view[16],
                         const float proj[16]) {
    float vp[16];
    MatrixMultiply(vp, view, proj);
    Log("shaderlab: %s view (%zu parts)", tag, scene.parts.size());
    for (size_t i = 0; i < scene.parts.size(); ++i) {
        const ScenePart& part = scene.parts[i];
        const rec2::model::Part& src = scene.mesh.parts[i];
        bool any = false;
        float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
        for (const rec2::model::Vertex& vert : src.vertices) {
            const float cx = vert.x * vp[0] + vert.y * vp[4] + vert.z * vp[8] + vp[12];
            const float cy = vert.x * vp[1] + vert.y * vp[5] + vert.z * vp[9] + vp[13];
            const float cw = vert.x * vp[3] + vert.y * vp[7] + vert.z * vp[11] + vp[15];
            if (cw <= 0.01f) continue;
            const float sx = (cx / cw * 0.5f + 0.5f) * kWidth;
            const float sy = (0.5f - cy / cw * 0.5f) * kHeight;
            if (!any) { x0 = x1 = sx; y0 = y1 = sy; any = true; }
            else { if (sx < x0) x0 = sx; if (sx > x1) x1 = sx;
                   if (sy < y0) y0 = sy; if (sy > y1) y1 = sy; }
        }
        if (!any) continue;
        const float w = std::min(x1, float(kWidth)) - std::max(x0, 0.0f);
        const float h = std::min(y1, float(kHeight)) - std::max(y0, 0.0f);
        if (w <= 0 || h <= 0) continue;
        const char* name = part.material >= 0 &&
                           size_t(part.material) < scene.mesh.materials.size()
            ? scene.mesh.materials[size_t(part.material)].name.c_str() : "-";
        if (w * h < 4000) continue;
        Log("  %-18s %-24s %-7s %4dx%-4d at (%4.0f,%4.0f)",
            src.name.c_str(), name, RoleName(part.role), int(w), int(h), x0, y0);
    }
}

static bool CreateSceneTarget() {
    if (FAILED(g_app.dev->CreateTexture(kWidth, kHeight, 1, D3DUSAGE_RENDERTARGET,
                                        D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT,
                                        &g_app.sceneRT, nullptr)) || !g_app.sceneRT) {
        return false;
    }
    if (FAILED(g_app.sceneRT->GetSurfaceLevel(0, &g_app.sceneRTSurf)) || !g_app.sceneRTSurf)
        return false;
    if (FAILED(g_app.dev->CreateTexture(kWidth, kHeight, 1, D3DUSAGE_RENDERTARGET,
                                        D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT,
                                        &g_app.sceneCopy, nullptr)) || !g_app.sceneCopy) {
        return false;
    }
    if (FAILED(g_app.sceneCopy->GetSurfaceLevel(0, &g_app.sceneCopySurf)) ||
        !g_app.sceneCopySurf) {
        return false;
    }
    if (FAILED(g_app.dev->CreateDepthStencilSurface(kWidth, kHeight, D3DFMT_D24S8,
                                                    D3DMULTISAMPLE_NONE, 0, TRUE,
                                                    &g_app.sceneDepth, nullptr)) ||
        !g_app.sceneDepth) {
        return false;
    }
    if (FAILED(g_app.dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &g_app.backbuffer)) ||
        !g_app.backbuffer) {
        return false;
    }
    return true;
}

// A camera-facing sprite, so the pane/floor effects are judged at person scale.
// The quad is built from the view matrix's camera axes, which keeps it facing
// the camera without a vertex shader.
struct SpriteVert {
    float x, y, z;
    float u, v;
};

static void DrawCharacter(IDirect3DDevice9* dev, const float view[16],
                          const float proj[16]) {
    if (!g_app.chr) return;
    const float right[3] = { view[0], view[4], view[8] };
    const float up[3] = { view[1], view[5], view[9] };
    const float center[3] = { 2.2f, 1.35f, 2.0f };  // on the shop floor
    const float halfW = 1.35f, halfH = 1.35f;
    SpriteVert v[4];
    const float corners[4][2] = { { -1, 1 }, { 1, 1 }, { -1, -1 }, { 1, -1 } };
    const float uv[4][2] = { { 0, 1 }, { 1, 1 }, { 0, 0 }, { 1, 0 } };
    for (int i = 0; i < 4; ++i) {
        v[i].x = center[0] + right[0] * corners[i][0] * halfW + up[0] * corners[i][1] * halfH;
        v[i].y = center[1] + right[1] * corners[i][0] * halfW + up[1] * corners[i][1] * halfH;
        v[i].z = center[2] + right[2] * corners[i][0] * halfW + up[2] * corners[i][1] * halfH;
        v[i].u = uv[i][0];
        v[i].v = uv[i][1];
    }
    dev->SetTransform(D3DTS_VIEW, (const D3DMATRIX*)view);
    dev->SetTransform(D3DTS_PROJECTION, (const D3DMATRIX*)proj);
    dev->SetFVF(D3DFVF_XYZ | D3DFVF_TEX1);
    dev->SetRenderState(D3DRS_LIGHTING, FALSE);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_ZENABLE, TRUE);
    // Alpha test has already cut the silhouette, so writing depth is what lets
    // the glass pass behind the person be rejected.
    dev->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
    dev->SetRenderState(D3DRS_ALPHATESTENABLE, TRUE);
    dev->SetRenderState(D3DRS_ALPHAFUNC, D3DCMP_GREATER);
    dev->SetRenderState(D3DRS_ALPHAREF, 0x40);
    SetBlend(dev, true);
    dev->SetTexture(0, g_app.chr);
    dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
    dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(SpriteVert));
    dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
    SetBlend(dev, false);
}

// ---------------------------------------------------------------------------
// Routed surfaces on the real geometry
// ---------------------------------------------------------------------------
//
// Retail fills the frame first and then draws its transparent surfaces from a
// CopyRects snapshot, so the effects can sample "what is behind me" without
// reading the target they write.  The lab does the same: the opaque scene is
// captured into sceneCopy, then glass/floor/water/light are drawn on the real
// parts with the scene's depth buffer still bound.
//
// The mesh FVF (0x152) carries only one texture coordinate set, and these
// shaders need screen, art and world coordinates at once, so the routed parts
// get a small dynamic vertex stream built per frame.

struct SceneVert {
    float x, y, z;
    DWORD color;
    float u0, v0;  // screen UV (glass/floor/surface) or art UV (light)
    float u1, v1;  // ripple / world / second layer
    float u2, v2;  // pane atlas / caustic
};
static const DWORD kSceneFvf = D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX3;

static bool ProjectToScreen(const float vp[16], float x, float y, float z,
                            float* sx, float* sy) {
    const float px = x * vp[0] + y * vp[4] + z * vp[8] + vp[12];
    const float py = x * vp[1] + y * vp[5] + z * vp[9] + vp[13];
    const float pw = x * vp[3] + y * vp[7] + z * vp[11] + vp[15];
    if (pw <= 0.01f) return false;
    *sx = (px / pw * 0.5f + 0.5f) * kWidth;
    *sy = (0.5f - py / pw * 0.5f) * kHeight;
    return true;
}

// Noon, dusk and night: the additive light takes its colour and strength from
// the same preset the tint preview cycles.  A shaft at night is barely there.
static void TimeOfDayTint(float c[4]) {
    switch (g_app.tintPreset) {
    case 1: c[0] = 1.00f; c[1] = 0.70f; c[2] = 0.42f; c[3] = 0.60f; break;
    case 2: c[0] = 0.35f; c[1] = 0.45f; c[2] = 0.85f; c[3] = 0.10f; break;
    default: c[0] = 1.00f; c[1] = 0.95f; c[2] = 0.82f; c[3] = 0.70f; break;
    }
}

static IDirect3DTexture9* PartTexture(const Scene& scene, const ScenePart& part) {
    if (part.material >= 0 && size_t(part.material) < scene.textures.size())
        return scene.textures[size_t(part.material)];
    return nullptr;
}

static void DrawSceneEffects(IDirect3DDevice9* dev, const Scene& scene,
                             const float view[16], const float proj[16]) {
    if (!scene.loaded || !g_app.sceneCopy) return;

    float vp[16];
    MatrixMultiply(vp, view, proj);
    const float t = float(g_app.time);
    const float aspect = float(kWidth) / kHeight;

    IDirect3DTexture9* frameA = g_app.waterA;
    IDirect3DTexture9* frameB = g_app.waterB;
    if (!g_app.umi.empty()) {
        const int n = int(g_app.umi.size());
        const int base = int(g_app.time * 20.0) % n;
        frameA = g_app.umi[size_t(base)];
        frameB = g_app.umi[size_t((base + 7) % n)];
    }

    dev->SetPixelShader(nullptr);
    dev->SetTransform(D3DTS_VIEW, (const D3DMATRIX*)view);
    dev->SetTransform(D3DTS_PROJECTION, (const D3DMATRIX*)proj);
    dev->SetFVF(kSceneFvf);
    dev->SetRenderState(D3DRS_LIGHTING, FALSE);
    dev->SetRenderState(D3DRS_CULLMODE, g_cullMode);
    dev->SetRenderState(D3DRS_ZENABLE, TRUE);
    dev->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);

    // Draw order matters: reflection under the surface, the shadow decal on
    // the water, glass last of the surfaces, additive light on top of
    // everything.
    const SceneRole kOrder[] = { kRoleFloor, kRoleWaterSurface, kRoleShadow,
                                 kRoleGlass, kRoleAdditive };
    for (int pass = 0; pass < 5; ++pass) {
        const SceneRole role = kOrder[pass];
        IDirect3DPixelShader9* ps = nullptr;
        if (role == kRoleFloor) ps = g_sceneFx[kFxFloor].shader;
        else if (role == kRoleWaterSurface) ps = g_sceneFx[kFxSurface].shader;
        else if (role == kRoleGlass) ps = g_sceneFx[kFxGlass].shader;
        else if (role == kRoleAdditive) ps = g_sceneFx[kFxAdditive].shader;
        if (role != kRoleShadow && !ps) continue;
        dev->SetPixelShader(ps);
        dev->SetRenderState(D3DRS_ZENABLE, TRUE);

        if (role == kRoleShadow) {
            // Retail's shadow decals are white with the shadow painted in; a
            // multiply (ZERO/SRCCOLOR) leaves the water alone and darkens the
            // bars, instead of covering the pond with a white sheet.
            SetBlend(dev, true, D3DBLEND_ZERO, D3DBLEND_SRCCOLOR);
            dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
            dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
            dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
            dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
            for (DWORD stage = 1; stage <= 3; ++stage)
                dev->SetTextureStageState(stage, D3DTSS_COLOROP, D3DTOP_DISABLE);
        } else if (role == kRoleFloor) {
            SetBlend(dev, false);
            const float c0[4] = { t, 0, 0,
                                  g_app.maskOn ? g_app.reflection : 0.0f };
            dev->SetPixelShaderConstantF(0, c0, 1);
        } else if (role == kRoleWaterSurface) {
            SetBlend(dev, true);
            const float c0[4] = { 0.07f, 1.0f, 0.55f, 0.80f };
            const float c1[4] = { 1.0f, 0.5f, 0.70f, 0.85f };
            dev->SetPixelShaderConstantF(0, c0, 1);
            dev->SetPixelShaderConstantF(1, c1, 1);
        } else if (role == kRoleGlass) {
            SetBlend(dev, true);
            const float c0[4] = { t, g_app.distortion, 0.92f,
                                  g_app.maskOn ? 0.16f : 0.06f };
            const float c1[4] = { 1.0f, 0.0f, aspect, 0.5f };
            const float c2[4] = { 0.80f, 0.10f, 0.0f, 0.0f };
            dev->SetPixelShaderConstantF(0, c0, 1);
            dev->SetPixelShaderConstantF(1, c1, 1);
            dev->SetPixelShaderConstantF(2, c2, 1);
        } else {
            SetBlend(dev, true, D3DBLEND_SRCALPHA, D3DBLEND_ONE);
            dev->SetRenderState(D3DRS_ZENABLE, FALSE);  // light lies on top
            dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);  // shafts are single-sided planes
            float tod[4];
            TimeOfDayTint(tod);
            // Slow shimmer so the shafts read as dust in moving light.
            const float exposure = 1.25f * (1.0f + 0.12f * sinf(t * 1.7f));
            const float c0[4] = { exposure, 0, 0, 0 };
            dev->SetPixelShaderConstantF(0, c0, 1);
            dev->SetPixelShaderConstantF(1, tod, 1);
        }

        for (size_t i = 0; i < scene.parts.size(); ++i) {
            const ScenePart& part = scene.parts[i];
            if (!part.verts || part.role != role) continue;
            const rec2::model::Part& src = scene.mesh.parts[i];
            if (src.indices.empty()) continue;

            IDirect3DTexture9* art = PartTexture(scene, part);
            // The converted window's glass material points at a blank white
            // image, so the retail pane atlas is substituted and the part's UV
            // box (an arbitrary corner of the blank atlas) is stretched over
            // it. Lamp and jar glass index their real shop atlases directly.
            const bool paneAtlas = role == kRoleGlass &&
                (NameMatches(part.node, "Box86") || !art);
            const float uvSpanU = part.uvHi[0] - part.uvLo[0];
            const float uvSpanV = part.uvHi[1] - part.uvLo[1];

            // The floor's mirror line is its far (top) projected edge; the
            // screen-space reflection is flipped about it.
            float mirrorY = float(kHeight);
            if (role == kRoleFloor) {
                for (const rec2::model::Vertex& vert : src.vertices) {
                    float sx = 0, sy = 0;
                    if (ProjectToScreen(vp, vert.x, vert.y, vert.z, &sx, &sy) &&
                        sy < mirrorY) {
                        mirrorY = sy;
                    }
                }
            }

            std::vector<SceneVert> verts(src.vertices.size());
            for (size_t k = 0; k < src.vertices.size(); ++k) {
                const rec2::model::Vertex& in = src.vertices[k];
                SceneVert& out = verts[k];
                float sx = 0, sy = 0;
                ProjectToScreen(vp, in.x, in.y, in.z, &sx, &sy);
                out.x = in.x; out.y = in.y; out.z = in.z;
                out.color = in.diffuse;
                switch (role) {
                case kRoleGlass:
                    out.u0 = sx / kWidth;                    // scene snapshot
                    out.v0 = sy / kHeight;
                    out.u1 = in.u * 2.0f + t * 0.03f;        // ripple
                    out.v1 = in.v * 2.0f;
                    if (paneAtlas) {
                        out.u2 = uvSpanU > 1e-4f ? (in.u - part.uvLo[0]) / uvSpanU : 0.5f;
                        out.v2 = uvSpanV > 1e-4f ? (in.v - part.uvLo[1]) / uvSpanV : 0.5f;
                    } else {
                        out.u2 = in.u;                       // retail atlas UV
                        out.v2 = in.v;
                    }
                    break;
                case kRoleFloor:
                    out.u0 = in.u * 2.0f;                    // floor tiling
                    out.v0 = in.v * 2.0f;
                    // On the real floor part the projection is the only screen
                    // mapping available to the fixed ps_1_4 budget, so the
                    // snapshot is flipped about the screen mid-line: the scene
                    // above the floor shows up mirrored in the boards, masked
                    // and attenuated by the reflection mask.
                    out.u1 = sx / kWidth;                    // mirrored frame
                    out.v1 = 1.0f - sy / kHeight;
                    out.u2 = sx / 128.0f;                    // reflection mask
                    out.v2 = sy / 128.0f;
                    break;
                case kRoleWaterSurface:
                    out.u0 = sx / kWidth;                    // screen snapshot
                    out.v0 = sy / kHeight;
                    out.u1 = in.x * 0.18f + t * 0.020f;      // world waves
                    out.v1 = in.z * 0.18f + t * 0.055f;
                    out.u2 = in.u;                           // bed art UV
                    out.v2 = in.v;
                    break;
                case kRoleShadow:
                    out.u0 = in.u;
                    out.v0 = in.v;
                    out.u1 = in.u;
                    out.v1 = in.v;
                    out.u2 = in.u;
                    out.v2 = in.v;
                    break;
                default:  // additive: godrays use the art UV, shimmer the world
                    if (EqualsNoCase(part.effect, "godray")) {
                        out.u0 = in.u;
                        out.v0 = in.v;
                        out.u1 = in.u;
                        out.v1 = in.v;
                    } else {
                        out.u0 = in.x * 0.22f + t * 0.050f;
                        out.v0 = in.z * 0.22f + t * 0.030f;
                        out.u1 = in.x * 0.17f - t * 0.040f;
                        out.v1 = in.z * 0.17f + t * 0.060f;
                    }
                    out.u2 = out.u1;
                    out.v2 = out.v1;
                    break;
                }
            }

            if (role == kRoleGlass) {
                // glass.psh: r0/stage0 snapshot, r2/stage2 ripple,
                // r3/stage3 retail pane (window atlas remap or material atlas).
                SetTextureStage(dev, 0, g_app.sceneCopy, D3DTADDRESS_CLAMP);
                SetTextureStage(dev, 2, g_app.noise, D3DTADDRESS_WRAP);
                SetTextureStage(dev, 3, paneAtlas || !art ? g_app.pane : art,
                                paneAtlas || !art ? D3DTADDRESS_CLAMP : D3DTADDRESS_WRAP);
                dev->SetTexture(1, nullptr);
                // Lamps are lit by time of day: dim by day, glowing warm at
                // dusk and bright at night.  Window and jar glass keep the
                // fixed pane/mask glow.
                const bool lamp = NameMatches(part.node, "Box114") ||
                                  NameMatches(part.node, "Box119");
                float glow = g_app.maskOn ? 0.16f : 0.06f;
                if (lamp) {
                    glow = g_app.tintPreset == 2 ? 0.62f :
                           g_app.tintPreset == 1 ? 0.36f : 0.10f;
                }
                const float c0[4] = { t, g_app.distortion, 0.92f, glow };
                dev->SetPixelShaderConstantF(0, c0, 1);
            } else if (role == kRoleFloor) {
                SetTextureStage(dev, 0, art ? art : g_app.floor, D3DTADDRESS_WRAP);
                SetTextureStage(dev, 1, g_app.sceneCopy, D3DTADDRESS_CLAMP);
                SetTextureStage(dev, 2, g_app.mask, D3DTADDRESS_WRAP);
                dev->SetTexture(3, nullptr);
            } else if (role == kRoleWaterSurface) {
                // surface.psh: r1/stage1 wave field, r3/stage3 refracted bed
                // art (the retail mizuyuka image), r0/stage0 scene snapshot,
                // r2/stage2 caustics.
                SetTextureStage(dev, 0, g_app.sceneCopy, D3DTADDRESS_CLAMP);
                SetTextureStage(dev, 1, frameA, D3DTADDRESS_WRAP);
                SetTextureStage(dev, 2, frameB, D3DTADDRESS_WRAP);
                SetTextureStage(dev, 3, art ? art : g_app.waterA, D3DTADDRESS_WRAP);
            } else if (role == kRoleShadow) {
                SetTextureStage(dev, 0, art ? art : g_app.mask, D3DTADDRESS_CLAMP);
                dev->SetTexture(1, nullptr);
                dev->SetTexture(2, nullptr);
                dev->SetTexture(3, nullptr);
            } else {
                // Godrays have no retail art texture (the `nohit` material is
                // untextured), so the vertex colour alone shapes the beam:
                // white * v0 fades from the warm lit end to black.  The
                // shimmer pools multiply the material image by a second umi
                // frame so the caustics twinkle.
                const bool godray = EqualsNoCase(part.effect, "godray");
                // An unbound stage is not reliably white on every driver, so
                // the 1x1 white texture stands in for "no art layer".
                SetTextureStage(dev, 0, art ? art : (godray ? g_app.white : frameA),
                                godray ? D3DTADDRESS_CLAMP : D3DTADDRESS_WRAP);
                SetTextureStage(dev, 1, godray ? g_app.white : frameB, D3DTADDRESS_WRAP);
                dev->SetTexture(2, nullptr);
                dev->SetTexture(3, nullptr);
            }

            dev->DrawIndexedPrimitiveUP(D3DPT_TRIANGLELIST, 0, part.verts,
                                        UINT(src.indices.size() / 3),
                                        src.indices.data(), D3DFMT_INDEX32,
                                        verts.data(), sizeof(SceneVert));
        }
    }

    dev->SetPixelShader(nullptr);
    dev->SetTexture(0, nullptr);
    dev->SetTexture(1, nullptr);
    dev->SetTexture(2, nullptr);
    dev->SetTexture(3, nullptr);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
    SetBlend(dev, false);
}

static void RenderSceneToTarget() {
    g_app.sceneDrawn = false;
    const Scene* scene = ActiveScene();
    if (!scene || !g_app.sceneRTSurf || !g_app.sceneDepth) return;

    IDirect3DDevice9* dev = g_app.dev;
    // Target switches must happen outside a BeginScene/EndScene block: a switch
    // inside one is dropped (silently leaving the old target bound), which made
    // the overlays sample the target they were drawing into.
    dev->SetRenderTarget(0, g_app.sceneRTSurf);
    dev->SetDepthStencilSurface(g_app.sceneDepth);
    dev->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER,
               D3DCOLOR_XRGB(12, 15, 20), 1.0f, 0);
    dev->BeginScene();

    float view[16], proj[16];
    if (g_app.freeCam && !g_app.camFixed && g_app.camScene != scene)
        SyncFreeCamera(*scene);
    if (g_app.freeCam) FreeCamera(*scene, view, proj);
    else if (g_app.variant == kWater) OrbitCamera(*scene, view, proj);
    else ShopCamera(view, proj);
    DrawSceneMesh(dev, *scene, view, proj);
    if (g_app.chOn && g_app.variant != kWater) DrawCharacter(dev, view, proj);
    dev->EndScene();

    // Retail's CopyRects snapshot: the opaque frame the transparent pass
    // samples.  The depth buffer is still the scene's, so glass behind the
    // person or a counter is rejected instead of painting over them.
    if (g_app.sceneCopySurf) {
        dev->StretchRect(g_app.sceneRTSurf, nullptr, g_app.sceneCopySurf, nullptr,
                         D3DTEXF_NONE);
    }
    dev->BeginScene();
    DrawSceneEffects(dev, *scene, view, proj);
    dev->EndScene();
    dev->SetRenderTarget(0, g_app.backbuffer);
    dev->SetDepthStencilSurface(nullptr);
    g_app.sceneDrawn = true;
}

static bool SceneHasRole(const Scene* scene, SceneRole role) {
    if (!scene) return false;
    for (const ScenePart& part : scene->parts)
        if (part.verts && part.role == role) return true;
    return false;
}

static void RenderFrame() {
    IDirect3DDevice9* dev = g_app.dev;
    RenderSceneToTarget();
    dev->Clear(0, nullptr, D3DCLEAR_TARGET, D3DCOLOR_XRGB(12, 15, 20), 1.0f, 0);
    dev->BeginScene();
    if (g_app.variant < 0) {
        DrawBackdrop(dev);
    } else if (g_app.variant == kTint) {
        DrawTint(dev);
    } else {
        DrawBackdrop(dev);
        // The routed scene already shades the real part; the screen-space
        // preview is only for stages without a matching surface.
        const Scene* scene = ActiveScene();
        if (g_app.variant == kGlass && !SceneHasRole(scene, kRoleGlass)) DrawGlass(dev);
        else if (g_app.variant == kFloor && !SceneHasRole(scene, kRoleFloor)) DrawFloor(dev);
        else if (g_app.variant == kWater &&
                 !SceneHasRole(scene, kRoleWaterSurface)) DrawWater(dev);
    }
    dev->EndScene();
}

// ---------------------------------------------------------------------------
// Capture
// ---------------------------------------------------------------------------

static bool SaveBMP(const std::string& path, int w, int h, const uint32_t* bgraTopDown) {
    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "wb") != 0 || !f) return false;
    const int rowBytes = w * 3;
    const int pad = (4 - (rowBytes % 4)) % 4;
    const int imageBytes = (rowBytes + pad) * h;
    BITMAPFILEHEADER bf{};
    BITMAPINFOHEADER bi{};
    bf.bfType = 0x4D42;
    bf.bfOffBits = sizeof(bf) + sizeof(bi);
    bf.bfSize = bf.bfOffBits + imageBytes;
    bi.biSize = sizeof(bi);
    bi.biWidth = w;
    bi.biHeight = h;  // bottom-up
    bi.biPlanes = 1;
    bi.biBitCount = 24;
    bi.biCompression = BI_RGB;
    bi.biSizeImage = imageBytes;
    fwrite(&bf, sizeof(bf), 1, f);
    fwrite(&bi, sizeof(bi), 1, f);
    const uint8_t zero[3] = { 0, 0, 0 };
    for (int y = h - 1; y >= 0; --y) {
        const uint32_t* row = bgraTopDown + size_t(y) * w;
        for (int x = 0; x < w; ++x) {
            const uint32_t c = row[x];
            const uint8_t bgr[3] = { uint8_t(c & 0xFF), uint8_t((c >> 8) & 0xFF),
                                     uint8_t((c >> 16) & 0xFF) };
            fwrite(bgr, 3, 1, f);
        }
        if (pad) fwrite(zero, 1, pad, f);
    }
    fclose(f);
    return true;
}

static bool CaptureFrame(const std::string& path) {
    IDirect3DDevice9* dev = g_app.dev;
    IDirect3DSurface9* rt = nullptr;
    if (FAILED(dev->GetRenderTarget(0, &rt))) return false;
    D3DSURFACE_DESC desc{};
    rt->GetDesc(&desc);
    IDirect3DSurface9* off = nullptr;
    if (FAILED(dev->CreateOffscreenPlainSurface(desc.Width, desc.Height, desc.Format,
                                                D3DPOOL_SYSTEMMEM, &off, nullptr))) {
        rt->Release();
        return false;
    }
    bool ok = false;
    if (SUCCEEDED(dev->GetRenderTargetData(rt, off))) {
        D3DLOCKED_RECT locked{};
        if (SUCCEEDED(off->LockRect(&locked, nullptr, D3DLOCK_READONLY))) {
            std::vector<uint32_t> px(size_t(desc.Width) * desc.Height);
            for (UINT y = 0; y < desc.Height; ++y) {
                const uint32_t* src = (const uint32_t*)((const uint8_t*)locked.pBits + y * locked.Pitch);
                uint32_t* dst = px.data() + size_t(y) * desc.Width;
                for (UINT x = 0; x < desc.Width; ++x) dst[x] = src[x] | 0xFF000000u;
            }
            off->UnlockRect();
            ok = SaveBMP(path, int(desc.Width), int(desc.Height), px.data());
        }
    }
    off->Release();
    rt->Release();
    return ok;
}

// ---------------------------------------------------------------------------
// Window
// ---------------------------------------------------------------------------

static Rect* ActiveRect() {
    switch (g_app.variant) {
    case kGlass: return &g_app.glass;
    case kFloor: return &g_app.floorRect;
    case kWater: return &g_app.waterRect;
    default: return nullptr;
    }
}

static void ResetRect() {
    g_app.glass = { 600, 100, 880, 360 };
    g_app.floorRect = { 0, 380, 960, 540 };
    g_app.waterRect = { 560, 400, 900, 520 };
}

static void UpdateTitle() {
    char title[256];
    const Effect& e = g_effects[g_app.variant];
    const char* scene = !g_app.sceneOn ? "scene:off"
                      : (g_app.variant == kWater ? (g_dungeon.loaded ? "dungeon" : "scene:-")
                                                 : (g_shop.loaded ? "shop" : "scene:-"));
    snprintf(title, sizeof(title),
             "ShaderLab - %s | %s | %s%s | t=%.1f%s | dist=%.3f refl=%.2f | %s | %d fps",
             kVariantName[g_app.variant], e.shader ? "ok" : "FALLBACK", scene,
             g_app.chOn ? " +char" : "",
             g_app.time, g_app.paused ? " (paused)" : "",
             g_app.distortion, g_app.reflection,
             g_app.variant == kTint ? (g_app.tintPreset == 0 ? "noon" :
                                       g_app.tintPreset == 1 ? "dusk" : "night") : "",
             g_app.fps);
    SetWindowTextA(g_app.window, title);
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_DESTROY:
        g_app.quit = true;
        return 0;
    case WM_KEYDOWN:
        if (wp >= '1' && wp <= '4') {
            g_app.variant = int(wp - '1');
        } else if (wp == VK_TAB) {
            g_app.variant = (g_app.variant + 1) % kVariantCount;
        } else if (wp == VK_SPACE) {
            g_app.paused = !g_app.paused;
        } else if (wp == 'M') {
            g_app.maskOn = !g_app.maskOn;
        } else if (wp == 'B') {
            g_app.sceneOn = !g_app.sceneOn;
        } else if (wp == 'K') {
            g_app.chOn = !g_app.chOn;
        } else if (wp == 'O') {
            g_app.freeCam = !g_app.freeCam;
            if (g_app.freeCam) {
                if (const Scene* scene = ActiveScene()) SyncFreeCamera(*scene);
            }
            Log("shaderlab: free camera %s", g_app.freeCam ? "on (WASD/QE, RMB look)" : "off");
        } else if (wp == 'I') {
            float dir[3];
            CameraDir(g_app.camYaw, g_app.camPitch, dir);
            const Scene* scene = ActiveScene();
            Log("shaderlab: camera preset eye (%.4f, %.4f, %.4f) forward (%.4f, %.4f, %.4f)",
                g_app.camEye[0], g_app.camEye[1], g_app.camEye[2],
                dir[0], dir[1], dir[2]);
            Log("shaderlab: camera yaw %.4f pitch %.4f fov 45.0 scene %s",
                g_app.camYaw, g_app.camPitch, scene ? scene->path.c_str() : "-");
        } else if (wp == 'N') {
            g_app.tintPreset = (g_app.tintPreset + 1) % 3;
        } else if (wp == 'R') {
            ResetRect();
        } else if (wp == VK_F5) {
            LoadShaders(g_app.dev);
        } else if (wp == VK_F12) {
            g_app.capture = true;
        } else if (wp == VK_ESCAPE) {
            g_app.quit = true;
        }
        return 0;
    case WM_LBUTTONDOWN: {
        Rect* r = ActiveRect();
        if (r) {
            g_app.dragging = true;
            g_app.dragStart = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            g_app.dragRectStart = *r;
            SetCapture(hwnd);
        }
        return 0;
    }
    case WM_MOUSEMOVE: {
        if (g_app.looking) {
            const int x = GET_X_LPARAM(lp), y = GET_Y_LPARAM(lp);
            g_app.camYaw += float(x - g_app.lookLast.x) * 0.0035f;
            g_app.camPitch = Clamp(g_app.camPitch - float(y - g_app.lookLast.y) * 0.0035f,
                                   -1.45f, 1.45f);
            g_app.lookLast = { x, y };
        }
        if (g_app.dragging) {
            Rect* r = ActiveRect();
            if (r) {
                const float dx = float(GET_X_LPARAM(lp) - g_app.dragStart.x);
                const float dy = float(GET_Y_LPARAM(lp) - g_app.dragStart.y);
                *r = { g_app.dragRectStart.x0 + dx, g_app.dragRectStart.y0 + dy,
                       g_app.dragRectStart.x1 + dx, g_app.dragRectStart.y1 + dy };
            }
        }
        return 0;
    }
    case WM_RBUTTONDOWN:
        if (g_app.freeCam) {
            g_app.looking = true;
            g_app.lookLast = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            SetCapture(hwnd);
        }
        return 0;
    case WM_RBUTTONUP:
        g_app.looking = false;
        ReleaseCapture();
        return 0;
    case WM_LBUTTONUP:
        g_app.dragging = false;
        ReleaseCapture();
        return 0;
    case WM_MOUSEWHEEL: {
        const int delta = GET_WHEEL_DELTA_WPARAM(wp);
        if (g_app.variant == kGlass)
            g_app.distortion = Clamp(g_app.distortion + delta / 120.0f * 0.005f, 0.0f, 0.12f);
        else if (g_app.variant == kFloor || g_app.variant == kWater)
            g_app.reflection = Clamp(g_app.reflection + delta / 120.0f * 0.05f, 0.0f, 1.0f);
        return 0;
    }
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

static bool CreateDevice() {
    g_app.d3d = Direct3DCreate9(D3D_SDK_VERSION);
    if (!g_app.d3d) {
        Log("shaderlab: Direct3DCreate9 failed");
        return false;
    }
    D3DCAPS9 caps{};
    const D3DDEVTYPE types[2] = { D3DDEVTYPE_HAL, D3DDEVTYPE_REF };
    D3DPRESENT_PARAMETERS pp{};
    pp.BackBufferWidth = kWidth;
    pp.BackBufferHeight = kHeight;
    pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    pp.BackBufferCount = 1;
    pp.MultiSampleType = D3DMULTISAMPLE_NONE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.hDeviceWindow = g_app.window;
    pp.Windowed = TRUE;
    pp.EnableAutoDepthStencil = FALSE;
    pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;

    for (D3DDEVTYPE type : types) {
        if (FAILED(g_app.d3d->GetDeviceCaps(D3DADAPTER_DEFAULT, type, &caps))) continue;
        Log("shaderlab: %s, pixel shader 0x%08X, vertex shader 0x%08X",
            type == D3DDEVTYPE_HAL ? "HAL" : "REF",
            caps.PixelShaderVersion, caps.VertexShaderVersion);
        if (FAILED(g_app.d3d->CreateDevice(D3DADAPTER_DEFAULT, type, g_app.window,
                                           D3DCREATE_SOFTWARE_VERTEXPROCESSING, &pp,
                                           &g_app.dev))) {
            g_app.dev = nullptr;
            continue;
        }
        return true;
    }
    Log("shaderlab: no D3D9 device (HAL or REF)");
    return false;
}

static bool CreateTextures() {
    IDirect3DDevice9* dev = g_app.dev;
    Bitmap sceneBitmap;
    const std::string scenePath = ExeDir() + "scene.bmp";
    if (LoadBMP(scenePath, &sceneBitmap)) {
        Log("shaderlab: backdrop %s (%dx%d)", scenePath.c_str(), sceneBitmap.width,
            sceneBitmap.height);
        g_app.scene = MakeTexture(dev, sceneBitmap.width, sceneBitmap.height,
                                  sceneBitmap.pixels.data());
    } else {
        std::vector<uint32_t> px;
        BuildScene(px, kWidth, kHeight);
        g_app.scene = MakeTexture(dev, kWidth, kHeight, px.data());
        Log("shaderlab: procedural backdrop (drop scene.bmp beside the exe to use a capture)");
    }

    std::vector<uint32_t> px;
    MakeNoise(px, 128, 128);   g_app.noise = MakeTexture(dev, 128, 128, px.data());
    const uint32_t whitePx = 0xFFFFFFFFu;
    g_app.white = MakeTexture(dev, 1, 1, &whitePx);
    MakeEnv(px, 64, 64);       g_app.env = MakeTexture(dev, 64, 64, px.data());
    MakeWater(px, 128, 128, 0.0f);  g_app.waterA = MakeTexture(dev, 128, 128, px.data());
    MakeWater(px, 128, 128, 1.7f);  g_app.waterB = MakeTexture(dev, 128, 128, px.data());
    MakeMask(px, 128, 128);    g_app.mask = MakeTexture(dev, 128, 128, px.data());
    MakeFloor(px, 256, 256);   g_app.floor = MakeTexture(dev, 256, 256, px.data());

    // Retail pane atlas (the top-left window of shop_window.png), for the
    // gradient/muntins the glass shader lays over the refracted frame.
    Bitmap atlas;
    if (DecodeImageFile(g_panePath, &atlas, nullptr)) {
        // The retail atlas packs the big window top-left, the small window
        // bottom-left and the curtains on the right; the big pane is the
        // top-left quarter.
        const int size = std::min(atlas.width, atlas.height) / 2;
        Bitmap pane = CropBitmap(atlas, 0, 0, size, size);
        g_app.pane = MakeTexture(dev, pane.width, pane.height, pane.pixels.data());
        Log("shaderlab: pane atlas %s (%dx%d)", g_panePath.c_str(), atlas.width,
            atlas.height);
    } else {
        MakePane(px, 256, 256);
        g_app.pane = MakeTexture(dev, 256, 256, px.data());
        Log("shaderlab: procedural pane");
    }

    // Character billboard: frame 0 of the idle strip, or a silhouette.
    Bitmap chr;
    if (DecodeImageFile(g_charPath, &chr, nullptr) && chr.height >= 32) {
        const int cell = chr.height;
        Bitmap frame = CropBitmap(chr, 0, 0, std::min(cell, chr.width), cell);
        g_app.chr = MakeTexture(dev, frame.width, frame.height, frame.pixels.data());
        Log("shaderlab: character %s (%dx%d)", g_charPath.c_str(), chr.width, chr.height);
    } else {
        MakeChar(px, 96, 96);
        g_app.chr = MakeTexture(dev, 96, 96, px.data());
        Log("shaderlab: procedural character");
    }

    // The retail water series, packed 6x5 (umi.sequence.json) - 30 live frames.
    Bitmap sheet;
    if (DecodeImageFile(g_sheetPath, &sheet, nullptr) && sheet.width >= 6 && sheet.height >= 5) {
        const int cw = sheet.width / 6, ch = sheet.height / 5;
        for (int f = 0; f < 30; ++f) {
            Bitmap frame = CropBitmap(sheet, (f % 6) * cw, (f / 6) * ch, cw, ch);
            if (IDirect3DTexture9* t = MakeTexture(dev, cw, ch, frame.pixels.data()))
                g_app.umi.push_back(t);
        }
        Log("shaderlab: water sequence %s (%dx%d, %zu frames)", g_sheetPath.c_str(),
            sheet.width, sheet.height, g_app.umi.size());
    } else {
        Log("shaderlab: no water sheet at %s (procedural water)", g_sheetPath.c_str());
    }

    // Real stages: shop for the interior effects, dungeon for the water plane.
    if (!g_scenePath.empty()) LoadScene(dev, g_scenePath, g_shop);
    if (!g_waterPath.empty()) LoadScene(dev, g_waterPath, g_dungeon);
    if (!CreateSceneTarget()) Log("shaderlab: scene target unavailable");

    if (g_app.freeCam) {
        if (g_shop.loaded) SyncFreeCamera(g_shop);
        else if (g_dungeon.loaded) SyncFreeCamera(g_dungeon);
    }

    if (g_shop.loaded) {
        float view[16], proj[16];
        if (g_app.freeCam) FreeCamera(g_shop, view, proj);
        else ShopCamera(view, proj);
        LogSceneView(g_shop, g_app.freeCam ? "shop/free" : "shop/retail", view, proj);
    }
    if (g_dungeon.loaded) {
        float view[16], proj[16];
        if (g_app.freeCam) FreeCamera(g_dungeon, view, proj);
        else OrbitCamera(g_dungeon, view, proj);
        LogSceneView(g_dungeon, g_app.freeCam ? "dungeon/free" : "dungeon/orbit",
                     view, proj);
    }

    return g_app.scene && g_app.noise && g_app.env && g_app.waterA && g_app.waterB &&
           g_app.mask && g_app.floor;
}

static void ReleaseAll() {
    for (auto& e : g_effects) {
        if (e.shader) e.shader->Release();
        e.shader = nullptr;
    }
    for (auto& e : g_sceneFx) {
        if (e.shader) e.shader->Release();
        e.shader = nullptr;
    }
    IDirect3DTexture9* texs[] = { g_app.scene, g_app.noise, g_app.env, g_app.waterA,
                                  g_app.waterB, g_app.mask, g_app.floor, g_app.pane,
                                  g_app.chr, g_app.white };
    for (auto* t : texs)
        if (t) t->Release();
    for (IDirect3DTexture9* t : g_app.umi)
        if (t) t->Release();
    g_app.umi.clear();
    if (g_app.sceneRTSurf) g_app.sceneRTSurf->Release();
    if (g_app.sceneCopySurf) g_app.sceneCopySurf->Release();
    if (g_app.sceneDepth) g_app.sceneDepth->Release();
    if (g_app.sceneRT) g_app.sceneRT->Release();
    if (g_app.sceneCopy) g_app.sceneCopy->Release();
    if (g_app.backbuffer) g_app.backbuffer->Release();
    g_app.sceneRTSurf = nullptr;
    g_app.sceneCopySurf = nullptr;
    g_app.sceneDepth = nullptr;
    g_app.sceneRT = nullptr;
    g_app.sceneCopy = nullptr;
    g_app.backbuffer = nullptr;
    ReleaseScene(g_shop);
    ReleaseScene(g_dungeon);
    g_app.scene = g_app.noise = g_app.env = g_app.waterA = g_app.waterB = g_app.mask =
        g_app.floor = g_app.pane = g_app.chr = nullptr;
    if (g_app.dev) g_app.dev->Release();
    if (g_app.d3d) g_app.d3d->Release();
    g_app.dev = nullptr;
    g_app.d3d = nullptr;
}

// ---------------------------------------------------------------------------
// Main
// ---------------------------------------------------------------------------

int main(int argc, char** argv) {
    bool selftest = false;
    std::string outDir = ExeDir() + "shots";
    std::string recetteDir;
    std::string shotVariant;
    float camEye[3] = { 0, 0, 0 }, camAt[3] = { 0, 0, 0 };
    bool haveCamEye = false, haveCamAt = false;
    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        const bool has = i + 1 < argc;
        if (strcmp(a, "--selftest") == 0) {
            selftest = true;
            if (has && argv[i + 1][0] != '-') outDir = argv[++i];
        } else if (strcmp(a, "--recette") == 0 && has) {
            recetteDir = argv[++i];
        } else if (strcmp(a, "--scene") == 0 && has) {
            g_scenePath = argv[++i];
        } else if (strcmp(a, "--water") == 0 && has) {
            g_waterPath = argv[++i];
        } else if (strcmp(a, "--char") == 0 && has) {
            g_charPath = argv[++i];
        } else if (strcmp(a, "--pane") == 0 && has) {
            g_panePath = argv[++i];
        } else if (strcmp(a, "--sheet") == 0 && has) {
            g_sheetPath = argv[++i];
        } else if (strcmp(a, "--orbit") == 0) {
            g_app.freeCam = true;  // start in the free camera, framed on the stage
        } else if (strcmp(a, "--cameye") == 0 && has) {
            haveCamEye = sscanf(argv[++i], "%f,%f,%f",
                                &camEye[0], &camEye[1], &camEye[2]) == 3;
        } else if (strcmp(a, "--camat") == 0 && has) {
            haveCamAt = sscanf(argv[++i], "%f,%f,%f",
                               &camAt[0], &camAt[1], &camAt[2]) == 3;
        } else if (strcmp(a, "--shot") == 0 && has) {
            shotVariant = argv[++i];
        } else if (strcmp(a, "--tod") == 0 && has) {
            const char* v = argv[++i];
            if (strcmp(v, "dusk") == 0) g_app.tintPreset = 1;
            else if (strcmp(v, "night") == 0) g_app.tintPreset = 2;
            else g_app.tintPreset = 0;
        } else if (strcmp(a, "--flipz") == 0) {
            g_flipZ = true;
        } else if (strcmp(a, "--cull") == 0 && has) {
            const char* m = argv[++i];
            g_cullMode = strcmp(m, "none") == 0 ? D3DCULL_NONE
                       : strcmp(m, "cw") == 0   ? D3DCULL_CW
                                                : D3DCULL_CCW;
        }
    }
    if (!recetteDir.empty()) {
        if (g_scenePath.empty())
            g_scenePath = AssetUnder(recetteDir, "xfile\\shop\\shop_1st.glb");
        if (g_waterPath.empty())
            g_waterPath = AssetUnder(recetteDir, "xfile\\turibasi\\dun_turi03.glb");
        if (g_charPath.empty())
            g_charPath = AssetUnder(recetteDir, "bmp\\chr\\chr00_idle_right.png");
        if (g_panePath.empty())
            g_panePath = AssetUnder(recetteDir, "xfile\\shop\\shop_window.png");
        if (g_sheetPath.empty())
            g_sheetPath = AssetUnder(recetteDir, "bmp\\umi\\umi_sheet.png");
    }
    if (g_scenePath.empty()) g_scenePath = JoinDir(ExeDir(), "scene.glb");
    if (g_waterPath.empty()) g_waterPath = JoinDir(ExeDir(), "water.glb");
    if (g_charPath.empty()) g_charPath = JoinDir(ExeDir(), "char.png");
    if (g_panePath.empty()) g_panePath = JoinDir(ExeDir(), "pane.png");
    if (g_sheetPath.empty()) g_sheetPath = JoinDir(ExeDir(), "umi_sheet.png");

    if (!LoadAssembler()) return 2;

    WNDCLASSEXA wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleA(nullptr);
    wc.hCursor = LoadCursorA(nullptr, IDC_ARROW);
    wc.lpszClassName = "ShaderLabWnd";
    RegisterClassExA(&wc);

    RECT rc{ 0, 0, kWidth, kHeight };
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
    g_app.window = CreateWindowExA(0, wc.lpszClassName, "ShaderLab", WS_OVERLAPPEDWINDOW,
                                   CW_USEDEFAULT, CW_USEDEFAULT, rc.right - rc.left,
                                   rc.bottom - rc.top, nullptr, nullptr, wc.hInstance, nullptr);
    if (!g_app.window) {
        Log("shaderlab: CreateWindow failed");
        return 2;
    }

    if (!CreateDevice() || !CreateTextures()) {
        ReleaseAll();
        return 2;
    }
    LoadShaders(g_app.dev);

    if (haveCamEye && haveCamAt) {
        g_app.freeCam = true;
        g_app.camFixed = true;
        float dir[3] = { camAt[0] - camEye[0], camAt[1] - camEye[1],
                         camAt[2] - camEye[2] };
        const float len = sqrtf(dir[0]*dir[0] + dir[1]*dir[1] + dir[2]*dir[2]);
        if (len > 1e-4f) for (float& d : dir) d /= len;
        for (int i = 0; i < 3; ++i) g_app.camEye[i] = camEye[i];
        CameraAngles(dir, &g_app.camYaw, &g_app.camPitch);
        g_app.camScene = ActiveScene();
        Log("shaderlab: camera from args eye (%.1f, %.1f, %.1f) at (%.1f, %.1f, %.1f)",
            camEye[0], camEye[1], camEye[2], camAt[0], camAt[1], camAt[2]);
        if (const Scene* scene = ActiveScene()) {
            float view[16], proj[16];
            FreeCamera(*scene, view, proj);
            LogSceneView(*scene, "args", view, proj);
        }
    }

    g_app.dev->SetRenderState(D3DRS_LIGHTING, FALSE);
    g_app.dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    g_app.dev->SetRenderState(D3DRS_ZENABLE, FALSE);
    g_app.dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    g_app.dev->SetFVF(kFvf);

    ShowWindow(g_app.window, SW_SHOW);
    UpdateWindow(g_app.window);

    if (!shotVariant.empty()) {
        int v = -1;
        for (int i = 0; i < kVariantCount; ++i)
            if (shotVariant == kVariantName[i]) v = i;
        if (v < 0) {
            Log("shaderlab: --shot wants one of glass|floor|water|tint");
            ReleaseAll();
            return 2;
        }
        g_app.variant = v;
        if (g_app.camFixed) {
            if (const Scene* scene = ActiveScene()) {
                float view[16], proj[16];
                FreeCamera(*scene, view, proj);
                LogSceneView(*scene, "shot", view, proj);
            }
        }
        for (int f = 0; f < 30; ++f) {
            g_app.time += 1.0 / 60.0;
            RenderFrame();
        }
        const std::string path = "shot_" + shotVariant + ".bmp";
        Log("shaderlab: shot %s -> %s", shotVariant.c_str(),
            CaptureFrame(path) ? path.c_str() : "FAILED");
        ReleaseAll();
        return 0;
    }

    if (selftest) {
        CreateDirectoryA(outDir.c_str(), nullptr);
        auto preset = [](float ex, float ey, float ez, float ax, float ay, float az) {
            g_app.freeCam = true;
            g_app.camFixed = true;
            const float dir[3] = { ax - ex, ay - ey, az - ez };
            float len = sqrtf(dir[0]*dir[0] + dir[1]*dir[1] + dir[2]*dir[2]);
            if (len < 1e-4f) len = 1.0f;
            const float unit[3] = { dir[0] / len, dir[1] / len, dir[2] / len };
            g_app.camEye[0] = ex; g_app.camEye[1] = ey; g_app.camEye[2] = ez;
            CameraAngles(unit, &g_app.camYaw, &g_app.camPitch);
            g_app.camScene = ActiveScene();
        };
        // Backdrop reference: the retail shop framing, no effect quad.
        g_app.variant = -1;
        RenderFrame();
        CaptureFrame(outDir + "\\backdrop.bmp");
        for (int v = 0; v < kVariantCount; ++v) {
            g_app.variant = v;
            if (v == kTint) {
                g_app.tintPreset = 1;  // dusk, so the grade is visible
                g_app.freeCam = false;
            } else if (v == kGlass) {
                preset(20, 25, 5, 20, 25, -45);     // facing the shop window
            } else if (v == kFloor) {
                preset(15, 12, 45, 15, 0, 5);       // looking across the floor
            } else if (v == kWater) {
                // OrbitCamera frames the whole dungeon pond + bridge.
                g_app.freeCam = false;
            }
            for (int f = 0; f < 30; ++f) {
                g_app.time += 1.0 / 60.0;
                RenderFrame();
            }
            const std::string path = outDir + "\\" + kVariantName[v] + ".bmp";
            const bool ok = CaptureFrame(path);
            Log("shaderlab: selftest %s -> %s", kVariantName[v], ok ? path.c_str() : "FAILED");
            g_app.dev->Present(nullptr, nullptr, nullptr, nullptr);
        }
        ReleaseAll();
        return 0;
    }

    LARGE_INTEGER freq{}, prev{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&prev);

    while (!g_app.quit) {
        MSG msg;
        while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) g_app.quit = true;
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
        if (g_app.quit) break;

        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        const double dt = double(now.QuadPart - prev.QuadPart) / double(freq.QuadPart);
        prev = now;

        if (!g_app.paused) g_app.time += Clamp(float(dt), 0.0f, 0.1f);
        UpdateFreeCamera(Clamp(float(dt), 0.0f, 0.1f));
        g_app.titleClock += dt;
        g_app.fpsClock += dt;
        ++g_app.frames;
        if (g_app.fpsClock >= 0.25) {
            g_app.fps = int(g_app.frames / g_app.fpsClock);
            g_app.frames = 0;
            g_app.fpsClock = 0;
        }
        if (g_app.titleClock >= 0.25) {
            UpdateTitle();
            g_app.titleClock = 0;
        }

        RenderFrame();
        if (g_app.capture) {
            g_app.capture = false;
            const std::string path = std::string("shot_") + kVariantName[g_app.variant] + ".bmp";
            Log("shaderlab: capture %s -> %s", kVariantName[g_app.variant],
                CaptureFrame(path) ? path.c_str() : "FAILED");
        }
        g_app.dev->Present(nullptr, nullptr, nullptr, nullptr);
    }

    ReleaseAll();
    return 0;
}
