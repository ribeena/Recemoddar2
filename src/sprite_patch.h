#pragma once

// Phase 5: character-sprite atlas overlay.
//
// The retail sprite emitter (0x45A56F) turns (character slot, animation block,
// line) into a frame number F and draws the frame from formdata.bin + the
// retail sheet (chrNN.bmp).  When a character slot has an atlas pair
// (overrides/chr/chrNN.png + .json - the chr_unpack.py authoring format), the
// proxy draws that frame itself from the manifest instead, so:
//   * the atlas PNG (not the retail sheet) is the art source;
//   * appended frames (ids the retail .idx never references) render, because
//     the manifest carries their fragments and the retail formdata has none;
//   * every other slot/frame keeps the retail emitter exactly as-is.
//
// The twin reuses the D3D transforms the caller already set up (the emitter is
// called mid-render with world/view/proj live) and emits the same
// FVF 0x142 XYZ|DIFFUSE|TEX1 quads retail would, but samples the atlas.

#include <string>

namespace rec2 {
namespace sprite {

// Called once at load. When [Sprites] is enabled, reports the atlas slots.
// The overlay itself is a SetTexture substitution, so no code hook is needed.
// Returns true when ready.
bool Install();

// True when the sprite overlay is active.
bool Enabled();

// Debug: how many slots have a rebuilt sheet.
unsigned long long AtlasFramesDrawn();

// For a bound retail chrNN.bmp, returns the rebuilt retail-order sheet for
// that slot (or nullptr when the slot has no atlas / the feature is off).
// Called from the Phase 3 SetTexture seam.
void* SheetForChrTexture(int slot);

}  // namespace sprite
}  // namespace rec2
