# Single-DLL Recettear mod — roadmap

Goal: replace the Recemoddar + FancyScreenPatch + dxwrapper/dgVoodoo stack with **one
drop-in `d3d8.dll`** that does its own DLL proxying and runtime patching. Content
overrides are driven by JSON/INI data: no `formdata.bin` regeneration and no archive
repack.

Legend: `[ ]` todo · `[~]` in progress · `[x]` done · `[!]` blocked

Status: **Phases 0–6 complete** and shipped as **`v1.0.0`** (commit `837964d`,
`d3d8.dll` sha256 `6B8349EBD5F4AA5F543844E42190C8C275A91B495D611F6BBB894226D69775FB`).
Phase 7 is optional, Phase 8 (custom dungeon shaders) is the next planned work.
Two Phase 1/4 checks remain open; see **Verification status** for what is proven
in-game and what is not.

What is in the box: a proxy that loads the real `d3d8.dll` and patches the live
`IDirect3D8`/`IDirect3DDevice8` vtables in place, a wide 2D layer with data-driven HUD
anchoring, texture/geometry/sprite overrides from JSON manifests, and a config surface
covering display, filtering, post-process, textures, models and sprites. Retail stays
unmodified on disk.

---

## Phase 0 — Investigation (complete)

- [x] Confirm the D3D8 seam: one import (`IAT 0x5152A0`, thunk `0x503118`), one
      `Direct3DCreate8` call (`0x47AC79`), raw `IDirect3DDevice8*` at `0x73DFCBC`,
      stock vtable offsets.
- [x] Prove a `d3d8.dll` proxy works and that the device vtable must be patched
      **in place** (copying it crashes — real vtable is shorter than the header claims).
      Reference: `recettear-re/tools/d3d8log/d3d8log.c`.
- [x] **Correction:** retail uses the *same* `.x` for graphics **and** collision in
      dungeons — editing a dungeon `.x` makes the character fall through the world.
      Shop movement is a 2D circle; dungeon movement is node-driven but the floor/wall
      `.x` still supplies the collision surface. Therefore the replacement must keep the
      **original `.x` loaded and used for collision**, and swap only the draw.
- [x] Root-cause Recemoddar memory errors: mutating the image struct's width/height makes
      `LoadImage` allocate `w*h*8` at HD size, then the engine uploads/frees on the
      original sizing → leaks, `OUT_OF_MEMORY`, heap corruption. DDS bytes are also fed
      to a loader that expects the original raw format.
- [x] Confirm glTF (`.glb`) is the best replacement format and the parser is reusable from
      `recettear-re/src/graphics/model.cpp`; `.obj` as fallback; `.usd` rejected.
- [x] Confirm shader options: post-process via offscreen RT (easy), custom shaders for
      replacement meshes (moderate), retail fixed-function replacement (hard, skip).
- [x] Inventory reusable RE code (see "Reuse map" below).

---

## Phase 1 — Single-DLL foundation (`d3d8.dll`)

Ship one `d3d8.dll` next to `recettear.exe`; no dxwrapper, no dgVoodoo, no FancyScreenPatch.
Implemented in this repo — see `README.md`.

- [x] Create the new project/repo with x86/Debug+Release.
- [x] Port the `d3d8log` proxy: load the real DLL by full path from `System32`/`SysWOW64`.
- [x] In-place device vtable patch with arity-agnostic `pushad`/`popad`/`jmp [original]` thunks.
- [x] Hook at minimum: `CreateDevice`, `CreateTexture`, `SetTexture`, `SetStreamSource`,
      `DrawPrimitive`, `DrawIndexedPrimitive`, `DrawPrimitiveUP`, `SetTextureStageState`,
      `SetRenderState`, `SetViewport`, `BeginScene`/`EndScene`, `Present`.
- [x] Passthrough verification with a 32-bit smoke test: hidden window → real device →
      `BeginScene`/`Clear`/`EndScene`/`Present` through the hooked vtable.
- [x] In-game run in a clean copy of the retail install (`tests/run_in_game.ps1`):
      `CreateDevice` 1024×768 fullscreen, vtable patched 26/26, frame 600 =
      600 presents / 3600 draws / 4200 textures set / 71 textures created, no crash.
