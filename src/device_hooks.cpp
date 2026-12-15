#include "device_hooks.h"
#include "config.h"
#include "log.h"
#include "model_patch.h"
#include "presentation.h"
#include "runtime_patch.h"
#include "texture_patch.h"

#include <cstring>

namespace rec2 {
namespace hooks {

static Stats g_stats;
static uint64_t g_frame = 0;

// Resource-creation counters by pool, so a lost-device reset failure can be
// traced to outstanding default-pool resources (which block D3D8 Reset).
static unsigned g_texDefault = 0, g_texManaged = 0;
static unsigned g_vbDefault = 0,  g_vbManaged = 0;
static unsigned g_ibDefault = 0,  g_ibManaged = 0;
static unsigned g_rtCreated = 0,  g_dsCreated = 0;

static const char* SlotName(int slot) {
    switch (slot) {
    case 3:  return "TestCooperativeLevel";
    case 14: return "Reset";
    case 15: return "Present";
    case 20: return "CreateTexture";
    case 23: return "CreateVertexBuffer";
    case 24: return "CreateIndexBuffer";
    case 29: return "UpdateTexture";
    case 31: return "SetRenderTarget";
    case 34: return "BeginScene";
    case 35: return "EndScene";
    case 36: return "Clear";
    case 37: return "SetTransform";
    case 40: return "SetViewport";
    case 42: return "SetMaterial";
    case 44: return "SetLight";
    case 46: return "LightEnable";
    case 50: return "SetRenderState";
    case 61: return "SetTexture";
    case 63: return "SetTextureStageState";
    case 70: return "DrawPrimitive";
    case 71: return "DrawIndexedPrimitive";
    case 72: return "DrawPrimitiveUP";
    case 76: return "SetVertexShader";
    case 77: return "SetPixelShader";
    case 83: return "SetStreamSource";
    case 85: return "SetIndices";
    default: return "device";
    }
}

static const char* RenderStateName(DWORD s) {
    switch (s) {
    case 7:   return "ZENABLE";
    case 8:   return "FILLMODE";
    case 9:   return "SHADEMODE";
    case 14:  return "ZWRITEENABLE";
    case 15:  return "ALPHATESTENABLE";
    case 19:  return "SRCBLEND";
    case 20:  return "DESTBLEND";
    case 22:  return "CULLMODE";
    case 23:  return "ZFUNC";
    case 24:  return "ALPHAREF";
    case 25:  return "ALPHAFUNC";
    case 27:  return "ALPHABLENDENABLE";
    case 28:  return "FOGENABLE";
    case 34:  return "FOGCOLOR";
    case 36:  return "FOGSTART";
    case 37:  return "FOGEND";
    case 50:  return "SetRenderState";
    case 137: return "LIGHTING";
    case 139: return "AMBIENT";
    case 140: return "FOGVERTEXMODE";
    case 141: return "COLORVERTEX";
    case 168: return "COLORWRITEENABLE";
    default:  return nullptr;
    }
}

static const char* StageStateName(DWORD t) {
    switch (t) {
    case 1:  return "COLOROP";
    case 2:  return "COLORARG1";
    case 3:  return "COLORARG2";
    case 4:  return "ALPHAOP";
    case 5:  return "ALPHAARG1";
    case 6:  return "ALPHAARG2";
    case 16: return "MAGFILTER";
    case 17: return "MINFILTER";
    case 18: return "MIPFILTER";
    case 21: return "MAXANISOTROPY";
    default: return nullptr;
    }
}

static const char* TransformName(DWORD s) {
    switch (s) {
    case 2:   return "view";
    case 3:   return "projection";
    case 256: return "world";
    default:
        if (s >= 16 && s < 256) return "texture";
        return nullptr;
    }
}

static bool Readable(const void* p, size_t n) {
    if (!p) return false;
    MEMORY_BASIC_INFORMATION mbi = {};
    size_t done = 0;
    while (done < n) {
        const BYTE* q = static_cast<const BYTE*>(p) + done;
        if (!VirtualQuery(q, &mbi, sizeof(mbi))) return false;
        if (mbi.State != MEM_COMMIT) return false;
        if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
        const size_t chunk = mbi.RegionSize -
            (reinterpret_cast<size_t>(q) - reinterpret_cast<size_t>(mbi.BaseAddress));
        if (!chunk) return false;
        done += chunk;
    }
    return true;
}

static void OnPresent() {
    ++g_stats.presents;
    ++g_frame;
    if (g_stats.presents % 600 == 0) {
        LogAt(1, "frame %llu: presents=%llu draws=%llu up=%llu indexed=%llu "
                 "texSet=%llu texMade=%llu",
              static_cast<unsigned long long>(g_frame),
              static_cast<unsigned long long>(g_stats.presents),
              static_cast<unsigned long long>(g_stats.draws),
              static_cast<unsigned long long>(g_stats.drawsUp),
              static_cast<unsigned long long>(g_stats.drawsIndexed),
              static_cast<unsigned long long>(g_stats.texturesSet),
              static_cast<unsigned long long>(g_stats.texturesMade));
        LogAt(1, "resources: tex default/managed=%u/%u vb=%u/%u ib=%u/%u rt=%u ds=%u",
              g_texDefault, g_texManaged, g_vbDefault, g_vbManaged,
              g_ibDefault, g_ibManaged, g_rtCreated, g_dsCreated);
    }
}

void Dispatch(int slot, DWORD* frame) {
    if (!Cfg().enableDeviceHooks) return;

    switch (slot) {
    case 15:
        present::BeforePresent(reinterpret_cast<void*>(frame[1]));
        OnPresent();
        tex::OnPresent();
        model::OnPresent();
        return;

    case 14:
        LogAt(1, "Reset(presentationParameters=%p)", reinterpret_cast<void*>(frame[2]));
        g_stats = {};
        g_texDefault = g_texManaged = 0;
        g_vbDefault = g_vbManaged = 0;
        g_ibDefault = g_ibManaged = 0;
        g_rtCreated = g_dsCreated = 0;
        return;

    case 20:
        ++g_stats.texturesMade;
        if (frame[7] == 0) ++g_texDefault; else ++g_texManaged;
        LogAt(2, "CreateTexture %ux%u levels=%u usage=0x%08X fmt=0x%08X pool=%u",
              frame[2], frame[3], frame[4], frame[5], frame[6], frame[7]);
        return;

    case 23:
        if (frame[5] == 0) ++g_vbDefault; else ++g_vbManaged;
        LogAt(3, "CreateVertexBuffer length=%u usage=0x%08X fvf=0x%08X pool=%u",
              frame[2], frame[3], frame[4], frame[5]);
        return;

    case 24:
        if (frame[5] == 0) ++g_ibDefault; else ++g_ibManaged;
        LogAt(3, "CreateIndexBuffer length=%u usage=0x%08X fmt=0x%08X pool=%u",
              frame[2], frame[3], frame[4], frame[5]);
        return;

    case 25:
        ++g_rtCreated;
        LogAt(2, "CreateRenderTarget %ux%u fmt=0x%08X msaa=%u q=%u lockable=%u",
              frame[2], frame[3], frame[4], frame[5], frame[6], frame[7]);
        return;

    case 26:
        ++g_dsCreated;
        LogAt(2, "CreateDepthStencilSurface %ux%u fmt=0x%08X msaa=%u",
              frame[2], frame[3], frame[4], frame[5]);
        return;

    case 29:
        LogAt(2, "UpdateTexture src=%p dst=%p",
              reinterpret_cast<void*>(frame[2]), reinterpret_cast<void*>(frame[3]));
        return;

    case 28:
        present::BeforeCopyRects(frame);
        return;

    case 31:
        present::BeforeSetRenderTarget(frame);
        LogAt(2, "SetRenderTarget target=%p",
              reinterpret_cast<void*>(frame[2]));
        return;

    case 34:
        present::BeforeFrame(reinterpret_cast<void*>(frame[1]));
        LogAt(3, "BeginScene");
        return;
    case 35:
        LogAt(3, "EndScene");
        return;

    case 36:
        present::BeforeClear(frame);
        LogAt(2, "Clear count=%u flags=0x%08X colour=0x%08X",
              frame[2], frame[4], frame[5]);
        return;

    case 37: {
        const char* name = TransformName(frame[2]);
        LogAt(3, "SetTransform %s (state=%u)",
              name ? name : "?", frame[2]);
        return;
    }

    case 40: {
        present::BeforeSetViewport(frame);
        struct Viewport8 { DWORD X, Y, Width, Height; float MinZ, MaxZ; };
        const Viewport8* vp = reinterpret_cast<const Viewport8*>(frame[2]);
        if (Readable(vp, sizeof(Viewport8))) {
            LogAt(2, "SetViewport x=%u y=%u w=%u h=%u z=[%.3f..%.3f]",
                  vp->X, vp->Y, vp->Width, vp->Height, vp->MinZ, vp->MaxZ);
        } else {
            LogAt(2, "SetViewport %p", reinterpret_cast<void*>(frame[2]));
        }
        return;
    }

    case 42:
        LogAt(3, "SetMaterial %p", reinterpret_cast<void*>(frame[2]));
        return;

    case 44:
        LogAt(3, "SetLight index=%u %p", frame[2], reinterpret_cast<void*>(frame[3]));
        return;
    case 46:
        LogAt(3, "LightEnable index=%u enable=%u", frame[2], frame[3]);
        return;

    case 50: {
        const char* name = RenderStateName(frame[2]);
        if (name) LogAt(2, "SetRenderState %s = %u", name, frame[3]);
        else      LogAt(3, "SetRenderState #%u = %u", frame[2], frame[3]);
        return;
    }

    case 61:
        ++g_stats.texturesSet;
        tex::BeforeSetTexture(frame);
        LogAt(2, "SetTexture stage=%u tex=%p",
              frame[2], reinterpret_cast<void*>(frame[3]));
        return;

    case 63: {
        const char* name = StageStateName(frame[3]);
        if (name) LogAt(2, "SetTextureStageState stage=%u %s = %u",
                        frame[2], name, frame[4]);
        else      LogAt(3, "SetTextureStageState stage=%u #%u = %u",
                        frame[2], frame[3], frame[4]);
        return;
    }

    case 70:
        present::BeforeDraw(slot);
        ++g_stats.draws;
        LogAt(2, "DrawPrimitive type=%u prims=%u", frame[2], frame[3]);
        return;

    case 71:
        present::BeforeDraw(slot);
        ++g_stats.draws;
        ++g_stats.drawsIndexed;
        LogAt(2, "DrawIndexedPrimitive type=%u minIdx=%u nVerts=%u startIdx=%u prims=%u",
              frame[2], frame[3], frame[4], frame[5], frame[6]);
        return;

    case 72:
        present::OnDrawPrimitiveUP(frame);
        present::BeforeDraw(slot);
        ++g_stats.draws;
        ++g_stats.drawsUp;
        LogAt(2, "DrawPrimitiveUP type=%u prims=%u data=%p stride=%u",
              frame[2], frame[3], reinterpret_cast<void*>(frame[4]), frame[5]);
        return;

    case 76:
        present::OnSetFvf(frame[2]);
        LogAt(2, "SetVertexShader fvf=0x%08X", frame[2]);
        return;

    case 77:
        LogAt(2, "SetPixelShader shader=%p", reinterpret_cast<void*>(frame[2]));
        return;

    case 83:
        LogAt(3, "SetStreamSource stream=%u buf=%p stride=%u offset=%u",
              frame[2], reinterpret_cast<void*>(frame[3]), frame[4], frame[5]);
        return;

    case 85:
        LogAt(3, "SetIndices ib=%p baseVertex=%u",
              reinterpret_cast<void*>(frame[2]), frame[3]);
        return;

    case 3:
        LogAt(3, "TestCooperativeLevel");
        return;

    default:
        LogAt(3, "S%02d %s args=%08X %08X %08X %08X",
              slot, SlotName(slot), frame[2], frame[3], frame[4], frame[5]);
        return;
    }
}

const Stats& GetStats() { return g_stats; }

void NoteCreateTexture(unsigned width, unsigned height, DWORD pool) {
    (void)width; (void)height;
    ++g_stats.texturesMade;
    if (pool == 0) ++g_texDefault; else ++g_texManaged;
}

} // namespace hooks
} // namespace rec2

extern "C" void __cdecl Rec2_Dispatch(int slot, DWORD* frame) {
    rec2::hooks::Dispatch(slot, frame);
}
