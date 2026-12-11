#pragma once

#include <windows.h>

namespace rec2 {
namespace model {

// Phase 4: static scene-mesh draw replacement.
//
// Hooks Load3D (0x472836) to learn path -> ID3DXMesh, then patches the shared
// ID3DXMesh vtable's DrawSubset slot in place. The original .x stays loaded and
// still supplies collision/floor data; only the draw is substituted.
//
// Idempotent. Returns true if the hooks are live.
bool Install();

bool Enabled();

// Called once per presented frame: hotkey toggle and lifetime sweep.
void OnPresent();

void Shutdown();

} // namespace model
} // namespace rec2
