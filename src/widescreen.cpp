// Mid-function hooks that reposition screen elements for widescreen.
// These handle cases the [HUD] batch-rewrite layer cannot reach:
// UV adjustments, local-variable overrides, and screen-specific positioning
// that would otherwise collide with other screens sharing the same atlas path.
//
// The v1 recemoddar used safetyhook mid-function hooks at these same
// addresses.  We replicate the logic but with our model: the 2D layer is
// 4:3-centred, not stretched, so "unstretching" adjustments are not needed.
// What remains is repositioning elements outward to fill the 16:9 frame.
//
// characterOffsets: how far (in design units) to push elements from the
// 4:3 centre toward the screen edges.  At 1280×720 the pillarbox is 160 px
// per side = 106.7 design units.  We use half that for the portrait side
// and the full amount for the panel side so they spread evenly.

#include "widescreen.h"
#include "mid_hook.h"
#include "log.h"
#include "runtime_patch.h"

#include <windows.h>
#include <cstring>
#include <cstdio>

namespace rec2 {
namespace widescreen {

namespace {

// ---------------------------------------------------------------------------
// Widescreen layout constants
// ---------------------------------------------------------------------------

// Pillarbox width in design (640-wide) units at the current render size.
// Computed lazily on first hook invocation since the game's screen globals
// are written by ApplyWidescreen after DLL_PROCESS_ATTACH.
static float g_barDesign = 0.0f;     // bar width in 640-wide design units
static float g_screenW   = 0.0f;     // physical render width (lazy)
static float g_screenH   = 0.0f;     // physical render height (lazy)
static float g_vScreenW  = 0.0f;     // virtual 4:3 width at 480-high (lazy)

static void EnsureSizes() {
    if (g_barDesign > 0.0f) return;
    if (!patch::KnownRetail()) return;

    // Game's backbuffer-size globals (no ASLR, absolute VAs).
    const DWORD* gw = reinterpret_cast<const DWORD*>(0x5CBC04);
    const DWORD* gh = reinterpret_cast<const DWORD*>(0x5CBC08);
    if (!gw || !gh || *gw == 0 || *gh == 0) return;

    g_screenW = static_cast<float>(*gw);
    g_screenH = static_cast<float>(*gh);
    if (g_screenW <= 0.0f || g_screenH <= 0.0f) return;

    const float aspect = g_screenW / g_screenH;
    g_vScreenW = aspect * 480.0f;
    g_barDesign = (g_vScreenW - 640.0f) * 0.5f;
    LogAt(1, "widescreen: screen %.0fx%.0f vw=%.1f barDesign=%.1f",
          g_screenW, g_screenH, g_vScreenW, g_barDesign);
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Guild / adventurer selection screen
// ---------------------------------------------------------------------------

// Character portrait: expand UVs and shift left so the portrait uses more
// of the available width.  Hooked at 0x0045cda4.
static void AdjustDungeonChar(midhook::Context& ctx) {
    EnsureSizes();
    float* u  = reinterpret_cast<float*>(ctx.ebp - 0x28);
    float* v  = reinterpret_cast<float*>(ctx.ebp - 0x24);
    float* uw = reinterpret_cast<float*>(ctx.ebp - 0x20);
    float* vh = reinterpret_cast<float*>(ctx.ebp - 0x1C);

    // In v1, characterOffsets shifted the UV window left.  We shift by
    // half the bar width so the portrait moves into the left pillarbox.
    const float shift = g_barDesign * 0.5f;
    *u -= shift;
    // Expand the UV sample so more of the source art is visible.
    *v  -= 32.0f;
    *uw += 31.0f;
    *vh += 31.0f;
}

// Equipment backplates: shift left and hide over-drawn extra rows.
// Hooked at 0x0045cef1.
static void AdjustEquipmentBack(midhook::Context& ctx) {
    EnsureSizes();
    short* rowIdx = reinterpret_cast<short*>(ctx.ebp - 0x4);
    float* u = reinterpret_cast<float*>(ctx.ebp - 0x28);
    float* v = reinterpret_cast<float*>(ctx.ebp - 0x24);

    *u -= g_barDesign;

    // Move over-drawn extra items offscreen (v1: row >= 472 means offscreen)
    if (*rowIdx >= static_cast<short>(472)) {
        *v += 500.0f;
    } else {
        *v += 20.0f;
    }
}

// Equipment info text: shift left, hide extra rows.
// Hooked at 0x0045d175.
static void AdjustEquipmentInfo(midhook::Context& ctx) {
    EnsureSizes();
    float* valueX = reinterpret_cast<float*>(ctx.esp + 0);
    float* valueY = reinterpret_cast<float*>(ctx.esp + 4);

    *valueX -= g_barDesign;

    if (*valueY > 440.0f) {
        *valueY += 500.0f;
    } else {
        *valueY += 20.0f;
    }
}

// Character description text lines: shift left.
// Hooked at 0x0045d054, 0x0045d091, 0x0045d0ce, 0x0045d10b.
static void AdjustDungeonCharDescriptTxt(midhook::Context& ctx) {
    EnsureSizes();
    float* valueX = reinterpret_cast<float*>(ctx.esp + 0);
    *valueX -= g_barDesign;
}

// Character hire price text: shift left.
// Hooked at 0x0045d019.
static void AdjustDungeonCharPrice(midhook::Context& ctx) {
    EnsureSizes();
    float* valueX = reinterpret_cast<float*>(ctx.esp + 0);
    float* valueY = reinterpret_cast<float*>(ctx.esp + 4);
    *valueX -= g_barDesign + 32.0f;
    *valueY += 22.0f;
}

// Price parchment background: expand UVs and shift left.
// Hooked at 0x0045cf6b.
static void AdjustDungeonCharPriceBack(midhook::Context& ctx) {
    EnsureSizes();
    float* valueU  = reinterpret_cast<float*>(ctx.ebp - 0x18);
    float* valueUW = reinterpret_cast<float*>(ctx.ebp - 0x10);
    float* valueVH = reinterpret_cast<float*>(ctx.ebp - 0xC);
    float* valueX  = reinterpret_cast<float*>(ctx.ebp - 0x28);
    float* valueY  = reinterpret_cast<float*>(ctx.ebp - 0x24);
    float* valueW  = reinterpret_cast<float*>(ctx.ebp - 0x20);
    float* valueH  = reinterpret_cast<float*>(ctx.ebp - 0x1C);

    // Wider UV sample for the price parchment
    *valueU  = 244.0f;
    *valueUW = 488.0f;
    *valueVH = 365.0f;
    *valueW  = 244.0f;   // 488 - 244
    *valueH  = 45.0f;    // 365 - 320

    *valueX -= g_barDesign + 42.0f;
    *valueY += 20.0f;
}

// Dungeon map: widen to 750 design units and re-centre.
// Hooked at 0x0045d617.
static void AdjustDungeonMap(midhook::Context& ctx) {
    EnsureSizes();
    float* drawW = reinterpret_cast<float*>(ctx.ebp - 0x10);
    float* drawX = reinterpret_cast<float*>(ctx.ebp - 0x28);
    float* uvW   = reinterpret_cast<float*>(ctx.ebp - 0x20);

    const float imgWidth = 750.0f;
    *uvW   = imgWidth;
    *drawX = (g_vScreenW - imgWidth) * 0.5f;
    *drawW = imgWidth;
}

// ---------------------------------------------------------------------------
// Market screen
// ---------------------------------------------------------------------------

// Tear (shopkeeper): adjust UV rectangle.
// Hooked at 0x00494bc5.
static void AdjustMarketTear(midhook::Context& ctx) {
    EnsureSizes();
    // SHAdjustUVRect with relative=true, x = -barDesign, y = nullptr,
    // width = 512, height = 512
    float* drawX = reinterpret_cast<float*>(ctx.ebp - 0x20);
    float* drawY = reinterpret_cast<float*>(ctx.ebp - 0x1C);
    float* drawW = reinterpret_cast<float*>(ctx.ebp - 0x18);
    float* drawH = reinterpret_cast<float*>(ctx.ebp - 0x14);

    *drawX = (-g_barDesign / 640.0f) * g_vScreenW;
    *drawY = (*drawY / 480.0f) * g_screenH * 0.5f;  // keep vertical scale
    // Actually SHAdjustUVRect with y=nullptr means keep y, just scale it
    *drawY = (*drawY / 480.0f) * g_screenH;
    *drawW = 512.0f;
    *drawH = 512.0f;
}

// Recette (player character in market): adjust UV.
// Hooked at 0x00494c68.
static void AdjustMarketRecette(midhook::Context& ctx) {
    EnsureSizes();
    float* drawX = reinterpret_cast<float*>(ctx.ebp - 0x20);
    float* drawY = reinterpret_cast<float*>(ctx.ebp - 0x1C);
    float* drawW = reinterpret_cast<float*>(ctx.ebp - 0x18);
    float* drawH = reinterpret_cast<float*>(ctx.ebp - 0x14);

    // x = drawRectX - barDesign, y = 32, w = 512, h = 512
    *drawX = (*drawX - g_barDesign) / 640.0f * g_vScreenW;
    *drawY = 32.0f / 480.0f * g_screenH;
    *drawW = 512.0f;
    *drawH = 512.0f;
}

// Buy/sell items window: reposition.
// Hooked at 0x0046b0cb.
static void AdjustMarketBuyItemsWindow(midhook::Context& ctx) {
    EnsureSizes();
    float* drawX = reinterpret_cast<float*>(ctx.ebp - 0x34);
    // v1: ((x-240)/640)*vScreenW + 240
    // In our model, map from design to virtual screen, keeping the 240 anchor
    *drawX = ((*drawX - 240.0f) / 640.0f) * g_vScreenW + 240.0f;
}

// Market window (general): reposition.
// Hooked at 0x0046bd18.
static void AdjustMarketWindow(midhook::Context& ctx) {
    EnsureSizes();
    float* drawX = reinterpret_cast<float*>(ctx.ebp - 0x34);
    *drawX = ((*drawX - 32.0f) / 640.0f) * g_vScreenW + 32.0f;
}

// Initial market window: reposition.
// Hooked at 0x004940fe.
static void AdjustInitMarketWindow(midhook::Context& ctx) {
    EnsureSizes();
    float* drawX = reinterpret_cast<float*>(ctx.ebp - 0x48);
    *drawX = ((*drawX - 256.0f) / 640.0f) * g_vScreenW + 256.0f;
}

// ---------------------------------------------------------------------------
// Pause menu
// ---------------------------------------------------------------------------

// Pause character portrait: widen.
// Hooked at 0x00480c44.
static void AdjustPauseChar(midhook::Context& ctx) {
    EnsureSizes();
    float* w = reinterpret_cast<float*>(ctx.ebp - 0x1C);
    float* h = reinterpret_cast<float*>(ctx.ebp - 0x18);
    *w += 32.0f;
    *h += 32.0f;
}

// Recette portrait on pause: shift based on submenu.
// Hooked at 0x0048216a.
static void AdjustPauseRecTe(midhook::Context& ctx) {
    EnsureSizes();
    float* x = reinterpret_cast<float*>(ctx.ebp - 0x40);
    float* y = reinterpret_cast<float*>(ctx.ebp - 0x3C);

    // Read game globals for submenu state
    const int menuTransition = *reinterpret_cast<int*>(0x074b2880);
    const int index = *reinterpret_cast<int*>(0x074b2878);
    const int currentMenu = *reinterpret_cast<int*>(0x074b2844 + index * sizeof(int));

    const float shift = g_barDesign * 0.75f;

    if (currentMenu == 0 || currentMenu == 1) {
        // No submenu or items
        *x += shift + (static_cast<float>(menuTransition) / 10.0f * -320.0f);
    } else if (currentMenu == 6 || currentMenu == 3) {
        // Encyclopedia or save
        *x += shift;
        unsigned int alphaFade = static_cast<unsigned int>(menuTransition) * 0x1a;
        if (alphaFade > 255) alphaFade = 255;
        alphaFade = 255 - alphaFade;
        unsigned int* color = reinterpret_cast<unsigned int*>(ctx.esp + 0xC);
        *color = (alphaFade << 24) | 0x00FFFFFF;
    } else if (currentMenu == 2) {
        // Options
        const float perc = static_cast<float>(menuTransition) / 10.0f;
        *x += shift + (perc * (-320.0f - g_barDesign));
    } else {
        *x += shift;
    }

    *y += 32.0f;
}

// Pause main menu items: proportional shift.
// Hooked at 0x00482368 and 0x004823ff.
static void AdjustPauseMainMenu(midhook::Context& ctx) {
    EnsureSizes();
    float* x = reinterpret_cast<float*>(ctx.ebp - 0x40);

    float amount = g_barDesign * 2.0f;
    if (*x <= 432.0f) {
        amount = (*x / 432.0f) * (g_barDesign * 2.0f);
    }
    *x += amount;
}

// Pause menu title: reposition.
// Hooked at 0x0048248f.
static void AdjustPauseMenuTitle(midhook::Context& ctx) {
    EnsureSizes();
    float* x = reinterpret_cast<float*>(ctx.ebp - 0x40);
    float* y = reinterpret_cast<float*>(ctx.ebp - 0x3C);

    *x -= 368.0f + 128.0f + g_barDesign * 0.25f;
    *y += 38.0f;
}

// Pause menu calendar / date display.
// Hooked at 0x004824c8.
static void AdjustPauseMenuCal(midhook::Context& ctx) {
    EnsureSizes();
    float* val = reinterpret_cast<float*>(ctx.ebp - 0x4);
    *val += g_barDesign;
}

// ---------------------------------------------------------------------------
// Start screen
// ---------------------------------------------------------------------------

// Start screen background: fill the window.
// Hooked at 0x0049c6fb.
static void AdjustStartBGHook(midhook::Context& ctx) {
    EnsureSizes();
    float* w = reinterpret_cast<float*>(ctx.ebp - 0x34);
    float* h = reinterpret_cast<float*>(ctx.ebp - 0x30);
    float* x = reinterpret_cast<float*>(ctx.ebp - 0x3C);
    float* y = reinterpret_cast<float*>(ctx.ebp - 0x38);

    *w = g_screenW * 0.5f;
    *h = g_screenH * 0.5f;
    *x = (g_vScreenW - 640.0f) * 0.25f;  // half because these are in half-size coords
    *y = (g_screenH - 480.0f) * 0.25f;

    float* v      = reinterpret_cast<float*>(ctx.ebp - 0x14);
    float* vheight = reinterpret_cast<float*>(ctx.ebp - 0x20);
    *vheight = *v + (640.0f * (g_screenH / g_screenW));
}

// Start screen background fade: fill the window.
// Hooked at 0x0049c763.
static void AdjustStartBGFadeHook(midhook::Context& ctx) {
    EnsureSizes();
    float* w = reinterpret_cast<float*>(ctx.ebp - 0x34);
    float* h = reinterpret_cast<float*>(ctx.ebp - 0x30);
    float* x = reinterpret_cast<float*>(ctx.ebp - 0x3C);
    float* y = reinterpret_cast<float*>(ctx.ebp - 0x38);

    *w = g_screenW * 0.5f;
    *h = g_screenH * 0.5f;
    *x = (g_vScreenW - 640.0f) * 0.25f;
    *y = (g_screenH - 480.0f) * 0.25f;
}

// Start screen logo: reposition.
// Hooked at 0x0049c84e.
static void AdjustStartLogo(midhook::Context& ctx) {
    EnsureSizes();
    float* x = reinterpret_cast<float*>(ctx.ebp - 0x3C);
    *x = ((*x - 64.0f) / 640.0f) * g_vScreenW + 64.0f;
}

// Start screen copyright text: shift down.
// Hooked at 0x0049c7d8.
static void AdjustStartC(midhook::Context& ctx) {
    EnsureSizes();
    float* y = reinterpret_cast<float*>(ctx.ebp - 0x38);
    *y += 28.0f;
}

// ---------------------------------------------------------------------------
// Event / IVT scenes
// ---------------------------------------------------------------------------

// Event fade overlay: fill the window.
// Hooked at 0x0046d7da and 0x0046ce66.
static void AdjustEventFade(midhook::Context& ctx) {
    EnsureSizes();
    float* x = reinterpret_cast<float*>(ctx.ebp - 0x5C);
    float* y = reinterpret_cast<float*>(ctx.ebp - 0x58);
    float* w = reinterpret_cast<float*>(ctx.ebp - 0x54);
    float* h = reinterpret_cast<float*>(ctx.ebp - 0x50);

    *x = (g_vScreenW - 640.0f) * 0.25f;
    *y = (g_screenH - 480.0f) * 0.25f;
    *w = g_screenW * 0.5f;
    *h = g_screenH * 0.5f;
}

// ---------------------------------------------------------------------------
// Fusion menu
// ---------------------------------------------------------------------------

// Fusion offscreen X: scale to virtual screen.
// Hooked at 0x00493683.
static void AdjustFusion(midhook::Context& ctx) {
    EnsureSizes();
    float* offX = reinterpret_cast<float*>(ctx.ebp - 0x4C);
    *offX = (*offX / 640.0f) * g_vScreenW;
}

// ---------------------------------------------------------------------------
// Button prompt (3-button HUD)
// ---------------------------------------------------------------------------

// Button 3 prompt height.
// Hooked at 0x0046be31.
static void AdjustButton3Prompt(midhook::Context& ctx) {
    EnsureSizes();
    float* h = reinterpret_cast<float*>(ctx.ebp - 0x30);
    *h += 32.0f;
}

// ---------------------------------------------------------------------------
// Hook table
// ---------------------------------------------------------------------------

struct HookEntry {
    uintptr_t va;
    midhook::Fn handler;
    const char* name;
};

const HookEntry kHooks[] = {
    // Guild
    { 0x0045cda4, AdjustDungeonChar,             "DungeonChar" },
    { 0x0045cef1, AdjustEquipmentBack,            "EquipmentBack" },
    { 0x0045d175, AdjustEquipmentInfo,            "EquipmentInfo" },
    { 0x0045d054, AdjustDungeonCharDescriptTxt,   "CharDescTxt1" },
    { 0x0045d091, AdjustDungeonCharDescriptTxt,   "CharDescTxt2" },
    { 0x0045d0ce, AdjustDungeonCharDescriptTxt,   "CharDescTxt3" },
    { 0x0045d10b, AdjustDungeonCharDescriptTxt,   "CharDescTxt4" },
    { 0x0045d019, AdjustDungeonCharPrice,         "CharPrice" },
    { 0x0045cf6b, AdjustDungeonCharPriceBack,     "CharPriceBack" },
    { 0x0045d617, AdjustDungeonMap,               "DungeonMap" },

    // Market
    { 0x00494bc5, AdjustMarketTear,               "MarketTear" },
    { 0x00494c68, AdjustMarketRecette,            "MarketRecette" },
    { 0x0046b0cb, AdjustMarketBuyItemsWindow,     "MarketBuyWindow" },
    { 0x0046bd18, AdjustMarketWindow,             "MarketWindow" },
    { 0x004940fe, AdjustInitMarketWindow,         "InitMarketWindow" },

    // Pause
    { 0x00480c44, AdjustPauseChar,                "PauseChar" },
    { 0x0048216a, AdjustPauseRecTe,               "PauseRecTe" },
    { 0x00482368, AdjustPauseMainMenu,            "PauseMenu1" },
    { 0x004823ff, AdjustPauseMainMenu,            "PauseMenu2" },
    { 0x0048248f, AdjustPauseMenuTitle,           "PauseTitle" },
    { 0x004824c8, AdjustPauseMenuCal,             "PauseCal" },

    // Start screen
    { 0x0049c6fb, AdjustStartBGHook,              "StartBG" },
    { 0x0049c763, AdjustStartBGFadeHook,          "StartBGFade" },
    { 0x0049c84e, AdjustStartLogo,                "StartLogo" },
    { 0x0049c7d8, AdjustStartC,                   "StartC" },

    // Events
    { 0x0046d7da, AdjustEventFade,                "EventFade1" },
    { 0x0046ce66, AdjustEventFade,                "EventFade2" },

    // Fusion
    { 0x00493683, AdjustFusion,                   "Fusion" },

    // Button
    { 0x0046be31, AdjustButton3Prompt,            "Button3" },
};

int g_installed = 0;

}  // namespace

int Install() {
    if (g_installed > 0) return g_installed;
    if (!patch::KnownRetail()) {
        LogAt(1, "widescreen: not retail; skipping hooks");
        return 0;
    }

    // Sizes are lazily initialised on first hook invocation; the game's
    // screen globals may not be written yet at DLL_PROCESS_ATTACH.

    int ok = 0;
    for (const auto& h : kHooks) {
        // Read the 5 bytes at the hook site to use as the prefix.
        // The site is in the game's code section (no ASLR), so these
        // bytes are deterministic for retail 1.108.
        const uint8_t* site = reinterpret_cast<const uint8_t*>(h.va);
        if (!site || reinterpret_cast<uintptr_t>(site) < 0x401000) {
            LogAt(0, "widescreen: bad address 0x%08X for %s",
                  static_cast<unsigned>(h.va), h.name);
            continue;
        }

        // Verify the site is readable
        MEMORY_BASIC_INFORMATION mbi = {};
        if (!VirtualQuery(site, &mbi, sizeof(mbi)) ||
            mbi.State != MEM_COMMIT ||
            (mbi.Protect & PAGE_NOACCESS)) {
            LogAt(0, "widescreen: unreadable address 0x%08X for %s",
                  static_cast<unsigned>(h.va), h.name);
            continue;
        }

        if (midhook::Install(h.va, site, 5, h.handler)) {
            ++ok;
            LogAt(1, "widescreen: hooked %s at 0x%08X", h.name,
                  static_cast<unsigned>(h.va));
        } else {
            LogAt(0, "widescreen: failed to hook %s at 0x%08X",
                  h.name, static_cast<unsigned>(h.va));
        }
    }

    g_installed = ok;
    LogAt(1, "widescreen: installed %d/%d hooks",
          ok, static_cast<int>(sizeof(kHooks) / sizeof(kHooks[0])));
    return ok;
}

void Uninstall() {
    for (const auto& h : kHooks) {
        midhook::Uninstall(h.va);
    }
    g_installed = 0;
}

}  // namespace widescreen
}  // namespace rec2
