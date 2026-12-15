// Single-DLL d3d8 proxy for Recettear.
//
// The game imports d3d8.dll by name and calls IDirect3D8/IDirect3DDevice8
// through raw COM vtables. This DLL sits beside recettear.exe as d3d8.dll,
// loads the real system d3d8.dll by full path, and rewrites individual vtable
// entries in place.
//
// Two rules carried over from recettear-re/tools/d3d8log:
//   1. Patch entries in place. Copying the whole vtable crashes the game,
//      because the shipped vtable is shorter than a d3d8.h layout claims.
//   2. The thunks are arity agnostic: pushad, call a cdecl dispatcher with
//      (slot, frame), popad, jmp [original]. A wrong slot guess can only
//      mislabel a log entry, never corrupt the stack.
//
// Reset is the one slot that needs post-call work (recreating the offscreen
// render target), so it gets a typed hook instead of a thunk.

#include "proxy.h"
#include "config.h"
#include "device_hooks.h"
#include "d3d8_min.h"
#include "log.h"
#include "presentation.h"
#include "runtime_patch.h"
#include "texture_patch.h"

#include <cstdint>
#include <cstdio>
#include <mutex>

namespace rec2 {

using Create8Fn      = void* (WINAPI*)(unsigned int);
using CreateDeviceFn = HRESULT (WINAPI*)(void* self, unsigned int adapter,
                                         unsigned int deviceType, HWND focus,
                                         unsigned int flags, void* presentParams,
                                         void** outDevice);
using ResetFn        = HRESULT (WINAPI*)(void* self, void* presentParams);
using CreateTextureFn = HRESULT (WINAPI*)(void* self, unsigned int width,
                                         unsigned int height, unsigned int levels,
                                         DWORD usage, DWORD format, DWORD pool,
                                         void** outTexture);

static HMODULE        g_realDll = nullptr;
static Create8Fn      g_realCreate8 = nullptr;
static CreateDeviceFn g_realCreateDevice = nullptr;
static ResetFn        g_realReset = nullptr;
static CreateTextureFn g_realCreateTexture = nullptr;
static BYTE*          g_realBase = nullptr;
static DWORD          g_realSize = 0;

static unsigned char* g_code = nullptr;
static const DWORD    kCodeSize = 64 * 1024;
static DWORD          g_codeUsed = 0;

// Original implementations of the stock device vtable, captured before any
// slot is patched. Index 0..kMaxCopiedSlot.
static const int kMaxCopiedSlot = 96;
static void* g_origSlot[kMaxCopiedSlot + 1] = {};

static void* g_device = nullptr;
static HWND  g_hwnd = nullptr;

static bool g_deviceHooked = false;
static bool g_d3dHooked = false;

static const int kDeviceSlots[] = {
    3, 15, 23, 24, 25, 26, 28, 29, 31, 34, 35, 36, 37, 40, 42, 44, 46,
    50, 61, 63, 70, 71, 72, 76, 83, 85
};

static bool IsRealCode(const void* fn) {
    if (!fn || !g_realBase) return false;
    const BYTE* p = static_cast<const BYTE*>(fn);
    return p >= g_realBase && p < g_realBase + g_realSize;
}

static void ReadImageRange(HMODULE mod) {
    const IMAGE_DOS_HEADER* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(mod);
    const IMAGE_NT_HEADERS* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(
        reinterpret_cast<const BYTE*>(mod) + dos->e_lfanew);
    g_realBase = reinterpret_cast<BYTE*>(mod);
    g_realSize = nt->OptionalHeader.SizeOfImage;
}

// pushad; mov eax,esp; add eax,32; push eax; push slot;
// mov eax,Rec2_Dispatch; call eax; add esp,8; popad; jmp dword ptr [original]
static void* EmitThunk(int slot, void* target) {
    if (!g_code || g_codeUsed + 40 > kCodeSize) return nullptr;
    unsigned char* p = g_code + g_codeUsed;
    const DWORD base = static_cast<DWORD>(reinterpret_cast<uintptr_t>(p + 29));

    p[0] = 0x60;
    p[1] = 0x89; p[2] = 0xE0;
    p[3] = 0x83; p[4] = 0xC0; p[5] = 0x20;
    p[6] = 0x50;
    p[7] = 0x68; *reinterpret_cast<DWORD*>(p + 8) = static_cast<DWORD>(slot);
    p[12] = 0xB8;
    *reinterpret_cast<DWORD*>(p + 13) =
        static_cast<DWORD>(reinterpret_cast<uintptr_t>(&Rec2_Dispatch));
    p[17] = 0xFF; p[18] = 0xD0;
    p[19] = 0x83; p[20] = 0xC4; p[21] = 0x08;
    p[22] = 0x61;
    p[23] = 0xFF; p[24] = 0x25;
    *reinterpret_cast<DWORD*>(p + 25) = base;
    *reinterpret_cast<void**>(p + 29) = target;

    g_codeUsed += 40;
    return p;
}

static HRESULT WINAPI Hook_Reset(void* self, void* presentParams) {
    const PresentParams8* use = present::PrepareReset(
        self, static_cast<const PresentParams8*>(presentParams), g_hwnd);
    HRESULT hr = g_realReset(self, const_cast<PresentParams8*>(use));
    if (SUCCEEDED(hr)) {
        present::OnResetDone(self);
    } else {
        LogAt(0, "Reset failed: hr=0x%08lX", static_cast<unsigned long>(hr));
    }
    return hr;
}

// Typed CreateTexture hook (slot 20).
//
// This is a *passthrough*: the game's render-target textures must stay
// DEFAULT-pool RENDERTARGET objects, because the dungeon pause/echo effect
// really does render into their surfaces (0x454191) and then samples them.
// Downgrading them to MANAGED made the effect's SetRenderTarget invalid and its
// output black.
//
// A full Reset is still possible: the game's own device-loss path releases
// these objects first (0x474e7a) and recreates them afterwards (0x472f5d), and
// our Reset hook releases/rebuilds only the offscreen we own. The hook logs
// these textures so a reset blocker is easy to spot.
static HRESULT WINAPI Hook_CreateTexture(void* self, UINT width, UINT height,
                                         UINT levels, DWORD usage, DWORD format,
                                         DWORD pool, void** outTexture) {
    LogAt(2, "CreateTexture %ux%u levels=%u usage=0x%08X fmt=0x%08X pool=%u",
          width, height, levels, usage, format, pool);

    const bool gameRenderTarget =
        (usage & d3d8::kUsageRenderTarget) != 0 &&
        pool == d3d8::kPoolDefault;
    if (gameRenderTarget && present::Active()) {
        LogAt(1, "CreateTexture: game RT %ux%u fmt=0x%08X kept default (pause/echo)",
              width, height, format);
    }

    // Count the pool actually requested of the driver, so the "resources"
    // heartbeat reflects what can block a Reset.
    hooks::NoteCreateTexture(width, height, pool);

    const HRESULT hr = g_realCreateTexture(self, width, height, levels, usage,
                                           format, pool, outTexture);
    if (SUCCEEDED(hr) && outTexture && *outTexture) {
        LogAt(2, "CreateTexture -> %p", *outTexture);
        if (gameRenderTarget && present::Active()) {
            present::NoteGameRtTexture(*outTexture);
        }
    }
    return hr;
}

static bool PatchDeviceVtable(void* device) {
    if (!device) return false;
    void** vt = *reinterpret_cast<void***>(device);
    if (!vt || !IsRealCode(vt[0])) {
        LogAt(0, "device vtable is not the real d3d8 vtable; refusing to patch");
        return false;
    }

    const SIZE_T bytes = static_cast<SIZE_T>(kMaxCopiedSlot + 1) * sizeof(void*);
    DWORD oldProtect = 0;
    if (!VirtualProtect(vt, bytes, PAGE_READWRITE, &oldProtect)) {
        LogAt(0, "VirtualProtect(device vtable) failed: %lu", GetLastError());
        return false;
    }

    // Snapshot the originals first, so internal calls can bypass our hooks.
    for (int slot = 0; slot <= kMaxCopiedSlot; ++slot) {
        g_origSlot[slot] = IsRealCode(vt[slot]) ? vt[slot] : nullptr;
    }

    int patched = 0;
    for (int slot : kDeviceSlots) {
        if (slot < 0 || slot > kMaxCopiedSlot) continue;
        void* fn = g_origSlot[slot];
        if (!fn) continue;
        void* thunk = EmitThunk(slot, fn);
        if (!thunk) continue;
        vt[slot] = thunk;
        ++patched;
    }

    // Reset needs a typed hook: it must recreate the offscreen after the real
    // Reset succeeds.
    if (g_origSlot[d3d8::kSlotReset]) {
        g_realReset = reinterpret_cast<ResetFn>(g_origSlot[d3d8::kSlotReset]);
        vt[d3d8::kSlotReset] = reinterpret_cast<void*>(&Hook_Reset);
        ++patched;
    }

    // CreateTexture needs a typed hook so the game's default-pool render-target
    // texture can be created as managed (see Hook_CreateTexture), which is what
    // finally unblocks a full Reset.
    if (g_origSlot[d3d8::kSlotCreateTexture]) {
        g_realCreateTexture =
            reinterpret_cast<CreateTextureFn>(g_origSlot[d3d8::kSlotCreateTexture]);
        vt[d3d8::kSlotCreateTexture] = reinterpret_cast<void*>(&Hook_CreateTexture);
        ++patched;
    }

    DWORD ignored = 0;
    VirtualProtect(vt, bytes, oldProtect, &ignored);

    LogAt(1, "device vtable patched: %d/%d thunks + Reset + CreateTexture",
          patched - (g_realReset ? 1 : 0) - (g_realCreateTexture ? 1 : 0),
          static_cast<int>(sizeof(kDeviceSlots) / sizeof(kDeviceSlots[0])));
    return patched > 0;
}

static HRESULT WINAPI Hook_CreateDevice(void* self, UINT adapter, DWORD type,
                                        HWND focus, DWORD flags,
                                        void* presentParams, void** outDevice) {
    PresentParams8 gameParams = {};
    const bool haveParams = presentParams != nullptr;
    if (haveParams) gameParams = *static_cast<const PresentParams8*>(presentParams);

    present::Plan plan;
    if (haveParams) plan = present::MakePlan(&gameParams, focus);

    if (haveParams) {
        LogAt(1, "CreateDevice request: adapter=%u type=%u flags=0x%08lX "
                 "backbuffer=%ux%u fmt=%u count=%u msaa=%u swap=%u "
                 "windowed=%d depth=%u/%u",
              adapter, type, static_cast<unsigned long>(flags),
              gameParams.BackBufferWidth, gameParams.BackBufferHeight,
              gameParams.BackBufferFormat, gameParams.BackBufferCount,
              gameParams.MultiSampleType, gameParams.SwapEffect,
              static_cast<int>(gameParams.Windowed),
              gameParams.EnableAutoDepthStencil, gameParams.AutoDepthStencilFormat);
        if (plan.active) {
            LogAt(1, "CreateDevice override: windowed %dx%d, 4:3 render %dx%d",
                  plan.backW, plan.backH, plan.renderW, plan.renderH);
        }
    }

    void* useParams = plan.active ? static_cast<void*>(&plan.params) : presentParams;
    HRESULT hr = g_realCreateDevice(self, adapter, type, focus, flags,
                                    useParams, outDevice);

    if (FAILED(hr) && plan.active) {
        LogAt(0, "windowed CreateDevice failed (0x%08lX); retrying with the game's params",
              static_cast<unsigned long>(hr));
        plan.active = false;
        hr = g_realCreateDevice(self, adapter, type, focus, flags,
                                presentParams, outDevice);
    }

    if (SUCCEEDED(hr) && outDevice && *outDevice) {
        LogAt(1, "CreateDevice ok, device=%p", *outDevice);
        g_device = *outDevice;
        g_hwnd = focus;
        if (!g_deviceHooked) {
            g_deviceHooked = true;
            PatchDeviceVtable(*outDevice);
        }
        present::OnDeviceCreated(*outDevice, plan, focus);
    } else {
        LogAt(0, "CreateDevice failed: hr=0x%08lX", static_cast<unsigned long>(hr));
    }
    return hr;
}

static bool HookD3D8(void* d3d) {
    void** vt = *reinterpret_cast<void***>(d3d);
    if (!vt || !IsRealCode(vt[0])) {
        LogAt(0, "IDirect3D8 vtable is not in the real d3d8.dll; refusing to hook");
        return false;
    }

    DWORD oldProtect = 0;
    const SIZE_T bytes = 16 * sizeof(void*);
    if (!VirtualProtect(vt, bytes, PAGE_READWRITE, &oldProtect)) {
        LogAt(0, "VirtualProtect(IDirect3D8 vtable) failed: %lu", GetLastError());
        return false;
    }
    g_realCreateDevice = reinterpret_cast<CreateDeviceFn>(vt[15]);
    vt[15] = reinterpret_cast<void*>(&Hook_CreateDevice);
    DWORD ignored = 0;
    VirtualProtect(vt, bytes, oldProtect, &ignored);

    LogAt(1, "IDirect3D8::CreateDevice hooked");
    return true;
}

static bool InitReal() {
    wchar_t sys[MAX_PATH] = {};
    const UINT n = GetSystemDirectoryW(sys, MAX_PATH);
    if (!n || n >= MAX_PATH) {
        LogAt(0, "GetSystemDirectoryW failed: %lu", GetLastError());
        return false;
    }

    wchar_t path[MAX_PATH + 32] = {};
    _snwprintf_s(path, MAX_PATH + 32, _TRUNCATE, L"%s\\d3d8.dll", sys);

    g_realDll = LoadLibraryW(path);
    if (!g_realDll) {
        LogAt(0, "could not load real d3d8.dll (%ls): %lu", path, GetLastError());
        return false;
    }

    g_realCreate8 = reinterpret_cast<Create8Fn>(GetProcAddress(g_realDll, "Direct3DCreate8"));
    if (!g_realCreate8) {
        LogAt(0, "real d3d8.dll has no Direct3DCreate8 export");
        return false;
    }

    ReadImageRange(g_realDll);

    g_code = static_cast<unsigned char*>(
        VirtualAlloc(nullptr, kCodeSize, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!g_code) {
        LogAt(0, "VirtualAlloc(thunk pool) failed: %lu", GetLastError());
        return false;
    }

    LogAt(1, "real d3d8 loaded from %ls (base %p, image size %lu)",
          path, g_realBase, g_realSize);
    return true;
}

static std::once_flag g_once;
static bool g_ok = false;

bool Ensure() {
    std::call_once(g_once, []() { g_ok = InitReal(); });
    return g_ok;
}

void* RealDeviceSlot(int slot) {
    if (slot < 0 || slot > kMaxCopiedSlot) return nullptr;
    return g_origSlot[slot];
}

void* Device() { return g_device; }

static void* Create8(unsigned int sdk) {
    if (!Ensure()) return nullptr;

    void* d3d = g_realCreate8(sdk);
    if (!d3d) {
        LogAt(0, "real Direct3DCreate8 returned null");
        return nullptr;
    }

    if (!g_d3dHooked) {
        g_d3dHooked = true;
        HookD3D8(d3d);
    } else {
        LogAt(1, "Direct3DCreate8 called again; only the first IDirect3D8 is hooked");
    }
    return d3d;
}

void ProxyShutdown() {
    const hooks::Stats& s = hooks::GetStats();
    LogAt(1, "stats: presents=%llu draws=%llu up=%llu indexed=%llu texSet=%llu texMade=%llu",
          static_cast<unsigned long long>(s.presents),
          static_cast<unsigned long long>(s.draws),
          static_cast<unsigned long long>(s.drawsUp),
          static_cast<unsigned long long>(s.drawsIndexed),
          static_cast<unsigned long long>(s.texturesSet),
          static_cast<unsigned long long>(s.texturesMade));
    const tex::Stats& t = tex::GetStats();
    LogAt(1, "textures: loaded=%u matched=%u replaced=%u failed=%u released=%u swept=%u",
          t.loaded, t.matched, t.replaced, t.failed, t.released, t.swept);
    // Do not release D3D objects or FreeLibrary during process teardown.
}

} // namespace rec2

// ---------------------------------------------------------------------------
// d3d8.dll exports. Names are aliased in Recemoddar2.def to the __stdcall
// decorated symbols the game imports.
// ---------------------------------------------------------------------------

extern "C" void* __stdcall Direct3DCreate8(unsigned int sdk) {
    return rec2::Create8(sdk);
}

extern "C" int __stdcall ValidateVertexShader(DWORD* a, DWORD b, DWORD* c,
                                              DWORD d, DWORD* e) {
    using Fn = int (WINAPI*)(DWORD*, DWORD, DWORD*, DWORD, DWORD*);
    static Fn f = nullptr;
    if (!rec2::Ensure()) return 1;
    if (!f) f = reinterpret_cast<Fn>(
        GetProcAddress(reinterpret_cast<HMODULE>(rec2::g_realDll), "ValidateVertexShader"));
    return f ? f(a, b, c, d, e) : 1;
}

extern "C" int __stdcall ValidatePixelShader(DWORD* a, DWORD* b, DWORD c, DWORD* d) {
    using Fn = int (WINAPI*)(DWORD*, DWORD*, DWORD, DWORD*);
    static Fn f = nullptr;
    if (!rec2::Ensure()) return 1;
    if (!f) f = reinterpret_cast<Fn>(
        GetProcAddress(reinterpret_cast<HMODULE>(rec2::g_realDll), "ValidatePixelShader"));
    return f ? f(a, b, c, d) : 1;
}

extern "C" void __stdcall DebugSetMute(void) {
    using Fn = void (WINAPI*)(void);
    static Fn f = nullptr;
    if (!rec2::Ensure()) return;
    if (!f) f = reinterpret_cast<Fn>(
        GetProcAddress(reinterpret_cast<HMODULE>(rec2::g_realDll), "DebugSetMute"));
    if (f) f();
}
