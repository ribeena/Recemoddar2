#pragma once

namespace rec2 {
namespace widescreen {

// Initialise mid-function hooks that adjust screen-element positions and UVs
// for widescreen.  These handle cases the [HUD] batch-rewrite layer cannot
// reach (local variables baked into vertex data before DrawPrimitiveUP).
// Returns the number of hooks installed.
int Install();

// Remove all hooks installed by Install().
void Uninstall();

}  // namespace widescreen
}  // namespace rec2