- [ ] Pixel-level frame capture comparison against vanilla (same scene, same frame).
      Still open: visual parity is judged from screenshots and in-game play, not a
      per-pixel diff.
- [x] Config file + file logging (`OutputDebugString` and a log file).
- [x] Runtime patcher scaffold: fail-safe byte writes (expected-bytes check) and the
      retail 1.108 size gate; no exe addresses applied yet.
- [ ] Optional: embed a d3d8→d3d9 translation (d3d8to9-style, permissively licensed)
      instead of forwarding to native D3D8.

**Acceptance:** one file installed, game runs, no external wrappers, vtable hooks visible
in the log. — **Met** in the clean-copy run above.

**Baseline telemetry (retail 1.108, title screen, 1024×768 fullscreen):**
`BehaviourFlags=0x44` (hardware vertex processing + multithreaded), `SwapEffect=3` (FLIP),
`D3DFMT_X8R8G8B8`, auto-depth `D3DFMT_D16`. Six `DrawPrimitiveUP` calls per frame and no
`DrawIndexedPrimitive` on the title screen — the 2D path is entirely user-pointer draws.
`winmode=2` in `recet.ini` therefore means fullscreen; Phase 2 has to override it.

---

## Phase 2 — Presentation & shaders (complete except the shader pack)

Implemented in `src/presentation.cpp` / `src/d3d8_min.h` — see `README.md`.

- [x] Windowed / borderless-windowed / fullscreen; intercept `CreateDevice` backbuffer
      size and window style/procedure (`Mode=windowed|borderless|game`, client-size
      correction, centring).
- [x] Arbitrary resolution via a **4:3 offscreen render target** blitted centred with
      letterbox/pillarbox (`Aspect=game`) or stretched (`Aspect=stretch`); engine
      `width/height` globals written to `0x5CBC04/08`.
- [x] **Widescreen** (`Aspect=wide`): the backbuffer is the offscreen, the aspect float at
      `0x519338` is written to the frame aspect (so the projection builder widens), and
      the finished 2D vertices are rewritten at the device seam (`DrawPrimitiveUP`,
      slot 72). Retail's 640×480 layer keeps its vertical scale and is anchored by the
      `[HUD]` rules in Phase 6. This was originally deferred and is now shipped.
- [x] Frame limiter / vsync (`FPSCap`, `VSync` via `D3DSWAPEFFECT_COPY_VSYNC`).
- [x] Texture filtering / anisotropic filtering via per-draw `SetTextureStageState`
      overrides, split 2D/3D by FVF (`Mode2D`/`Mode3D`, `MaxAnisotropy`). World-space
      draws are further split by texture class from the loader path
      (`ModeSprites`/`ModeItems`/`ModeMesh`; blank follows `Mode3D`), for
      FancyScreenPatch-style granularity without call-site patches. Proven in the
      Day 45 shop: the first sprite/item draws get mag=1/min=1/mip=0 (`point`), the
      first mesh draw gets mag=3/min=3/mip=2/aniso=8 (`aniso`), while other 3D draws
      get `linear` and screen-space draws get `Mode2D`.
- [x] Offscreen render target: redirect the game frame to a 960×720 (for 1280×720) RT and
      blit to the backbuffer.
- [~] Shader pack: `grayscale` post-process (`ps_1_1`, `Strength` blend) implemented and
      verified in 3D; FXAA / sharpening / scaling / CRT are **not** started.
- [x] Window menu: hide the game's `File` menu bar (`MenuBar=alt|hide|show`); with `alt`
      it re-attaches only while Alt is held.
- [x] Device-lost recovery: `TestCooperativeLevel` is checked at frame start and a
      resettable device is `Reset` + rebuilt. The game's render-target textures stay
      `RENDERTARGET`/`DEFAULT` (they drive the pause/echo effect), so a reset relies on
      the game's own device-loss path: it releases those textures at `0x474E7A`, calls
      `Reset`, and recreates them at `0x472F5D`; the post-`Reset` hook rebuilds our
      offscreen. A forced `TestResetAt` with those textures alive reports a blocked
      `Reset`; `Mode=windowed|borderless` avoids the common fullscreen alt-tab loss in
      the first place.

