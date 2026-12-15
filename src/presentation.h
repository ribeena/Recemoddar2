#pragma once

#include "d3d8_min.h"

namespace rec2 {
namespace present {

struct Plan {
    bool active = false;
    bool borderless = false;
    int  backW = 0;
    int  backH = 0;
    int  renderW = 0;
    int  renderH = 0;
    PresentParams8 params{};
};

// Decide what to pass to CreateDevice/Reset from the game's parameters and the
// [Display] config. active == false means "leave the game alone".
Plan MakePlan(const PresentParams8* game, HWND hwnd);

// Called after the real CreateDevice succeeded.
void OnDeviceCreated(void* device, const Plan& plan, HWND hwnd);

// Reset: release the offscreen resources and return the params to pass to the
// real Reset. The returned pointer is valid until the next Reset.
const PresentParams8* PrepareReset(void* device, const PresentParams8* game, HWND hwnd);
void OnResetDone(void* device);

// Pre-call hooks from the device thunks (they may rewrite stack arguments).
void BeforePresent(void* device);
void BeforeFrame(void* device);
void BeforeSetRenderTarget(DWORD* frame);
void BeforeCopyRects(DWORD* frame);
void BeforeSetViewport(DWORD* frame);
void BeforeClear(DWORD* frame);
void BeforeDraw(int slot);

// SetVertexShader also carries the fixed-function FVF; used to tell 2D from 3D.
void OnSetFvf(DWORD fvf);

// DrawPrimitiveUP: rewrite the 2D vertex batch for wide mode before submission.
void OnDrawPrimitiveUP(DWORD* frame);

bool Active();

// The 2D layer map for the frame being drawn: design (raw/2) units are placed
// at screen x = design * sx + offX. Exposed for the mid-function hooks, which
// have to rewrite the game's own quad locals to hit a screen rectangle.
struct LayerView {
    float sx = 1.0f;
    float sy = 1.0f;
    float offX = 0.0f;
    float offY = 0.0f;
    float width = 0.0f;
};
LayerView CurrentLayer();
int RenderWidth();
int RenderHeight();

// True while the wide layer is installed (aspect = wide and the retail exe
// was recognised). Layout hooks must check this, not the frame aspect: a 16:9
// window presenting a 4:3 image is still 4:3 play.
bool Wide();

// Register a texture the game created as its own render target (e.g. the
// dungeon pause/echo surfaces).  These are tracked so the 2D batcher can
// auto-apply `fill` to them.
void NoteGameRtTexture(void* texture);

} // namespace present
} // namespace rec2
