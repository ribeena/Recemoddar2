# ShaderLab

A standalone window for iterating the ps_1_4 effects Recemoddar2 will inject
(glass/refraction, floor reflection, water, time-of-day grade) without launching
Recettear. It renders the real converted stages (`shop_1st.glb`,
`dun_turi03.glb`) into an off-screen target and shades over that, which is the
stand-in for the game's CopyRects snapshot.

## Why ps_1_4 (and D3D9)

Recettear is a Direct3D 8 game: its ceiling is **vs_1_1 / ps_1_1–ps_1_4**, with
6 texture reads and 2 phases. D3D9 can create those same shader models, so the
token stream and the instruction/read budget are identical to what the device
layer will run. Only the API wrapper differs, which keeps the tool small.

No D3DX and no legacy SDK: modern `fxc.exe` refuses ps_1_x, but
`d3dcompiler_47.dll` still exports **`D3DAssemble`**, which accepts ps_1_4 text
at runtime. That is what makes F5 hot-reload work.

## Build and run

```
build_shaderlab.bat
shaderlab.exe --recette "D:\...\recettear-re\original"
```

`--recette` points at the mods tree and fills in the default asset paths:

| Asset | Default under `--recette` |
|---|---|
| `--scene` | `mods\xfile\shop\shop_1st.glb` (shop backdrop) |
| `--water` | `mods\xfile\turibasi\dun_turi03.glb` (dungeon water) |
| `--char` | `mods\bmp\chr\chr00_idle_right.png` (billboard frame 0) |
| `--pane` | `mods\xfile\shop\shop_window.png` (retail pane atlas) |
| `--sheet` | `mods\bmp\umi\umi_sheet.png` (30 water frames) |

Every asset falls back to a procedural stand-in, so the tool runs with no game
files at all. A `scene.bmp` beside the exe is used as the backdrop texture when
no `--scene` glb is given.

```
shaderlab.exe --recette "..." --selftest shots
```

renders every variant, writes `shots\<variant>.bmp` plus `shots\backdrop.bmp`,
and exits — useful as a smoke test and for diffing after a shader change. Each
variant gets its own framing: glass faces the shop window, floor uses the retail
camera, water orbits the dungeon pond.

Scene diagnostics:

* `--cameye x,y,z --camat x,y,z` pins a camera for the rest of the run (good
  for reproducible captures; `I` prints the same numbers from the live camera).
* `--orbit` starts in the free camera framed on the whole shop mesh instead of
  the retail camera (eye `(-1, 13.001, 19)`, forward
  `(0, -0.5483, -0.8363)`, 45° vertical FOV).
* `--shot glass|floor|water|tint` renders one variant (30 steps of animation),
  writes `shot_<variant>.bmp` and exits.
* `--tod noon|dusk|night` picks the time-of-day preset (tint, godray strength
  and lamp glow).
* `--cull none|cw|ccw` overrides the cull mode. The converted stages are
  **CCW-front**, so the interior is what the camera sees with `cw` (D3D's
  `D3DCULL_CW` culls clockwise triangles, keeping the inverted winding).
* `--flipz` mirrors the glb on Z, to compare handedness with retail.

## Controls

| Input | Action |
|---|---|
| `1`–`4` / `Tab` | glass / floor / water / tint |
| drag LMB | move the active screen-space quad |
| wheel | distortion (glass) or reflection strength (floor, water) |
| `B` | 3D backdrop on/off (compare against `scene.bmp`) |
| `K` | character billboard on/off (glass and floor are judged at person scale) |
| `O` | toggle the free camera: `WASD` move, `Q`/`E` down/up, `Shift` sprint, hold RMB to look |
| `I` | log the current camera eye / forward / yaw / pitch / FOV as a reusable preset |
| `M` | toggle the reflection mask |
| `N` | cycle the time-of-day preset (tint and additive light) |
| `Space` | pause the clock |
| `R` | reset the quad |
| `F5` | reload all `.psh` files |
| `F12` | capture `shot_<variant>.bmp` |
| `Esc` | quit |

## Routing: materials -> shader roles

The lab routes converted parts by node, material or author tag. A **`#tag`
suffix in the material name** is the authoring channel the engine will use
(e.g. `shop_window#glass`); the tag is stripped before any exact-name matching
and the lab logs the decision per part, e.g.
`Frame_World/Frame_Box86/Box86 Material__sub___188_0 -> glass #glass`.

