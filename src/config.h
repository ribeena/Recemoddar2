#pragma once

#include <windows.h>

#include <string>
#include <vector>

namespace rec2 {

struct DisplayConfig {
    // "game" = leave the game's presentation alone (Phase 1 behaviour).
    // "windowed" / "borderless" = force a window at Width x Height.
    std::wstring mode = L"game";

    // 0 = use the game's requested backbuffer size (or the monitor for borderless).
    int width = 0;
    int height = 0;

    // "game" = render 4:3 and letterbox/pillarbox; "stretch" = fill the window
    // (distorts); "wide" = render the 3D scene at the window aspect and centre
    // the 4:3 2D layout over it.
    std::wstring aspect = L"game";

    bool vsync = true;
    int  fpsCap = 0;              // 0 = uncapped
    DWORD barsColor = 0x000000;   // 0x00RRGGBB

    // One-shot backbuffer capture for automated verification (0 = off).
    // `captureFrames` may hold several present indices; each capture gets a
    // `_<frame>` suffix so one replay run can sample multiple screens.
    int captureFrame = 0;
    std::vector<int> captureFrames;
    std::wstring captureFile = L"recemoddar2_capture.bmp";

    // Hot capture trigger: while this file exists, the next presented frame is
    // captured and the file is deleted. Lets a human recording session (or a
    // test harness) grab exactly the frame they are looking at.
    std::wstring captureTrigger;

    // The game's window class attaches a menu bar ("File"). In our window modes:
    //   "hide" = detach it, "show" = leave it, "alt" = detach, show while Alt is held.
    std::wstring menuBar = L"alt";

    // Test aid: force an offscreen rebuild at this present index to exercise the
    // recovery path.
    int testRecreateAt = 0;

    // Test aid: force a genuine device Reset at this present index, to exercise
    // the default-pool release/rebuild path (TestRecreateAt only rebuilds the
    // offscreen).
    int testResetAt = 0;

    // Test aid: write the game's mode/page globals at this present index, so a
    // menu screen can be reached from a replay (the pause menu is bound to a
    // key the replay proxy cannot deliver).
    int testModeAt = 0;
    int testMode = -1;
    int testPage = 0;
    // Only force it once the game is already on this mode (-1 = any). Use it to
    // jump into a follow-on screen only after its resources have loaded.
    int testModeFrom = -1;
    // Frames to wait after the mode appears, so the screen's objects exist.
    int testModeHold = 60;
};

struct FilteringConfig {
    bool enable = false;
    std::wstring mode2d = L"linear";  // point | linear (screen-space, XYZRHW)
    std::wstring mode3d = L"aniso";   // point | linear | aniso (world-space)
    // Texture-class overrides for world-space draws, using the asset path the
    // loader saw. Empty = fall through to Mode3D.
    std::wstring modeSprites = L"point";  // bmp/chr, bmp/en: character billboards
    std::wstring modeItems   = L"point";  // bmp/item: item billboards
    std::wstring modeMesh;                // xfile, xfile2: UV-wrapped models
    int maxAnisotropy = 8;
};

struct PostProcessConfig {
    bool enable = false;
    std::wstring effect = L"grayscale";  // none | grayscale
    float strength = 1.0f;               // 0..1 blend toward the effect
};

struct TexturesConfig {
    // Load replacement textures from <exe>\<OverrideDir>\... at the loader seam.
    bool enable = true;

    // Folder (relative to the exe) that mirrors the game's asset paths.
    std::wstring overrideDir = L"mods";

    // Reject replacements larger than this on either axis (0 = no clamp).
    // Modern D3D8 drivers report 2048-8192; 4096 is a safe default.
    int maxSize = 4096;
};

struct ModelsConfig {
    // Draw replacement .glb/.obj geometry in place of a loaded .x mesh. The
    // original .x is always loaded unchanged, so collision/floor data still
    // comes from it; only the DrawSubset call is intercepted.
    bool enable = false;

    // Folder (relative to the exe) mirroring the game's .x paths, e.g.
    // mods\xfile\shop\shop_1st.glb replaces xfile/shop/shop_1st.x.
    std::wstring overrideDir = L"mods";