**Acceptance:** configurable resolution/aspect/window mode and filtering work at
non-1920×1080 sizes; a post-process shader is visible and toggleable. — **Met**
(windowed 1280×720 and borderless 1920×1080, `Mode=game` passthrough 1,200 frames, Day 45
shop captures in `tests/`).

---

## Phase 3 — Texture pipeline rewrite (fixes Recemoddar's bugs)

Replaces dimension mutation with device-layer texture ownership. Implemented in
`src/texture_patch.cpp` and the typed `CreateTexture` hook in `src/proxy.cpp`.

- [x] Hook the texture creation/upload path; **never mutate the engine image struct**.
- [x] Hook the loader (`LoadImage`, `0x47193C`) and `Texture_ReleaseGroup`
      (`0x471905`); call the original unchanged and attach overrides to the
      resulting texture pointer.
- [x] Load replacement PNG/JPG/BMP (WIC), TGA, and DDS (DXT1/3/5 + uncompressed
      24/32-bit) into our own MANAGED `IDirect3DTexture8`.
- [x] Tag map: retail texture pointer → `{ our texture, width, height }`.
- [x] Bind substitution at `SetTexture` (slot 61), keyed by the retail texture,
      under a critical section.
- [x] Release our textures at `Texture_ReleaseGroup` plus a present-time leak
      sweep for textures that leave the engine's slot table another way.
- [x] Override lookup: `<path>_4x` / `_2x` / same-size under
      dds/png/tga/bmp, mirroring Recemoddar's asset naming.
- [x] **No UV scaling needed:** `UI_UV_Layout` divides texel coordinates by the
      original `[+4]/[+8]` dimensions, which we leave untouched, so a uniformly
      scaled replacement lines up automatically.
- [x] Recemoddar's `_2x`/`_4x` UV hack and the `0x471B24` re-entry hack are not
      needed and are not reproduced; the `imgPointers` leak cannot occur because
      the struct is never grown.
- [x] Max-size clamp (`[Textures] MaxSize`), managed textures (reset-safe).
- [x] Replacement lookup is `.dds` → `.png` → `.tga` → `.bmp` per size tier, with
      full mip chains generated on replace (retail-parity box filtering).
- [x] Item icon filtering: 2D item-list icons are classified as `Item` too, so they
      are filtered exactly like the 3D item view (default `ModeItems=point`) instead
      of falling through to `Mode2D`.

**Phase 3b — render targets and the pause/echo effect (complete):**

- [x] Identify the game's render-target **textures** (`RENDERTARGET` + `DEFAULT`
      pool, 960×720 and 1280×256) and what they are for: the dungeon pause/echo
      effect renders *into* their surfaces (`0x454191`) and samples them.
- [x] Keep them exactly as requested and pass their `SetRenderTarget` binds
      through; only back-buffer binds are redirected to the offscreen. This
      restored the pause menu (mode 9): its blurred scene backdrop and panels
      render over the 4:3 offscreen, and texture overrides stay visible inside it.
      The viewport override is also skipped while a game surface is bound.
- [x] Green colorkey parity: retail's `.bmp` → `ColorKey=0xFF00FF00` rule is
      reproduced on decoded replacements (alpha 0 on exact pure green); DXT is
      documented as unsupported for keying.
- [x] A game-driven `Reset` is safe: we release the offscreen first, the game's
      path releases its own RT textures, and the post-`Reset` hook rebuilds.
      (`TestResetAt` mid-session is expected to block while those RTs are live.)

**Acceptance:** no `setDDTexture…` / `OUT_OF_MEMORY` across screen transitions;
HD textures survive a long session; `.x` textures are no longer special-cased;
the pause/echo effect renders over its own scene capture. — **Met** for the
loader/RT/pause paths; `.x` mesh draw substitution is Phase 4.

---

## Phase 4 — Static scene mesh replacement (`.glb` / `.obj`)

Visual-only: original `.x` stays loaded for collision/floor data; replacement is drawn instead.

