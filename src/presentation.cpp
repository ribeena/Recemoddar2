#include "presentation.h"

#include "config.h"
#include "log.h"
#include "proxy.h"
#include "runtime_patch.h"
#include "texture_patch.h"

#include <cstring>
#include <string>

namespace rec2 {
namespace present {

namespace {

// ---------------------------------------------------------------------------
// Function-pointer helpers. All calls go through the *original* vtable entries
// captured by proxy.cpp, never through our own thunks.
// ---------------------------------------------------------------------------

template <typename Fn>
Fn Dev(int slot) {
    return reinterpret_cast<Fn>(RealDeviceSlot(slot));
}

using CreateTextureFn = HRESULT (WINAPI*)(void*, UINT, UINT, UINT, DWORD, DWORD,
                                         DWORD, void**);
using GetBackBufferFn = HRESULT (WINAPI*)(void*, UINT, DWORD, void**);
using CreateDepthFn   = HRESULT (WINAPI*)(void*, UINT, UINT, DWORD, DWORD, void**);
using SetRenderTargetFn = HRESULT (WINAPI*)(void*, void*, void*);
using GetRenderTargetFn = HRESULT (WINAPI*)(void*, void**);
using SetViewportFn   = HRESULT (WINAPI*)(void*, const Viewport8*);
using ClearFn         = HRESULT (WINAPI*)(void*, DWORD, const void*, DWORD, DWORD,
                                          float, DWORD);
using BeginSceneFn    = HRESULT (WINAPI*)(void*);
using EndSceneFn      = HRESULT (WINAPI*)(void*);
using SetRenderStateFn = HRESULT (WINAPI*)(void*, DWORD, DWORD);
using GetRenderStateFn = HRESULT (WINAPI*)(void*, DWORD, DWORD*);
using SetTextureFn    = HRESULT (WINAPI*)(void*, DWORD, void*);
using GetTextureFn    = HRESULT (WINAPI*)(void*, DWORD, void**);
using SetTssFn        = HRESULT (WINAPI*)(void*, DWORD, DWORD, DWORD);
using GetTssFn        = HRESULT (WINAPI*)(void*, DWORD, DWORD, DWORD*);
using SetVertexShaderFn = HRESULT (WINAPI*)(void*, DWORD);
using GetVertexShaderFn = HRESULT (WINAPI*)(void*, DWORD*);
using DrawUpFn        = HRESULT (WINAPI*)(void*, DWORD, UINT, const void*, UINT);
using TestCoopFn      = HRESULT (WINAPI*)(void*);
using ResetFn         = HRESULT (WINAPI*)(void*, void*);

using CreatePixelShaderFn      = HRESULT (WINAPI*)(void*, const DWORD*, DWORD*);
using SetPixelShaderFn         = HRESULT (WINAPI*)(void*, DWORD);
using GetPixelShaderFn         = HRESULT (WINAPI*)(void*, DWORD*);
using DeletePixelShaderFn      = HRESULT (WINAPI*)(void*, DWORD);
using SetPixelShaderConstantFn = HRESULT (WINAPI*)(void*, DWORD, const void*, DWORD);

using SurfaceLockFn   = HRESULT (WINAPI*)(void*, LockedRect8*, const void*, DWORD);
using SurfaceUnlockFn = HRESULT (WINAPI*)(void*);
using GetSurfaceLevelFn = HRESULT (WINAPI*)(void*, UINT, void**);
using ReleaseFn       = ULONG (WINAPI*)(void*);

void ReleaseObj(void* obj) {
    if (obj) reinterpret_cast<ReleaseFn>((*(void***)obj)[2])(obj);
}

void* SurfaceLevel(void* texture, UINT level) {
    void* surf = nullptr;
    auto fn = reinterpret_cast<GetSurfaceLevelFn>((*(void***)texture)[15]);
    if (FAILED(fn(texture, level, &surf))) return nullptr;
    return surf;
}

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------

void* g_device   = nullptr;
HWND  g_hwnd     = nullptr;
Plan  g_plan;
bool  g_active   = false;

// The game's window class attaches a menu bar ("File"). We detach it so it does
// not draw over the presentation; "MenuBar=alt" re-attaches it while Alt is held.
HMENU g_gameMenu = nullptr;
bool  g_altMenuShown = false;

void* g_offTex   = nullptr;   // IDirect3DTexture8 (render target)
void* g_offSurf  = nullptr;   // its level-0 surface
void* g_offDepth = nullptr;   // matching depth-stencil

// Whether the device's current render target is our offscreen. The game binds
// its own surfaces for the dungeon pause/echo effect; while one of those is
// bound its viewports must not be rewritten to the offscreen size.
bool g_ownRtBound = false;

// ps_1_1 grayscale with a blend factor:
//   tex t0
//   dp3 r1.rgb, t0, c0      ; c0 = luminance weights
//   +mov r1.a, t0.a
//   mul r1.rgb, r1, c1      ; c1 = strength replicated
//   mad r0.rgb, t0, c2, r1  ; c2 = 1-strength replicated
//   +mov r0.a, t0.a
// Assembled with the June 2010 D3DX assembler (ps_1_1).
const DWORD kGrayscaleShader[] = {
    0xFFFF0101, 0x00000042, 0xB00F0000, 0x00000008,
    0x80070001, 0xB0E40000, 0xA0E40000, 0x40000001,
    0x80080001, 0xB0FF0000, 0x00000005, 0x80070001,
    0x80E40001, 0xA0E40001, 0x00000004, 0x80070000,
    0xB0E40000, 0xA0E40002, 0x80E40001, 0x40000001,
    0x80080000, 0xB0FF0000, 0x0000FFFF,
};

DWORD g_pixelShader = 0;
bool  g_pixelShaderTried = false;

Viewport8 g_renderVp{};
Viewport8 g_fullVp{};

DWORD g_currentFvf = 0;
uint64_t g_presents = 0;
uint64_t g_totalPresents = 0;   // never reset by Reset; drives test/capture triggers
bool g_captured = false;
bool g_testResetIssued = false;
bool g_loggedWindow = false;
bool g_loggedForeignTarget = false;
bool g_loggedFilter2d = false;
bool g_loggedFilter3d = false;
bool g_loggedFilterSprite = false;
bool g_loggedFilterItem = false;
bool g_loggedFilterMesh = false;
uint64_t g_lastTick = 0;
DWORD    g_startTick = 0;

constexpr uintptr_t kImageBase = 0x400000;

uintptr_t VaToPtr(uintptr_t va) {
    return patch::Base() + (va - kImageBase);
}

void WriteGameSize(int w, int h) {
    if (!patch::KnownRetail()) return;
    const uintptr_t widthVa  = VaToPtr(0x5CBC04);
    const uintptr_t heightVa = VaToPtr(0x5CBC08);
    const DWORD dw = static_cast<DWORD>(w);
    const DWORD dh = static_cast<DWORD>(h);
    if (!patch::Write(widthVa, &dw, sizeof(dw)) ||
        !patch::Write(heightVa, &dh, sizeof(dh))) {
        LogAt(0, "presentation: could not write the game's screen-size globals");
        return;
    }
    LogAt(2, "presentation: game size globals -> %dx%d", w, h);
}

void MonitorRect(HWND hwnd, bool workArea, int* x, int* y, int* w, int* h) {
    *x = *y = 0;
    *w = GetSystemMetrics(SM_CXSCREEN);
    *h = GetSystemMetrics(SM_CYSCREEN);
    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY);
    if (!mon) return;
    MONITORINFO mi = {};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) return;
    const RECT& r = workArea ? mi.rcWork : mi.rcMonitor;
    *x = r.left;
    *y = r.top;
    *w = r.right - r.left;
    *h = r.bottom - r.top;
}

void FitClientSize(HWND hwnd, int w, int h) {
    // AdjustWindowRect uses the process DPI context; on scaled desktops the
    // resulting client area can be a few pixels off. Measure and correct.
    for (int pass = 0; pass < 2; ++pass) {
        RECT cr = {};
        GetClientRect(hwnd, &cr);
        const int cw = cr.right - cr.left;
        const int ch = cr.bottom - cr.top;
        if (cw == w && ch == h) return;

        RECT wr = {};
        GetWindowRect(hwnd, &wr);
        const int outerW = (wr.right - wr.left) + (w - cw);
        const int outerH = (wr.bottom - wr.top) + (h - ch);
        SetWindowPos(hwnd, nullptr, 0, 0, outerW, outerH,
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
}

void DetachGameMenu(HWND hwnd) {
    if (!g_gameMenu) g_gameMenu = GetMenu(hwnd);
    if (!g_gameMenu) return;
    if (GetMenu(hwnd)) {
        SetMenu(hwnd, nullptr);
        DrawMenuBar(hwnd);
    }
    g_altMenuShown = false;
}

// Re-attach/shrink the menu bar while keeping the client area the same size.
void SetGameMenuShown(HWND hwnd, bool show) {
    if (!g_gameMenu || !hwnd) return;
    const bool attached = GetMenu(hwnd) != nullptr;
    if (show == attached) return;
    const int mh = GetSystemMetrics(SM_CYMENU);
    RECT wr = {};
    GetWindowRect(hwnd, &wr);
    const int w = wr.right - wr.left;
    const int h = wr.bottom - wr.top;
    if (show) {
        SetMenu(hwnd, g_gameMenu);
        SetWindowPos(hwnd, nullptr, 0, 0, w, h + mh,
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    } else {
        SetMenu(hwnd, nullptr);
        SetWindowPos(hwnd, nullptr, 0, 0, w, h - mh,
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    }
    DrawMenuBar(hwnd);
    g_altMenuShown = show;
}

void ApplyWindow(HWND hwnd, int w, int h, bool borderless) {
    if (!hwnd || w <= 0 || h <= 0) return;

    {
        char cls[128] = {0};
        GetClassNameA(hwnd, cls, sizeof cls);
        HMENU menu = GetMenu(hwnd);
        HMENU sys = GetSystemMenu(hwnd, FALSE);
        void* classMenu = reinterpret_cast<void*>(
            GetClassLongPtrA(hwnd, GCLP_MENUNAME));
        LogAt(1, "presentation: hwnd=%p class=%s menu=%p sysmenu=%p classMenu=%p",
              hwnd, cls, menu, sys, classMenu);
    }

    // The window class carries a "File" menu bar that otherwise draws across
    // the top of our presentation. Detach it unless the config asks to keep it.
    if (Cfg().display.menuBar != L"show") DetachGameMenu(hwnd);
    LogAt(1, "presentation: menu after=%p (MenuBar=%ls)",
          GetMenu(hwnd), Cfg().display.menuBar.c_str());

    if (borderless) {
        int mx, my, mw, mh;
        MonitorRect(hwnd, false, &mx, &my, &mw, &mh);
        LONG style = static_cast<LONG>(WS_POPUP | WS_VISIBLE);
        SetWindowLongA(hwnd, GWL_STYLE, style);
        int x = mx, y = my, ww = mw, wh = mh;
        if (w != mw || h != mh) {
            ww = w;
            wh = h;
            x = mx + (mw - w) / 2;
            y = my + (mh - h) / 2;
        }
        SetWindowPos(hwnd, HWND_TOP, x, y, ww, wh,
                     SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        FitClientSize(hwnd, ww, wh);
        SetForegroundWindow(hwnd);
        LogAt(1, "presentation: borderless window %dx%d at %d,%d", ww, wh, x, y);
        return;
    }

    LONG style = GetWindowLongA(hwnd, GWL_STYLE);
    style &= ~WS_POPUP;
    style |= WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_VISIBLE;
    style &= ~(WS_THICKFRAME | WS_MAXIMIZEBOX);
    SetWindowLongA(hwnd, GWL_STYLE, style);

    RECT r = {0, 0, w, h};
    AdjustWindowRect(&r, static_cast<DWORD>(style), FALSE);
    const int ww = r.right - r.left;
    const int wh = r.bottom - r.top;

    int mx, my, mw, mh;
    MonitorRect(hwnd, true, &mx, &my, &mw, &mh);
    const int x = mx + (mw - ww) / 2;
    const int y = my + (mh - wh) / 2;
    SetWindowPos(hwnd, HWND_TOP, x, y, ww, wh,
                 SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    FitClientSize(hwnd, w, h);
    SetForegroundWindow(hwnd);
    LogAt(1, "presentation: windowed %dx%d (outer %dx%d) at %d,%d",
          w, h, ww, wh, x, y);
}

void ReleaseOffscreen() {
    g_ownRtBound = false;
    if (g_offSurf)  LogAt(2, "presentation: release offscreen surf -> %lu",
                          reinterpret_cast<ReleaseFn>((*(void***)g_offSurf)[2])(g_offSurf));
    g_offSurf = nullptr;
    if (g_offTex)   LogAt(2, "presentation: release offscreen tex -> %lu",
                          reinterpret_cast<ReleaseFn>((*(void***)g_offTex)[2])(g_offTex));
    g_offTex = nullptr;
    ReleaseObj(g_offDepth);
    g_offDepth = nullptr;
}

void* AcquireBackBuffer(void* device) {
    auto getBack = Dev<GetBackBufferFn>(d3d8::kSlotGetBackBuffer);
    void* back = nullptr;
    if (FAILED(getBack(device, 0, d3d8::kBackBufferMono, &back))) return nullptr;
    return back;
}

bool CreateOffscreen(void* device) {
    ReleaseOffscreen();

    DWORD fmt = g_plan.params.BackBufferFormat;
    if (!fmt) fmt = d3d8::kFmtX8R8G8B8;

    LogAt(1, "presentation: creating %dx%d offscreen (fmt=%lu)",
          g_plan.renderW, g_plan.renderH, static_cast<unsigned long>(fmt));

    auto createTexture = Dev<CreateTextureFn>(d3d8::kSlotCreateTexture);
    void* tex = nullptr;
    HRESULT hr = createTexture(device, static_cast<UINT>(g_plan.renderW),
                               static_cast<UINT>(g_plan.renderH), 1,
                               d3d8::kUsageRenderTarget, fmt,
                               d3d8::kPoolDefault, &tex);
    if (FAILED(hr) && fmt != d3d8::kFmtX8R8G8B8) {
        LogAt(1, "presentation: RT format %lu failed, retrying X8R8G8B8",
              static_cast<unsigned long>(fmt));
        hr = createTexture(device, static_cast<UINT>(g_plan.renderW),
                           static_cast<UINT>(g_plan.renderH), 1,
                           d3d8::kUsageRenderTarget, d3d8::kFmtX8R8G8B8,
                           d3d8::kPoolDefault, &tex);
    }
    if (FAILED(hr) || !tex) {
        LogAt(0, "presentation: CreateTexture(%dx%d, render target) failed 0x%08lX",
              g_plan.renderW, g_plan.renderH, static_cast<unsigned long>(hr));
        return false;
    }
    LogAt(1, "presentation: offscreen texture %p", tex);

    void* surf = SurfaceLevel(tex, 0);
    if (!surf) {
        LogAt(0, "presentation: GetSurfaceLevel failed");
        ReleaseObj(tex);
        return false;
    }
    LogAt(1, "presentation: offscreen surface %p", surf);

    auto createDepth = Dev<CreateDepthFn>(d3d8::kSlotCreateDepthStencil);
    void* depth = nullptr;
    hr = createDepth(device, static_cast<UINT>(g_plan.renderW),
                     static_cast<UINT>(g_plan.renderH), d3d8::kFmtD16,
                     d3d8::kMultiSampleNone, &depth);
    if (FAILED(hr) || !depth) {
        LogAt(0, "presentation: CreateDepthStencilSurface failed 0x%08lX",
              static_cast<unsigned long>(hr));
        ReleaseObj(surf);
        ReleaseObj(tex);
        return false;
    }
    LogAt(1, "presentation: offscreen depth %p", depth);

    g_offTex = tex;
    g_offSurf = surf;
    g_offDepth = depth;
    LogAt(1, "presentation: offscreen %dx%d fmt=%lu, depth=%p",
          g_plan.renderW, g_plan.renderH, static_cast<unsigned long>(fmt), depth);
    return true;
}

void BindOffscreen(void* device) {
    if (!g_offSurf) return;
    auto setRt = Dev<SetRenderTargetFn>(d3d8::kSlotSetRenderTarget);
    setRt(device, g_offSurf, g_offDepth);
    g_ownRtBound = true;
    auto setVp = Dev<SetViewportFn>(d3d8::kSlotSetViewport);
    setVp(device, &g_renderVp);
}

// ---------------------------------------------------------------------------
// Capture
// ---------------------------------------------------------------------------

#pragma pack(push, 1)
struct BmpFileHeader {
    WORD  bfType;
    DWORD bfSize;
    WORD  bfReserved1;
    WORD  bfReserved2;
    DWORD bfOffBits;
};
struct BmpInfoHeader {
    DWORD biSize;
    LONG  biWidth;
    LONG  biHeight;
    WORD  biPlanes;
    WORD  biBitCount;
    DWORD biCompression;
    DWORD biSizeImage;
    LONG  biXPelsPerMeter;
    LONG  biYPelsPerMeter;
    DWORD biClrUsed;
    DWORD biClrImportant;
};
#pragma pack(pop)

void WriteBmp(const wchar_t* path, const void* bits, int pitch, int w, int h) {
    HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        LogAt(0, "capture: CreateFileW failed: %lu", GetLastError());
        return;
    }

    const DWORD rowBytes = static_cast<DWORD>(w) * 4u;
    BmpFileHeader fh = {};
    fh.bfType = 0x4D42; // 'BM'
    fh.bfOffBits = sizeof(BmpFileHeader) + sizeof(BmpInfoHeader);
    fh.bfSize = fh.bfOffBits + rowBytes * static_cast<DWORD>(h);

    BmpInfoHeader ih = {};
    ih.biSize = sizeof(ih);
    ih.biWidth = w;
    ih.biHeight = h; // bottom-up
    ih.biPlanes = 1;
    ih.biBitCount = 32;
    ih.biCompression = 0; // BI_RGB
    ih.biSizeImage = rowBytes * static_cast<DWORD>(h);

    DWORD wrote = 0;
    WriteFile(f, &fh, sizeof(fh), &wrote, nullptr);
    WriteFile(f, &ih, sizeof(ih), &wrote, nullptr);

    const BYTE* src = static_cast<const BYTE*>(bits);
    for (int y = h - 1; y >= 0; --y) {
        WriteFile(f, src + static_cast<size_t>(y) * pitch, rowBytes, &wrote, nullptr);
    }
    CloseHandle(f);
}

void CaptureBackbuffer(void* back) {
    if (!back) return;
    auto lock = reinterpret_cast<SurfaceLockFn>((*(void***)back)[9]);
    auto unlock = reinterpret_cast<SurfaceUnlockFn>((*(void***)back)[10]);

    LockedRect8 lr = {};
    HRESULT hr = lock(back, &lr, nullptr, 0);
    if (FAILED(hr) || !lr.pBits) {
        LogAt(0, "capture: backbuffer LockRect failed 0x%08lX",
              static_cast<unsigned long>(hr));
        return;
    }
    WriteBmp(Cfg().display.captureFile.c_str(), lr.pBits, lr.Pitch,
             g_plan.backW, g_plan.backH);
    unlock(back);
    LogAt(1, "capture: wrote %ls (%dx%d)", Cfg().display.captureFile.c_str(),
          g_plan.backW, g_plan.backH);
}

// ---------------------------------------------------------------------------
// Blit
// ---------------------------------------------------------------------------

struct QuadVertex {
    float x, y, z, rhw;
    DWORD color;
    float u, v;
};

bool EnsurePixelShader(void* device) {
    if (g_pixelShader) return true;
    if (g_pixelShaderTried) return false;
    g_pixelShaderTried = true;

    auto createPs = Dev<CreatePixelShaderFn>(d3d8::kSlotCreatePixelShader);
    if (!createPs) {
        LogAt(0, "post-process: CreatePixelShader slot is unavailable");
        return false;
    }
    HRESULT hr = createPs(device, kGrayscaleShader, &g_pixelShader);
    if (FAILED(hr) || !g_pixelShader) {
        LogAt(0, "post-process: CreatePixelShader failed 0x%08lX",
              static_cast<unsigned long>(hr));
        g_pixelShader = 0;
        return false;
    }
    LogAt(1, "post-process: ps_1_1 grayscale shader created (handle=%lu)",
          static_cast<unsigned long>(g_pixelShader));
    return true;
}

void ReleasePixelShader(void* device) {
    if (!g_pixelShader) {
        g_pixelShaderTried = false;
        return;
    }
    auto del = Dev<DeletePixelShaderFn>(d3d8::kSlotDeletePixelShader);
    if (del) del(device, g_pixelShader);
    g_pixelShader = 0;
    g_pixelShaderTried = false;
}

void DrawTexQuad(void* device, int x, int y, int w, int h, void* tex) {
    DWORD rsZ = 0, rsZW = 0, rsAB = 0, rsAT = 0, rsCull = 0, rsLight = 0, rsFog = 0;
    DWORD cOp = 0, cArg1 = 0, aOp = 0, aArg1 = 0;
    DWORD mag = 0, min = 0, mip = 0, aniso = 0;
    DWORD oldTexCoord = 0, oldTexTransform = 0, oldPs = 0;
    bool usePs = false;
    void* oldTex = nullptr;
    DWORD oldFvf = 0;

    auto getRs = Dev<GetRenderStateFn>(d3d8::kSlotGetRenderState);
    auto setRs = Dev<SetRenderStateFn>(d3d8::kSlotSetRenderState);
    auto getTss = Dev<GetTssFn>(d3d8::kSlotGetTextureStageState);
    auto setTss = Dev<SetTssFn>(d3d8::kSlotSetTextureStageState);
    auto getTex = Dev<GetTextureFn>(d3d8::kSlotGetTexture);
    auto setTex = Dev<SetTextureFn>(d3d8::kSlotSetTexture);
    auto getVs = Dev<GetVertexShaderFn>(d3d8::kSlotGetVertexShader);
    auto setVs = Dev<SetVertexShaderFn>(d3d8::kSlotSetVertexShader);

    getRs(device, d3d8::kRsZEnable, &rsZ);
    getRs(device, d3d8::kRsZWriteEnable, &rsZW);
    getRs(device, d3d8::kRsAlphaTestEnable, &rsAT);
    getRs(device, d3d8::kRsAlphaBlendEnable, &rsAB);
    getRs(device, d3d8::kRsCullMode, &rsCull);
    getRs(device, d3d8::kRsLighting, &rsLight);
    getRs(device, d3d8::kRsFogEnable, &rsFog);
    getTss(device, 0, d3d8::kTsColorOp, &cOp);
    getTss(device, 0, d3d8::kTsColorArg1, &cArg1);
    getTss(device, 0, d3d8::kTsAlphaOp, &aOp);
    getTss(device, 0, d3d8::kTsAlphaArg1, &aArg1);
    getTss(device, 0, d3d8::kTsMagFilter, &mag);
    getTss(device, 0, d3d8::kTsMinFilter, &min);
    getTss(device, 0, d3d8::kTsMipFilter, &mip);
    getTss(device, 0, d3d8::kTsMaxAnisotropy, &aniso);
    getTex(device, 0, &oldTex);
    getVs(device, &oldFvf);

    setRs(device, d3d8::kRsZEnable, 0);
    setRs(device, d3d8::kRsZWriteEnable, 0);
    setRs(device, d3d8::kRsAlphaTestEnable, 0);
    setRs(device, d3d8::kRsAlphaBlendEnable, 0);
    setRs(device, d3d8::kRsCullMode, d3d8::kCullNone);
    setRs(device, d3d8::kRsLighting, 0);
    setRs(device, d3d8::kRsFogEnable, 0);
    setTex(device, 0, tex);
    setTss(device, 0, d3d8::kTsColorOp, d3d8::kTopSelectArg1);
    setTss(device, 0, d3d8::kTsColorArg1, d3d8::kTaTexture);
    setTss(device, 0, d3d8::kTsAlphaOp, d3d8::kTopSelectArg1);
    setTss(device, 0, d3d8::kTsAlphaArg1, d3d8::kTaTexture);
    setTss(device, 0, d3d8::kTsMagFilter, d3d8::kTexLinear);
    setTss(device, 0, d3d8::kTsMinFilter, d3d8::kTexLinear);
    setTss(device, 0, d3d8::kTsMipFilter, d3d8::kTexNone);
    setVs(device, d3d8::kFvfXyzRhwDiffuseTex1);

    const PostProcessConfig& pp = Cfg().postProcess;
    if (pp.enable && pp.effect == L"grayscale" && EnsurePixelShader(device)) {
        auto getPs = Dev<GetPixelShaderFn>(d3d8::kSlotGetPixelShader);
        auto setPs = Dev<SetPixelShaderFn>(d3d8::kSlotSetPixelShader);
        auto setPsConst =
            Dev<SetPixelShaderConstantFn>(d3d8::kSlotSetPixelShaderConstant);
        if (getPs && setPs && setPsConst) {
            getTss(device, 0, d3d8::kTsTexCoordIndex, &oldTexCoord);
            getTss(device, 0, d3d8::kTsTextureTransform, &oldTexTransform);
            getPs(device, &oldPs);
            setTss(device, 0, d3d8::kTsTexCoordIndex, d3d8::kTexCoordIndex0);
            setTss(device, 0, d3d8::kTsTextureTransform, d3d8::kTexTransformDisable);
            setPs(device, g_pixelShader);

            const float s = pp.strength;
            const float luma[4] = {0.299f, 0.587f, 0.114f, 0.0f};
            const float mul[4]  = {s, s, s, 1.0f};
            const float add[4]  = {1.0f - s, 1.0f - s, 1.0f - s, 0.0f};
            setPsConst(device, 0, luma, 1);
            setPsConst(device, 1, mul, 1);
            setPsConst(device, 2, add, 1);
            usePs = true;
        }
    }

    const float fx = static_cast<float>(x);
    const float fy = static_cast<float>(y);
    const float fw = static_cast<float>(w);
    const float fh = static_cast<float>(h);
    const QuadVertex verts[4] = {
        { fx,      fy,      0.0f, 1.0f, 0xFFFFFFFFu, 0.0f, 0.0f },
        { fx + fw, fy,      0.0f, 1.0f, 0xFFFFFFFFu, 1.0f, 0.0f },
        { fx,      fy + fh, 0.0f, 1.0f, 0xFFFFFFFFu, 0.0f, 1.0f },
        { fx + fw, fy + fh, 0.0f, 1.0f, 0xFFFFFFFFu, 1.0f, 1.0f },
    };

    auto begin = Dev<BeginSceneFn>(d3d8::kSlotBeginScene);
    auto end = Dev<EndSceneFn>(d3d8::kSlotEndScene);
    auto drawUp = Dev<DrawUpFn>(d3d8::kSlotDrawPrimitiveUP);

    const HRESULT hr = begin(device);
    const bool ownScene = SUCCEEDED(hr);
    drawUp(device, d3d8::kPtTriangleStrip, 2, verts, sizeof(QuadVertex));
    if (ownScene) end(device);

    if (usePs) {
        auto setPs = Dev<SetPixelShaderFn>(d3d8::kSlotSetPixelShader);
        setPs(device, oldPs);
        setTss(device, 0, d3d8::kTsTexCoordIndex, oldTexCoord);
        setTss(device, 0, d3d8::kTsTextureTransform, oldTexTransform);
    }

    setVs(device, oldFvf);
    setTex(device, 0, oldTex);
    setTss(device, 0, d3d8::kTsMagFilter, mag);
    setTss(device, 0, d3d8::kTsMinFilter, min);
    setTss(device, 0, d3d8::kTsMipFilter, mip);
    setTss(device, 0, d3d8::kTsMaxAnisotropy, aniso);
    setTss(device, 0, d3d8::kTsColorOp, cOp);
    setTss(device, 0, d3d8::kTsColorArg1, cArg1);
    setTss(device, 0, d3d8::kTsAlphaOp, aOp);
    setTss(device, 0, d3d8::kTsAlphaArg1, aArg1);
    setRs(device, d3d8::kRsZEnable, rsZ);
    setRs(device, d3d8::kRsZWriteEnable, rsZW);
    setRs(device, d3d8::kRsAlphaTestEnable, rsAT);
    setRs(device, d3d8::kRsAlphaBlendEnable, rsAB);
    setRs(device, d3d8::kRsCullMode, rsCull);
    setRs(device, d3d8::kRsLighting, rsLight);
    setRs(device, d3d8::kRsFogEnable, rsFog);
    if (oldTex) ReleaseObj(oldTex);
}

void Blit(void* device, void* back) {
    auto setRt = Dev<SetRenderTargetFn>(d3d8::kSlotSetRenderTarget);
    auto setVp = Dev<SetViewportFn>(d3d8::kSlotSetViewport);
    auto clear = Dev<ClearFn>(d3d8::kSlotClear);

    setRt(device, back, nullptr);
    g_ownRtBound = false;
    setVp(device, &g_fullVp);
    clear(device, 0, nullptr, d3d8::kClearTarget,
          Cfg().display.barsColor, 1.0f, 0);

    int dx = (g_plan.backW - g_plan.renderW) / 2;
    int dy = (g_plan.backH - g_plan.renderH) / 2;
    int dw = g_plan.renderW;
    int dh = g_plan.renderH;
    if (Cfg().display.aspect == L"stretch") {
        dx = 0;
        dy = 0;
        dw = g_plan.backW;
        dh = g_plan.backH;
    }
    DrawTexQuad(device, dx, dy, dw, dh, g_offTex);
}

void LimitFps() {
    const int cap = Cfg().display.fpsCap;
    if (cap <= 0) return;

    LARGE_INTEGER freq = {};
    LARGE_INTEGER now = {};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);
    if (!g_lastTick) {
        g_lastTick = static_cast<uint64_t>(now.QuadPart);
        return;
    }
    const double target = static_cast<double>(g_lastTick) +
                          static_cast<double>(freq.QuadPart) / cap;
    while (static_cast<double>(now.QuadPart) < target) {
        Sleep(1);
        QueryPerformanceCounter(&now);
    }
    g_lastTick = static_cast<uint64_t>(now.QuadPart);
}

} // namespace

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

Plan MakePlan(const PresentParams8* game, HWND hwnd) {
    Plan p;
    if (!game) return p;

    const DisplayConfig& d = Cfg().display;
    const bool wantWindow = (d.mode == L"windowed" || d.mode == L"borderless");
    if (!wantWindow) return p;

    if (!patch::KnownRetail()) {
        LogAt(0, "presentation: display override requires retail 1.108; staying in game mode");
        return p;
    }

    p.active = true;
    p.borderless = (d.mode == L"borderless");
    p.params = *game;

    int mx, my, mw, mh;
    MonitorRect(hwnd, false, &mx, &my, &mw, &mh);

    p.backW = d.width > 0 ? d.width
                          : (p.borderless ? mw : static_cast<int>(game->BackBufferWidth));
    p.backH = d.height > 0 ? d.height
                           : (p.borderless ? mh : static_cast<int>(game->BackBufferHeight));
    if (p.backW <= 0 || p.backH <= 0) {
        p.active = false;
        return p;
    }

    // Largest 4:3 area that fits the backbuffer. The game's UI and projection
    // are both 4:3; the offscreen keeps them correct and the blit decides
    // whether the result is letterboxed or stretched.
    if (p.backW * 3 >= p.backH * 4) {
        p.renderH = p.backH;
        p.renderW = (p.backH * 4) / 3;
    } else {
        p.renderW = p.backW;
        p.renderH = (p.backW * 3) / 4;
    }
    if (p.renderW < 320) p.renderW = 320;
    if (p.renderH < 240) p.renderH = 240;

    p.params.Windowed = TRUE;
    p.params.BackBufferWidth = static_cast<UINT>(p.backW);
    p.params.BackBufferHeight = static_cast<UINT>(p.backH);
    p.params.BackBufferCount = 1;
    p.params.MultiSampleType = d3d8::kMultiSampleNone;
    // Direct3D 8 only allows COPY/COPY_VSYNC swap effects in windowed mode.
    // COPY_VSYNC is how D3D8 expresses windowed vsync.
    p.params.SwapEffect = d.vsync ? d3d8::kSwapEffectCopyVsync
                                  : d3d8::kSwapEffectCopy;
    p.params.hDeviceWindow = hwnd;
    p.params.FullScreen_RefreshRateInHz = 0;
    p.params.FullScreen_PresentationInterval = 0;
    p.params.EnableAutoDepthStencil = TRUE;
    // D3D8 defines only LOCKABLE_BACKBUFFER; drop the game's fullscreen-only bits.
    // Capturing the final image needs a lockable back buffer.
    p.params.Flags = (Cfg().display.captureFrame > 0) ? 0x1u : 0u;

    return p;
}

void OnDeviceCreated(void* device, const Plan& plan, HWND hwnd) {
    if (g_device != device) {
        // A brand new device: the old one is gone, so drop the shader handle
        // without trying to delete it.
        g_pixelShader = 0;
        g_pixelShaderTried = false;
    }
    g_device = device;
    g_hwnd = hwnd;
    g_plan = plan;
    g_active = plan.active;
    g_presents = 0;
    g_captured = false;
    g_loggedWindow = false;
    g_loggedForeignTarget = false;
    g_loggedFilter2d = false;
    g_loggedFilter3d = false;
    g_loggedFilterSprite = false;
    g_loggedFilterItem = false;
    g_loggedFilterMesh = false;
    g_lastTick = 0;
    g_startTick = GetTickCount();

    if (!g_active) {
        LogAt(1, "presentation: passthrough (Mode=game)");
        return;
    }

    ApplyWindow(hwnd, plan.backW, plan.backH, plan.borderless);
    if (!CreateOffscreen(device)) {
        g_active = false;
        LogAt(0, "presentation: offscreen setup failed; falling back to the backbuffer");
        return;
    }

    WriteGameSize(plan.renderW, plan.renderH);
    g_renderVp = {0, 0, static_cast<DWORD>(plan.renderW),
                  static_cast<DWORD>(plan.renderH), 0.0f, 1.0f};
    g_fullVp = {0, 0, static_cast<DWORD>(plan.backW),
                static_cast<DWORD>(plan.backH), 0.0f, 1.0f};
    BindOffscreen(device);

    LogAt(1, "presentation: %ls %dx%d, 4:3 render %dx%d, aspect=%ls, vsync=%d, bars=0x%06lX",
          plan.borderless ? L"borderless" : L"windowed", plan.backW, plan.backH,
          plan.renderW, plan.renderH, Cfg().display.aspect.c_str(),
          Cfg().display.vsync ? 1 : 0,
          static_cast<unsigned long>(Cfg().display.barsColor));
}

const PresentParams8* PrepareReset(void* device, const PresentParams8* game, HWND hwnd) {
    ReleasePixelShader(device);
    ReleaseOffscreen();
    g_active = false;
    if (!game) return game;

    g_hwnd = hwnd ? hwnd : g_hwnd;
    g_plan = MakePlan(game, g_hwnd);
    if (!g_plan.active) return game;

    g_active = true;
    return &g_plan.params;
}

void OnResetDone(void* device) {
    g_device = device;
    if (!g_plan.active) {
        g_active = false;
        return;
    }

    g_active = true;
    g_presents = 0;
    g_captured = false;
    g_loggedWindow = false;
    g_loggedForeignTarget = false;
    g_loggedFilter2d = false;
    g_loggedFilter3d = false;
    g_loggedFilterSprite = false;
    g_loggedFilterItem = false;
    g_loggedFilterMesh = false;
    g_lastTick = 0;
    g_startTick = GetTickCount();

    ApplyWindow(g_hwnd, g_plan.backW, g_plan.backH, g_plan.borderless);
    if (!CreateOffscreen(device)) {
        g_active = false;
        LogAt(0, "presentation: offscreen setup failed after Reset");
        return;
    }
    WriteGameSize(g_plan.renderW, g_plan.renderH);
    g_renderVp = {0, 0, static_cast<DWORD>(g_plan.renderW),
                  static_cast<DWORD>(g_plan.renderH), 0.0f, 1.0f};
    g_fullVp = {0, 0, static_cast<DWORD>(g_plan.backW),
                static_cast<DWORD>(g_plan.backH), 0.0f, 1.0f};
    BindOffscreen(device);
    LogAt(1, "presentation: reset -> %dx%d backbuffer, %dx%d render",
          g_plan.backW, g_plan.backH, g_plan.renderW, g_plan.renderH);
}

void UpdateMenuBar() {
    if (!g_hwnd || Cfg().display.menuBar != L"alt") return;
    const bool alt = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
    if (alt != g_altMenuShown) SetGameMenuShown(g_hwnd, alt);
}

// Tear down and rebuild the offscreen presentation in place. This is the part of
// recovery we control; it is exercised by the TestRecreateAt hook and by
// OnResetDone after a genuine reset.
bool RebuildPresentation(void* device) {
    auto setRt = Dev<SetRenderTargetFn>(d3d8::kSlotSetRenderTarget);
    if (void* back = AcquireBackBuffer(device)) {
        setRt(device, back, nullptr);
        g_ownRtBound = false;
        ReleaseObj(back);
    }
    ReleasePixelShader(device);
    ReleaseOffscreen();
    if (!CreateOffscreen(device)) {
        g_active = false;
        LogAt(0, "presentation: rebuild failed");
        return false;
    }
    WriteGameSize(g_plan.renderW, g_plan.renderH);
    g_renderVp = {0, 0, static_cast<DWORD>(g_plan.renderW),
                  static_cast<DWORD>(g_plan.renderH), 0.0f, 1.0f};
    g_fullVp = {0, 0, static_cast<DWORD>(g_plan.backW),
                static_cast<DWORD>(g_plan.backH), 0.0f, 1.0f};
    BindOffscreen(device);
    LogAt(1, "presentation: rebuilt offscreen %dx%d", g_plan.renderW, g_plan.renderH);
    return true;
}

// Drop our device-owned objects, run the real Reset with our present params, and
// rebuild the offscreen presentation. Returns true when Reset succeeded.
bool ResetDeviceNow(void* device, const char* why) {
    LogAt(1, "presentation: resetting (%s)", why);

    // Unbind our render targets before releasing them. D3D8 rejects
    // SetRenderTarget(NULL, NULL); bind the real back buffer instead, otherwise
    // the offscreen surface stays bound, survives our Release, and blocks Reset.
    auto setRt = Dev<SetRenderTargetFn>(d3d8::kSlotSetRenderTarget);
    if (void* back = AcquireBackBuffer(device)) {
        setRt(device, back, nullptr);
        g_ownRtBound = false;
        ReleaseObj(back);
    }

    ReleasePixelShader(device);
    ReleaseOffscreen();

    auto reset = Dev<ResetFn>(d3d8::kSlotReset);
    // LOCKABLE_BACKBUFFER is a creation-only flag, but it is also what permits
    // the capture path to LockRect the backbuffer. Keep it when capturing, and
    // drop it only on the retry if a driver rejects it on Reset.
    PresentParams8 p = g_plan.params;
    p.Flags = (Cfg().display.captureFrame > 0) ? 0x1u : 0u;
    HRESULT rh = reset(device, &p);
    if (FAILED(rh) && p.Flags != 0) {
        PresentParams8 p2 = p;
        p2.Flags = 0;
        const HRESULT rh2 = reset(device, &p2);
        LogAt(1, "presentation: Reset retry flags=0 -> 0x%08lX",
              static_cast<unsigned long>(rh2));
        if (SUCCEEDED(rh2)) { rh = rh2; p = p2; }
    }
    if (FAILED(rh) && p.SwapEffect != d3d8::kSwapEffectCopy) {
        PresentParams8 p2 = p;
        p2.SwapEffect = d3d8::kSwapEffectCopy;
        const HRESULT rh2 = reset(device, &p2);
        LogAt(1, "presentation: Reset retry swap=COPY -> 0x%08lX",
              static_cast<unsigned long>(rh2));
        if (SUCCEEDED(rh2)) { rh = rh2; p = p2; }
    }

    if (SUCCEEDED(rh)) {
        g_plan.params = p;
        OnResetDone(device);
        LogAt(1, "presentation: device reset recovered (%s)", why);
        return true;
    }

    // Reset can be refused while a DEFAULT-pool resource is alive. The game's
    // own device-loss path releases its render-target textures before calling
    // Reset and recreates them afterwards, so a reset driven by the game should
    // succeed. A forced reset from RecoverDevice/TestResetAt can still be
    // blocked by those live textures; a failed Reset also wedges the device, so
    // leave it alone rather than corrupting it.
    LogAt(0, "presentation: Reset blocked hr=0x%08lX (live default-pool resource?)",
          static_cast<unsigned long>(rh));
    return false;
}

// The retail loop does not recover a lost device by itself. TestCooperativeLevel
// tells us when it becomes resettable; then we reset and rebuild. Attempts are
// throttled so a genuinely lost device does not spin Reset every frame.
bool RecoverDevice(void* device) {
    // While the window is minimized the device is expected to be unavailable;
    // wait until it is restored instead of hammering Reset.
    if (g_hwnd && IsIconic(g_hwnd)) return false;

    static uint64_t lastAttempt = 0;
    auto test = Dev<TestCoopFn>(d3d8::kSlotTestCooperativeLevel);
    const HRESULT hr = test(device);
    if (hr == static_cast<HRESULT>(0x88760869L)) {          // D3DERR_DEVICENOTRESET
        if (g_presents - lastAttempt < 30) return false;
        lastAttempt = g_presents;
        return ResetDeviceNow(device, "device lost");
    }
    if (hr == static_cast<HRESULT>(0x88760868L)) return false;   // D3DERR_DEVICELOST
    return true;
}

// Called at the start of each frame (BeginScene pre-hook), which is the canonical
// place for device-loss recovery: the previous frame's Present has completed and
// no scene is open. Doing it inside the Present hook makes D3D8 refuse the Reset
// with D3DERR_DEVICELOST even when the device is cooperative.
void BeforeFrame(void* device) {
    if (!g_active || !device) return;
    UpdateMenuBar();
    if (!RecoverDevice(device)) return;
    if (Cfg().display.testRecreateAt > 0 &&
        g_totalPresents == static_cast<uint64_t>(Cfg().display.testRecreateAt)) {
        RebuildPresentation(device);
    }
    if (Cfg().display.testResetAt > 0 && !g_testResetIssued &&
        g_totalPresents == static_cast<uint64_t>(Cfg().display.testResetAt)) {
        g_testResetIssued = true;
        ResetDeviceNow(device, "test");
    }
}

void BeforePresent(void* device) {
    if (!g_active || !device) return;
    ++g_presents;
    ++g_totalPresents;
    if (!g_offSurf) { LimitFps(); return; }

    // A twice-per-second heartbeat so external scripts can drive input by game
    // state instead of wall-clock time (startup and load times vary).
    if (g_presents % 30 == 0) {
        unsigned long mode = 0;
        unsigned long saveWin = 0;
        if (patch::KnownRetail()) {
            mode = *reinterpret_cast<volatile unsigned long*>(0x438B1C0u);
            saveWin = *reinterpret_cast<volatile unsigned long*>(0x9643550u);
        }
        LogAt(1, "pulse %llu t=%lu mode=%lu savewin=%lu",
              static_cast<unsigned long long>(g_presents),
              static_cast<unsigned long>(GetTickCount() - g_startTick),
              mode, saveWin);
    }

    if (!g_loggedWindow && g_presents == 60 && g_hwnd) {
        g_loggedWindow = true;
        RECT cr = {}, wr = {};
        GetClientRect(g_hwnd, &cr);
        GetWindowRect(g_hwnd, &wr);
        const LONG style = GetWindowLongA(g_hwnd, GWL_STYLE);
        LogAt(1, "presentation: window check client=%ldx%ld outer=%ldx%ld "
                 "style=0x%08lX visible=%d foreground=%d",
              cr.right - cr.left, cr.bottom - cr.top,
              wr.right - wr.left, wr.bottom - wr.top,
              static_cast<unsigned long>(style),
              IsWindowVisible(g_hwnd) ? 1 : 0,
              GetForegroundWindow() == g_hwnd ? 1 : 0);
    }

    // Only blit when the game is drawing into our offscreen. If it left one of
    // its own surfaces bound, presenting that is the game's business.
    auto getRt = Dev<GetRenderTargetFn>(d3d8::kSlotGetRenderTarget);
    void* rt = nullptr;
    if (SUCCEEDED(getRt(device, &rt)) && rt) {
        const bool ours = (rt == g_offSurf);
        ReleaseObj(rt);
        if (!ours) {
            if (!g_loggedForeignTarget) {
                LogAt(1, "presentation: foreign render target bound; blit skipped");
                g_loggedForeignTarget = true;
            }
            LimitFps();
            return;
        }
    }

    // GetBackBuffer is re-fetched every frame: with a discard swap chain the
    // surface can change, and a stale pointer would be a use-after-free.
    void* back = AcquireBackBuffer(device);
    if (!back) {
        LogAt(0, "presentation: GetBackBuffer failed; skipping blit");
        LimitFps();
        return;
    }

    Blit(device, back);

    // The backbuffer must be unbound before it can be locked.
    BindOffscreen(device);
    if (Cfg().display.captureFrame > 0 && !g_captured &&
        g_totalPresents >= static_cast<uint64_t>(Cfg().display.captureFrame)) {
        g_captured = true;
        CaptureBackbuffer(back);
    }
    ReleaseObj(back);

    LimitFps();
}

void BeforeSetRenderTarget(DWORD* frame) {
    if (!g_active || !frame) return;
    void* rt = reinterpret_cast<void*>(frame[2]);
    if (!rt) {
        g_ownRtBound = false;
        return;
    }
    if (rt == g_offSurf) {
        g_ownRtBound = true;
        return;
    }

    // Only the real back buffer is redirected to our offscreen. The game's own
    // render-target surfaces are the dungeon pause/echo effect (0x454191); it
    // renders into them and samples them afterwards, so hijacking those binds
    // is exactly what turned the pause screen black.
    bool isBackBuffer = false;
    if (void* back = AcquireBackBuffer(g_device)) {
        isBackBuffer = (rt == back);
        ReleaseObj(back);
    }
    if (!isBackBuffer) {
        g_ownRtBound = false;
        return;
    }

    frame[2] = reinterpret_cast<DWORD>(g_offSurf);
    frame[3] = reinterpret_cast<DWORD>(g_offDepth);
    g_ownRtBound = true;
    auto setVp = Dev<SetViewportFn>(d3d8::kSlotSetViewport);
    setVp(g_device, &g_renderVp);
}

void BeforeSetViewport(DWORD* frame) {
    if (!g_active || !frame) return;
    // The game's viewports are in the 4:3 render space; force the full offscreen
    // so a stale backbuffer-sized viewport cannot crop the scene. When the game
    // has one of its own surfaces bound (pause/echo), leave its viewport alone:
    // those surfaces are usually smaller than our offscreen.
    if (!g_ownRtBound) return;
    frame[2] = reinterpret_cast<DWORD>(&g_renderVp);
}

void BeforeDraw(int slot) {
    (void)slot;
    if (!g_active || !Cfg().filtering.enable) return;

    const FilteringConfig& f = Cfg().filtering;
    const bool is2d = (g_currentFvf & d3d8::kFvfXyzRhw) != 0;

    // The FVF split only knows screen-space (XYZRHW) vs transformed geometry.
    // Texture class adds the axis FancyScreenPatch exposed (shop items, sprites,
    // mesh textures): character/item billboards and mesh models are all
    // transformed draws, so Mode3D alone cannot tell them apart.
    const tex::FilterClass cls = tex::BoundFilterClass();
    const std::wstring* mode = nullptr;
    const char* label = nullptr;
    bool* logged = nullptr;

    if (!is2d) {
        if (cls == tex::FilterClass::Character && !f.modeSprites.empty()) {
            mode = &f.modeSprites; label = "sprite"; logged = &g_loggedFilterSprite;
        } else if (cls == tex::FilterClass::Item && !f.modeItems.empty()) {
            mode = &f.modeItems; label = "item"; logged = &g_loggedFilterItem;
        } else if (cls == tex::FilterClass::Mesh && !f.modeMesh.empty()) {
            mode = &f.modeMesh; label = "mesh"; logged = &g_loggedFilterMesh;
        }
    }
    if (!mode) {
        mode = is2d ? &f.mode2d : &f.mode3d;
        label = is2d ? "2d" : "3d";
        logged = is2d ? &g_loggedFilter2d : &g_loggedFilter3d;
    }

    DWORD mag = d3d8::kTexLinear;
    DWORD min = d3d8::kTexLinear;
    DWORD mip = d3d8::kTexLinear;
    if (*mode == L"point") {
        mag = min = d3d8::kTexPoint;
        mip = d3d8::kTexNone;
    } else if (*mode == L"aniso") {
        mag = min = d3d8::kTexAnisotropic;
        mip = d3d8::kTexLinear;
    }

    auto setTss = Dev<SetTssFn>(d3d8::kSlotSetTextureStageState);
    setTss(g_device, 0, d3d8::kTsMagFilter, mag);
    setTss(g_device, 0, d3d8::kTsMinFilter, min);
    setTss(g_device, 0, d3d8::kTsMipFilter, mip);
    if (*mode == L"aniso") {
        setTss(g_device, 0, d3d8::kTsMaxAnisotropy,
               static_cast<DWORD>(f.maxAnisotropy));
    }

    // Prove the right constants land on the right draw class: log the first
    // draw of each class once (LogLevel 1), then stay quiet.
    if (logged && !*logged) {
        *logged = true;
        LogAt(1, "filter %s first draw: mag=%lu min=%lu mip=%lu aniso=%lu",
              label, static_cast<unsigned long>(mag),
              static_cast<unsigned long>(min), static_cast<unsigned long>(mip),
              static_cast<unsigned long>(
                  *mode == L"aniso" ? f.maxAnisotropy : 0));
    }
}

void OnSetFvf(DWORD fvf) {
    g_currentFvf = fvf;
}

bool Active() { return g_active; }

} // namespace present
} // namespace rec2
