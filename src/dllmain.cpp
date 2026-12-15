#include <windows.h>

#include "config.h"
#include "log.h"
#include "model_patch.h"
#include "proxy.h"
#include "runtime_patch.h"
#include "sprite_patch.h"
#include "texture_patch.h"
#include "widescreen.h"

namespace {

// Log the faulting code/address/module before Windows tears the process down.
// This is invaluable for a mod that installs inline hooks: it distinguishes a
// fault in our DLL from one in the game or the driver.
LONG WINAPI CrashFilter(EXCEPTION_POINTERS* info) {
    if (!info || !info->ExceptionRecord) return EXCEPTION_CONTINUE_SEARCH;

    const EXCEPTION_RECORD* rec = info->ExceptionRecord;
    const void* addr = rec->ExceptionAddress;

    HMODULE mod = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(addr), &mod);
    wchar_t module[MAX_PATH] = L"?";
    if (mod) GetModuleFileNameW(mod, module, MAX_PATH);

    rec2::LogAt(0, "CRASH code=0x%08lX addr=%p module=%ls",
                static_cast<unsigned long>(rec->ExceptionCode), addr, module);
    if (rec->NumberParameters >= 2) {
        rec2::LogAt(0, "CRASH params: 0x%p 0x%p",
                    reinterpret_cast<void*>(rec->ExceptionInformation[0]),
                    reinterpret_cast<void*>(rec->ExceptionInformation[1]));
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

} // namespace

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID reserved) {
    (void)reserved;
    switch (reason) {
    case DLL_PROCESS_ATTACH:
        DisableThreadLibraryCalls(hModule);
        rec2::LoadConfig(hModule);
        rec2::LogInit(rec2::Cfg().logFile.c_str());
        rec2::LogAt(1, "Recemoddar2 (v2 d3d8 proxy) attached, pid %lu",
                    GetCurrentProcessId());
        SetUnhandledExceptionFilter(CrashFilter);
        rec2::patch::ApplyPhase1();
        rec2::tex::Install();
        rec2::model::Install();
        rec2::sprite::Install();
        if (rec2::Cfg().hud.enableMidHooks) rec2::widescreen::Install();
        break;

    case DLL_PROCESS_DETACH:
        rec2::model::Shutdown();
        rec2::ProxyShutdown();
        rec2::LogAt(1, "proxy detached");
        rec2::LogShutdown();
        break;

    default:
        break;
    }
    return TRUE;
}
