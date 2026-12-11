// 32-bit smoke test for the Recemoddar2 d3d8 proxy.
//
// 1. Loads the proxy and calls Direct3DCreate8.
// 2. Creates a hidden window and calls IDirect3D8::CreateDevice through the
//    proxy's hooked vtable slot.
// 3. Issues BeginScene/Clear/EndScene/Present through the hooked device
//    vtable, then releases both objects.
//
// Passing means the proxy loads the real d3d8.dll, the CreateDevice hook runs,
// the device vtable is patched in place, and the arity-agnostic thunks forward
// correctly.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdio>
#include <cstring>

using Create8Fn = void* (WINAPI*)(unsigned int);

struct PresentParameters8 {
    unsigned int BackBufferWidth;
    unsigned int BackBufferHeight;
    unsigned int BackBufferFormat;
    unsigned int BackBufferCount;
    unsigned int MultiSampleType;
    unsigned int SwapEffect;
    HWND         hDeviceWindow;
    int          Windowed;
    int          EnableAutoDepthStencil;
    unsigned int AutoDepthStencilFormat;
    unsigned int Flags;
    unsigned int FullScreen_RefreshRateInHz;
    unsigned int FullScreen_PresentationInterval;
};

using CreateDeviceFn = long (WINAPI*)(void* self, unsigned int adapter,
                                      unsigned int deviceType, HWND focus,
                                      unsigned int flags,
                                      PresentParameters8* pp, void** outDevice);
using SimpleFn = long (WINAPI*)(void* self);
using ClearFn  = long (WINAPI*)(void* self, unsigned int count, const void* rects,
                                unsigned int flags, unsigned int colour, float z,
                                unsigned int stencil);
using PresentFn = long (WINAPI*)(void* self, const void* src, const void* dst,
                                 HWND overrideWindow, const void* dirty);
using ResetFn   = long (WINAPI*)(void* self, PresentParameters8* pp);
using TestCoopFn = long (WINAPI*)(void* self);
using CreateTextureFn = long (WINAPI*)(void* self, unsigned int w, unsigned int h,
                                       unsigned int levels, unsigned int usage,
                                       unsigned int format, unsigned int pool,
                                       void** outTex);
using ReleaseFn = unsigned long (WINAPI*)(void* self);

static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    return DefWindowProcA(h, m, w, l);
}

static HWND MakeHiddenWindow() {
    WNDCLASSA wc = {};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleA(nullptr);
    wc.lpszClassName = "Rec2Smoke";
    RegisterClassA(&wc);
    return CreateWindowExA(0, "Rec2Smoke", "rec2 smoke", WS_OVERLAPPEDWINDOW,
                           0, 0, 64, 64, nullptr, nullptr, wc.hInstance, nullptr);
}