| Role | Shop (`shop_1st.glb`) | Dungeon (`dun_turi03.glb`) |
|---|---|---|
| `glass` | `Box86` (`Material__sub___188_0`, window), `Box114`/`Box119` (`Material__80_0`, lamp), `Box39` (`Material__72_0`, jar) | — |
| `floor` | `Box03` (`Material__sub___38_0`, reflective floor) | — |
| `additive` | `aI_u_W_F_N_g09`, `g10`, `g14`, `g15`, `nohit` (`nohit`, godrays) | all `mizu` planes (`Plane08`, `Plane176`–`183`, shimmer) |
| `surface` | — | `Plane117` (`Material__159_0`, water surface) |
| `shadow` | — | `Plane116` (`nohit__sub___2_0`, multiply decal) |
| `hidden` | — | `Plane174`, `Plane07` |

Author tags: `#glass #floor #surface #godray #shimmer #shadow #hidden`. Blender
duplicate names (`Material__80_0.001`) match their base name.

## Transparent pass (CopyRects stand-in)

Retail fills the frame first and draws transparent surfaces from a snapshot;
the lab mirrors that: the opaque parts render into an off-screen target, the
frame is copied with `StretchRect` into `sceneCopy`, and the routed surfaces are
then drawn on the real geometry into the same target with the scene depth buffer
still bound (so glass behind the character/counter is rejected). Passes run in
order **floor -> surface -> shadow -> glass -> additive**. The routed parts get a
dynamic 40-byte vertex stream (`XYZ|DIFFUSE|TEX3`) because the mesh FVF only has
one texture-coordinate set while these shaders need screen, art and world UVs at
once.

## Shaders (`shaders\*.psh`)

| File | Samplers | Notes |
|---|---|---|
| `glass.psh` | t0 frame, t2 ripple, t3 retail pane | phase-1 offset, phase-2 dependent scene read; the retail pane multiplies the view and adds a lit-pane glow |
| `floor.psh` | t0 floor, t1 mirrored frame, t2 mask | `tex + refl × mask`; the screen-space preview mirrors about the quad top, the real floor part mirrors the snapshot about the screen mid-line |
| `surface.psh` | t0 scene snapshot, t1 wave field (umi A), t2 caustics (umi B), t3 bed art | world-space waves refract the retail `mizuyuka` bed (`Material__159_0`); dependent bed read in phase 2 |
| `additive.psh` | t0 art or white, t1 second layer or white | `SRCALPHA/ONE`; godrays are shaped by the glTF vertex colour (fades to black) with a time-of-day tint and slow shimmer; `mizu` shimmer multiplies `water.bmp` by a second umi frame |
| `water.psh` | t0/t1 live `umi` frames, t2 env | procedural fallback only when no dungeon glb is loaded; frames advance at 20 fps |
| `tint.psh` | t0 frame | `tex × tint + glow` |

The glass pane is `shop_window.png` cropped to its top-left quarter: bright
panes, dark muntins and the warm inner gradient. The converted window glass
material points at a blank white embedded image, so the lab substitutes the pane
atlas and stretches the part's UV box over it; lamp and jar glass index their
real `shop_etc`/`shop_bins` atlases directly. Binding the retail pane is what
makes the effect read like the retail window instead of a generic distortion.

The dungeon's `mizu` planes carry `water.bmp` with a vertex colour; retail
draws them additively over the animated `waterfile:` series, which the lab
takes from `umi_sheet.png` (6×5, row order). The godray `nohit` material is
untextured, so those parts bind a 1×1 white texture and let the vertex colour
shape the beam.

### ps_1_4 gotcha: the stage comes from the destination register

In ps_1_4 the texture stage is selected by the **destination register number**
for **every** `texld`, dependent or not: `texld r2, t1` samples stage 2 (using
texcoord set 1), not stage 1. Bind the textures to match the registers
(`DrawGlass` binds backdrop=0, ripple=2, pane=3), or the shader silently samples
the wrong texture — an unbound stage reads as white, and the lab now binds an
explicit 1×1 white where a layer must be neutral. This cost a debugging round;
it is also why `water.psh` reads its reflection into `r2`.

### ps_1_4 budget

8 arithmetic slots per phase, 2 phases, 6 texture reads. The glass sheen is
computed before `phase` for exactly this reason: the panel math after the
dependent read already uses 7 slots.

## Limits

The lab proves the shader, not the seam. State leaks, deferred draws, DXT
textures and the engine's animated textures still need one in-game check per
effect. The lab also uses a D3D9 device, so a shader that the game's D3D8
runtime rejects can only be caught in-game.
