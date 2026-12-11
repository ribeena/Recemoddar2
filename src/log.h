#pragma once

#include <windows.h>

namespace rec2 {

// Opens the log (truncating) and sets the size limit.
void LogInit(const wchar_t* path);
void LogShutdown();

// level 0 = errors, 1 = info, 2 = per-call, 3 = verbose.
void LogAt(int level, const char* fmt, ...);

bool LogOn();

} // namespace rec2
