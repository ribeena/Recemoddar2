#include "log.h"
#include "config.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace rec2 {

static HANDLE           g_file = INVALID_HANDLE_VALUE;
static CRITICAL_SECTION g_cs;
static bool             g_csInit = false;
static unsigned long long g_written = 0;
static unsigned long long g_limit = 0;

static void EnsureCs() {
    if (!g_csInit) {
        InitializeCriticalSection(&g_cs);
        g_csInit = true;
    }
}

bool LogOn() { return g_file != INVALID_HANDLE_VALUE; }

void LogInit(const wchar_t* path) {
    EnsureCs();
    EnterCriticalSection(&g_cs);
    if (g_file != INVALID_HANDLE_VALUE) {
        CloseHandle(g_file);
        g_file = INVALID_HANDLE_VALUE;
    }
    g_file = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                         CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    g_written = 0;
    g_limit = static_cast<unsigned long long>(Cfg().logMaxMb) * 1024ull * 1024ull;
    LeaveCriticalSection(&g_cs);
}

void LogShutdown() {
    if (!g_csInit) return;
    EnterCriticalSection(&g_cs);
    if (g_file != INVALID_HANDLE_VALUE) {
        CloseHandle(g_file);
        g_file = INVALID_HANDLE_VALUE;
    }
    LeaveCriticalSection(&g_cs);
}

void LogAt(int level, const char* fmt, ...) {
    if (level > Cfg().logLevel) return;

    char line[2048];
    int prefix = _snprintf_s(line, sizeof(line), _TRUNCATE, "[%d] ", level);
    if (prefix < 0) prefix = 0;

    va_list ap;
    va_start(ap, fmt);
    const int n = _vsnprintf_s(line + prefix, sizeof(line) - prefix, _TRUNCATE, fmt, ap);
    va_end(ap);
    if (n < 0) return;

    OutputDebugStringA(line);

    if (!g_csInit) return;
    EnterCriticalSection(&g_cs);
    if (g_file != INVALID_HANDLE_VALUE && g_written < g_limit) {
        DWORD wrote = 0;
        const DWORD len = static_cast<DWORD>(prefix + n);
        WriteFile(g_file, line, len, &wrote, nullptr);
        WriteFile(g_file, "\r\n", 2, &wrote, nullptr);
        g_written += len + 2;
    }
    LeaveCriticalSection(&g_cs);
}

} // namespace rec2
