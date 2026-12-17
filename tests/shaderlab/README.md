# ShaderLab

A standalone window for iterating the ps_1_4 effects Recemoddar2 will inject
(glass/refraction, floor reflection, water, time-of-day grade) without launching
Recettear.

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
shaderlab.exe
```

Drop a captured shop frame named `scene.bmp` beside the exe to use it as the
backdrop. Without it, the tool draws a procedural shop stand-in.

```
shaderlab.exe --selftest shots
```

renders every variant, writes `shots\<variant>.bmp` plus `shots\backdrop.bmp`,
and exits — useful as a smoke test and for diffing after a shader change.

## Controls

| Input | Action |
|---|---|
| `1`–`4` / `Tab` | glass / floor / water / tint |
| drag LMB | move the active quad |
| wheel | distortion (glass) or reflection strength (floor, water) |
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
| `glass.psh` | t0 scene UV, t1 ripple, t2 env | phase-1 offset, phase-2 dependent scene read |
| `floor.psh` | t0 floor, t1 mirrored scene, t2 mask | included as `tex × (1 + refl·mask)` |
| `water.psh` | t0/t1 scroll layers, t2 env | layers are scrolled on the CPU here; a VS drives them in-game |
| `tint.psh` | t0 frame | `tex × tint + glow` |

### ps_1_4 gotcha: the stage comes from the destination register

In ps_1_4, a **dependent** `texld rN, rM` samples the texture stage selected by
the **destination register number** (not by the coordinate source). Writing
`texld r2, r1` reads stage 2. The glass shader therefore does its displaced
scene read as `texld r0, r1` (stage 0), and that is the only stage it can use for
the frame. This is documented inline; it cost a full debugging round.

## Limits

The lab proves the shader, not the seam. State leaks, deferred draws, DXT
textures and the engine's animated textures still need one in-game check per
effect. The lab also uses a D3D9 device, so a shader that the game's D3D8
runtime rejects can only be caught in-game.
