#pragma once

#include <cstdint>
#include <cstddef>

namespace rec2 {
namespace patch {

// Base address the exe was loaded at. Retail is fixed-image (no ASLR), so
// docs/ addresses are base + VA on this build.
uintptr_t Base();

// True when the running image matches the retail 1.108 file size.
// Phase 1 only warns; later phases gate patches on this.
bool KnownRetail();

// Verify the bytes at an absolute VA match what the caller expects.
bool Verify(uintptr_t va, const void* expected, size_t n);

// Write bytes at an absolute VA (temporarily making the page writable).
bool Write(uintptr_t va, const void* bytes, size_t n);

// Write only if the current bytes equal `expected` (fail-safe patching).
bool Replace(uintptr_t va, const void* expected, const void* replacement, size_t n);

bool Dword(uintptr_t va, uint32_t expected, uint32_t value);
bool Float(uintptr_t va, float expected, float value);

// Install an inline hook: steal `stolenLen` bytes at `runtimeVa` into a
// trampoline (verified against `prefix`/`prefixLen`), patch the site with
// `jmp [targetSlot]`, and return the trampoline in `trampolineOut`.  The
// trampoline replays the stolen bytes then `jmp [resumeSlot]`.
bool InstallInline(uintptr_t runtimeVa, const uint8_t* prefix, size_t prefixLen,
                   size_t stolenLen, void** targetSlot, void** resumeSlot,
                   void** trampolineOut);

// Phase 1: report the image and apply no patches yet.
void ApplyPhase1();

} // namespace patch
} // namespace rec2