    // Subsets that the replacement does not provide: "skip" (draw nothing,
    // a full replacement) or "original" (keep the retail subset).
    std::wstring missingSubsets = L"skip";

    // Replacement materials never to draw, by (lower-case) material name.
    // Comma/semicolon/space separated. The point is water: a converted .x
    // carries its `mizu` plane, but the engine draws that surface itself with
    // the animated `waterfile:` frames, so a replacement plane drawn with the
    // static `water.bmp` hides the animation. `SkipMaterials=mizu` leaves the
    // engine's animated water visible and lets the replacement contribute only
    // the geometry around it.
    std::vector<std::wstring> skipMaterials;

    // Replacement materials to play as an animated texture sequence, by
    // (lower-case) material name. The engine loads every frame of the stage's
    // `waterfile:` series anyway; `AnimateMaterials=mizu` binds those live frames
    // to the replacement's water plane, so the mod's own geometry animates even
    // where the engine does not draw water. Skip wins when both list a name.
    std::vector<std::wstring> animateMaterials;

    // Asset-pattern substring of the sequence to animate from (e.g. `umi`).
    // Empty uses the longest sequence currently loaded, which for a dungeon is
    // the water series.
    std::wstring animateSequence;

    // Frames per second for animated materials. Retail's 30 water frames advance
    // at roughly 20 fps, which is the default.
    int animateFps = 20;

    // How a replacement part is matched to the retail DrawSubset index.
    //   primitive = the part order (one retail subset per .x material-list
    //               entry; this is the exporter's contract and the default)
    //   material  = the glTF material index (only for assets whose subsets are
    //               deduplicated per material; not what retail's loader does)
    std::wstring indexMode = L"primitive";

    // Axes the replacement was authored in.
    //   auto  = pick whichever interpretation lands on the retail mesh bounds
    //   y-up  = standard glTF (Blender's "+Y Up" export option enabled)
    //   z-up  = Blender's own Z-up axes ("+Y Up" disabled). The loader
    //           un-rotates the model before the retail conversion.
    std::wstring axis = L"auto";

    // Draw replacement parts with backface culling disabled. Some converted
    // assets contain single-sided planes (windows, decals) whose authored
    // winding differs from the retail subset; enabling this keeps them visible.
    bool twoSided = false;

    // Use images packed into the .glb (Blender's default). Off treats a packed
    // image as absent: materials then resolve to a file next to the .glb (the
    // image's original stem), to an already-loaded retail texture, or to the
    // live subset texture. This is the "geometry only" mode: the .glb never
    // ships art, and the game's own textures (including Phase 3 overrides)
    // keep applying. Parts with no live subset texture and no external image
    // then inherit whatever the game last bound, so ship the .bmp files too.
    bool useEmbeddedTextures = true;

    // Log every Load3D and the first draw of each replacement.
    bool debug = false;

    // Optional runtime toggle (e.g. "f9"; F10 activates the window menu).
    // Empty = no hotkey.
    std::wstring toggleKey;
};

// One [HUD] line: either an asset-path substring or a design-space rect, and
// its anchor. Anchors are horizontal only (wide mode always fills the frame's
// height). Rules are matched once per 2D vertex batch, so a text run or a
// rotating sprite is never split down the middle:
//   left / right = pull the batch to that screen edge
//   centre       = keep the batch on the centred 4:3 canvas (the default)
//   <number>     = explicit design-unit delta on top of the centred position
//   fill         = stretch the batch across the full frame width (backgrounds,
//                  event letterbox bars), keeping its vertical scale
//   bars         = give the whole frame the backdrop's own shape: height stays
//                  the screen height, width follows the texture, BarsColor
//                  beyond it (retail 4:3 screens with in-design markers)
//   expand       = like bars, but only for this batch and always sampling the
//                  whole texture (retail atlases whose art continues past the
//                  4:3 window the game samples). The sides the art does not
//                  cover keep whatever is behind it (the 3D scene or another
//                  backdrop), so the art can sit on a background
//   expand-pillar = the same, but the uncovered sides are painted BarsColor
//                  (when nothing is behind the art and the bars should be
//                  black)
struct HudRule {
    // Path form: lower-case asset-path substring (ANSI). Empty for rect rules.
    std::string match;

