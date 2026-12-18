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
and exits — useful as a smoke test and for diffing after a shader change.

Scene diagnostics:

* `--orbit` frames the whole shop mesh instead of the retail camera
  (eye `(-1, 13.001, 19)`, 45° vertical FOV).
* `--cull none|cw|ccw` overrides the cull mode. The converted stages are
  **CCW-front**, so the interior is what the camera sees with `cw` (D3D's
  `D3DCULL_CW` culls clockwise triangles, keeping the inverted winding).
* `--flipz` mirrors the glb on Z, to compare handedness with retail.

## Controls

| Input | Action |
|---|---|
| `1`–`4` / `Tab` | glass / floor / water / tint |
| drag LMB | move the active quad |
| wheel | distortion (glass) or reflection strength (floor, water) |
| `B` | 3D backdrop on/off (compare against `scene.bmp`) |
| `K` | character billboard on/off (glass and floor are judged at person scale) |
| `O` | orbit camera for the shop (debug framing) |
| `M` | toggle the reflection mask |
| `N` | cycle the time-of-day preset (tint) |
| `Space` | pause the clock |
| `R` | reset the quad |
| `F5` | reload all `.psh` files |
| `F12` | capture `shot_<variant>.bmp` |
| `Esc` | quit |

## Shaders (`shaders\*.psh`)

| File | Samplers | Notes |
|---|---|---|
| `glass.psh` | t0 frame, t2 ripple, t3 retail pane | phase-1 offset, phase-2 dependent scene read; the retail pane multiplies the view and adds a lit-pane glow |
| `floor.psh` | t0 floor, t1 mirrored frame, t2 mask | `tex × (1 + refl·mask)`, mirrored about the quad's top edge |
| `water.psh` | t0/t1 live `umi` frames, t2 env | drawn on the real `mizu` parts with their own UVs, frames advance at 20 fps |
| `tint.psh` | t0 frame | `tex × tint + glow` |

The glass pane is `shop_window.png` cropped to its top-left quarter: bright
panes, dark muntins and the warm inner gradient. Binding it is what makes the
effect read like the retail window instead of a generic distortion.

The water variant shades the dungeon's own water parts (`DrawWaterParts`), so
the shader lands on the retail geometry with the retail UVs. Retail itself
draws a static `water.bmp` plane and adds the animated `waterfile:` series on
top; the lab's frames come from the packed `umi_sheet.png` (6×5, row order).

### ps_1_4 gotcha: the stage comes from the destination register

In ps_1_4 the texture stage is selected by the **destination register number**
for **every** `texld`, dependent or not: `texld r2, t1` samples stage 2, not
stage 1. Bind the textures to match the registers (`DrawGlass` binds backdrop=0,
ripple=2, pane=3), or the shader silently samples the wrong texture — an
unbound stage reads as white. This cost a debugging round; it is also why
`water.psh` reads its reflection into `r2`.

### ps_1_4 budget

8 arithmetic slots per phase, 2 phases, 6 texture reads. The glass sheen is
computed before `phase` for exactly this reason: the panel math after the
dependent read already uses 7 slots.

## Limits

The lab proves the shader, not the seam. State leaks, deferred draws, DXT
textures and the engine's animated textures still need one in-game check per
effect. The lab also uses a D3D9 device, so a shader that the game's D3D8
runtime rejects can only be caught in-game.
