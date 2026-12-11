#pragma once

#include <windows.h>

namespace rec2 {

// Lazily loads the real d3d8.dll and prepares the thunk pool. Thread-safe.
bool Ensure();

// The original implementation of a stock device-vtable slot. Captured before
// any slot is patched, so internal calls bypass our hooks.
void* RealDeviceSlot(int slot);

// The device created by the game, or null.
void* Device();

// Log statistics and detach. Called from DLL_PROCESS_DETACH.
void ProxyShutdown();

} // namespace rec2
