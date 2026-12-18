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

struct ScenePart {
    UINT verts = 0;
    int material = -1;
    bool water = false;  // material name contains "mizu"
};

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

static bool ContainsNoCase(const std::string& text, const char* needle) {
    std::string hay = text, n = needle;
    for (char& c : hay) c = (char)tolower((unsigned char)c);
    for (char& c : n) c = (char)tolower((unsigned char)c);
    return hay.find(n) != std::string::npos;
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
static bool LoadScene(IDirect3DDevice9* dev, const std::string& path, Scene& scene,
                      bool animeWater) {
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
        if (part.materialIndex < scene.mesh.materials.size()) {
            const std::string& name = scene.mesh.materials[part.materialIndex].name;
            gpu.water = animeWater && ContainsNoCase(name, "mizu");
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

    int waterParts = 0;
    for (const ScenePart& p : scene.parts) if (p.water) ++waterParts;
    Log("shaderlab: scene %s: %zu parts, %zu materials, radius %.1f%s", path.c_str(),
        scene.parts.size(), scene.mesh.materials.size(), scene.radius,
        waterParts ? " (water plane found)" : "");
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

static void DrawSceneMesh(IDirect3DDevice9* dev, const Scene& scene, bool skipWater,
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
            if (!part.verts || (skipWater && part.water)) continue;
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
    std::vector<IDirect3DTexture9*> umi; // live 30-frame water sequence

    // Scene render target: the 3D backdrop, and the t0 stand-in for the
    // in-game CopyRects snapshot.
    IDirect3DTexture9* sceneRT = nullptr;
    IDirect3DSurface9* sceneRTSurf = nullptr;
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
    bool orbitShop = false; // debug: frame the whole shop mesh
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
        Log("  %-26s %4dx%-4d at (%4.0f,%4.0f)%s", name, int(w), int(h), x0, y0,
            part.water ? " water" : "");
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
    dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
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

// The water parts drawn with the water shader and the live umi frames. The
// converted .x water planes carry their own UVs, so the shader needs no
// screen-space quad: this is the shape the in-game hook would shade.
static void DrawWaterParts(IDirect3DDevice9* dev, const Scene& scene,
                           const float view[16], const float proj[16]) {
    if (!scene.loaded || !g_effects[kWater].shader) return;

    IDirect3DTexture9* frameA = g_app.waterA;
    IDirect3DTexture9* frameB = g_app.waterB;
    if (!g_app.umi.empty()) {
        const int n = int(g_app.umi.size());
        const int base = int(g_app.time * 20.0) % n;
        frameA = g_app.umi[size_t(base)];
        frameB = g_app.umi[size_t((base + 7) % n)];
    }
    dev->SetPixelShader(g_effects[kWater].shader);
    SetTextureStage(dev, 0, frameA, D3DTADDRESS_WRAP);
    SetTextureStage(dev, 1, frameB, D3DTADDRESS_WRAP);
    SetTextureStage(dev, 2, g_app.env, D3DTADDRESS_WRAP);
    // c0 = (tint, unused, alpha, reflection)
    const float c0[4] = { 0.85f, 0, 0.92f, g_app.maskOn ? 0.25f : 0.0f };
    dev->SetPixelShaderConstantF(0, c0, 1);

    dev->SetTransform(D3DTS_VIEW, (const D3DMATRIX*)view);
    dev->SetTransform(D3DTS_PROJECTION, (const D3DMATRIX*)proj);
    dev->SetFVF(rec2::model::kVertexFvf);
    dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_ZENABLE, TRUE);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_CULLMODE, g_cullMode);
    SetBlend(dev, true);
    for (size_t i = 0; i < scene.parts.size(); ++i) {
        const ScenePart& part = scene.parts[i];
        if (!part.water || !part.verts) continue;
        const rec2::model::Part& src = scene.mesh.parts[i];
        if (src.indices.empty()) continue;
        dev->DrawIndexedPrimitiveUP(D3DPT_TRIANGLELIST, 0, part.verts,
                                    UINT(src.indices.size() / 3),
                                    src.indices.data(), D3DFMT_INDEX32,
                                    src.vertices.data(),
                                    sizeof(rec2::model::Vertex));
    }
    dev->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
    SetBlend(dev, false);
    dev->SetPixelShader(nullptr);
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
    if (g_app.variant == kWater || g_app.orbitShop) OrbitCamera(*scene, view, proj);
    else ShopCamera(view, proj);
    DrawSceneMesh(dev, *scene, g_app.variant == kWater, view, proj);
    if (g_app.variant == kWater) DrawWaterParts(dev, *scene, view, proj);
    if (g_app.chOn && g_app.variant != kWater) DrawCharacter(dev, view, proj);

    dev->EndScene();
    dev->SetRenderTarget(0, g_app.backbuffer);
    dev->SetDepthStencilSurface(nullptr);
    g_app.sceneDrawn = true;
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
        if (g_app.variant == kGlass) DrawGlass(dev);
        else if (g_app.variant == kFloor) DrawFloor(dev);
        else DrawWater(dev);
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
            g_app.orbitShop = !g_app.orbitShop;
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
    if (!g_scenePath.empty()) LoadScene(dev, g_scenePath, g_shop, /*animeWater=*/false);
    if (!g_waterPath.empty()) LoadScene(dev, g_waterPath, g_dungeon, /*animeWater=*/true);
    if (!CreateSceneTarget()) Log("shaderlab: scene target unavailable");

    if (g_shop.loaded) {
        float view[16], proj[16];
        if (g_app.orbitShop) OrbitCamera(g_shop, view, proj);
        else ShopCamera(view, proj);
        LogSceneView(g_shop, g_app.orbitShop ? "shop/orbit" : "shop/retail", view, proj);
    }
    if (g_dungeon.loaded) {
        float view[16], proj[16];
        OrbitCamera(g_dungeon, view, proj);
        LogSceneView(g_dungeon, "dungeon/orbit", view, proj);
    }

    return g_app.scene && g_app.noise && g_app.env && g_app.waterA && g_app.waterB &&
           g_app.mask && g_app.floor;
}

static void ReleaseAll() {
    for (auto& e : g_effects) {
        if (e.shader) e.shader->Release();
        e.shader = nullptr;
    }
    IDirect3DTexture9* texs[] = { g_app.scene, g_app.noise, g_app.env, g_app.waterA,
                                  g_app.waterB, g_app.mask, g_app.floor, g_app.pane,
                                  g_app.chr };
    for (auto* t : texs)
        if (t) t->Release();
    for (IDirect3DTexture9* t : g_app.umi)
        if (t) t->Release();
    g_app.umi.clear();
    if (g_app.sceneRTSurf) g_app.sceneRTSurf->Release();
    if (g_app.sceneDepth) g_app.sceneDepth->Release();
    if (g_app.sceneRT) g_app.sceneRT->Release();
    if (g_app.backbuffer) g_app.backbuffer->Release();
    g_app.sceneRTSurf = nullptr;
    g_app.sceneDepth = nullptr;
    g_app.sceneRT = nullptr;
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
            g_app.orbitShop = true;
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

    g_app.dev->SetRenderState(D3DRS_LIGHTING, FALSE);
    g_app.dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    g_app.dev->SetRenderState(D3DRS_ZENABLE, FALSE);
    g_app.dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    g_app.dev->SetFVF(kFvf);

    ShowWindow(g_app.window, SW_SHOW);
    UpdateWindow(g_app.window);

    if (selftest) {
        CreateDirectoryA(outDir.c_str(), nullptr);
        // Backdrop reference (no effect quad).
        g_app.variant = -1;
        RenderFrame();
        CaptureFrame(outDir + "\\backdrop.bmp");
        for (int v = 0; v < kVariantCount; ++v) {
            g_app.variant = v;
            if (v == kTint) g_app.tintPreset = 1;  // dusk, so the grade is visible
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
