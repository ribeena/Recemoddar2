#include "presentation.h"

#include "config.h"
#include "log.h"
#include "proxy.h"
#include "runtime_patch.h"
#include "texture_patch.h"

#include <cstring>
#include <cstdio>
#include <cfloat>
#include <string>
#include <set>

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

// Set of game-owned render-target textures (the dungeon pause/echo surfaces).
// When a 2D batch draws one of these with no asset path, we auto-apply `fill`
// so the echo captures the full screen instead of the 4:3 slice.
std::set<void*> g_gameRtTextures;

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
size_t g_captureIndex = 0;    // next entry in display.captureFrames to write
unsigned g_hotCaptures = 0;   // hot-trigger captures written this run
bool g_testResetIssued = false;
bool g_testModeIssued = false;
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

// ---------------------------------------------------------------------------
// Widescreen (Aspect=wide)
//
// The retail engine is 4:3 in two independent places:
//   * the projection builder reads the aspect float at 0x519338 (`1.3333333`);
//   * 2D is authored in a 640x480 design space, and every 2D path scales the
//     finished vertices by `current_width / 640`, so a wider window makes the
//     whole 2D layer bigger instead of revealing more of the scene.
//
// Wide mode writes the aspect float so the 3D scene widens, and rewrites the
// *finished* 2D vertices: x and y are rescaled to the retail vertical scale
// (height/480) and the 640-wide canvas is centred in the frame. Every 2D path
// funnels through the engine's sprite batcher, so transforming it there keeps
// the layer coherent: UI_UV_Layout quads, glyph runs, rotated sprites (the
// clock wheel and its hand), event bars and backgrounds all get the same
// mapping and cannot drift apart. The engine's 640-unit design constants are
// untouched; only the final vertex coordinates change.
//
// [HUD] rules then pull selected batches out to the real screen edges, or
// stretch them across the full frame width (`fill`).
// ---------------------------------------------------------------------------

bool  g_wide = false;
float g_uiWidth = 1.0f;    // renderW / 640: the scale the engine already applied
int   g_renderW = 0;

// Where the 640x480 design canvas lands on screen. The default is the retail
// 4:3 canvas at full screen height, centred. A `bars` UI backdrop replaces it
// with a layer whose height is still the screen height but whose width follows
// the texture's own shape: 4:3 art keeps the black pillarbox, a 16:9
// replacement fills the frame, wider art loses a sliver at the sides. Whatever
// the art does not cover is BarsColor.
struct LayerMap {
    float sx = 1.0f;
    float sy = 1.0f;
    float offX = 0.0f;
    float offY = 0.0f;
    float width = 0.0f;   // screen pixels covered by the 640-unit canvas
};
LayerMap g_layerRetail;   // 4:3 canvas, height = renderH, centred
LayerMap g_layer;         // mapping used for the frame currently drawn
LayerMap g_layerNext;     // mapping a `bars` backdrop asked for; next frame

// Two flags because a batch's rule is only known when that batch is drawn and
// HUD batches can come before the backdrop one: `g_layerFrameNext` is this
// frame's finding, `g_layerFrame` carries it to the next frame (blit crop and
// layer map). A steady screen settles after one frame.
bool g_layerFrame = false;
bool g_layerFrameNext = false;

// An `expand`ed full-screen backdrop (`bmp/ivent/bg_`, the guild art) is also
// its own 2D canvas: when it is narrower than the frame (4:3 art on a wide
// screen) the HUD must inset from the art's edge, not from the physical screen
// edge, or the day/time clock would land in the black bar. These carry the
// backdrop's screen span the same way the `bars` layer map does.
float g_backdropX0 = 0.0f;
float g_backdropX1 = 0.0f;
float g_backdropX0Next = 0.0f;
float g_backdropX1Next = 0.0f;
bool g_backdropFrame = false;
bool g_backdropFrameNext = false;
// `expand-pillar` asked for BarsColor in the uncovered sides this frame.
bool g_backdropMask = false;
bool g_backdropMaskNext = false;

// 2D vertices reach the driver through DrawPrimitiveUP (slot 72), either from
// the engine's Flush2D (0x405354) or from direct submissions such as the
// rotated-sprite drawer (0x406241, clock wheel/hand). The device hook is the
// one place all of them meet.
constexpr size_t kVertexStride = 0x20;
constexpr DWORD  kFvfPositionMask = 0x00E;
constexpr DWORD  kFvfXyzRhw = 0x004;

// Discovery log for the [HUD] table: report the first N distinct batches.
int g_logLayoutLeft = 0;
int g_logFrom = 0;
std::vector<std::string> g_logSeen;

// Set by a capture: dump the next frames' batches regardless of the streaming
// budget, so every capture on disk has a matching layout listing.
int g_dumpFrames = 0;

std::string NormalisePath(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        if (c == '\\') c = '/';
    }
    return s;
}

// A replacement file that is an exact 2x/4x enlargement of the retail sheet
// keeps retail's UV layout: the game's sub-rectangle selects the same artwork,
// just at more pixels. Sample that rectangle (like a retail texture) instead of
// stretching the whole sheet, whose unused right/bottom side would otherwise
// show up as empty space and push the art off-centre (the dungeon map case).
bool ReplacementKeepsAtlas(void* texture, int texW, int texH) {
    int rw = 0, rh = 0;
    if (!tex::ReplacementRetailSize(texture, rw, rh)) return false;
    if (rw <= 0 || rh <= 0 || texW <= 0 || texH <= 0) return false;
    if (texW % rw != 0 || texH % rh != 0) return false;
    const int mul = texW / rw;
    return mul >= 2 && texH / rh == mul;
}

// UV span of the sheet a screen-space rule should display. A crop pins it
// (`expand 0.625`); otherwise a replacement shows all of itself while a retail
// texture - or an exact 2x/4x enlargement of it - keeps the sub-rectangle the
// game sampled, whose unused side would otherwise show as empty space.
void ResolveSampleSpan(float cropU, float cropV, bool replaced, bool atlas,
                       float uSpan, float vSpan, float& wantU, float& wantV) {
    if (cropU < 1.0f || cropV < 1.0f) {
        wantU = cropU;
        wantV = cropV;
    } else if (replaced && !atlas) {
        wantU = 1.0f;
        wantV = 1.0f;
    } else {
        wantU = uSpan;
        wantV = vSpan;
    }
}

