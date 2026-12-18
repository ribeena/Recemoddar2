# Recemoddar2 - Phases 1-6

The v2 single-DLL replacement for the Recemoddar + FancyScreenPatch + dxwrapper
stack. It ships as **`d3d8.dll`**, sits beside `recettear.exe`, loads the real
system `d3d8.dll` by full path, and patches the live `IDirect3D8` /
`IDirect3DDevice8` vtables in place.

See [`ROADMAP.md`](ROADMAP.md) for the full plan. This project covers Phase 1
(**proxy + telemetry**), Phase 2 (**presentation**: window/resolution control, a
4:3 offscreen render target with letterbox/pillarbox, filtering overrides, a
post-process pixel shader), Phase 3 (**texture pipeline**: device-layer
replacement textures without touching the engine image struct, green-colorkey
parity with retail BMPs, and native ownership of the game's pause/echo render
targets), Phase 4 (**static scene meshes**: draw a `.glb`/`.obj` in place of
a `.x` while the original `.x` stays loaded for collision and floor data),
Phase 5 (**sprite atlases**: manifest-driven frames, new animation ids and an
in-memory `.idx` table), and Phase 6 (**widescreen HUD**: `Aspect=wide` plus the
data-driven `[HUD]` anchoring rules).

## Build

Requires Visual Studio 2022 with the C++ x86 toolset.

```bat
build.bat Release
```

Output: `bin\Release\d3d8.dll`.

## Install (Phase 1)

1. Build the DLL.
2. Copy `bin\Release\d3d8.dll` and `recemoddar2.ini` next to `recettear.exe`.
3. Launch the game. A log is written to `recemoddar2.log` beside the exe.

Do **not** keep the old dxwrapper / dgVoodoo `LoadCustomDllPath` setup in the
same folder: this DLL replaces that layer. To isolate a problem, set
`EnableDeviceHooks=0` in `recemoddar2.ini` and the DLL becomes a pure
pass-through proxy.

## What Phase 2 proves

- **Window control:** `Mode=windowed|borderless|game` re-creates the device as a
  windowed backbuffer of the requested size, corrects the client area, and
  centres it. `Mode=game` is pure pass-through.
- **4:3 presentation:** the game renders into an offscreen 4:3 target (e.g.
  960×720 for a 1280×720 window), then the proxy blits it centred with
  letterbox/pillarbox bars (`BarsColor`). `Aspect=stretch` scales it to fill the
  whole backbuffer instead.
- **Game-size globals:** `WriteGameSize` sets the engine's `width/height` at
  `0x5CBC04/08`, so the UI layout and projection match the render target.
- **Filtering:** per-draw `SetTextureStageState` overrides for stage 0, split by
  FVF into 2D (`XYZRHW`) and 3D draws (`Mode2D`/`Mode3D` = `point|linear|aniso`,
  `MaxAnisotropy`). 3D draws are further split by texture class from the asset
  path: `ModeSprites` (character/customer billboards from `bmp/chr`, `bmp/en`),
  `ModeItems` (`bmp/item` billboards) and `ModeMesh` (`xfile`/`xfile2` model
  textures). A blank class follows `Mode3D`; screen-space draws always use
  `Mode2D`. The class split is derived from `LoadImage`, so it requires
  `[Textures] Enable=1`; with the loader hooks off, everything uses
  `Mode2D`/`Mode3D`.
- **Post-process:** a `ps_1_1` grayscale shader runs in the blit, with
  `Effect=none|grayscale` and `Strength` (0 = off, 1 = full).
- **Timing:** `VSync` (uses `D3DSWAPEFFECT_COPY_VSYNC`) and `FPSCap`.
- **Capture:** `CaptureFrame` writes one BMP of the backbuffer for tests.
- **Window menu:** the game's window class attaches a `File` menu bar that draws
  across the top of a windowed/borderless presentation. `MenuBar=alt` detaches it
  and re-attaches it only while Alt is held (`hide`/`show` also available).
- **Device loss:** at frame start the proxy calls `TestCooperativeLevel` and, if
  the device is resettable, `Reset`s it and rebuilds the offscreen. The game's
  own render-target textures stay `RENDERTARGET`/`DEFAULT` because the dungeon
  pause/echo effect really renders into them (downgrading them made the pause
  screen black). A reset is therefore only safe when the game has released them
  first, which its own device-loss path does (release at `0x474E7A`, `Reset`,
  recreate at `0x472F5D`); our post-`Reset` hook then rebuilds the offscreen.
  Forcing `TestResetAt` mid-session while those textures are alive is expected to
  report a blocked `Reset` — that is a test-only limitation, not a device-loss
  path. `Mode=windowed|borderless` also avoids the common fullscreen alt-tab loss.

Verified in the Day 45 shop (real 3D, `indexed` draws flowing): 4:3 pillarbox,
`Aspect=stretch` fill, grayscale in 3D, and filtering, **proven at the device
layer** by the per-class first-draw log:

| class | config | first draw |
|---|---|---|
| 2D (`XYZRHW`) | `point` | mag=1 min=1 mip=0 |
| 3D other | `linear` | mag=2 min=2 mip=2 |
| sprite (`bmp/chr`, `bmp/en`) | `point` | mag=1 min=1 mip=0 |
| item (`bmp/item`) | `point` | mag=1 min=1 mip=0 |
| mesh (`xfile`, `xfile2`) | `aniso` | mag=3 min=3 mip=2 aniso=8 |

(The shop animates, so screenshot A/B is noisy; the logged constants are the
reliable proof that each override reaches its draw path.) `Mode=game` presented
1,200 frames in pass-through.

### Widescreen (`Aspect=wide`)

`Aspect=wide` renders the 3D scene at the full backbuffer aspect and lets the
engine widen the projection, while the 640×480 2D layout keeps its retail
vertical scale and starts out centred over the scene:

- the aspect float at `0x519338` is written to `render_width / render_height`,
  so the projection builder sees 16:9/21:9 instead of `1.3333333`;
- the backbuffer is the offscreen (no 4:3 round trip), so the blit is 1:1;
- the finished 2D vertices are rewritten at the device seam
  (`DrawPrimitiveUP`, slot 72). The engine has already multiplied every 2D
  vertex by `render_width / 640` on **both** axes, so that one place sees a
  coherent 4:3 layer however it was built — `Flush2D` batches, glyph runs and
  the direct rotated-sprite drawer (clock wheel/hand) alike. Without this a wide
  frame would show a 1280×960 2D layer.

