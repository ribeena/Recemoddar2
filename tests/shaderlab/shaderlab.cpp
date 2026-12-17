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
#include <windows.h>
#include <d3d9.h>
#include <windowsx.h>
#include <cstdio>
#include <cstdarg>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <string>
#include <vector>

#pragma comment(lib, "d3d9.lib")
#pragma comment(lib, "user32.lib")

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

    int variant = kGlass;
    Rect glass{ 600, 100, 880, 360 };
    Rect floorRect{ 0, 380, 960, 540 };
    Rect waterRect{ 560, 400, 900, 520 };

    double time = 0.0;
    bool paused = false;
    bool maskOn = true;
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

// ---------------------------------------------------------------------------
// Rendering
// ---------------------------------------------------------------------------

static void SetBlend(IDirect3DDevice9* dev, bool enabled, DWORD src = D3DBLEND_SRCALPHA,
                     DWORD dst = D3DBLEND_INVSRCALPHA) {
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, enabled ? TRUE : FALSE);
    dev->SetRenderState(D3DRS_SRCBLEND, src);
    dev->SetRenderState(D3DRS_DESTBLEND, dst);
}

static void DrawBackdrop(IDirect3DDevice9* dev) {
    dev->SetPixelShader(nullptr);
    SetTextureStage(dev, 0, g_app.scene, D3DTADDRESS_CLAMP);
    dev->SetTexture(1, nullptr);
    dev->SetTexture(2, nullptr);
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
    SetTextureStage(dev, 0, g_app.scene, D3DTADDRESS_CLAMP);
    SetTextureStage(dev, 1, g_app.noise, D3DTADDRESS_WRAP);
    SetTextureStage(dev, 2, g_app.env, D3DTADDRESS_CLAMP);
    SetBlend(dev, true);

    const float c0[4] = { float(g_app.time), g_app.distortion, 0.92f, 0.07f };
    const float c1[4] = { 1.0f, g_app.maskOn ? 1.0f : 0.0f, float(kWidth) / kHeight, 0 };
    dev->SetPixelShaderConstantF(0, c0, 1);
    dev->SetPixelShaderConstantF(1, c1, 1);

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
        v[i].u2 = (x - r.x0) / w;           // env
        v[i].v2 = (y - r.y0) / h;
    }
    dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(V));
}

static void DrawFloor(IDirect3DDevice9* dev) {
    dev->SetPixelShader(g_effects[kFloor].shader);
    SetTextureStage(dev, 0, g_app.floor, D3DTADDRESS_WRAP);
    SetTextureStage(dev, 1, g_app.scene, D3DTADDRESS_CLAMP);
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
        v[i].v1 = Clamp(2 * kHorizon * kHeight - y, 0, kHeight) / kHeight;
        v[i].u2 = (x - r.x0) / 128.0f;      // mask
        v[i].v2 = (y - r.y0) / 128.0f;
    }
    dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(V));
}

static void DrawWater(IDirect3DDevice9* dev) {
    dev->SetPixelShader(g_effects[kWater].shader);
    SetTextureStage(dev, 0, g_app.waterA, D3DTADDRESS_WRAP);
    SetTextureStage(dev, 1, g_app.waterB, D3DTADDRESS_WRAP);
    SetTextureStage(dev, 2, g_app.env, D3DTADDRESS_WRAP);
    SetBlend(dev, true);

    const float t = float(g_app.time);
    const float c0[4] = { 0.70f, 0, 0.55f, g_app.maskOn ? g_app.reflection : 0.0f };
    dev->SetPixelShaderConstantF(0, c0, 1);

    const Rect& r = g_app.waterRect;
    V v[4];
    QuadVerts(v, r);
    const float uvs[4][2] = { { r.x0, r.y0 }, { r.x1, r.y0 }, { r.x0, r.y1 }, { r.x1, r.y1 } };
    for (int i = 0; i < 4; ++i) {
        const float x = uvs[i][0], y = uvs[i][1];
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
    SetTextureStage(dev, 0, g_app.scene, D3DTADDRESS_CLAMP);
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

static void RenderFrame() {
    IDirect3DDevice9* dev = g_app.dev;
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
    snprintf(title, sizeof(title),
             "ShaderLab - %s | %s | t=%.1f%s | dist=%.3f refl=%.2f | %s | %d fps",
             kVariantName[g_app.variant], e.shader ? "ok" : "FALLBACK",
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

    return g_app.scene && g_app.noise && g_app.env && g_app.waterA && g_app.waterB &&
           g_app.mask && g_app.floor;
}

static void ReleaseAll() {
    for (auto& e : g_effects) {
        if (e.shader) e.shader->Release();
        e.shader = nullptr;
    }
    IDirect3DTexture9* texs[] = { g_app.scene, g_app.noise, g_app.env, g_app.waterA,
                                  g_app.waterB, g_app.mask, g_app.floor };
    for (auto* t : texs)
        if (t) t->Release();
    g_app.scene = g_app.noise = g_app.env = g_app.waterA = g_app.waterB = g_app.mask =
        g_app.floor = nullptr;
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
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--selftest") == 0) {
            selftest = true;
            if (i + 1 < argc && argv[i + 1][0] != '-') outDir = argv[++i];
        }
    }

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