struct BatchRule {
    std::wstring anchor = L"centre";
    float offset = 0.0f;
    float x0 = 0.0f;    // fill: batch bounds in design units
    float x1 = 0.0f;
    bool byRect = false;  // left/right: align the rule rect, not the batch
    float rx0 = 0.0f;     // the rule's design rect (byRect rules)
    float rx1 = 0.0f;
    float cropU = 1.0f;   // expand: artwork's share of the sheet (see config.h)
    float cropV = 1.0f;
    bool maskPillars = false;   // expand-pillar: paint BarsColor in the sides
    const char* name = "centre";
};

// The pause overlay (`0x4820BA`) draws a sub-panel chosen by the page's kind,
// `[0x74B2844 + [0x74B2878]*4]` (see the dispatch at 0x4829C7): 0 the status
// page, 4 the "return to game" tab (no panel), 1/2/3/5/6 the content pages -
// item list (`0x4812E4` -> `0x49B556`), equipment, the encyclopedia grid
// (`0x49F8B8`) and friends.
//
// The content pages are retail-centred layouts that mix sheet art with
// per-glyph text batches and loose item icons, neither of which carries an
// asset path, so a rect anchor that moves a plate leaves its labels and icons
// behind; the backdrop moves with the pause rule and would leave the page off
// its own art. Every [HUD] rule is therefore skipped while a content page is
// shown, which keeps the whole page at retail's 4:3 composition.
//
// The kind on its own is only the *highlighted* tab while the tab strip is up.
// The overlay draws the sub-panel only while the page's slide-in counter
// `[0x74B2880]` is non-zero (test at 0x4829C2), and the counter stays 0 until
// the tab is confirmed (`0x480879` starts the dwell, `0x480841` bumps the
// counter). Requiring it keeps the ordinary pause composition wide while a
// book is merely selected, and switches the rules off only once the page
// actually opens - including its slide-in and slide-out.
bool OnPauseContentPage() {
    if (!patch::KnownRetail()) return false;
    if ((*reinterpret_cast<volatile unsigned*>(0x438B1C0u) & 31u) != 9) {
        return false;
    }
    // Mode 9 also covers the daily report (page 1) and the loot pick (page 2);
    // their overlays do not touch the pause page state, which may still hold
    // the last pause page, so only the pause itself (page 0) may skip rules.
    if (*reinterpret_cast<volatile int*>(0x6A4997Cu) != 0) return false;
    const int counter = *reinterpret_cast<volatile int*>(0x74B2880u);
    const unsigned page = *reinterpret_cast<volatile unsigned*>(0x74B2878u);
    if (page > 8) return false;   // never a real page index
    const unsigned kind = *reinterpret_cast<volatile unsigned*>(0x74B2844u + page * 4);
    const bool content = counter > 0 && kind != 0 && kind != 4;
    static int last = -1;
    if (static_cast<int>(content) != last) {
        last = content ? 1 : 0;
        LogAt(1, "pause: page=%u kind=%u counter=%d -> %s", page, kind, counter,
              content ? "content page, rules off" : "status/tab strip, rules on");
    }
    return content;
}

// First matching [HUD] line for a batch, using its design-space bounds. Rules
// carrying a `mode` scope only match on those screens.
BatchRule MatchBatch(const std::string& path, float bx0, float by0,
                     float bx1, float by1) {
    BatchRule out;
    const float cx = (bx0 + bx1) * 0.5f;
    const float cy = (by0 + by1) * 0.5f;
    // Mode 0..12 fit in five bits; clamp so the shift is always defined. On a
    // build whose mode global isn't the retail one, only unscoped rules apply.
    const unsigned mode = patch::KnownRetail()
        ? (*reinterpret_cast<volatile unsigned*>(0x438B1C0u) & 31u)
        : 31u;
    const unsigned modeBit = 1u << mode;
    const bool contentPage = OnPauseContentPage();
    if (contentPage) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            LogAt(1, "presentation: pause content page; [HUD] rules skipped "
                     "so the page keeps retail's 4:3 composition");
        }
    }
    for (const HudRule& rule : Cfg().hud.rules) {
        if (contentPage) continue;
        if (!(rule.modes & modeBit)) continue;
        if (rule.byRect) {
            if (cx < rule.x0 || cx >= rule.x1 || cy < rule.y0 || cy >= rule.y1) {
                continue;
            }
            if (!rule.pathFilters.empty()) {
                bool named = false;
                for (const std::string& filter : rule.pathFilters) {
                    if (!path.empty() &&
                        path.find(filter) != std::string::npos) {
                        named = true;
                        break;
                    }
                }
                if (!named) continue;
            }
        } else if (path.empty() || path.find(rule.match) == std::string::npos) {
            continue;
        }
        if (rule.minW > 0.0f && (bx1 - bx0) < rule.minW) continue;
        out.anchor = rule.anchor;
        out.offset = rule.offset;
        out.byRect = rule.byRect;
        out.rx0 = rule.x0;
        out.rx1 = rule.x1;
        out.x0 = bx0;
        out.x1 = bx1;
        out.cropU = rule.cropU;
        out.cropV = rule.cropV;
        out.maskPillars = rule.maskPillars;
        if (rule.anchor == L"left") {
            out.name = "left";
        } else if (rule.anchor == L"right") {
            out.name = "right";
        } else if (rule.anchor == L"fill") {
            out.name = "fill";
        } else if (rule.anchor == L"bars") {
            out.name = "bars";
        } else if (rule.anchor == L"expand") {
            out.name = rule.maskPillars ? "expand-pillar" : "expand";
        } else if (rule.anchor == L"spread") {
            out.name = "spread";
        } else if (rule.anchor == L"widen") {
            out.name = "widen";
        } else if (rule.anchor == L"offset") {
            out.name = "offset";
        } else {
            out.name = "centre";
        }
        return out;
    }
    return out;
}

void BeginLayoutDump(const char* reason) {
    g_logSeen.clear();
    g_dumpFrames = 2;
    LogAt(1, "--- layout dump: %s at present %llu ---", reason,
          static_cast<unsigned long long>(g_totalPresents));
}