The mapping is `x' = x / widthScale * scaleX + shift` and
`y' = y / widthScale * scaleY + offsetY`, with `widthScale = renderW / 640`.
Normally `scale`/`offset` are the centred 4:3 canvas (`heightScale = renderH /
480`, offset `barPixels`); a `[HUD]` rule can replace them for one batch.

### HUD anchoring (`[HUD]`)

The 640×480 2D layer is centred by default, so corner HUD items sit at the edge
of that canvas rather than the real screen edge. `[HUD]` pulls individual
**flush batches** outward or stretches them across the frame, without touching
the engine's own layout constants:

```ini
[HUD]
; <asset path substring>   = left | right | centre | fill | bars | expand |
;                           expand-pillar | spread <factor> | widen <units> |
;                           <design units>
; @x0,y0,x1,y1             = left | right | centre | fill | bars | expand |
;                           expand-pillar | spread <factor> | widen <units> |
;                           <design units>
; either key may carry a width floor: ... w<design units>
; an @rect key may add a sheet filter: ... path <substring>[,<substring>]
; any value may carry a screen scope:  ... mode 6   |   ... mode 2,7,9
worldmap_             = expand-pillar     ; town map, all time-of-day atlases
boukenguild_bg        = expand-pillar     ; guild room: fill, leave the UI alone
bmp/ivent/bg_         = expand-pillar     ; event/market art beyond the 4:3 crop
bmp/system.bmp        = fill              ; cinematic bars span the full width
@0,0,260,120          = left 12 mode 1,6,8,11 ; day clock + pix counter
@0,0,390,480 path pause_endless,item_win = left 0 mode 2,7,9
@390,0,640,480 path pause_endless       = right 0 mode 2,7,9  ; pause right half
```

`mode` takes the engine's screen-mode number (0 title, 1 dungeon, 5 dialogue,
6 shop, 8 town map, 9 pause/report, 11 guild board, …) and goes on the **value**,
after the anchor. A rule without a scope applies on every screen; a scoped rule
is skipped elsewhere, so a shop-only anchor can share a rect with the pause HUD
without moving it.

The shop's bottom-left level bar has a default `@rect` rule bounded in x. The
bottom-right gold display has none: it shares its band with the item window's
"Purchase Price" / "Number possessed" labels, and a loose rect would tear them
apart. Bounding x keeps the rule on the narrow left cluster and clears that
text.

- The town map is spelled `worldmap_nomal.bmp` (one `a`) in the retail data.
  Override files have to mirror that stem exactly (`mods/bmp/worldmap_nomal.png`);
  a file called `worldmap_normal.png` is never requested and is silently ignored.
  Negative lookups are cached for the process, so add the file before starting
  the game.
- **Path keys** match the asset path `LoadImage` saw (`bmp\item_win.tga`), so
  they are stable across screens that share a sheet.
- **`@rect` keys** match when the batch's *centre* is inside the 640×480 design
  rect. The retail HUD draws most of its pieces from one shared sheet
  (`bmp\item_win.tga`), so rects are the practical key for it.
- **`w<number>`** on either key rejects batches narrower than that many design
  units. It separates a full-width letterbox bar from a small sprite that
  happens to sit in the same strip, and it keeps small art crossing a HUD
  rect out of the move (the shipped level/XP rule uses `w40`, while single
  glyphs are about 10 units wide and the adventurer-select list icons 32).
  (`>=` is not usable: the ini parser splits
  key and value at the first `=`.)
- `left` / `right` pull a batch to the real screen edge. For a path key that is
  the batch's own edge; for an `@rect` key the **rect's** edge is aligned, so
  every piece of a HUD cluster keeps its relative position (put the rect's left
  edge on the cluster's leftmost art). `centre` keeps the centred default (use
  it to exempt a path from a broader rule); a number is a nudge in design units.
- `fill` ignores the centring shift and stretches the batch's design width
  across `renderW`, keeping the vertical scale. Art authored at 16:9 (a mod's
  replacement background, event bars) fills the frame instead of leaving the
  game's clear colour in the side bars.
- In wide mode the game's own frame clear is repainted with `BarsColor`, so a
  screen that only covers the centred 4:3 canvas (the market backdrop, for
  example) gets black sides rather than the engine's bright clear colour. Clears
  of the game's own render targets (pause/echo) are left alone.
