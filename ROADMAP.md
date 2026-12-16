# Single-DLL Recettear mod — roadmap

Goal: replace the Recemoddar + FancyScreenPatch + dxwrapper/dgVoodoo stack with **one
drop-in `d3d8.dll`** that does its own DLL proxying and runtime patching.

Legend: `[ ]` todo · `[~]` in progress · `[x]` done · `[!]` blocked

Status: **Phase 1 complete**, **Phase 2 complete**, **Phase 3 complete** (`build.bat`
builds `d3d8.dll`; proxy loads the real DLL, hooks `CreateDevice`, patches 25 device
slots + typed `Reset`/`CreateTexture` hooks, forwards through the thunks, and controls
presentation). Verified in-game: windowed/borderless sizing, a 4:3 offscreen target with
pillarbox, `Aspect=stretch`, per-draw 2D/3D filtering with texture-class splits
(sprites/items/mesh), and a grayscale post-process shader
all work on the Day 45 shop (real 3D, indexed draws). Texture replacement works for
PNG/TGA/BMP/DDS (incl. DXT) with the engine image struct untouched, the pause/echo
render targets are left native so the dungeon pause screen renders correctly, and a
game-driven device `Reset` rebuilds the offscreen with overrides still bound afterwards.
Pixel-level comparison against vanilla and true widescreen UI are still todo.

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
Implemented in this repo - see `README.md`.

- [x] Create the new project/repo (or new folder in this repo) with x86/Debug+Release.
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

## Phase 2 — Presentation & shaders (complete)

Implemented in `src/presentation.cpp` / `src/d3d8_min.h` — see `README.md`.

- [x] Windowed / borderless-windowed / fullscreen; intercept `CreateDevice` backbuffer
      size and window style/procedure (`Mode=windowed|borderless|game`, client-size
      correction, centring).
- [x] Arbitrary resolution via a **4:3 offscreen render target** blitted centred with
      letterbox/pillarbox (`Aspect=game`) or stretched (`Aspect=stretch`); engine
      `width/height` globals written to `0x5CBC04/08`. `Aspect=game` preserves retail's
      4:3 framing; **true widescreen UI/scene expansion** is deferred (needs the `0x519338`
      constant + `UI_UV_Layout` work in Phase 6).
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
      verified in 3D; FXAA / sharpening / scaling / CRT are later.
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
      the fixed-function `0x152` stream matches retail.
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

Notes: retail contains 53 subsets for the Day 45 shop (one per `.x` material-list
entry), not 22 unique materials, so the default `IndexMode=primitive` maps glTF
primitive order to `DrawSubset` index. Retail keeps authored winding for mirrored
frames, so the loader must not reverse indices. The replacement is authored in
`.x` space by `xfile_to_gltf.py`; `TwoSided=1` is available for assets whose
winding differs. Exporting from Blender with `Materials` disabled collapses each
multi-material object to one primitive, loses 6 subsets and shifts the mapping;
the loader logs a warning for that.

**Acceptance:** `shop_1st.glb` (and one dungeon prop) render in place of the `.x`; collision and movement
unchanged; toggle back to the original at runtime. — **Met for `shop_2nd.glb`**
(the Day 45 shop), including a Blender-edited re-export; a dungeon prop is still
untested.

---

## Phase 5 — Sprite / animation `.idx` extension

Use RE's solved format instead of reading the packed original at runtime.

- [ ] Port the `.idx` parser (`0x479F78` layout) and sheet loader (`0x473070`) knowledge.
- [ ] Load `formdata.bin` tables and the 32×32 tile packing (68 slots).
- [ ] Consume the `chr_unpack.py` atlas + JSON manifest format.
- [ ] Append extra animation frames from loose PNGs via the manifest.
- [ ] Rebuild the in-memory sheet / frame list without depending on the original pack.
- [ ] Validate frame timing and anchor (frame cell, not crop — see RE notes).

**Acceptance:** a character with added frames animates correctly in-game.

---

## Phase 6 — FancyScreenPatch HUD/layout port

- [ ] Extract FSP's HUD coordinate table (115 `Hijack` sites / ~279 blocks) into data.
- [ ] Apply the HUD-width and per-widget rects at runtime.
- [ ] Verify the pause/blur and save-slot cases FSP documents as glitches.
- [ ] Port float interpolation / camera smoothing only if still wanted.

**Acceptance:** widescreen HUD matches FSP output at 16:9 and 21:9.

---

## Phase 7 — Optional

- [ ] Mouse camera/control mapping (re-attach RE's mapping to retail input globals).
- [ ] Animated/skinned model replacement (needs glTF skinning driven by `.x` animation).
- [ ] In-game settings menu for the mod.
- [ ] Installer/uninstaller.

---

## Non-goals (explicitly out of scope)

- Reimplementing retail on D3D11 (that is `recettear-re`, a separate product).
- Porting RE's PBR / shadow maps / SSR — they need the full re-engineered renderer.
- OpenUSD support.
- Full FancyScreenPatch feature parity (wrappers, Special K, etc.).
- Changing retail collision/physics.

---

## Reuse map (from `recettear-re`)

| Need | Source |
|---|---|
| D3D8 proxy + in-place vtable hooks | `tools/d3d8log/d3d8log.c` |
| Retail render state per draw | `d3d8log` captures + `tools/d3d8_state.py` |
| glTF parser | `src/graphics/model.cpp` (`LoadFromGltf`) |
| `.x` → glTF/JSON | `tools/xfile_export.py`, `tools/xfile_to_gltf.py` |
| Archive/LZSS/CRC | `src/data/archives.*`, `tools/archive.py`, `tools/lzss.py` |
| Sprite `.idx` + atlas | `tools/chr_unpack.py`, `src/graphics/chr_atlas.*` |
| Function/address map | `docs/functions.md`, `docs/architecture.md`, `docs/ui-layout.md` |
| Format reference | `docs/formats.md` |

---

## Main risks

1. **Identifying which model is drawn** at the device level (Phase 4) — needs careful
   tagging, but RE's maps make it tractable.
2. **D3D8→D3D9 fidelity** — fixed-function edge cases (fog, `MODULATE2X`, alpha test).
   Mitigate by starting with passthrough and comparing captures.
3. **Animated `.x` models** — explicitly deferred; keep Phase 4 static-only.
4. **Exe version drift** — pin to retail 1.108 (SHA-256
   `19691ebc…ac50`) and fail safe if the hash differs.
