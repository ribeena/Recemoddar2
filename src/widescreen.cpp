// Mid-function hooks that let the widescreen layer reach values the game has
// already baked into locals before it builds a 2D quad. Only full-screen
// graphics are hooked here:
//
//   * the title-screen background and its fade rectangle
//   * the event / cutscene fade rectangle
//
// The layout hooks the v1 mod installed (guild portrait, market windows, pause
// menus) existed to compensate v1's *stretch-to-fill* layer, where every sprite
// was blown up 2x horizontally against 1.5x vertically. This mod never stretches
// the layer: the 4:3 canvas keeps its aspect and is centred, and wide backdrops
// are handled by the [HUD] `bars` / `expand` anchors instead. Re-applying those
// offsets here would move art that is already in the right place.
//
// All hook sites are `call rel32` (the game calls its own helper with the quad
// as arguments), so a handler rewrites the pushed arguments in place and the
// call then runs with the new values.

#include "widescreen.h"

#include "log.h"
#include "mid_hook.h"
#include "presentation.h"
#include "runtime_patch.h"

#include <windows.h>

namespace rec2 {
namespace widescreen {

namespace {

// Rewrite a quad so its screen-space rectangle is (0, 0, renderW, renderH).
// `x`/`y`/`w`/`h` point at the game's locals, which are in design units (the
// engine doubles them into its 2x vertex space itself); the presentation layer
// maps design to screen with sx/sy plus offX/offY.
void FillScreen(float* x, float* y, float* w, float* h) {
    const present::LayerView layer = present::CurrentLayer();
    if (layer.sx <= 0.0f || layer.sy <= 0.0f) return;
    const float renderW = static_cast<float>(present::RenderWidth());
    const float renderH = static_cast<float>(present::RenderHeight());
    if (renderW <= 0.0f || renderH <= 0.0f) return;
    *x = (0.0f - layer.offX) / layer.sx;
    *y = (0.0f - layer.offY) / layer.sy;
    *w = renderW / layer.sx;
    *h = renderH / layer.sy;
}

bool g_loggedCover = false;
void LogCoverOnce(const char* name, float x, float y, float w, float h,
                  float nx, float ny, float nw, float nh) {
    if (g_loggedCover) return;
    g_loggedCover = true;
    const present::LayerView layer = present::CurrentLayer();
    LogAt(1, "ws: %s x=%.0f y=%.0f w=%.0f h=%.0f -> x=%.0f y=%.0f w=%.0f h=%.0f "
             "(layer %.2f/%.2f off %.0f,%.0f screen %dx%d)",
          name, x, y, w, h, nx, ny, nw, nh, layer.sx, layer.sy, layer.offX,
          layer.offY, present::RenderWidth(), present::RenderHeight());
}

// Title-screen background (0x0049c6fb) and its fade copy (0x0049c763).
//
// The backdrop art is a 640x480 window (u 0..640, v 360.0..840.0) in a taller
// texture. Widening the quad to a 16:9 frame while keeping that window samples
// 640x480 texels into 853x480 design units, i.e. stretches the painting 1.33x
// horizontally. Crop the sampled band instead, centred, so one texel stays one
// texel and the art keeps its shape (v1 did the same thing, top-aligned).
void AdjustStartBG(midhook::Context& ctx) {
    float* x = reinterpret_cast<float*>(ctx.ebp - 0x3C);
    float* y = reinterpret_cast<float*>(ctx.ebp - 0x38);
    float* w = reinterpret_cast<float*>(ctx.ebp - 0x34);
    float* h = reinterpret_cast<float*>(ctx.ebp - 0x30);
    float* u0 = reinterpret_cast<float*>(ctx.ebp - 0x2C);
    float* v0 = reinterpret_cast<float*>(ctx.ebp - 0x28);
    float* u1 = reinterpret_cast<float*>(ctx.ebp - 0x24);
    float* v1 = reinterpret_cast<float*>(ctx.ebp - 0x20);
    const float ox = *x, oy = *y, ow = *w, oh = *h;
    FillScreen(x, y, w, h);

    const float renderW = static_cast<float>(present::RenderWidth());
    const float renderH = static_cast<float>(present::RenderHeight());
    const float uSpan = *u1 - *u0;
    const float vSpan = *v1 - *v0;
    if (renderW > renderH + 0.5f && uSpan > 0.0f && vSpan > 0.0f) {
        const float want = uSpan * renderH / renderW;
        if (vSpan > want) {
            *v0 += (vSpan - want) * 0.5f;
            *v1 = *v0 + want;
        }
    }
    LogCoverOnce("StartBG", ox, oy, ow, oh, *x, *y, *w, *h);
}

void AdjustStartBGFade(midhook::Context& ctx) {
    FillScreen(reinterpret_cast<float*>(ctx.ebp - 0x3C),
               reinterpret_cast<float*>(ctx.ebp - 0x38),
               reinterpret_cast<float*>(ctx.ebp - 0x34),
               reinterpret_cast<float*>(ctx.ebp - 0x30));
}

// Event / cutscene fade rectangle (two sites).
void AdjustEventFade(midhook::Context& ctx) {
    float* x = reinterpret_cast<float*>(ctx.ebp - 0x5C);
    float* y = reinterpret_cast<float*>(ctx.ebp - 0x58);
    float* w = reinterpret_cast<float*>(ctx.ebp - 0x54);
    float* h = reinterpret_cast<float*>(ctx.ebp - 0x50);
    const float ox = *x, oy = *y, ow = *w, oh = *h;
    FillScreen(x, y, w, h);
    LogCoverOnce("EventFade", ox, oy, ow, oh, *x, *y, *w, *h);
}

// Adventurer list in the guild: the game draws one more row than the list can
// show, and that row sits past the bottom of the design canvas. This hook is
// model-independent (it only hides the overflow row); the v1 stretch
// compensation around it is not reproduced.
//
// 0x0045cef1: the row backplate. `local_8` is the row's atlas v; a row at or
// past 472 is the overflow one, so push its sample out of the sheet.
void AdjustEquipmentBack(midhook::Context& ctx) {
    const short* row = reinterpret_cast<const short*>(ctx.ebp - 0x4);
    float* v = reinterpret_cast<float*>(ctx.ebp - 0x24);
    if (*row < static_cast<short>(472)) return;
    *v += 500.0f;
}

// 0x0045d175: the row's item name, passed as the (x, y) arguments of the
// helper call. y > 440 is the overflow row; the design canvas ends at 480, so
// +500 puts it well below the screen.
void AdjustEquipmentInfo(midhook::Context& ctx) {
    float* y = reinterpret_cast<float*>(ctx.esp + 4);
    if (*y <= 440.0f) return;
    *y += 500.0f;
}

// 0x00480c44: the pause screen's character portrait (v1's AdjustPauseChar).
// The engine lays the 512x512 portrait out at a fixed design rect; v1 widened
// it by 32 design units on both axes in widescreen so the composition uses the
// extra room instead of leaving the character at 4:3 size. The portrait's own
// art keeps its shape because the extra size goes into transparent margin.
void AdjustPauseChar(midhook::Context& ctx) {
    float* w = reinterpret_cast<float*>(ctx.ebp - 0x1C);
    float* h = reinterpret_cast<float*>(ctx.ebp - 0x18);
    if (!present::Wide()) return;
    const float renderW = static_cast<float>(present::RenderWidth());
    const float renderH = static_cast<float>(present::RenderHeight());
    if (renderW <= 0.0f || renderH <= 0.0f) return;
    if (renderW * 3.0f <= renderH * 4.0f) return;   // 4:3 or narrower
    static bool logged = false;
    if (!logged) {
        logged = true;
        LogAt(1, "ws: PauseChar w=%.1f h=%.1f -> w=%.1f h=%.1f",
              *w, *h, *w + 32.0f, *h + 32.0f);
    }
    *w += 32.0f;
    *h += 32.0f;
}

// 0x00493683: the fusion panel's offscreen window. The retail game draws it at
// design x = 640, i.e. just right of the 4:3 canvas, and slides it left as the
// slot rows are picked. On a wide frame that canvas edge is 160 px inside the
// window, so the panel would sit half-visible at the canvas edge. v1 stretched
// this x across the full width; do the same in our layer: pick the design x
// whose final screen position is the retail x widened to the frame
// (designX * renderW/640). The window is then fully past the right edge and
// slides in, as it did in v1.
void AdjustFusion(midhook::Context& ctx) {
    if (!present::Wide()) return;
    const present::LayerView layer = present::CurrentLayer();
    // A 16:9 window can still present this screen as a 4:3 image (the fusion
    // room has no wide backdrop). Its panels are already laid out for the
    // centred canvas, so converting x again would drag the window and its text
    // off the left edge. Only a full-width layer has room to spread into.
    if (layer.offX > 0.5f) return;
    float* x = reinterpret_cast<float*>(ctx.ebp - 0x4C);
    const float renderW = static_cast<float>(present::RenderWidth());
    if (layer.sx <= 0.0f || renderW <= 0.0f) return;
    *x = (*x * (renderW / 640.0f) - layer.offX) / layer.sx;
}

struct HookEntry {
    uintptr_t va;
    midhook::Fn handler;
    const char* name;
};

const HookEntry kHooks[] = {
    { 0x0049c6fb, AdjustStartBG,     "StartBG" },
    { 0x0049c763, AdjustStartBGFade, "StartBGFade" },
    { 0x0046d7da, AdjustEventFade,   "EventFade1" },
    { 0x0046ce66, AdjustEventFade,   "EventFade2" },
    { 0x0045cef1, AdjustEquipmentBack, "EquipmentBack" },
    { 0x0045d175, AdjustEquipmentInfo, "EquipmentInfo" },
    { 0x00480c44, AdjustPauseChar,     "PauseChar" },
    { 0x00493683, AdjustFusion,         "Fusion" },
};

int g_installed = 0;

}  // namespace

int Install() {
    if (g_installed > 0) return g_installed;
    if (!patch::KnownRetail()) {
        LogAt(1, "widescreen: not retail; skipping hooks");
        return 0;
    }

    int ok = 0;
    for (const auto& h : kHooks) {
        const uint8_t* site = reinterpret_cast<const uint8_t*>(h.va);
        if (midhook::Install(h.va, site, 5, h.handler)) {
            ++ok;
            LogAt(1, "widescreen: hooked %s at 0x%08X", h.name,
                  static_cast<unsigned>(h.va));
        } else {
            LogAt(0, "widescreen: failed to hook %s at 0x%08X", h.name,
                  static_cast<unsigned>(h.va));
        }
    }

    g_installed = ok;
    LogAt(1, "widescreen: installed %d/%d hooks", ok,
          static_cast<int>(sizeof(kHooks) / sizeof(kHooks[0])));
    return ok;
}

void Uninstall() {
    for (const auto& h : kHooks) midhook::Uninstall(h.va);
    g_installed = 0;
}

}  // namespace widescreen
}  // namespace rec2