- [x] **Keep the original `.x` loaded and used for collision.** Dungeons derive collision
      from the same `.x`, so loading over the original (what Recemoddar does) is what
      makes characters fall through the world. Only the draw is substituted.
- [x] Hook `Load3D` (`0x472836`) to record model path → loaded model identity.
- [x] Identify the per-model draw path at the device layer (draw routine or
      stream/texture correlation): the scene loop (`0x455191`) calls the shared
      `ID3DXMesh::DrawSubset` vtable slot (`+0xC`), so that slot is patched in place.
- [x] Port the glTF parser from `recettear-re/src/graphics/model.cpp` (`.glb`/`.gltf`
      plus `.obj`, managed D3D8 vertex/index buffers, `DrawIndexedPrimitiveUP` fallback).
- [x] `.obj` fallback loader for static geometry.
- [x] Reproduce the retail render state per draw: the game's own material, texture,
      cull, depth, alpha, fog and lighting state is left in place and used as-is.
- [ ] Custom vertex/pixel shaders for replacement meshes (SM 2.0/3.0) — deferred;
      the fixed-function `0x152` stream matches retail. Tracked as Phase 8.
- [x] Override lookup: `mods/xfile/…/name.glb` beside the original `.x`.
- [x] Authoring rule: replacement must sit in the original's coordinate space / origin /
      scale. The loader converts glTF's right-handed space to retail's left-handed
      vertex buffer (negate Z); `Debug=1` logs retail vs replacement bounds.
- [x] Add a debug overlay: model path, original vs replacement bounds, tri count
      (log form; see `[Models] Debug`).
- [x] Blender round-trip authoring: an edited/re-exported `.glb` loads like the
      converter's output (object names and per-object primitive order survive the
      round-trip, so positional subset mapping still lines up).
- [x] Accept both index widths (Blender writes `UNSIGNED_SHORT`, the converter
      `UNSIGNED_INT`) and all common `COLOR_0` encodings (float `VEC3`/`VEC4`,
      normalised packed bytes); normalisation must not be applied to indices.
- [x] Accept a Blender export made with `+Y Up` disabled: `[Models] Axis=auto`
      detects the rotated bounds against the retail mesh and un-rotates.
- [x] Disable/enable the whole pipeline by config (`[Models] Enable=0`, restart).
      There is **no runtime toggle**; the acceptance wording below used to imply one.

Notes: retail contains 53 subsets for the Day 45 shop (one per `.x` material-list
entry), not 22 unique materials, so the default `IndexMode=primitive` maps glTF
primitive order to `DrawSubset` index. Retail keeps authored winding for mirrored
frames, so the loader must not reverse indices. The replacement is authored in
`.x` space by `recettear-re/tools/xfile_to_gltf.py`; `TwoSided=1` is available for
assets whose winding differs. Exporting from Blender with `Materials` disabled
collapses each multi-material object to one primitive, loses 6 subsets and shifts
the mapping; the loader logs a warning for that.

**Acceptance:** `shop_1st.glb` (and one dungeon prop) render in place of the `.x`;
collision and movement unchanged; disable by config restores the original. — **Met
for `shop_2nd.glb`** (the Day 45 shop), including a Blender-edited re-export; a
dungeon prop is still **untested**.

---

## Phase 5 — Sprite / animation `.idx` extension (complete except sheet growth)

Uses RE's solved format instead of reading the packed original at runtime. Implemented
in `src/sprite_patch.cpp` / `src/chr_atlas.cpp`; enabled with `[Sprites] Enable=1`.

- [x] Port the `.idx` layout (`0x479F78`) and sheet-loader (`0x473070`) knowledge into
      `recettear-re/tools/chr_unpack.py`, which emits `overrides/chr/chrNN.json`
      (retail geometry + the `.idx` block table) plus the atlas PNG.
- [x] Load the `formdata.bin` tables and the 32×32 tile packing: 68 **character
      slots**, 512 tiles in a 512×1024 sheet. (The old note called the 68 a tile count;
      they are unrelated numbers.)