int main(int argc, char** argv) {
    const char* dll = (argc > 1) ? argv[1] : "d3d8.dll";

    HMODULE mod = LoadLibraryA(dll);
    if (!mod) {
        std::printf("LoadLibraryA(%s) failed: %lu\n", dll, GetLastError());
        return 1;
    }

    auto create8 = reinterpret_cast<Create8Fn>(GetProcAddress(mod, "Direct3DCreate8"));
    if (!create8) {
        std::printf("Direct3DCreate8 export not found\n");
        return 2;
    }

    void* d3d = create8(220);
    std::printf("Direct3DCreate8 -> %p\n", d3d);
    if (!d3d) return 3;

    HWND hwnd = MakeHiddenWindow();
    if (!hwnd) {
        std::printf("CreateWindowExA failed: %lu\n", GetLastError());
        return 4;
    }

    PresentParameters8 pp = {};
    pp.BackBufferWidth = 64;
    pp.BackBufferHeight = 64;
    pp.BackBufferFormat = 22;      // D3DFMT_X8R8G8B8
    pp.BackBufferCount = 1;
    pp.SwapEffect = 1;             // D3DSWAPEFFECT_DISCARD
    pp.hDeviceWindow = hwnd;
    pp.Windowed = 1;
    pp.EnableAutoDepthStencil = 1;
    pp.AutoDepthStencilFormat = 80; // D3DFMT_D16

    void** d3dVt = *reinterpret_cast<void***>(d3d);
    auto createDevice = reinterpret_cast<CreateDeviceFn>(d3dVt[15]);

    // Optional: mimic the proxy's windowed override exactly (COPY_VSYNC +
    // LOCKABLE_BACKBUFFER at 1280x720) to test Reset with those params.
    bool gameParams = false;
    for (int i = 2; i < argc; ++i)
        if (std::strcmp(argv[i], "--gameparams") == 0) gameParams = true;
    if (gameParams) {
        pp.BackBufferWidth = 1280;
        pp.BackBufferHeight = 720;
        pp.SwapEffect = 4;   // D3DSWAPEFFECT_COPY_VSYNC
        pp.Flags = 1;        // D3DPRESENTFLAG_LOCKABLE_BACKBUFFER
    }

    void* device = nullptr;
    long hr = createDevice(d3d, 0, 1 /*HAL*/, hwnd,
                           0x20 /*SOFTWARE_VERTEXPROCESSING*/, &pp, &device);
    if (hr < 0 || !device) {
        std::printf("HAL CreateDevice failed: hr=0x%08lX, trying REF\n",
                    static_cast<unsigned long>(hr));
        hr = createDevice(d3d, 0, 2 /*REF*/, hwnd, 0x20, &pp, &device);
    }
    std::printf("CreateDevice -> hr=0x%08lX device=%p\n",
                static_cast<unsigned long>(hr), device);

    if (hr >= 0 && device) {
        void** devVt = *reinterpret_cast<void***>(device);
        auto begin   = reinterpret_cast<SimpleFn>(devVt[34]);
        auto end     = reinterpret_cast<SimpleFn>(devVt[35]);
        auto clear   = reinterpret_cast<ClearFn>(devVt[36]);
        auto present = reinterpret_cast<PresentFn>(devVt[15]);
        auto release = reinterpret_cast<ReleaseFn>(devVt[2]);

        begin(device);
        clear(device, 0, nullptr, 1 /*TARGET*/, 0x000000FFu, 1.0f, 0);
        end(device);
        present(device, nullptr, nullptr, nullptr, nullptr);

        const bool doReset = (argc > 2 && std::strcmp(argv[2], "--reset") == 0);
        if (doReset) {
            auto testCoop = reinterpret_cast<TestCoopFn>(devVt[3]);
            auto reset    = reinterpret_cast<ResetFn>(devVt[14]);

            // Optionally hold many default-pool textures across the Reset, to
            // see whether outstanding default-pool resources block it.
            const bool withTextures = (argc > 3 && std::strcmp(argv[3], "--textures") == 0);
            const bool managedTextures = (argc > 3 && std::strcmp(argv[3], "--managed") == 0);
            void* textures[64] = {};
            if (withTextures || managedTextures) {
                auto createTex = reinterpret_cast<CreateTextureFn>(devVt[20]);
                const unsigned int pool = managedTextures ? 1u : 0u;  // MANAGED / DEFAULT
                for (int i = 0; i < 64; ++i) {
                    createTex(device, 64, 64, 1, 0, 22 /*X8R8G8B8*/, pool,
                              &textures[i]);
                }
                std::printf("held %d %s-pool textures across reset\n", 64,
                            managedTextures ? "managed" : "default");
            }

            std::printf("TestCooperativeLevel -> 0x%08lX\n",
                        static_cast<unsigned long>(testCoop(device)));
            const long rh = reset(device, &pp);
            std::printf("Reset(same pp) -> 0x%08lX\n",
                        static_cast<unsigned long>(rh));
            if (rh >= 0) {
                begin(device);
                clear(device, 0, nullptr, 1, 0x0000FF00u, 1.0f, 0);
                end(device);
                present(device, nullptr, nullptr, nullptr, nullptr);
                std::printf("presented after reset\n");
            }
            if (withTextures || managedTextures) {
                auto releaseTex = reinterpret_cast<ReleaseFn>(devVt[2]);
                for (int i = 0; i < 64; ++i)
                    if (textures[i]) releaseTex(textures[i]);
            }
        }

        release(device);
        std::printf("device released\n");
    }

    auto releaseD3D = reinterpret_cast<ReleaseFn>(
        (*reinterpret_cast<void***>(d3d))[2]);
    releaseD3D(d3d);

    DestroyWindow(hwnd);
    std::printf("smoke test done\n");
    return (hr < 0 || !device) ? 5 : 0;
}