void LogBatch(const BatchRule& rule, const std::string& path, void* texture,
              int count, const float* raw, float bx0, float by0, float bx1,
              float by1, float shift, float u0, float v0, float u1, float v1) {
    const bool dumping = g_dumpFrames > 0;
    if (!dumping &&
        (g_logLayoutLeft <= 0 || g_presents < static_cast<uint64_t>(g_logFrom))) {
        return;
    }

    char key[512];
    std::snprintf(key, sizeof(key), "%p|%s|%.1f|%.1f|%.1f|%.1f", texture,
                  path.c_str(), raw[0], raw[1], raw[2], raw[3]);
    for (const std::string& seen : g_logSeen) {
        if (seen == key) return;
    }
    g_logSeen.emplace_back(key);
    if (!dumping) --g_logLayoutLeft;

    LogAt(1, "batch: %-13s %-30s tex=%p n=%d raw=%.0f,%.0f..%.0f,%.0f "
             "design=%.1f,%.1f..%.1f,%.1f uv=%.3f,%.3f..%.3f,%.3f (%+.0f px)",
          rule.name, path.empty() ? "(no path)" : path.c_str(), texture, count,
          raw[0], raw[1], raw[2], raw[3], bx0, by0, bx1, by1,
          u0, v0, u1, v1, shift);
}

// Diagnostic for the pause/echo pass: log the first few distinct quads that
// sample one of the game's own render-target textures, so the geometry of the
// echo is visible in the log without a full layout dump.
void LogGameRtBatch(void* texture, int count, const float* raw, float bx0,
                    float by0, float bx1, float by1, float u0, float v0,
                    float u1, float v1, bool onScreen) {
    static std::set<std::string> seen;
    if (seen.size() >= 24) return;
    char key[256];
    std::snprintf(key, sizeof(key), "%p|%.0f|%.0f|%.0f|%.0f", texture, raw[0],
                  raw[1], raw[2], raw[3]);
    if (!seen.insert(key).second) return;
    int texW = 0, texH = 0;
    tex::TextureSize(texture, texW, texH);
    LogAt(1, "echo: tex=%p %dx%d n=%d raw=%.0f,%.0f..%.0f,%.0f design=%.1f,%.1f.."
             "%.1f,%.1f uv=%.3f,%.3f..%.3f,%.3f %s",
          texture, texW, texH, count, raw[0], raw[1], raw[2], raw[3], bx0, by0,
          bx1, by1, u0, v0, u1, v1, onScreen ? "screen" : "offscreen");
}

// One-shot dump of a multi-quad echo batch, so the grid's own u/v columns are
// visible: the union above cannot show how each quad samples the render target.
void DumpEchoVerts(const float* verts, size_t count, size_t stride,
                   size_t uIdx, size_t vIdx) {
    static bool done = false;
    if (done || count < 13 || count > 400) return;
    done = true;
    LogAt(1, "echo: dumping %u vertices", static_cast<unsigned>(count));
    for (size_t i = 0; i < count; ++i) {
        const float* v = verts + i * stride;
        LogAt(1, "echo: v%u x=%.1f y=%.1f u=%.4f v=%.4f",
              static_cast<unsigned>(i), v[0], v[1], v[uIdx], v[vIdx]);
    }
}

// A `bars` backdrop is pillarboxed inside retail's 4:3 canvas, and an
// `expand-pillar` one at its own shape, so neither covers the whole render
// target while the 3D scene behind them does: event characters and the guild
// room are drawn *after* their 2D backdrop, so they can stand in what should
// be the black bar. The bars are normally the frame clear colour, so they sit
// under every draw. Repaint them here - on the offscreen, after the whole frame
// is composed and before it is copied - so no later draw can put anything back
// into them. Nothing legitimate lives there: HUD rules inset from the
// backdrop's edge, not the physical edge. A plain `expand` deliberately skips
// this, so a backdrop (or the 3D scene) behind the art still shows at its
// sides.
void MaskPillarboxSides(float backdropX0, float backdropX1) {
    if (!g_wide || !g_device) return;
    const float renderW = static_cast<float>(g_plan.renderW);
    const LONG renderH = static_cast<LONG>(g_plan.renderH);
    float x0 = backdropX0;
    float x1 = backdropX1;
    if (x0 < 0.0f) x0 = 0.0f;
    if (x1 > renderW) x1 = renderW;
    if (x0 <= 0.5f && x1 >= renderW - 0.5f) return;
    Rect8 rects[2] = {};
    DWORD n = 0;
    if (x0 > 0.5f) {
        rects[n].x1 = 0;
        rects[n].y1 = 0;
        rects[n].x2 = static_cast<LONG>(x0);
        rects[n].y2 = renderH;
        ++n;
    }
    if (x1 < renderW - 0.5f) {
        rects[n].x1 = static_cast<LONG>(x1);
        rects[n].y1 = 0;
        rects[n].x2 = static_cast<LONG>(renderW);
        rects[n].y2 = renderH;
        ++n;
    }
    if (n == 0) return;
    auto clear = Dev<ClearFn>(d3d8::kSlotClear);
    const HRESULT hr = clear(g_device, n, rects, d3d8::kClearTarget,
                             Cfg().display.barsColor, 1.0f, 0);
    static bool logged = false;
    if (!logged) {
        logged = true;
        LogAt(1, "presentation: masked the pillarbox at x=%.1f..%.1f (%u rect(s))",
              x0, x1, static_cast<unsigned>(n));
    }
    if (FAILED(hr)) {
        LogAt(0, "presentation: could not mask the pillarbox (0x%08lX)",
              static_cast<unsigned long>(hr));
    }
}