- [x] Consume the atlas + JSON manifest format; the manifest is the **single source of
      truth** and is looked up as `overrides\chr\chrNN.json` then `mods\chr\chrNN.json`.
- [x] Append extra animation frames from loose PNGs via `frame_overrides`, with
      `"like": <id>` geometry inheritance, `"key"` colour-keying (border-connected only)
      and `"side_split"` for left/right facing separation.
- [x] Apply the `animations` table to the in-memory `.idx` record at first draw and
      extend fragment counts/starts in memory: `formdata.bin` and the archive are never
      rewritten. A manifest without `animations` falls back to a loose `idx/<name>` file.
- [x] Frame geometry/anchor authored to retail rules (centred horizontally, bottom-aligned
      in the retail cell, uniform for every frame and strip; delays come from the
      manifest row).
- [ ] Grow the sheet beyond 512 tiles. New frames consume ~26 tiles each; the shipped
      test set has room for roughly 20 more before the sheet itself must move.
- [ ] Cheat/expression sheets and other `.idx` tables beyond character animation —
      same format, not exercised yet.
- [ ] Validate a full multi-character mod (several `chrNN` manifests at once) in a long
      session.

**Acceptance:** a character with added frames animates correctly in-game. — **Met** for
the left-idle-beside-right-run case in the README.

---

## Phase 6 — Widescreen HUD and layout (replaces the FancyScreenPatch port)

FSP's approach was to hijack 115 exe sites (~279 blocks) and rewrite coordinates. This
repo does it from data instead: at the device seam the 2D layer is remapped, and
`[HUD]` rules in `recemoddar2.ini` anchor individual **flush batches** without touching
the engine's layout constants. Implemented in `src/presentation.cpp`,
`src/widescreen.cpp` and the mid-hooks; documented in `README.md`.

- [x] Wide 2D layer: rewrite `DrawPrimitiveUP` vertices from the engine's 640×480 space
      to the frame (`x' = x/widthScale*scaleX+shift`, uniform vertical scale), for
      `Flush2D` batches, glyph runs and the direct rotated-sprite drawer alike.
- [x] `[HUD]` rules keyed by asset-path substring or 640×480 `@rect`, with per-screen
      `mode` scopes, `path` sheet filters on rects, `w<units>` width floors, and
      first-match-wins ordering.
- [x] Anchors: `left`/`right` (with design-unit insets), `centre`, `fill`, `bars`,
      `expand`, `expand-pillar`, `spread <factor>`, `widen <units>`, numeric nudges.
- [x] Backdrops: 4:3 `bars` pillarbox, `expand` at screen height with sides left alone,
      `expand-pillar` painting `BarsColor` into the uncovered sides, fractional
      `expand <u>[,<v>]` crop for flat art packed in an atlas, art-edge measurement so
      HUD insets stay on the art, and pillarbox masking of the sampled band.
- [x] Wide mode repaints the game's own frame clear with `BarsColor`; clears of the
      game's render targets are left alone.
- [x] Pause/status composition: calendar and character panels to the screen edges, gap
      in the middle; the status page keeps the wide rules.
- [x] Pause **content pages** (Items `0x4812E4`, Encyclopedia grid `0x49F8B8`, equipment,
      the other book pages) are retail-composed while open — every rule is skipped — and
      wide again on the tab strip. Keyed on the page-kind table
      (`[0x74B2844 + [0x74B2878]*4]`) and the slide-in counter `[0x74B2880]`, so merely
      highlighting a book changes nothing.
- [x] Wide-mode cull: hide overflow the 4:3 canvas used to clip instead of letting it
      spill into the side bars.
- [x] Mid-function hooks (`[Widescreen] EnableMidHooks`) for quads whose geometry is
      fixed before the device: title backdrop and the title/event fade rectangles; the
      echo render-target pass maps the design canvas to the frame.
- [x] Filtering class check that lets 2D item icons follow the 3D item rule, and a
      `w<units>` floor on the level-bar HUD rule so small list icons (32 units) and
      single glyphs (~10) stay put.
- [ ] Compare against FancyScreenPatch output at 16:9 and 21:9. Never attempted — this
      is a different mechanism, so the old "match FSP" acceptance no longer applies;
      21:9 is untested.
