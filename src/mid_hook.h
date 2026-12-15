#pragma once

#include <cstdint>

namespace rec2 {
namespace midhook {

// Context passed to a mid-function hook handler.  The handler may read and
// write any of these fields; modified register values are applied when the
// trampoline resumes.
struct Context {
    uintptr_t ebp;
    uintptr_t esp;
    uintptr_t eax;
    uintptr_t ebx;
    uintptr_t ecx;
    uintptr_t edx;
    uintptr_t esi;
    uintptr_t edi;
};

// Handler signature: receives a mutable context with the CPU state at the
// hooked instruction.  The original instruction has NOT executed yet.
using Fn = void (*)(Context& ctx);

// Install a mid-function hook at the absolute address `va`.  The first
// `prefixLen` bytes at `va` must match `prefix`.  The hook steals 5 bytes
// (a `jmp rel32`) and relocates them into a trampoline that calls `handler`
// before executing them.  Returns true on success.
//
// The stolen bytes must be position-independent (no relative branches or
// rip-relative addressing within those 5 bytes).
bool Install(uintptr_t va, const uint8_t* prefix, size_t prefixLen, Fn handler);

// Remove a previously installed mid-function hook and restore the original
// bytes.  Safe to call if the hook was never installed.
void Uninstall(uintptr_t va);

}  // namespace midhook
}  // namespace rec2