- `bars` shows a full-screen UI backdrop **pillarboxed in the 4:3 canvas**: the
  layer keeps retail's uniform mapping, so the HUD, map labels and markers
  drawn over it are neither moved nor stretched. A wider texture must not widen
  the layer (the town map's day clock and labels went wide before this). The
  backdrop alone is fitted to that canvas: a full-image replacement is cropped
  to the largest centred 4:3 region and shown at its native aspect, while a
  retail atlas (or an exact 2x/4x enlargement) keeps the sub-rectangle the game
  sampled, so white padding never appears. Use it when you want the retail 4:3
  crop of a wide sheet - a plain 4:3 painting, or a sheet whose extra side is
  padding rather than art. On a `bars` frame the other placement rules are
  ignored, and `left` / `right` are measured from the canvas's own edge, so a
  HUD inset (the day/time clock's 12 units) stays inside the pillarbox. A HUD
  batch can be submitted before the background one, so the decision is carried
  into the next frame; a steady screen settles after one frame.
- `expand` is like `bars` but applies to **that batch only**: the backdrop is
  shown with the screen's height at its own shape, and the rest of the layer
  keeps retail's 4:3 layout, so characters and panels on top are neither moved
  nor stretched. A replacement always samples the whole image: the mod kits ship
  2x redraws that continue past the window the retail sheet was sampled through
  (a 2:1 painting against a 4:3 sample), and keeping that window is what used to
  pillarbox them. A retail texture (or an exact 2x/4x copy) is presented by the
  game as the batch's design rect, so it keeps the sampled window *and* that
  rect's shape - an unmodded install therefore looks exactly like retail, and an
  overlay drawn in design space (the town map's markers) stays on the art. Use
  it for a screen whose backdrop should fill the frame while its UI stays put
  *and* whose sides are already covered by another backdrop or the 3D scene (the
  guild board map over the guild room). Whatever the art does not cover is left
  alone, so whatever sits behind it shows through. When an `expand`ed
  backdrop is narrower than the frame (4:3 art on a wide screen), it is that
  art's edge that a `left` / `right` HUD rule insets from - the backdrop is the
  screen's 2D canvas, so the day/time clock stays on the art instead of
  landing off it.
- `expand-pillar` is `expand` with the uncovered sides painted `BarsColor`.
  Use it when nothing should show behind the art and the bars should be black
  (the town map, the guild room). It takes the same `<u>[,<v>]` crop.
- `expand <u>[,<v>]` names the share of the sheet that actually holds the
  artwork, for a **flat** backdrop packed into a corner of a bigger atlas. Name
  the fraction rather than a pixel size (`0.625`, or `0.625,0.9375` when the art
  also stops short vertically) so it selects the same artwork whether the mod
  ships the retail sheet or an exact 2x/4x copy of it. The guild board map needs
  it when its paper is redrawn larger than the retail window: the art sits on
  another backdrop, so `expand 0.725` (no pillars) shows the whole map without
  black sides.
- `path <substring>[,<substring>]` on an `@rect` key restricts the rect to those
  sheets. Shared layouts put unrelated screens in the same design band (the pause
  money/level cluster and the shop clock share the top-left rect), and a rect
  alone would also catch an element of a *different* sheet that belongs to that
  other screen.
- The pause **content pages** (the item list `0x4812E4`, the Encyclopedia grid
  `0x49F8B8`, equipment and the other book pages) ignore `[HUD]` rules entirely
  while open: they are drawn from the pause sheets, but their rows mix in item
  icons and per-glyph text batches with no asset path, so anchoring a plate moves
  the art away from its own labels. Each page keeps the retail 4:3 composition
  and every piece stays centred together, backdrop included; the status page -
  the wide pause layout the rules are for - is unaffected. Merely highlighting a
  book in the tab strip does not count, so the ordinary pause composition stays
  wide until the page is actually opened. The page is identified from the pause
  overlay's own page-kind table and its slide-in counter, so nothing is guessed
  from geometry.
- `spread <factor>` moves a batch away from the frame centre by `factor-1` times
  its own distance, without changing its size. It spends the wide screen's extra
  room on the *gaps* between things: market/haggle characters and windows end up
  further apart instead of huddled on the centred 4:3 canvas. `factor` is a
  multiplier (`1.2` = 20% further out), not a design-unit amount.
- `widen <units>` redraws a batch `<units>` wide in 640×480 design units,
  centred on the frame. Art wider than the 4:3 canvas (the dungeon floor map) is
  then shown whole instead of being cropped at the canvas edge.
- **Rules are evaluated per batch**, not per quad, so text runs and rotated
  sprites are never split. They are first-match-wins in file order.
- A batch that draws one of the game's own **render targets** (the dungeon
  pause/echo pass) has no asset path, so it is matched automatically: the
  640×480 design canvas is mapped onto the whole frame on both axes (the pass
  can submit extra off-screen quads in the same batch, so the batch's own bounds
  are not a reliable frame). That is what makes the echo backdrop cover a 16:9
  window instead of the centred 4:3 slice.
- A 2D batch drawn **into** one of those surfaces is an intermediate image, not
  the frame: the echo build-up, blur and snapshot passes run in the game's own
  coordinates and are sampled later by the composite that does reach the screen.
  Those batches are left untouched. Moving them is what made the echo appear
  displaced toward the top-left with the right and bottom empty: the snapshot
  itself was being re-laid-out, so the final composite sampled a cropped scene.
  The first few render-target batches are logged as `echo:` lines (LogLevel 1,
  tagged `screen` or `offscreen`) and the first multi-quad grid is dumped vertex
  by vertex, so the geometry is visible if a screen still looks off.

The sample rules ship active, so `Aspect=wide` anchors the shop HUD without
extra configuration.

### Mid-function hooks (`[Widescreen] EnableMidHooks`)

A few quads are built from locals the game has already fixed before the batch
reaches the device, and they carry no asset path a `[HUD]` rule could match: the
title-screen background (and its fade copy) and the event/cutscene fade
rectangle. Those are hooked at their call sites (`0x49c6fb`, `0x49c763`,
`0x46d7da`, `0x46ce66`) and rewritten so the quad covers the window.

The title backdrop also needs its **UVs** rewritten, not just its rectangle. The
game samples a 640x480 window (`v` 360..840) of a taller texture; widening that
to a 16:9 quad without touching the UVs stretches the painting 1.33x
horizontally. The hook crops the sampled band instead (640x360, centred), so one
texel stays one texel and the art keeps its proportions. At `Aspect=normal` the
crop is a no-op, so 4:3 stays pixel-identical to retail.

The hook mechanism (`mid_hook.cpp`) hooks `call rel32` sites only: it saves every
GP register and the flags, runs the handler with `ebp`/`esp`, restores, then
re-emits the call against the same absolute target. No length disassembler is
needed because every supported site is a single 5-byte call, and any other
instruction is refused at install time with a log line.

The layout hooks the v1 mod installed (guild portrait and price parchment,
market windows, pause menu items/title/calendar, start logo and copyright,
button-3 prompt) are deliberately **not** ported: they existed to undo v1's
stretch-to-fill layer, which scaled every sprite 2x horizontally against 1.5x
vertically. This mod centres a 4:3 canvas instead and fills wide art with
`bars`/`expand`, so those offsets would move art that is already in the right
place.

Two v1 hooks are not stretch compensation and are worth revisiting if a screen
looks wrong:

- the **dungeon floor-map window** (`0x45d617`), which v1 widened from the
  retail 640 to 750 design units and re-placed. Nothing is ported yet, so the
  map keeps its retail size; widening it means hanging the art into the side
  bars, so it is a composition decision, not a fix.
- the **price parchment** on the dungeon status screen (`0x45cf6b`), which v1
  enlarged to show more of the background art behind the price.

The two exceptions that are ported are the **adventurer-list overflow rows**
(`0x45cef1` and `0x45d175`). That code is not stretch compensation: the game draws more rows than
the parchment can show, and the extra one is visible just past the bottom edge
on the guild's Adventurer Selection screen. The hook only hides the rows that
would be off the panel (row ≥ 472 in the row backplate, y > 440 for the item
name) by pushing them 500 design units down; the spacing of the visible rows is
left alone.


To discover keys and rects, run once with `[Widescreen] LogLayout=800` (and
`LogFrom=600` to skip the title) and copy the `batch:` lines from the log. A
capture writes the same listing for the frame it wrote (`--- layout dump ---`),
so screenshots and log entries line up:

```
[1] batch: left   bmp/item_win.tga   tex=173C3310 n=6 raw=0,608..584,944 design=0.0,405.3..389.3,629.3 (+160 px)
```

`n` is the vertex count, `raw` the screen-pixel bounds as the engine drew them,
`design` the same bounds divided by `widthScale` (back into 640×480 units), and
`(+160 px)` the shift the rule applied. Screens whose text comes from font
atlases have no path; those batches log as `(no path)` and can only be matched
by `@rect`.

## What Phase 3 proves

Texture replacement at the **device layer**, with the engine's image struct
untouched — which is the direct fix for Recemoddar's `OUT_OF_MEMORY` /
heap-corruption failures.

- **The seam:** `LoadImage` (`0x47193C`, cdecl) is inline-hooked with a 9-byte
  prologue trampoline; the original still loads the retail texture exactly as
  before. `Texture_ReleaseGroup` (`0x471905`) is hooked so our replacements are
  freed at the same lifetime boundary. The struct
  `{ IDirect3DTexture8*, width, height, group }` is **never written**.
- **Substitution:** the retail texture pointer is mapped to our own MANAGED
  `IDirect3DTexture8`; `SetTexture` (slot 61) rewrites its argument under a
  critical section. Because `UI_UV_Layout` divides texel coords by the untouched
  original `width/height`, a uniformly scaled replacement lines up with **no UV
  scaling** (Recemoddar's `_2x`/`_4x` UV hack is unnecessary, and the struct
  never grows, so the old memory blow-up cannot happen).
- **Formats:** PNG/JPG/BMP via WIC, TGA (uncompressed + RLE), and DDS
  (uncompressed 24/32-bit and DXT1/3/5). Mismatched dimensions/formats are fine;
  the game keeps binding by the original pointer.
- **Green colorkey:** retail asks D3DX for `ColorKey=0xFF00FF00` on `.bmp`
  assets (`LoadImage` scans the first 256 bytes of the path for `.b`). Replacements
  for those assets get the same rule: exact `(0,255,0)` pixels become alpha 0
  after decode. DXT replacements cannot be keyed without a decode/re-encode, so
  the log asks for an uncompressed file or a PNG with alpha instead.
- **Lookup:** `mods\<asset path>` mirrors the retail tree. For
  `bmp\item_win.tga` the order is `item_win_4x.{dds,png,tga,bmp}`,
  `item_win_2x.*`, then `item_win.*` (same size, any format).
- **Lifetime:** overrides are released in `Texture_ReleaseGroup`, plus a
  present-time sweep for textures that leave the engine's slot table another way.
- **Render targets (3b):** the game creates `RENDERTARGET` + `DEFAULT`-pool
  textures (960×720, 1280×256) for the dungeon pause/echo effect. They are left
  exactly as requested, and their `SetRenderTarget` binds pass through untouched,
  so the effect renders into itself and is sampled correctly. Only binds of the
  real back buffer are redirected to our offscreen; the viewport override is
  skipped while one of the game's surfaces is bound. `Mode=game` stays exact
  passthrough.

Verified in the Day 45 shop: a 2× TGA override of `bmp\item_win.tga` and a DXT1
override of `bmp\system.bmp` both bind (log + magenta pixel count), and a DDS
override works. With the pause/echo render targets kept native, the pause menu
(mode 9) renders its blurred scene backdrop and panels over the 4:3 offscreen
instead of black, and the `item_win_2x.png` override is still visible inside it
(magenta samples at capture). The menu key is Escape, which the game handles as
a window message rather than DirectInput, so `dinput8inject` cannot replay it;
pause tests are manual.

## What Phase 4 proves

Static scene meshes can be swapped for modern geometry without touching the
engine's models, collision or floor data.

- **The seam:** `Load3D` (`0x472836`, cdecl `int Load3D(Model* out, char* path,
  int arg)`) is inline-hooked with its 9-byte prologue; the original runs
  unchanged, so the game still gets its `.x` mesh and everything derived from it
  (collision, camera bounds, floor height). Only the *draw* changes.
- **The draw:** every retail mesh shares one `ID3DXMesh` vtable. The proxy patches
  its `DrawSubset` slot (`+0xC`) in place once, and forwards for every mesh that
  has no replacement. A replaced mesh draws its own geometry with the material,
  texture and render state the game bound for that subset.
- **Subset mapping:** retail builds one `DrawSubset` per entry in each mesh's
  `MeshMaterialList`, **in declaration order** (53 in the Day 45 shop, not 22
  unique materials). That order is *not* ascending global-material order: in
  `shop_2nd.x`, `Box03` declares `yuka_ita`, `kabe_nomal`, `shop_window`,
  `shop_hasira`, so the floor is subset 1 and the wall is subset 2 even though
  their global material indices are 16 and 17. `tools/xfile_to_gltf.py` emits
  primitives in that order, one glTF primitive per entry, so
  `[Models] IndexMode=primitive` (default) maps part *i* to `DrawSubset(i)`.
  A Blender import/export keeps the object names, the per-object primitive
  order and the material-slot order, so the positional mapping still lines up
  after a round-trip. Assets from the converter also carry the exact subset
  index in `extras`, which wins when Blender preserves custom properties; the
  positional mapping is what makes it work when they are dropped.
- **Coordinate space:** glTF is right-handed; retail's `.x` vertex buffer is
  left-handed (and includes the scene's `Frame_World` z-flip). The loader negates
  Z on positions and normals, which makes the replacement bounds match the
  retail mesh exactly. A Blender export with **`+Y Up` disabled** holds the
  retail model rotated -90 degrees about X; `[Models] Axis=auto` (default)
  detects that by comparing the replacement bounds with the retail mesh and
  un-rotates it. `y-up`/`z-up` force one interpretation. Retail keeps the
  authored triangle winding even for mirrored (negative-determinant) frames, so
  the loader does **not** reverse indices; doing so culls the window, shelves and
  outside backdrop.
- **Buffers:** managed vertex/index buffers (created through the real device
  slots) survive `Reset`, with a `DrawIndexedPrimitiveUP` fallback if creation
  fails. The FVF is `0x152` (XYZ, normal, one UV set, diffuse), stride 36.
- **Partial assets:** subsets the replacement omits follow
  `[Models] MissingSubsets=skip|original` (skip = full replacement, original =
  draw the retail subset).
- **Skipping or animating a material (`SkipMaterials`, `AnimateMaterials`):**
  both take a comma-separated, case-insensitive list of material names.
  Dungeon water is the case they exist for. A converted `.x` carries the retail
  `mizu` plane; the engine animates that surface from the stage's
  `waterfile:` series (`bmp/umi/umi_00000..29`), which a replacement plane
  textured with the static `water.bmp` covers up.
  - `SkipMaterials=mizu` never draws the replacement material. The engine's own
    animated water shows, and the replacement contributes only the geometry
    around it — right when the retail water footprint still matches the map.
  - `AnimateMaterials=mizu` keeps the replacement plane and binds the engine's
    **live water frames** to it, so the mod's own water geometry animates even
    where the engine does not draw water. Frames come from the same numbered
    series (retail art, or an authored `*.sequence.json` sheet);
    `AnimateFPS` (default 20) sets the rate, and `AnimateSequence` (a
    lower-case substring of the asset pattern, e.g. `umi`) picks the sequence
    when more than one is loaded. `SkipMaterials` wins if a name is in both.
- **Added geometry:** primitives past the retail subset count (a new object in
  Blender, or an explicit subset index that does not exist in the retail mesh)
  are drawn once, at the last retail subset, with their own material. Before
  this they were silently dropped, which made "replace the room *and* add a
  counter" impossible without splitting the model. Retail parts still map
  positionally, so an unedited export behaves exactly as before.
- **Material names are the flexible channel.** Names survive Blender
  round-trips (unlike `extras`), so the loader treats them as author intent:
  - `*flooring`, `*walls`, `*ceiling`, `*exterior`: the texture the game is
    *currently* using for that category. This is the player's chosen
    floor/wallpaper, and it follows a time-of-day change, without the mod
    shipping a texture.
  - `*subsetN`: the live texture bound for retail subset `N`.
  - `wood.bmp`, `textures/wood.png`: that image — packed in the `.glb`, found
    next to it, or an already-loaded retail texture with the same file name.
  - a converter name (`Material__…`, `xof_default`, `nohit`): inherit the
    game's texture for the subset. This is why the retail room keeps following
    the player's customisation with no extra work; rename the material only
    when you want to override a specific part.
- **Packed images are the default, but optional.** `[Models] UseEmbeddedTextures=0`
  treats images packed into the `.glb` as absent and resolves each material
  from a file next to the `.glb` instead (using the image's original name),
  then an already-loaded retail texture, then the live subset texture. This is
  the "geometry only" mode: the `.glb` never ships art, the game's own
  textures (and Phase 3 overrides) keep applying, and a Blender export does
  not grow by every source image. Caveat: in a dungeon there is no live subset
  texture and the retail `.bmp` files are not tracked, so the images must be
  shipped next to the `.glb` — otherwise those subsets inherit stale state.
- **Lookup:** `mods\xfile\shop\shop_2nd.x` is replaced by
  `mods\xfile\shop\shop_2nd.glb`, `.gltf` or `.obj`, in that order.
- **Debug:** `[Models] Debug=1` logs each `Load3D`, the mesh pointer, FVF, subset
  count, the retail vs replacement bounds, and — with `loader_test.exe <file.glb>`
  — the per-part mapping including which image (packed, URI) each material uses.
  `TwoSided=1` disables culling for replacement draws (for assets whose winding
  differs); `ToggleKey` toggles the feature at runtime.

Verified in the Day 45 shop with `shop_2nd.glb` converted from the retail
`shop_2nd.x`: the room, furniture, rug, window/outside view and door render in the
same place as retail, the player and customers move and collide normally, and the
replacement is only active while a replacement file exists. The window backdrop
and floor/wall textures are engine-supplied and follow the game's own
customisation/time-of-day swaps; because the replacement is drawn with whatever
texture the game binds for that subset, Phase 3 overrides of those textures apply
to the replacement too. Runtime `ToggleKey` hand-back to the original `.x` was
also verified in the same scene, as were added geometry and material names: an
extra floor primitive named `*walls` renders with the live wallpaper, and one
named after a packed image renders that image.

**Furniture works the same way.** Anything loaded through `Load3D` can be
replaced, not just the room: in the shop that is `xfile\table\shop_table01.x`,
`shop_shokutaku01/02.x`, `xfile\jutan\shop_jutan(.tora).x` and the
`xfile\jihanki\*.x` vending machines (2, 4, 3, 1, 1, 3-5 subsets respectively).
`tools/xfile_to_gltf.py` converts them and the replacement maps one primitive
per retail subset exactly as before. Verified by retexturing every table and rug
model to a packed checker image: the tables, counters and rug all switched to
the checker while the rest of the room kept its textures. Smaller models are
also where the material-name layer matters most — rename one of a vending
machine's subsets to `*flooring` and it follows the player's floor, name it
`shop_screen.bmp` and it picks up that image. A whole new table can be added to
such a model as extra primitives; they draw with the model on its last subset.

Note that some retail `.x` files (for example `jutan\shop_jutan.x`) contain `//`
comments in the middle of data blocks, which the converter now skips; before
that fix those files failed to parse. Every `.x` under `original\xfile` (229
files) now loads.

**Loaded is not the same as drawn.** The shop preloads every furniture variant
for all shop levels and draws only the active set. In the Day 45 shop the drawn
models are `shop_2nd`, `table\shop_shokutaku01`, `table\shop_shokutaku02`,
`jutan\shop_jutan`, `jihanki\shop_jihanki02` and `sougen\heigen_sora`;
`table\shop_table01/02`, `jutan\shop_jutan_tora` and the other `jihanki`
variants are loaded but never drawn there, so editing them has no visible
effect at that level. Use `[Models] Debug=1` and look for `DrawSubset` lines for
the model you are replacing; a replacement that never logs `drawing replacement`
is simply not on screen.

**Dungeon textures stay with the model.** The dungeon `.x` images are loaded
outside the tracked texture registry, so nothing is "live" for a replaced
subset to inherit — the converter-generated material names would otherwise fall
back to whatever texture happened to be bound last (the single-texture symptom
on a trimmed `uturikomi01.glb`). A converter name now keeps the live subset
texture only while one is genuinely bound (shop floor/wallpaper, time-of-day
backdrop) and otherwise draws the image the replacement ships — a Blender
round-trip packs the original images, so a trimmed dungeon room keeps its own
renga_kabe / renga_hasira / dun_kuro surfaces.

A shop exported from Blender (Khronos glTF I/O) after editing the converted
`.glb` renders the same room. **Start from a `.glb` produced by the current
`tools/xfile_to_gltf.py`**: older converter output sorted each object's
primitives by global material index, which shifted `DrawSubset` after any
multi-material object (the floor and wall in `Box03`). Re-importing the fixed
file gives Blender the right primitive/material order, and a subsequent export
keeps it. The glTF only has to keep:

- **Materials enabled.** With the exporter's `Materials` option off, Blender
  writes a single primitive for each multi-material object, so the shop loses 6
  of its 53 subsets and the positional mapping shifts. The loader warns about
  this (`N primitives but the retail mesh has M subsets`).
- **A consistent axis setting.** `+Y Up` on (the default) needs nothing;
  `Axis=auto` also accepts an export with it off.
- **16-bit or 32-bit indices.** Blender writes `UNSIGNED_SHORT` indices where the
  converter writes `UNSIGNED_INT`; both are read as integers (they must not be
  normalised like colour bytes, or every triangle collapses to index 0).
  Likewise `COLOR_0` may be float `VEC4` or `VEC3`, or normalised packed bytes.
- **Material names.** Blender preserves them and the loader uses them for
  authoring decisions (see the material-name list above). `extras` are not
  needed: subset mapping is positional, and any object order Blender preserves
  is the order the loader uses. New objects can be appended without disturbing
  the retail parts.

## What Phase 1 proves

- The game's one `d3d8.dll` import can be proxied from the game folder.
- The real DLL is loaded from `System32`/`SysWOW64` by absolute path.
- `IDirect3D8::CreateDevice` is hooked, and the returned device vtable is
  patched in place (26 slots).
- Calls reach the original through arity-agnostic `pushad`/`popad`/`jmp`
  thunks, so a wrong slot guess can only mislabel a log line.
- The retail game itself runs through the proxy: 600+ frames presented, all
  draws/textures/state changes flowing through the hooks, no crash.

## Smoke test

A 32-bit test creates a hidden window, a real D3D8 device, and issues
`BeginScene`/`Clear`/`EndScene`/`Present` through the hooked vtable:

```bat
tests\build_smoketest.bat
tests\smoketest.exe bin\Release\d3d8.dll
```

Expected: `CreateDevice -> hr=0x00000000`, then `device released`, exit code 0,
and a log containing `device vtable patched: 25/25 thunks + Reset + CreateTexture`
and a `Clear` line.

## Loader test

`tests/loader_test.cpp` builds a tiny `.glb` in the Blender style (TRS node, two
primitives, `UNSIGNED_SHORT` indices, both packed-byte and float `COLOR_0`) and
checks the parsed vertices, indices and colours. It guards the encodings that
differ between `xfile_to_gltf.py` and a Blender export:

```bat
tests\build_loader_test.bat
tests\loader_test.exe
```

Expected: `loader test passed`, exit code 0.

Pass a file to inspect a real asset instead of running the checks — same parser
the runtime uses, printing bounds and the primitive-to-subset mapping:

```bat
tests\loader_test.exe ..\somewhere\shop_2nd.glb
```

## In-game test

`tests/run_in_game.ps1` builds a **disposable clean copy** of the retail install and
runs it with only this proxy installed:

- hardlinks `bgm/`, `bin/`, `ef/`, `xfile/`, `xfile2/`, `manual/` (same volume, so no
  multi-GB copy),
- copies the small top-level files, including `recettear.exe`,
- excludes `dxwrapper`, `dgVoodoo`, `ReShade`, SpecialK (`dinput8.dll`) and
  `Recemoddar.dll`, so the run is not confounded,
- installs `bin\Release\d3d8.dll` plus a `LogLevel=2` test ini,
- launches the game, waits for the first frame summary, then stops it.

```powershell
powershell -ExecutionPolicy Bypass -File tests\run_in_game.ps1
# prepare only, launch yourself:
powershell -ExecutionPolicy Bypass -File tests\run_in_game.ps1 -NoLaunch
```

### Driving menus without guessing

The game reads DirectInput and ignores window messages, so the harness can use
the `dinput8inject` proxy from `recettear-re` (a `dinput8.dll`). Two ways to send
keys:

- **Scripted:** `-KeyScript "5:2C;f300:50"` presses DIK `0x2C` at 5 s and at
  present-frame 300 (`f` prefix = stable across machines).
- **Record/replay (preferred for long routes):** `-Record path.txt` logs the real
  scan-code edges you press (with millisecond timestamps) while you play; then
  `-Replay path.txt` plays that exact timeline back. A recorded route to the Day 45
  shop lives in `tests/replays/shop.txt` (`Z, Z, Right, Left`).

```powershell
# record a route by hand (keep the window focused; quit when done)
powershell -ExecutionPolicy Bypass -File tests\run_in_game.ps1 -Mode windowed `
  -Record tests\replays\shop.txt -Seconds 300
# replay it with the shipped [HUD] rules and screenshot frame 1200
powershell -ExecutionPolicy Bypass -File tests\run_in_game.ps1 -Mode windowed `
  -HudIni recemoddar2.ini -CaptureFrame 1200 -Replay tests\replays\shop.txt
```

Recording only captures what the *driver* reports, which is the raw keyboard of
the foreground window. The harness re-asserts focus every few seconds and says so
in its output; if the log stays empty the window never had focus. Because a long
route can drift (load times differ), **press F10 on any screen worth keeping**
while recording: the harness sees the key in the edge log, drops a
`capture.now` trigger, and the proxy writes `recemoddar2_capture_hot<N>.bmp` for
the frame on screen. That is the reliable way to grab an exact screen without
replaying to it.

For a one-off tour, double-click **`tests\record_play.bat`**. It asks for a
recording name and a one-line description, then runs the harness above with the
shipped `[HUD]` rules (`-HudIni recemoddar2.ini`), records until you
close the game window, and writes:

- `tests\replays\<name>.txt` — the replay, and `<name>.md` — the description
  plus the exact command that replays it;
- `tests\captures\<name>\` — every F10 frame, the log, and the effective ini.

The test install lives in `D:\Modding\Recettear\v2record` and is rebuilt from
the retail folder's own save each time, so a recording always starts from the
same progress and never touches the hand-testing copy (`v2test`). The folder
name must contain `record`; the wrapper refuses anything else because the
harness wipes its destination.

Multi-screen sweeps use a frame list: `-CaptureFrames "8300,8400,..."` writes
`recemoddar2_capture_<frame>.bmp` for each present index. Each capture also dumps
the batches of that frame into the log (`--- layout dump ---`), so an image and
its `[HUD]` data always match. Helpers:

- `tests/cut_replay.py <src> <ms> <dst>` truncates a recording so a run parks on
  one screen instead of replaying the whole tour;
- `tests/capture_sheet.ps1 -Pattern '<glob>' -Out sheet.png` tiles captures into
  one labelled contact sheet for triage;
- `tests/hud_sweep.ps1 -Log recemoddar2.log` prints, per captured frame, the
  rules that fired and every path-backed full-width batch (the `fill` suspects).

The default test folder is `D:\Modding\Recettear\v2test`; it is recreated on each run and
can be deleted freely. The script refuses to run unless `recettear.exe` is exactly
5,268,554 bytes (retail 1.108).

Observed on retail 1.108 (title screen, 1024×768 fullscreen): `device vtable patched:
25/25 thunks + Reset + CreateTexture`, then `frame 600: presents=600 draws=3600 up=3600 indexed=0 texSet=4200
texMade=71`. The title screen uses only `DrawPrimitiveUP` (six per frame).

## Texture overrides

Put files under `<exe>\mods\` mirroring the game's asset paths:

```
mods\bmp\item_win_2x.png      # 2x the retail 1024x1024 item window
mods\bmp\system_4x.dds        # 4x, DXT1/3/5 or uncompressed
mods\bmp\shopmode.tga         # same size, any supported format
```

Supported: PNG/JPG/BMP (WIC), TGA (raw + RLE), DDS (DXT1/3/5, 24/32-bit
uncompressed). The `_4x`/`_2x` suffix is a lookup preference, not a required
scale factor — a replacement can be any size. Point `[Textures] OverrideDir` at a
different folder, or set `Enable=0` to disable. For a test run, pass
`-ModsDir <folder>` to `run_in_game.ps1`; it is copied into the clean install's
`mods\`.

### Animated texture sequences (one sheet instead of N files)

Some retail animation is a numbered file series. The water layer is
`bmp/umi/umi_00000` … `umi_00029` (stage `waterfile:` + `wateranimnum:30`), 30
separate 64×64 files. `water.bmp` is unrelated: it is a static model material.
To replace the series, ship one sheet plus a `*.sequence.json` beside it:

```
mods\bmp\umi\umi_sheet.png           # 6 x 5 grid of 64x64 cells
mods\bmp\umi\umi.sequence.json
```

```json
{
  "pattern": "bmp/umi/umi_%05d",
  "sheet": "umi_sheet.png",
  "frames": 30,
  "grid": [6, 5]
}
```

- `pattern` is the **extensionless**, slash-normalized asset stem the loader
  sees, with one printf decimal field for the frame. `.bmp`/`.tga`/`.t` are
  ignored when matching, so the same rule covers `LoadImage` and mesh textures.
- `sheet` is relative to the manifest. `grid` is `[columns, rows]`, row-major
  unless `"order": "column"`. Cells must be equal size; the sheet may be larger
  than retail (e.g. 2× tiles) and gets the normal mip chain.
- Direct frame files still win: ship `umi_00007.png` if only one frame differs.

No individual frames are required, and the game still receives 30 ordinary
textures at the retail paths. Generate a starter sheet from retail art with:

```
python tools/umi_pack.py "<extracted>/bmp/umi" \
    --out-dir "<game>/mods/bmp/umi" --name umi
```

It writes `umi_sheet.png` (384×320) and `umi.sequence.json`; repaint the cells
from there. The packer and matcher are covered by `tests/sequence_test.exe`
(and `build_sequence_test.bat`).

## Character sprite atlases (Phase 5)

Enable with `[Sprites] Enable=1`. A character slot is overridden by a manifest
pair, searched as `<exe>\overrides\chr\chrNN.json` then
`<exe>\mods\chr\chrNN.json`:

```
mods\chr\chr00.json                  # frames, overrides and the animation table
mods\bmp\chr\chr00.png               # the atlas the manifest's frames refer to
mods\bmp\chr\chr00_run_right.png     # optional per-frame override art
```

The manifest is the **single source of truth**. It carries three things:

- `frames` + `atlas_grid` / `sheet_size` — retail geometry (rect, cell offset,
  fragments), generated once by `chr_unpack.py` (in the separate
  `recettear-re/tools/` project); this repo ships the result under
  `overrides/chr/`.
- `frame_overrides` — replacement art for a frame id. `"like": 40` copies frame
  40's retail geometry, so a modder can add a brand-new frame id without
  hand-writing the packing. `"key": [r,g,b]` keys a solid background out
  (border-connected pixels only, so white eye highlights survive); omit it for
  a transparent PNG. An override cell is placed centred horizontally and
  bottom-aligned in the retail cell, the same for every frame and strip, so
  poses don't jitter and run → idle doesn't jump. Author each cell with the
  character standing on the cell's bottom edge (retail leaves ~8 px margin).
- `animations` — the `.idx` block table itself (each row is five frame ids plus
  a delay). The DLL applies this to the in-memory `.idx` record at first draw,
  so **you never edit `idx/recette.idx`**: edit the frame ids in the manifest.
  (A manifest with no `animations` falls back to a loose `idx/<name>` file.)

`formdata.bin` and the archive are never rewritten — fragment counts/starts are
extended in memory, so new frame ids can use tiles the retail sheet never
referenced.

### Adding a left-facing idle beside a right-only run

Retail authors side art facing **left**; the engine mirrors it for the other
facing. Both facings read the same `.idx` side column, so to change only one,
set `"side_split": true` in the manifest. The DLL then plays the unmirrored
(left) facing from `.idx` column 2 and the mirrored (right) facing from column 4.

1. Save a strip in `mods/bmp/chr/`, one 96×96 cell per frame (4 cells =
   384×96 for a 4-line idle), authored left-facing.
2. Add frames that inherit retail geometry, choosing free frame ids:

   ```json
   "frame_overrides": {
     "60": {"image": "chr00_idle_left.png", "cell": 0, "like": 8},
     "61": {"image": "chr00_idle_left.png", "cell": 1, "like": 9},
     "62": {"image": "chr00_idle_left.png", "cell": 2, "like": 10},
     "63": {"image": "chr00_idle_left.png", "cell": 3, "like": 11}
   }
   ```

   `like` 8–11 are the retail side-idle frames. Add `"key": [255,255,255]`
   (or `[0,255,0]` for retail green) only if the PNG is not transparent.

3. In `animations`, open the idle block and change the **third** number of
   each row (column 2, the unmirrored side) to the new ids. Leave the fifth
   number (column 4, the mirrored side) at the retail frames:

   ```json
   "lines": [
     [16, 0, 60, 0, 8, 10],
     [17, 1, 61, 1, 9, 10],
     [18, 2, 62, 2, 10, 10],
     [19, 3, 63, 3, 11, 10]
   ]
   ```

4. Stage and check the log:

   ```powershell
   powershell -ExecutionPolicy Bypass -File tests\run_in_game.ps1 `
     -Sprites 1 -SpritesDebug 1 -ModsDir tests\mods_atlas -NoLaunch
   ```

   `sprites: applied manifest animations slot 0 (7 block(s), …)` confirms the
   JSON table is live. Then `dir 7 … col 2 -> frame 60..63` is new left idle
   and `dir 2 … col 4 -> frame 8..11` is retail right idle.

Column 2 is shared with the diagonal facings (the engine maps two diagonals to
the same column), so the new art also appears on those; retail already reuses
the side frames there. The rebuilt sheet is 512×1024 (512 tiles); new frames
consume about 26 tiles each, so the current test set has room for roughly 20
more before the sheet itself would need to grow (not supported yet).

## Configuration

`recemoddar2.ini`:

| Key | Meaning |
|---|---|
| `[General] LogLevel` | `0` errors, `1` info/summary, `2` every call, `3` verbose args |
| `[General] LogFile` | log path (relative to the exe, or absolute) |
| `[General] MaxLogMB` | stop writing past this size |
| `[Proxy] EnableDeviceHooks` | `1` install hooks, `0` pure pass-through |
| `[Display] Mode` | `game` (pass-through), `windowed`, `borderless` |
| `[Display] Width`/`Height` | window/backbuffer size (`0` = game default) |
| `[Display] Aspect` | `game` (4:3 pillarbox/letterbox), `stretch` (fill), `wide` (full-aspect 3D + rewritten 2D) |
| `[Display] VSync` | `1` uses a vsynced swap effect |
| `[Display] FPSCap` | `0` = uncapped, otherwise a frame-rate limit |
| `[Display] BarsColor` | letterbox/pillarbox colour, `RRGGBB` |
| `[Display] CaptureFrame` | write backbuffer BMPs at these present indices — one index or a comma list (`0` = off) |
| `[Display] CaptureFile` | capture path (multi-frame captures get a `_<frame>` suffix) |
| `[Display] CaptureTrigger` | file path polled every few frames; when it exists the current frame is written and the file deleted (hot capture, used by `-Record`) |
| `[Widescreen] LogLayout` | log this many distinct flush batches (`0` = off) |
| `[Widescreen] LogFrom` | skip batches before this present index |
| `[Widescreen] EnableMidHooks` | hook the title/event full-screen quads (`1` = on) |
| `[Display] MenuBar` | `alt` (hide, show while Alt held), `hide`, `show` |
| `[Display] TestRecreateAt` | rebuild the offscreen at this present index (`0` = off) |
| `[Display] TestResetAt` | force a device `Reset` at this present index (`0` = off); blocked while the game's pause/echo RTs are alive, so expect failure mid-screen |
| `[Filtering] Enable` | `1` applies the per-draw filter overrides |
| `[Filtering] Mode2D`/`Mode3D` | `point`, `linear`, `aniso` |
| `[Filtering] ModeSprites` | filter for 3D character/customer billboards (`bmp/chr`, `bmp/en`); blank = `Mode3D` |
| `[Filtering] ModeItems` | filter for 3D item billboards (`bmp/item`); blank = `Mode3D` |
| `[Filtering] ModeMesh` | filter for UV-wrapped model textures (`xfile`, `xfile2`); blank = `Mode3D` |
| `[Filtering] MaxAnisotropy` | max aniso level for `aniso` |
| `[PostProcess] Enable` | `1` runs the blit shader |
| `[PostProcess] Effect` | `none`, `grayscale` |
| `[PostProcess] Strength` | `0`..`1` blend (0 = off) |
| `[Textures] Enable` | `1` installs the `LoadImage`/release hooks |
| `[Textures] OverrideDir` | folder (relative to the exe) mirroring asset paths, default `mods` |
| `[Textures] MaxSize` | reject replacements larger than this on either axis (`0` = no clamp) |
| `[Models] Enable` | `1` installs the `Load3D`/`DrawSubset` hooks |
| `[Models] OverrideDir` | folder mirroring `.x` paths for `.glb`/`.gltf`/`.obj`, default `mods` |
| `[Models] MissingSubsets` | `skip` (full replacement) or `original` (keep the retail subset) |
| `[Models] IndexMode` | `primitive` (default, one subset per material-list entry) or `material` |
| `[Models] Axis` | `auto` (default, detect against the retail bounds), `y-up`, or `z-up` (Blender `+Y Up` off) |
| `[Models] TwoSided` | `1` disables culling for replacement draws |
| `[Models] Debug` | `1` logs `Load3D`, mesh/FVF/subsets, and retail vs replacement bounds |
| `[Models] ToggleKey` | optional runtime toggle, e.g. `f9` (F10 activates the window menu); empty = off |

## Safety

`runtime_patch.cpp` already verifies the running image is the retail 1.108
build (5,268,554 bytes) before any patch is allowed. Phase 1 applies no exe
patches; the helper (`Replace`/`Dword`/`Float`) checks expected bytes first so
a future patch fails safe on the wrong game version.

## Layout

```
src/config.*         ini + exe paths
src/log.*            file/OutputDebugString logger
src/proxy.*          real d3d8 loader, CreateDevice/Reset/CreateTexture hooks, vtable patch, exports
src/device_hooks.*   per-slot dispatch, stats, readable logging
src/presentation.*   window/mode, offscreen 4:3 RT, blit, filtering, post-process, capture
src/texture_patch.*  LoadImage/ReleaseGroup hooks, image decoders, SetTexture substitution
src/model_loader.*   .glb/.gltf/.obj parser, glTF node transforms, retail-space conversion
src/model_patch.*    Load3D hook, mesh-vtable DrawSubset patch, managed VB/IB draw
src/json_min.h       small JSON parser used by the glTF loader
src/d3d8_min.h       minimal D3D8 types + shipped vtable slot indices
src/runtime_patch.*  fail-safe byte patching + version check
src/dllmain.cpp      DllMain + unhandled-exception logging
Recemoddar2.def      d3d8.dll exports
tests/               device smoke test + clean-copy in-game harness + recorded replays
```
