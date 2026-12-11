#pragma once

#include <windows.h>
#include <cstdint>

namespace rec2 {
namespace hooks {

struct Stats {
    uint64_t presents      = 0;
    uint64_t draws         = 0;
    uint64_t drawsUp       = 0;
    uint64_t drawsIndexed  = 0;
    uint64_t texturesSet   = 0;
    uint64_t texturesMade  = 0;
};

const Stats& GetStats();

// Counters/logging for the typed CreateTexture hook (proxy.cpp).
void NoteCreateTexture(unsigned width, unsigned height, DWORD pool);

void Dispatch(int slot, DWORD* frame);

} // namespace hooks
} // namespace rec2

// The thunks call this cdecl function directly. `frame[0]` is the game's return
// address, `frame[1]` is the device (`this`, passed on the stack by the engine),
// and `frame[2..]` are the method arguments.
extern "C" void __cdecl Rec2_Dispatch(int slot, DWORD* frame);