- [ ] Camera smoothing / float interpolation from FSP — not ported (optional).

**Acceptance:** wide layouts are correct at 16:9 without per-screen exe patches; content
pages stay coherent. — **Met** at 1920×1080 borderless with the shipped rules (see
**Verification status** for the manual-capture caveat).

---

## Phase 7 — Optional

- [ ] Mouse camera/control mapping (re-attach RE's mapping to retail input globals).
- [ ] Animated/skinned model replacement (needs glTF skinning driven by `.x` animation).
- [ ] In-game settings menu for the mod.
- [ ] Installer/uninstaller.
- [ ] Additional post-process effects (FXAA, sharpening, scaling, CRT) — Phase 2's open box.

---

## Phase 8 — Shop and dungeon shaders / effects (next)

The device layer already owns every draw, so effects can be applied to replacement
meshes and to selected retail draws. The order below is cheapest-and-most-visible
first; every item ships with a fixed-function fallback.

### The ceiling (measured, not assumed)

- **Shader models:** D3D8 exposes **vs_1_1 and ps_1_1–ps_1_4 only** (`ps_2_0` is
  D3D9). Budget: 6 texture reads, 2 phases, ~8+6 arithmetic, no branching or loops.
  That rules out bloom, SSAO and depth-based SSR.
- **No framebuffer fetch, no MRT, no depth texture.** Anything that needs the frame
  behind a surface uses a `CopyRects` snapshot of the current render target, the
  previous frame's offscreen, or a scene pre-pass.
- **Retail lighting is real:** `LIGHTING=1`, one directional light
  `(0.2,0.4,0.2)`, diffuse 0.8 / ambient 0.6, `MODULATE2X` on top of vertex
  colours: `tex × 2 × vc × (0.6 + 0.8·N·L)`. A custom shader must reproduce the
  2× or the scene darkens.
- **No tangents in the retail stream:** FVF `0x152` is pos/normal/diffuse/uv and
  ps_1_4 has no `ddx/ddy`, so per-texel normal mapping only works on replacement
  meshes authored with tangents (low priority).
- **Animation is data:** stage `waterfile: bmp/umi/umi_000` + `wateranimnum: 30` +
  `wateranimspeed` loads 30 separate 64×64 frames. `water.bmp` is a static model
  texture, not the animation.

### 8.0 Shader lab

- [x] `tests/shaderlab`: a standalone Win32 window that renders a captured shop
      frame (or a flat test scene) behind draggable glass/floor/water quads and
      **hot-loads `.psh` files**, so shader maths and asset masks iterate without
      launching the game. Four starter variants: `glass` (screen-space
      refraction), `floor` (masked reflection), `water` (two scrolling layers),
      `tint` (time-of-day grade).
- [x] Assemble at runtime with `D3DAssemble` from `d3dcompiler_47.dll` (present on
      every Win10/11). Verified on this machine: it returns ps_1_4 tokens
      (`0xFFF...104`); modern `fxc.exe` refuses ps_1_x. No D3DX, no legacy SDK.
- [x] A D3D9 device for convenience with **ps_1_4 shaders only**. The shader
      tokens are identical; only the API wrapper differs. The retail state header
      (`MODULATE2X`, one light, fog) is the next addition before integration.
- [x] Keys: variant switch, drag quad, toggle mask/preset, pause clock, F12
      capture, F5 reload. `--selftest` renders every variant to BMP. Prints the
      assembled token count per shader.
- [x] Finding: ps_1_4 picks the **sampled texture stage from the destination
      register** of `texld`, so a dependent scene read must write `r0` (stage 0).
      Writing `r2` silently sampled stage 2 (the env map). Documented in
      `tests/shaderlab/shaders/glass.psh`.

### 8.1 Texture sequences (unblocks the water bug, no shader)

- [x] Map the engine's `umi_000NN` requests onto one authored sheet
      (`frames: 30, grid: 6×5`), so a mod ships one image instead of 30. Applies
      to turibasi, uturikomi00, ruri_last and every stage using `waterfile:`.
      Implemented at the texture seam: a `*.sequence.json` beside the sheet names
      the asset `pattern` (e.g. `bmp/umi/umi_%05d`), `frames` and `grid`; the
      loader crops each cell and builds the retail mip chain. The sheet is
      decoded once and shared across the 30 loads.
- [x] `tools/umi_pack.py` builds the starter sheet + manifest from the retail
      `umi_00000..29` frames (pure Python: BMP in, PNG out).
- [x] A plain "30 files" path still works: `mods/bmp/umi/umi_00000..29.png`;
      direct files win over a sequence.
- [x] `tests/sequence_test` covers stem normalization, printf-pattern matching,
      row/column cell mapping; the WIC decode + crop path was checked against
      the retail frames (cell 0/1/7/29 byte-identical).

### 8.2 Time of day and emissive light

- [ ] Tint the window backdrop (`bg_noon.bmp`), lamp/window quads and dungeon
      `hikari`/`tourou` surfaces from the game clock (world map already has
      `nomal`/`yugata`/`night` art).
- [ ] Additive lamp glow with a soft radial sprite; flicker optional.
- [ ] Per-stage colour grade (`ps_1_1` matrix on 3D only): yougan hot, mori green,
      koku_last cold.

### 8.3 Glass

- [ ] Shop window, jars, lampshades: fresnel rim + sphere-map/env reflection +
      specular. ps_1_1 `texm3x3` + a small ramp/sphere map; additive where retail
      already blends.
- [ ] **Refraction:** sample the frame behind the glass with an offset UV. Order of
      preference: (a) `CopyRects` snapshot at the first distorting draw — correct
      and one copy per frame, works because transparents are drawn last; (b) the
      previous frame's offscreen — zero cost, lags on camera moves; (c) an authored
      sphere map — fake, cheapest. A full scene pre-pass is the fallback if draw
      order interleaves opaque and transparent geometry.
- [ ] Window parallax: offset `bg_noon` UVs with camera motion so the street gains
      depth.
- [ ] Distortion glass / heat haze on yougan and koku_last: scrolling noise UV
      into the same snapshot.

### 8.4 Water

- [ ] Two scrolling layers + fresnel ramp + reflection from 8.3, replacing the
      `umi` frames per stage.
- [ ] Edge foam and caustics (masked additive quads) for turibasi, ruri_last,
      uturikomi00.

### 8.5 Floor reflections

- [ ] Mask-driven sheen: a companion `_s` specular/reflection mask per floor texture
      (`yuka_*`), so only wet/polished texels reflect.
- [ ] Masked previous-frame reflection (no extra pass), then evaluate a true planar
      pass: mirrored scene into a half-res RT with `SetClipPlane`, replayed through
      the draw hook, sampled projectively by `yuka_*` draws. Costly; scope to the
      shop floor only.
- [ ] Puddle/wet-floor masks for city and dungeon floors.

### 8.6 Decor-keyed variants

- [ ] Resolve dependent assets from the chosen shop decor — the loader already sees
      `xfile/wall/kabe_*`, `xfile/floor/yuka_*` and `xfile/jutan/*`, so a rule such
      as `shop_window@wall=kabe_jya,floor=yuka_jya,rug=shop_jutan_jya` can match
      curtains/pillars/window art to the chosen set, with a plain fallback.
- [ ] Per-decor tint fallback when no variant art exists.

### 8.7 Grass and particles (geometry injection, not just shaders)

- [ ] Append quads/draws when a map loads: planar grass in mori_dun/city, leaves,
      rain, dust motes; stage `windlerf`/`windfire` drives the sway phase.
- [ ] Alpha-tested cards with a VS wind curve; keep the retail depth/alpha state.

### Authoring

- [ ] Shader + parameters named by the override manifest beside the `.glb`/texture,
      so a mod ships art and effect together.

Risk: retail's stream layout and state changes are shared with fixed-function draws;
shader bindings must be scoped to the effect draw and restored afterwards. Mid-hooks
are byte-pinned to 1.108, and the shop's `MODULATE2X`/light constants must be
reproduced exactly or the scene shifts brightness.

---

## Verification status

**Verified in-game** (retail 1.108): windowed 1280×720 and borderless 1920×1080
(2D scale 2.25, 240 px bars), the Day 45 shop, title screen, town map, guild room and
guild board, dungeon pause/echo, the pause Encyclopedia page and the pause Items page,
texture replacement in every format, sprite atlas with a new left-facing idle, and a
Blender-round-tripped `shop_2nd.glb`.

**Confirmed by manual capture only:** the pause page timing (wide on the tab strip,
retail-composed once a book opens). The replay harness drifts at the pause transition,
so those states are judged from F10 screenshots, not automated runs.

**Not verified:** 21:9; a dungeon prop as a `.glb` replacement; fullscreen alt-tab
device loss (blocked `Reset` while the game's RT textures are live); animated models;
shader pack beyond `grayscale`.

**Release:** tag `v1.0.0` at `837964d`; assets `d3d8.dll` and `recemoddar2.ini` on the
GitHub release. The tree is standalone (its own `src/`, `tests/`, `overrides/`).

---

## Packaging notes

- This repo ships `tools/formdata_patch.py` only. The generators referenced above
  (`chr_unpack.py`, `xfile_to_gltf.py`, `xfile_export.py`, `archive.py`, `lzss.py`,
  `d3d8_state.py`, `d3d8log/`) live in the separate `recettear-re` project.
- `overrides/chr/*.json` is generated retail geometry, committed so a manifest can
  inherit frames without running the generator.
- `mods/` is user content: it is not part of the repo, and a missing override is a
  normal (cached) negative lookup, so add files before launching.
- `tests/` builds its own exes (`smoketest`, `loader_test`, `atlas_test`,
  `hudini_test`) and drives the game through `run_in_game.ps1`; captured frames and
  replays are workspace-local.

---

## Non-goals (explicitly out of scope)

- Reimplementing retail on D3D11 (that is `recettear-re`, a separate product).
- Porting RE's PBR / shadow maps / SSR — they need the full re-engineered renderer.
- OpenUSD support.
- Full FancyScreenPatch feature parity (wrappers, Special K, etc.); HUD layout is
  solved with data rules instead.
- Changing retail collision/physics.
- Rewriting `formdata.bin` or repacking the archive (all extensions happen in memory).

---

## Reuse map (from `recettear-re`)

| Need | Source |
|---|---|
| D3D8 proxy + in-place vtable hooks | `recettear-re/tools/d3d8log/d3d8log.c` |
| Retail render state per draw | `d3d8log` captures + `recettear-re/tools/d3d8_state.py` |
| glTF parser | `recettear-re/src/graphics/model.cpp` (`LoadFromGltf`) |
| `.x` → glTF/JSON | `recettear-re/tools/xfile_export.py`, `recettear-re/tools/xfile_to_gltf.py` |
| Archive/LZSS/CRC | `recettear-re/src/data/archives.*`, `tools/archive.py`, `tools/lzss.py` |
| Sprite `.idx` + atlas | `recettear-re/tools/chr_unpack.py`, `recettear-re/src/graphics/chr_atlas.*` |
| Function/address map | `recettear-re/docs/functions.md`, `docs/architecture.md`, `docs/ui-layout.md` |
| Format reference | `recettear-re/docs/formats.md` |

---

## Main risks

1. **Identifying which model is drawn** at the device level — mitigated by tagging in
   `Load3D` and patching `DrawSubset`; still sensitive to a new exe build.
2. **D3D8→D3D9 fidelity** — fixed-function edge cases (fog, `MODULATE2X`, alpha test).
   Mitigated by passthrough-first and capture comparison.
3. **Animated `.x` models** — explicitly deferred; replacement is static-only.
4. **Exe version drift** — pin to retail 1.108 (SHA-256
   `19691ebc…ac50`) and fail safe if the hash differs.
5. **Mid-hook fragility** — the title/fade hooks are byte-pinned to 1.108; a moved code
   site needs `EnableMidHooks=0` and a new address.
6. **HUD rule maintenance** — shared sheets mean one `@rect` can catch another screen's
   element; `mode` scopes, `path` filters and `w` floors exist for that, and new screens
   should be verified before adding broad rules.