void Transform2DBatch(float* verts, size_t count, size_t strideBytes) {
    const size_t stride = strideBytes / sizeof(float);
    // The 2D batches carry D3DFVF_XYZRHW | DIFFUSE | SPECULAR | TEX1 (0x1C4):
    // position 0..3, diffuse 4, specular 5, u 6, v 7. Read the offsets from the
    // FVF so a batch without the specular slot still works.
    const size_t uIdx = (g_currentFvf & d3d8::kFvfSpecular) ? 6 : 5;
    const size_t vIdx = uIdx + 1;
    const float invW = 1.0f / g_uiWidth;
    float bx0 = FLT_MAX, by0 = FLT_MAX, bx1 = -FLT_MAX, by1 = -FLT_MAX;
    float u0 = FLT_MAX, v0 = FLT_MAX, u1 = -FLT_MAX, v1 = -FLT_MAX;
    float raw[4] = {FLT_MAX, FLT_MAX, -FLT_MAX, -FLT_MAX};
    for (size_t i = 0; i < count; ++i) {
        const float* v = verts + i * stride;
        if (v[0] < raw[0]) raw[0] = v[0];
        if (v[1] < raw[1]) raw[1] = v[1];
        if (v[0] > raw[2]) raw[2] = v[0];
        if (v[1] > raw[3]) raw[3] = v[1];
        const float dx = v[0] * invW;
        const float dy = v[1] * invW;
        if (dx < bx0) bx0 = dx;
        if (dx > bx1) bx1 = dx;
        if (dy < by0) by0 = dy;
        if (dy > by1) by1 = dy;
        if (v[uIdx] < u0) u0 = v[uIdx];
        if (v[uIdx] > u1) u1 = v[uIdx];
        if (v[vIdx] < v0) v0 = v[vIdx];
        if (v[vIdx] > v1) v1 = v[vIdx];
    }

    void* texture = tex::BoundTexture();
    const std::string path = NormalisePath(tex::TexturePath(texture));
    BatchRule rule = MatchBatch(path, bx0, by0, bx1, by1);

    // Auto-fill: a 2D batch that draws a game render-target texture (the
    // dungeon pause/echo effect samples its own surfaces) with no asset
    // path.  There is no [HUD] key to match, so stretch it to full width
    // so the echo captures the whole frame instead of the 4:3 slice.
    const bool drawsGameRt =
        g_gameRtTextures.find(texture) != g_gameRtTextures.end();
    if (drawsGameRt) {
        LogGameRtBatch(texture, count, raw, bx0, by0, bx1, by1,
                       u0, v0, u1, v1, g_ownRtBound);
        if (count > 12) DumpEchoVerts(verts, count, stride, uIdx, vIdx);
    }

    // A 2D batch drawn into one of the game's own render-target surfaces (the
    // pause/echo passes) is an intermediate image, not the frame. Those passes
    // run in the game's own coordinates and are sampled later by the composite
    // that does reach the screen, so moving them here corrupts the effect: the
    // echo ends up scaled twice, shifted off-centre and clipped.
    if (!g_ownRtBound) return;

    if (rule.name[0] == 'c' && path.empty() && drawsGameRt) {
        rule = BatchRule{};
        rule.anchor = L"game";
        rule.name = "game";
        rule.x0 = bx0;
        rule.x1 = bx1;
    }
    // On a `bars` frame the layer map places the whole 2D canvas by the
    // backdrop's shape. Anchor rules are expressed in screen space, so keep
    // them off such frames or markers and HUD pieces would drift out of the
    // art. The `bars` rule itself must still match, or the frame would toggle
    // between native-shape and 4:3 layout every other frame. (`expand` only
    // moves its own batch, so ordinary rules still apply on those frames.)
    // `left` / `right` stay valid: they are measured from the layer's own edge
    // below, so on a `bars` frame the inset follows the backdrop's art instead
    // of drifting away from it (the day/time clock sits inside the art whether
    // the backdrop is a 4:3 atlas or a 16:9 replacement).
    if ((g_layerFrame || g_layerFrameNext) && rule.name[0] != 'b' &&
        rule.name[0] != 'g' && rule.name[0] != 'l' && rule.name[0] != 'r') {
        rule = BatchRule{};
    }

    // Wide mode reveals the space the 4:3 canvas used to clip. The game parks
    // things it does not want on screen just outside that canvas: inactive
    // shop/fusion tab panels to the right, the off-screen half of a two-column
    // list to the left, a scrolled-out row below. Retail hid them at the canvas
    // edge, but our layer maps the canvas to the middle of a wider frame, so
    // they would surface in the pillarbox. A batch wholly outside the 640x480
    // design canvas was never meant to be visible: drop it, unless a [HUD]
    // rule explicitly names it.
    if (g_wide && rule.name[0] == 'c' &&
        (bx0 >= 639.5f || bx1 <= 0.5f || by0 >= 479.5f || by1 <= 0.5f)) {
        return;
    }

    float shift = g_layer.offX;
    float spreadMove = 0.0f;
    float scaleX = g_layer.sx;
    float scaleY = g_layer.sy;
    float offsetY = g_layer.offY;
    float fillScale = 0.0f;
    // The 2D art's screen span: the retail canvas on a `bars` frame, the
    // expanded backdrop's own span on an `expand` frame, and the whole frame
    // otherwise. `left`/`right` insets are measured from this span so a HUD
    // piece stays inside the pillarbox instead of jumping onto the black bar.
    float frameLeft = 0.0f;
    float frameRight = static_cast<float>(g_renderW);
    float frameScale = g_layer.sx;
    if (g_layerFrame || g_layerFrameNext) {
        const LayerMap& m = g_layerFrameNext ? g_layerNext : g_layer;
        frameLeft = m.offX;
        frameRight = m.offX + m.width;
        frameScale = m.sx;
    } else if (g_backdropFrameNext || g_backdropFrame) {
        frameLeft = g_backdropFrameNext ? g_backdropX0Next : g_backdropX0;
        frameRight = g_backdropFrameNext ? g_backdropX1Next : g_backdropX1;
        if (frameLeft < 0.0f) frameLeft = 0.0f;
        if (frameRight > static_cast<float>(g_renderW)) {
            frameRight = static_cast<float>(g_renderW);
        }
    }
    if (frameRight < frameLeft) {
        frameLeft = 0.0f;
        frameRight = static_cast<float>(g_renderW);
    }
    if (rule.name[0] == 'l') {          // left
        // A rect rule marks a HUD cluster: shift the whole rect's left edge to
        // the frame edge so the pieces keep their relative layout. A path rule
        // moves the design origin (full-width art starts at x=0 anyway).
        // `rule.offset` is the inset in design units (`left 12`).
        shift = (rule.byRect ? (rule.offset - rule.rx0) * frameScale
                             : rule.offset * frameScale) + frameLeft;
    } else if (rule.name[0] == 'r') {   // right
        shift = frameRight -
                (rule.byRect ? (rule.rx1 + rule.offset)
                             : (rule.x1 + rule.offset)) * frameScale;
    } else if (rule.name[0] == 'o') {   // offset
        shift = g_layer.offX + rule.offset * g_layer.sy;
    } else if (rule.name[0] == 'f' && rule.x1 - rule.x0 > 1.0f) {
        fillScale = static_cast<float>(g_renderW) / (rule.x1 - rule.x0);
        shift = -rule.x0 * fillScale;
    } else if (rule.name[0] == 'g') {
        // game: a batch that samples one of the game's own render targets (the
        // pause/echo pass). Those surfaces hold a full render-sized image, and
        // the pass may submit extra off-screen quads in the same batch, so the
        // batch's own bounds are not a reliable frame. The game's notion of
        // "full screen" is the 640x480 design canvas: map that onto the frame so
        // the echo covers it whatever else the batch contains.
        fillScale = static_cast<float>(g_renderW) / 640.0f;
        shift = 0.0f;
        scaleY = static_cast<float>(g_plan.renderH) / 480.0f;
        offsetY = 0.0f;
    } else if (rule.name[0] == 'e') {
        // expand: this batch alone is a backdrop, shown at its native shape
        // with the screen's height. The rest of the 2D layer keeps retail's
        // 4:3 mapping, so characters, windows and panels are neither moved
        // nor stretched with it - that is what distinguishes it from `bars`.
        // `expand` means "show this picture", so any replacement is sampled
        // whole: the mod kits ship 2x redraws that continue past the window
        // the retail sheet was sampled through (a 2:1 image against a 4:3
        // sample), and cropping to that window is what pillarboxed them. Only
        // the retail texture itself keeps the sampled window, so an unmodded
        // install never shows the sheet's unused side.
        int texW = 0, texH = 0;
        const bool replaced = tex::IsReplacementTexture(texture);
        if (tex::TextureSize(texture, texW, texH) && texW > 0 && texH > 0) {
            const float uSpan = u1 - u0;
            const float vSpan = v1 - v0;
            float wantU = 1.0f, wantV = 1.0f;
            ResolveSampleSpan(rule.cropU, rule.cropV, replaced, false, uSpan,
                              vSpan, wantU, wantV);
            if (uSpan > 0.0f && vSpan > 0.0f &&
                (wantU != uSpan || wantV != vSpan)) {
                for (size_t i = 0; i < count; ++i) {
                    float* v = verts + i * stride;
                    v[uIdx] = (v[uIdx] - u0) / uSpan * wantU;
                    v[vIdx] = (v[vIdx] - v0) / vSpan * wantV;
                }
                u0 = 0.0f;
                v0 = 0.0f;
                u1 = wantU;
                v1 = wantV;
            }
            // A replacement's own shape decides the width. A retail sheet is
            // presented by the game as the batch's design rect, so use that
            // shape instead: the retail art keeps the squeeze the game applies
            // and any overlay drawn in design space stays on it.
            float drawAspect = wantU * texW / (wantV * texH);
            if (!replaced) {
                const float dw = bx1 - bx0;
                const float dh = by1 - by0;
                if (dw > 1.0f && dh > 1.0f) drawAspect = dw / dh;
            }
            const float width = static_cast<float>(g_plan.renderH) * drawAspect;
            scaleX = width / 640.0f;
            scaleY = static_cast<float>(g_plan.renderH) / 480.0f;
            shift = (static_cast<float>(g_plan.renderW) - width) * 0.5f;
            offsetY = 0.0f;
            // A full-canvas backdrop is the screen's 2D art: remember its
            // span so `left`/`right` HUD rules inset from the art's edge
            // rather than from the physical edge (which is a black bar when
            // the art is 4:3 on a wide screen).
            if (bx0 <= 1.0f && bx1 >= 639.0f) {
                g_backdropX0Next = shift;
                g_backdropX1Next = shift + width;
                g_backdropFrameNext = true;
                g_backdropMaskNext = rule.maskPillars;
            }
        }
    } else if (rule.name[0] == 'w' && rule.offset > 1.0f &&
               bx1 - bx0 > 1.0f) {
        // widen: draw the batch `offset` design units wide, centred on the
        // frame, so art wider than the 4:3 canvas (the dungeon floor map) fits
        // instead of being cropped at the canvas edge.
        scaleX = rule.offset * g_layer.sy / (bx1 - bx0);
        shift = static_cast<float>(g_renderW) * 0.5f -
                (bx0 + bx1) * 0.5f * scaleX;
    } else if (rule.name[0] == 's') {
        // spread: move the batch away from the frame centre by (factor-1)
        // times its own distance, without changing its size, so a wider screen
        // puts its extra room into the gap between characters and windows.
        const float designCentre =
            rule.byRect ? (rule.rx0 + rule.rx1) * 0.5f : (bx0 + bx1) * 0.5f;
        const float screenCentre = designCentre * g_layer.sx + g_layer.offX;
        spreadMove = (screenCentre - static_cast<float>(g_renderW) * 0.5f) *
                     (rule.offset - 1.0f);
    } else if (rule.name[0] == 'b') {
        // bars: a full-screen UI backdrop shown pillarboxed in retail's 4:3
        // canvas. The 2D layer keeps the retail mapping (offX, uniform
        // sx = sy), so the HUD, labels and markers drawn over the backdrop are
        // neither moved nor stretched - a wider texture must not widen the
        // layer (the town map's clock and labels would go wide). Instead the
        // backdrop alone is fitted to that canvas: a full-image replacement is
        // cropped to the largest centred 4:3 region so the art is shown at its
        // native aspect, while a retail atlas (or an exact 2x/4x enlargement)
        // keeps the sub-rectangle the game sampled, whose unused side would
        // otherwise show.
        g_layerFrameNext = true;
        g_layerNext = g_layerRetail;
        int texW = 0, texH = 0;
        const bool replaced = tex::IsReplacementTexture(texture);
        if (tex::TextureSize(texture, texW, texH) && texW > 0 && texH > 0) {
            const float uSpan = u1 - u0;
            const float vSpan = v1 - v0;
            const bool atlas = replaced && ReplacementKeepsAtlas(texture, texW, texH);
            float newU0 = u0, newU1 = u1, newV0 = v0, newV1 = v1;
            if (replaced && !atlas) {
                // Full-image redraw: show the largest centred 4:3 region at
                // its native aspect, cropped rather than squeezed into 4:3.
                const float designAspect = 640.0f / 480.0f;
                const float artAspect =
                    static_cast<float>(texW) / static_cast<float>(texH);
                if (artAspect > designAspect) {
                    const float span = designAspect / artAspect;
                    newU0 = (1.0f - span) * 0.5f;
                    newU1 = newU0 + span;
                    newV0 = 0.0f;
                    newV1 = 1.0f;
                } else {
                    const float span = artAspect / designAspect;
                    newV0 = (1.0f - span) * 0.5f;
                    newV1 = newV0 + span;
                    newU0 = 0.0f;
                    newU1 = 1.0f;
                }
            }
            if (uSpan > 0.0f && vSpan > 0.0f) {
                for (size_t i = 0; i < count; ++i) {
                    float* v = verts + i * stride;
                    v[uIdx] = newU0 + (v[uIdx] - u0) / uSpan * (newU1 - newU0);
                    v[vIdx] = newV0 + (v[vIdx] - v0) / vSpan * (newV1 - newV0);
                }
                u0 = newU0;
                v0 = newV0;
                u1 = newU1;
                v1 = newV1;
            }
        }
    }

    for (size_t i = 0; i < count; ++i) {
        float* v = verts + i * stride;
        const float dx = v[0] * invW;
        const float dy = v[1] * invW;
        v[0] = (fillScale > 0.0f) ? dx * fillScale + shift
                                  : dx * scaleX + shift;
        v[0] += spreadMove;
        v[1] = dy * scaleY + offsetY;
    }

    LogBatch(rule, path, texture, static_cast<int>(count), raw,
             bx0, by0, bx1, by1, shift, u0, v0, u1, v1);
}

