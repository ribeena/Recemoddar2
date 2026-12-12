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

// Called once at load; installs the emitter hook when [Sprites] is enabled.
// Returns true when the hook is installed (or was already).
bool Install();

// True when the emitter hook is active.
bool Enabled();

// Debug: how many frames were drawn through the atlas twin.
unsigned long long AtlasFramesDrawn();

// The rebuilt retail-order sheet for the active atlas frame (or nullptr).
// Consulted by the Phase 3 SetTexture seam to substitute the atlas pixels.
void* ActiveSheet();

// The active character slot, or -1.
int ActiveSlot();

}  // namespace sprite
}  // namespace rec2