    // Rect form (`@x0,y0,x1,y1`): match when the batch's centre lies inside.
    bool byRect = false;
    float x0 = 0.0f;
    float y0 = 0.0f;
    float x1 = 0.0f;
    float y1 = 0.0f;

    // Optional `path a,b` on a rect key: restrict the rect to those sheets, so
    // a rule for one element of a shared layout cannot catch another screen's
    // window in the same band. Empty = every path.
    std::vector<std::string> pathFilters;

    // Optional `w<units>` on either key: also require the batch to be at least
    // this wide in design units. Separates a full-width letterbox bar from a
    // small HUD sprite that happens to sit in the same band.
    float minW = 0.0f;

    // Anchor for this batch (or rect cluster):
    //   left/right/centre/fill/bars/expand/expand-pillar/spread/widen/offset
    // `spread N` pushes the batch away from the screen centre by N-1 times its
    // own distance, keeping its size; `widen N` rescales it to N design units
    // wide, centred. Both read `offset`.
    std::wstring anchor;
    float offset = 0.0f;   // design units, or the factor for `spread`

    // Optional `mode 6` / `mode 2,7,9` suffix on the value: apply the rule only
    // while the engine is in one of those screen modes (the same dispatch
    // global the frame loop reads). Default: every mode.
    unsigned modes = ~0u;

    // `expand 0.625[,0.95]` on the value: the artwork occupies only that
    // fraction of the sheet's width (and height, default all of it), as the
    // guild map does inside a 1024x512 atlas. Scale-invariant, so it selects
    // the same artwork from the retail sheet and from an exact 2x/4x
    // enlargement of it. 1,1 (the default) means "no crop".
    float cropU = 1.0f;
    float cropV = 1.0f;

    // `expand-pillar` rather than `expand`: paint BarsColor in the sides the
    // artwork does not cover. `expand` leaves them as they are, so a backdrop
    // drawn underneath the art (or the 3D scene) shows through.
    bool maskPillars = false;
};

// Widescreen HUD pass: per-batch anchoring of the 2D layer.
struct HudConfig {
    // 0 = off; N = log the first N *distinct* 2D batches (caller address,
    // asset path and 640x480-space bounds) so rules can be written from real
    // data.
    int logLayout = 0;

    // Only start logging once this many frames have been presented, so the
    // title/menu animation does not fill the budget before gameplay.
    int logFrom = 0;

    std::vector<HudRule> rules;  // file order; first match wins

    // Enable mid-function hooks that reposition screen elements (guild
    // panels, market windows, pause menus, start screen, events, fusion).
    // Defaults off while the trampoline is being hardened.
    bool enableMidHooks = false;
};

struct SpritesConfig {    // Draw character-sprite frames from an atlas pair (overrides/chr/chrNN.png
    // + .json, the chr_unpack.py authoring format) instead of the retail sheet.
    // The atlas may contain appended frames (ids the retail .idx never
    // references), which formdata has no data for and would otherwise not draw.
    bool enable = false;

    // Log which (slot, frame) the atlas override fires for.
    bool debug = false;
};

// Configuration read from recemmodar2.ini beside recettear.exe.
struct Config {
    // 0 = errors only, 1 = info/summary, 2 = every device call, 3 = verbose args.
    int logLevel = 1;

    // Rotating/limited file target for the log.
    int logMaxMb = 32;
    std::wstring logFile;

    // Master switch for the device-vtable hooks. Off = pure pass-through proxy.
    bool enableDeviceHooks = true;

    DisplayConfig display;
    FilteringConfig filtering;
    PostProcessConfig postProcess;
    TexturesConfig textures;
    ModelsConfig models;
    SpritesConfig sprites;
    HudConfig hud;
};

// Loads the ini once, deriving the exe directory. Safe to call from DllMain.
void LoadConfig(HMODULE self);

const Config& Cfg();

// Directory containing recettear.exe, without a trailing separator.
const std::wstring& ExeDir();

// Full path to recettear.exe.
const std::wstring& ExePath();

} // namespace rec2