void ApplyWidescreen(const Plan& p) {
    const bool wide = (Cfg().display.aspect == L"wide");
    if (!wide) {
        if (g_wide && patch::KnownRetail()) {
            const float aspect = 4.0f / 3.0f;
            patch::Write(VaToPtr(0x519338), &aspect, sizeof(aspect));
        }
        g_wide = false;
        g_logLayoutLeft = 0;
        return;
    }

    if (!patch::KnownRetail()) { g_wide = false; return; }

    const float aspect = static_cast<float>(p.renderW) / p.renderH;
    if (!patch::Write(VaToPtr(0x519338), &aspect, sizeof(aspect))) {
        LogAt(0, "presentation: could not write the 3D aspect constant");
        g_wide = false;
        return;
    }

    const float widthScale  = static_cast<float>(p.renderW) / 640.0f;
    const float heightScale = static_cast<float>(p.renderH) / 480.0f;
    const float barPixels   = (static_cast<float>(p.renderW) -
                               static_cast<float>(p.renderH) * 4.0f / 3.0f) * 0.5f;

    g_uiWidth = widthScale;
    g_renderW = p.renderW;
    g_wide = true;

    g_layerRetail.sx = heightScale;
    g_layerRetail.sy = heightScale;
    g_layerRetail.width = 640.0f * heightScale;
    g_layerRetail.offX = barPixels;
    g_layerRetail.offY = 0.0f;
    g_layer = g_layerRetail;
    g_layerNext = g_layerRetail;
    g_layerFrame = false;
    g_layerFrameNext = false;
    g_backdropFrame = false;
    g_backdropFrameNext = false;
    g_backdropMask = false;
    g_backdropMaskNext = false;
    g_backdropX0 = g_backdropX1 = 0.0f;
    g_backdropX0Next = g_backdropX1Next = 0.0f;

    g_logLayoutLeft = g_wide ? Cfg().hud.logLayout : 0;
    g_logFrom = Cfg().hud.logFrom;
    g_logSeen.clear();

    LogAt(1, "presentation: wide %dx%d aspect=%.5f, 2D %dx%d scale=%.4f (%d px bars)",
          p.renderW, p.renderH, aspect, p.renderW,
          static_cast<int>(heightScale * 480.0f), heightScale,
          static_cast<int>(barPixels + 0.5f));
    if (g_wide && !Cfg().hud.rules.empty()) {
        LogAt(1, "presentation: %d HUD rule(s) from [HUD]",
              static_cast<int>(Cfg().hud.rules.size()));
    }
    if (g_wide && g_logLayoutLeft > 0) {
        LogAt(1, "presentation: logging up to %d distinct 2D batches for [HUD]",
              g_logLayoutLeft);
    }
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

void CaptureBackbuffer(void* back, const wchar_t* path) {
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
    WriteBmp(path, lr.pBits, lr.Pitch, g_plan.backW, g_plan.backH);
    unlock(back);
    LogAt(1, "capture: wrote %ls (%dx%d)", path, g_plan.backW, g_plan.backH);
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

void DrawTexQuad(void* device, int x, int y, int w, int h, void* tex,
                 float u0 = 0.0f, float u1 = 1.0f) {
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
        { fx,      fy,      0.0f, 1.0f, 0xFFFFFFFFu, u0, 0.0f },
        { fx + fw, fy,      0.0f, 1.0f, 0xFFFFFFFFu, u1, 0.0f },
        { fx,      fy + fh, 0.0f, 1.0f, 0xFFFFFFFFu, u0, 1.0f },
        { fx + fw, fy + fh, 0.0f, 1.0f, 0xFFFFFFFFu, u1, 1.0f },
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

    // The frame is complete in the offscreen: mask a pillarboxed backdrop's
    // sides there, before the copy, so the 3D layer that ran after the 2D
    // backdrop cannot leave characters in the bars. This frame's span wins; the
    // previous frame's is the fallback for the first frame of a slow fade.
    // `expand` (no pillars) records the span for `left`/`right` insets but does
    // not ask for the mask.
    if (g_wide && g_offSurf) {
        float bx0 = 0.0f;
        float bx1 = 0.0f;
        bool haveSpan = false;
        bool mask = false;
        if (g_backdropFrameNext) {
            bx0 = g_backdropX0Next;
            bx1 = g_backdropX1Next;
            mask = g_backdropMaskNext;
            haveSpan = true;
        } else if (g_backdropFrame) {
            bx0 = g_backdropX0;
            bx1 = g_backdropX1;
            mask = g_backdropMask;
            haveSpan = true;
        }
        if (haveSpan && mask) {
            BindOffscreen(device);
            MaskPillarboxSides(bx0, bx1);
        }
    }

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

    // A `bars` frame is a UI backdrop laid out for the texture's own shape
    // rather than for 4:3. The 2D layer occupies [offX, offX + width] of this
    // render target; blit exactly that span so whatever the art does not cover
    // is BarsColor. Retail 4:3 atlases keep the pillarbox, a 16:9 replacement
    // fills the frame, and wider art loses the sides it maps outside.
    float u0 = 0.0f;
    float u1 = 1.0f;
    if (g_wide && g_layerFrame && g_plan.renderW > 0) {
        const float renderW = static_cast<float>(g_plan.renderW);
        float x0 = g_layer.offX;
        float x1 = g_layer.offX + g_layer.width;
        if (x0 < 0.0f) x0 = 0.0f;
        if (x1 > renderW) x1 = renderW;
        if (x1 > x0) {
            dx += static_cast<int>(x0);
            dw = static_cast<int>(x1 - x0);
            u0 = x0 / renderW;
            u1 = x1 / renderW;
        }
    }
    DrawTexQuad(device, dx, dy, dw, dh, g_offTex, u0, u1);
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
    //
    // Aspect=wide instead renders the 3D scene at the full backbuffer aspect
    // and centres the 4:3 2D layer over it (see ApplyWidescreen). Backbuffers
    // narrower than 4:3 have nothing to widen, so they keep the 4:3 fit.
    if (d.aspect == L"wide" && p.backW * 3 >= p.backH * 4) {
        p.renderW = p.backW;
        p.renderH = p.backH;
    } else if (p.backW * 3 >= p.backH * 4) {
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
    // A lockable backbuffer is needed to read pixels back, for both the
    // scheduled captures and the hot-capture trigger.
    p.params.Flags = (Cfg().display.captureFrame > 0 ||
                      !Cfg().display.captureTrigger.empty()) ? 0x1u : 0u;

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
    ApplyWidescreen(plan);
    g_renderVp = {0, 0, static_cast<DWORD>(plan.renderW),
                  static_cast<DWORD>(plan.renderH), 0.0f, 1.0f};
    g_fullVp = {0, 0, static_cast<DWORD>(plan.backW),
                static_cast<DWORD>(plan.backH), 0.0f, 1.0f};
    BindOffscreen(device);

    LogAt(1, "presentation: %ls %dx%d, render %dx%d, aspect=%ls, vsync=%d, bars=0x%06lX",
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
    ApplyWidescreen(g_plan);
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
    ApplyWidescreen(g_plan);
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
    p.Flags = (Cfg().display.captureFrame > 0 ||
               !Cfg().display.captureTrigger.empty()) ? 0x1u : 0u;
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
    if (Cfg().display.testModeAt > 0 && Cfg().display.testMode >= 0 &&
        !g_testModeIssued &&
        g_totalPresents >= static_cast<uint64_t>(Cfg().display.testModeAt) &&
        patch::KnownRetail()) {
        // The pause menu is bound to a key the replay proxy cannot deliver, so
        // a test build can open it the way the engine does: Menu_SetPage(0)
        // starts the same transition, and the frame loop switches the mode when
        // the fade counter reaches its step. Writing the mode global directly
        // skips the transition and renders nothing.
        const int limit = Cfg().display.testModeFrom;
        const unsigned long cur =
            *reinterpret_cast<volatile unsigned long*>(0x438B1C0u);
        static int held = 0;
        if (limit >= 0 && cur != static_cast<unsigned long>(limit)) {
            held = 0;
        } else if (++held >= Cfg().display.testModeHold) {
            held = 0;
            const auto u32 = [](unsigned addr) {
                return *reinterpret_cast<volatile unsigned*>(
                    static_cast<uintptr_t>(addr));
            };
            const auto i32 = [](unsigned addr) {
                return *reinterpret_cast<volatile int*>(
                    static_cast<uintptr_t>(addr));
            };
            const unsigned savePtr = u32(0x68DD2F0u);
            const unsigned save0 = savePtr ? u32(savePtr) : 0xDEADu;
            const unsigned slot =
                0x44E3798u + u32(0x438B1E0u) * 0x2DFC8u;
            using PredFn = int(__cdecl*)();
            const int busy = reinterpret_cast<PredFn>(0x434DD6u)();
            LogAt(1,
                  "test: try page %d (mode %lu present %llu) fade=%u busy=%u "
                  "page=%u b1c8=%u save=%08X/%08X cc08=%u b928=%u b924=%u "
                  "b4e0=%u af34=%d b148=%d bf7c=%u",
                  Cfg().display.testPage, cur,
                  static_cast<unsigned long long>(g_totalPresents),
                  u32(0x6A49998u), u32(0x6A4995Cu), u32(0x6A4997Cu),
                  u32(0x438B1C8u), savePtr, save0, u32(0x438CC08u),
                  u32(0x438B928u), u32(0x438B924u), u32(0x438B4E0u),
                  i32(0x438AF34u), i32(0x438B148u), u32(0x438BF7Cu));
            LogAt(1, "test: slotbytes %02X %02X %02X %02X predicate=%d",
                  *reinterpret_cast<volatile unsigned char*>(
                      static_cast<uintptr_t>(slot + 0x2BCD8)),
                  *reinterpret_cast<volatile unsigned char*>(
                      static_cast<uintptr_t>(slot + 0x2BCED)),
                  *reinterpret_cast<volatile unsigned char*>(
                      static_cast<uintptr_t>(slot + 0x2BCF0)),
                  *reinterpret_cast<volatile unsigned char*>(
                      static_cast<uintptr_t>(slot + 0x2BCFD)),
                  busy);
            using SetPageFn = void(__cdecl*)(int);
            reinterpret_cast<SetPageFn>(0x453384u)(Cfg().display.testPage);
            const unsigned fadeAfter = u32(0x6A49998u);
            if (fadeAfter != 0 || u32(0x438B1C0u) == 9) {
                g_testModeIssued = true;
                LogAt(1, "test: transition started fade=%u mode=%lu",
                      fadeAfter, u32(0x438B1C0u));
            } else {
                LogAt(1, "test: refused (fade=%u mode=%lu), will retry",
                      fadeAfter, u32(0x438B1C0u));
            }
        }
    }
}

void BeforePresent(void* device) {
    if (!g_active || !device) return;
    ++g_presents;
    ++g_totalPresents;
    if (g_dumpFrames > 0) --g_dumpFrames;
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
    // Hand this frame's finding to the next frame, which needs the layer map
    // before its background batch is drawn.
    g_layer = g_layerFrameNext ? g_layerNext : g_layerRetail;
    g_layerFrame = g_layerFrameNext;
    g_layerFrameNext = false;
    if (g_backdropFrameNext) {
        g_backdropX0 = g_backdropX0Next;
        g_backdropX1 = g_backdropX1Next;
        g_backdropMask = g_backdropMaskNext;
        g_backdropFrame = true;
    } else {
        g_backdropFrame = false;
        g_backdropMask = false;
    }
    g_backdropFrameNext = false;

    // The backbuffer must be unbound before it can be locked.
    BindOffscreen(device);
    const auto& captureFrames = Cfg().display.captureFrames;
    if (Cfg().display.captureFrame > 0 && !captureFrames.empty()) {
        while (g_captureIndex < captureFrames.size() &&
               g_totalPresents >=
                   static_cast<uint64_t>(captureFrames[g_captureIndex])) {
            const int frame = captureFrames[g_captureIndex];
            std::wstring path = Cfg().display.captureFile;
            if (captureFrames.size() > 1) {
                const size_t dot = path.find_last_of(L'.');
                const std::wstring suffix = L"_" + std::to_wstring(frame);
                path = (dot == std::wstring::npos)
                           ? path + suffix
                           : path.substr(0, dot) + suffix + path.substr(dot);
            }
            g_captured = true;
            CaptureBackbuffer(back, path.c_str());
            BeginLayoutDump("scheduled capture");
            ++g_captureIndex;
        }
    }

    // Hot capture: a human presses a marker key, the harness drops a trigger
    // file, and the next frame is written out. The frame on disk is exactly the
    // one the person was looking at, so no replay has to reproduce it.
    const std::wstring& trigger = Cfg().display.captureTrigger;
    if (!trigger.empty() && (g_totalPresents % 6) == 0 &&
        GetFileAttributesW(trigger.c_str()) != INVALID_FILE_ATTRIBUTES) {
        DeleteFileW(trigger.c_str());
        std::wstring path = Cfg().display.captureFile;
        const size_t dot = path.find_last_of(L'.');
        const std::wstring suffix = L"_hot" + std::to_wstring(g_hotCaptures++);
        path = (dot == std::wstring::npos)
                   ? path + suffix
                   : path.substr(0, dot) + suffix + path.substr(dot);
        CaptureBackbuffer(back, path.c_str());
        BeginLayoutDump("hot capture");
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

void BeforeCopyRects(DWORD* frame) {
    if (!g_active || !frame) return;
    void* src = reinterpret_cast<void*>(frame[2]);
    void* dst = reinterpret_cast<void*>(frame[5]);
    void* back = AcquireBackBuffer(g_device);
    const bool srcBack = back && src == back;
    const bool dstBack = back && dst == back;
    ReleaseObj(back);
    // Dedupe by the surface pair: the echo pass repeats the same copies every
    // frame while the menu is open.
    static std::set<std::string> seen;
    char key[96];
    std::snprintf(key, sizeof(key), "%p|%p", src, dst);
    if (!seen.insert(key).second || seen.size() > 16) return;
    LogAt(1, "CopyRects src=%p%s dst=%p%s rects=%u",
          src, srcBack ? " (back)" : "", dst, dstBack ? " (back)" : "",
          frame[4]);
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

// Wide mode: the game clears its 4:3 canvas to its own colour (a bright cyan on
// shop/event screens). That canvas is centred on the wide frame, so the colour
// would show as pillarboxes around retail art such as the market backdrop.
// Paint BarsColor instead, so whatever the art does not cover is the configured
// letterbox colour. Only a target clear is touched; the depth/stencil values and
// clears of the game's own render targets (pause/echo) keep what they had.
void BeforeClear(DWORD* frame) {
    if (!g_active || !g_wide || !frame) return;
    if (!g_ownRtBound) return;
    if ((frame[4] & d3d8::kClearTarget) == 0) return;
    frame[5] = Cfg().display.barsColor;
}

// Wide mode: rewrite a 2D vertex batch before the driver sees it. Called from
// the DrawPrimitiveUP device hook, which covers Flush2D and the direct rotated
// sprite submissions (clock wheel/hand) alike.
void OnDrawPrimitiveUP(DWORD* frame) {
    if (!g_wide || !frame) return;
    if ((g_currentFvf & d3d8::kFvfXyzRhw) == 0) return;

    const DWORD type = frame[2];
    const DWORD prims = frame[3];
    void* data = reinterpret_cast<void*>(frame[4]);
    const DWORD stride = frame[5];
    if (!data || stride != kVertexStride) return;

    size_t count = 0;
    if (type == 4) {          // D3DPT_TRIANGLELIST
        count = static_cast<size_t>(prims) * 3;
    } else if (type == 5 || type == 6) {  // TRIANGLESTRIP / TRIANGLEFAN
        count = static_cast<size_t>(prims) + 2;
    } else {
        return;
    }
    if (count < 3 || count > 20000) return;

    Transform2DBatch(static_cast<float*>(data), count, stride);
}

void BeforeDraw(int slot) {
    (void)slot;
    if (!g_active || !Cfg().filtering.enable) return;

    const FilteringConfig& f = Cfg().filtering;
    const bool is2d = (g_currentFvf & d3d8::kFvfXyzRhw) != 0;

    // The FVF split only knows screen-space (XYZRHW) vs transformed geometry.
    // Texture class adds the axis FancyScreenPatch exposed (shop items, sprites,
    // mesh textures): character/item billboards and mesh models are all
    // transformed draws, so Mode3D alone cannot tell them apart.  But item
    // icons and the item window itself are 2D UI draws that also bind
    // bmp/item textures â€” they need the same class check.
    const tex::FilterClass cls = tex::BoundFilterClass();
    const std::wstring* mode = nullptr;
    const char* label = nullptr;
    bool* logged = nullptr;

    if (!is2d || cls == tex::FilterClass::Item) {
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

LayerView CurrentLayer() {
    LayerView v;
    v.sx = g_layer.sx;
    v.sy = g_layer.sy;
    v.offX = g_layer.offX;
    v.offY = g_layer.offY;
    v.width = g_layer.width;
    return v;
}

int RenderWidth() { return g_renderW; }
int RenderHeight() { return g_plan.renderH; }
bool Wide() { return g_wide; }

void NoteGameRtTexture(void* texture) {
    if (texture) g_gameRtTextures.insert(texture);
}

} // namespace present
} // namespace rec2
