#pragma once

// Minimal Direct3D 8 declarations.
//
// The legacy include/d3d8 headers in this repo shadow the modern Windows SDK
// (old basetsd.h) and cannot be put on the include path. Phase 1 only needs a
// handful of structs and constants, so they live here instead of pulling in a
// 20-year-old SDK copy.

#include <windows.h>
#include <cstdint>

namespace rec2 {

// D3DPRESENT_PARAMETERS, exactly as Direct3D 8 defines it.
struct PresentParams8 {
    UINT BackBufferWidth;
    UINT BackBufferHeight;
    UINT BackBufferFormat;
    UINT BackBufferCount;
    UINT MultiSampleType;
    UINT SwapEffect;
    HWND hDeviceWindow;
    BOOL Windowed;
    BOOL EnableAutoDepthStencil;
    UINT AutoDepthStencilFormat;
    DWORD Flags;
    UINT FullScreen_RefreshRateInHz;
    UINT FullScreen_PresentationInterval;
};

struct Viewport8 {
    DWORD X;
    DWORD Y;
    DWORD Width;
    DWORD Height;
    float MinZ;
    float MaxZ;
};

struct SurfaceDesc8 {
    DWORD Format;
    DWORD Type;
    DWORD Usage;
    DWORD Pool;
    UINT Size;
    DWORD MultiSampleType;
    UINT Width;
    UINT Height;
};

struct LockedRect8 {
    INT Pitch;
    void* pBits;
};

// D3DRECT: a clear rectangle for IDirect3DDevice8::Clear.
struct Rect8 {
    LONG x1;
    LONG y1;
    LONG x2;
    LONG y2;
};

namespace d3d8 {

// Device vtable slots (stock Direct3D 8 order).
enum Slot : int {
    kSlotRelease                = 2,
    kSlotTestCooperativeLevel   = 3,
    kSlotReset                  = 14,
    kSlotPresent                = 15,
    kSlotGetBackBuffer          = 16,
    kSlotCreateTexture          = 20,
    kSlotCreateVertexBuffer     = 23,
    kSlotCreateIndexBuffer      = 24,
    kSlotCreateRenderTarget     = 25,
    kSlotCreateDepthStencil     = 26,
    kSlotCopyRects              = 28,
    kSlotUpdateTexture          = 29,
    kSlotSetRenderTarget        = 31,
    kSlotGetRenderTarget        = 32,
    kSlotBeginScene             = 34,
    kSlotEndScene               = 35,
    kSlotClear                  = 36,
    kSlotSetTransform           = 37,
    kSlotSetViewport            = 40,
    kSlotSetMaterial            = 42,
    kSlotSetLight               = 44,
    kSlotLightEnable            = 46,
    kSlotSetRenderState         = 50,
    kSlotGetRenderState         = 51,
    kSlotGetTexture             = 60,
    kSlotSetTexture             = 61,
    kSlotGetTextureStageState   = 62,
    kSlotSetTextureStageState   = 63,
    kSlotDrawPrimitive          = 70,
    kSlotDrawIndexedPrimitive   = 71,
    kSlotDrawPrimitiveUP        = 72,
    kSlotSetVertexShader        = 76,
    kSlotGetVertexShader        = 77,
    kSlotSetStreamSource        = 83,
    kSlotSetIndices             = 85,
    kSlotCreatePixelShader      = 87,
    kSlotSetPixelShader         = 88,
    kSlotGetPixelShader         = 89,
    kSlotDeletePixelShader      = 90,
    kSlotSetPixelShaderConstant = 91,
};

// D3D constants used by the presentation layer.
constexpr DWORD kFmtX8R8G8B8          = 22;
constexpr DWORD kFmtA8R8G8B8          = 21;
constexpr DWORD kFmtD16               = 80;
constexpr DWORD kFmtDxt1              = 0x31545844u;  // 'DXT1'
constexpr DWORD kFmtDxt3              = 0x33545844u;  // 'DXT3'
constexpr DWORD kFmtDxt5              = 0x35545844u;  // 'DXT5'
constexpr DWORD kSwapEffectDiscard    = 1;
constexpr DWORD kSwapEffectCopy       = 3;
constexpr DWORD kSwapEffectCopyVsync  = 4;
constexpr DWORD kIntervalImmediate    = 0x80000000u;
constexpr DWORD kIntervalOne          = 1;
constexpr DWORD kUsageRenderTarget    = 0x00000001u;
constexpr DWORD kPoolDefault          = 0;
constexpr DWORD kPoolManaged          = 1;
constexpr DWORD kMultiSampleNone      = 0;
constexpr DWORD kBackBufferMono       = 0;

constexpr DWORD kClearTarget          = 0x00000001u;

constexpr DWORD kCullNone             = 1;
constexpr DWORD kRsZEnable            = 7;
constexpr DWORD kRsZWriteEnable       = 14;
constexpr DWORD kRsAlphaTestEnable    = 15;
constexpr DWORD kRsCullMode           = 22;
constexpr DWORD kRsAlphaBlendEnable   = 27;
constexpr DWORD kRsFogEnable          = 28;
constexpr DWORD kRsLighting           = 137;

constexpr DWORD kTsColorOp            = 1;
constexpr DWORD kTsColorArg1          = 2;
constexpr DWORD kTsColorArg2          = 3;
constexpr DWORD kTsAlphaOp            = 4;
constexpr DWORD kTsAlphaArg1          = 5;
constexpr DWORD kTsMagFilter          = 16;
constexpr DWORD kTsMinFilter          = 17;
constexpr DWORD kTsMipFilter          = 18;
constexpr DWORD kTsMaxAnisotropy      = 21;
constexpr DWORD kTsTexCoordIndex      = 11;
constexpr DWORD kTsTextureTransform   = 24;

constexpr DWORD kTopSelectArg1        = 2;
constexpr DWORD kTaDiffuse            = 0;
constexpr DWORD kTaTexture            = 2;
constexpr DWORD kTexNone              = 0;
constexpr DWORD kTexPoint             = 1;
constexpr DWORD kTexLinear            = 2;
constexpr DWORD kTexAnisotropic       = 3;
constexpr DWORD kTexTransformDisable  = 0;
constexpr DWORD kTexCoordIndex0       = 0;

constexpr DWORD kPtTriangleList       = 4;
constexpr DWORD kPtTriangleStrip      = 5;

constexpr DWORD kFvfXyzRhw            = 0x004;
constexpr DWORD kFvfDiffuse           = 0x040;
constexpr DWORD kFvfSpecular          = 0x080;
constexpr DWORD kFvfTex1              = 0x100;
constexpr DWORD kFvfXyzRhwDiffuseTex1 = kFvfXyzRhw | kFvfDiffuse | kFvfTex1;

} // namespace d3d8
} // namespace rec2
