// Phase 4: static scene-mesh draw replacement.
//
// The retail loader (Load3D, 0x472836) parses a text .x into a single
// ID3DXMesh with one DrawSubset per material. The scene draw loop
// (0x455191) binds the material and texture for subset i, then calls
// mesh->DrawSubset(i) through the mesh vtable slot at +0xC.
//
// We leave that loader and the collision/floor data derived from it alone.
// Instead:
//   * hook Load3D's entry, run the original untouched, and record
//     mesh -> replacement geometry for the path just loaded;
//   * patch the shared ID3DXMesh vtable's DrawSubset slot in place (all
//     meshes share it), forwarding to the original for every mesh we do not
//     replace;
//   * when a replaced subset is drawn, upload our vertices/indices once and
//     draw them with the material/texture the game just bound;
//   * draw any extra primitives (new objects, indices past the retail subset
//     count) once at the last subset, with their own material texture.  A
//     material name can also ask for the live retail texture by role
//     (`*flooring`, `*walls`) or subset (`*subsetN`), or for an image by file
//     name, so added geometry can follow the player's customisation.
//
// A converter material name (`Material__*`) means "this is still the retail
// surface", so it inherits the live subset texture while the game is supplying
// one (shop wallpaper/flooring, time-of-day backdrop).  When it is not - the
// dungeon .x images are loaded outside the tracked texture registry - a packed
// or next-to-the-glb image from a Blender round-trip is drawn instead of
// leaving whatever texture happened to be bound last.
//
// The replacement is authored in the .x file's own coordinate space (the
// glTF exporter bakes node transforms the same way the engine does), so the
// retail world matrix, lighting and collision keep working unchanged.

#include "model_patch.h"

#include "config.h"
#include "d3d8_min.h"
#include "log.h"
#include "model_loader.h"
#include "proxy.h"
#include "runtime_patch.h"
#include "texture_patch.h"

#include <windows.h>

#include <cmath>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace rec2 {
namespace model {

namespace {

constexpr uintptr_t kImageBase      = 0x400000;
constexpr uintptr_t kLoad3DVa       = 0x472836;
constexpr uintptr_t kLoad3DResume   = 0x47283F;  // after the 9-byte prologue
constexpr uintptr_t kDeviceGlobalVa = 0x73DFCBC;

constexpr uint32_t kFvf             = model::kVertexFvf;  // 0x152
constexpr uint32_t kStride          = model::kVertexStride;

constexpr int kMeshSlotGetFvf    = 6;   // vtable byte offset 0x18
constexpr int kMeshSlotDrawSubset = 3;  // vtable byte offset 0x0C

constexpr DWORD kD3dFmtIndex16 = 101;
constexpr DWORD kD3dFmtIndex32 = 102;

constexpr DWORD kUsageWriteOnly = 0x0008;
constexpr DWORD kPoolManaged    = 1;

uintptr_t Va(uintptr_t va) { return patch::Base() + (va - kImageBase); }

using Load3DFn     = int (__cdecl*)(void* out, char* filename, int arg3);
using DrawSubsetFn = HRESULT (__stdcall*)(void* self, DWORD attribId);
using SetFvfFn     = HRESULT (WINAPI*)(void* self, DWORD fvf);
using DrawUpFn     = HRESULT (WINAPI*)(void* self, DWORD primType, UINT minIndex,
                                       UINT numVertices, UINT primitiveCount,
                                       const void* indexData, DWORD indexFormat,
                                       const void* vertexData, UINT stride);
using CreateVbFn   = HRESULT (WINAPI*)(void* self, UINT length, DWORD usage,
                                       DWORD fvf, DWORD pool, void** out);
using CreateIbFn   = HRESULT (WINAPI*)(void* self, UINT length, DWORD usage,
                                       DWORD format, DWORD pool, void** out);
using LockFn       = HRESULT (WINAPI*)(void* self, UINT offset, UINT size,
                                       void** data, DWORD flags);
using UnlockFn     = HRESULT (WINAPI*)(void* self);
using ReleaseFn    = ULONG (WINAPI*)(void* self);
using SetStreamFn  = HRESULT (WINAPI*)(void* self, UINT stream, void* vb, UINT stride);
using SetIndicesFn = HRESULT (WINAPI*)(void* self, void* ib, UINT baseVertex);
using DrawIndexedFn = HRESULT (WINAPI*)(void* self, DWORD primType, UINT minIndex,
                                        UINT numVertices, UINT startIndex,
                                        UINT primitiveCount);
using GetStateFn   = HRESULT (WINAPI*)(void* self, DWORD state, DWORD* value);
using SetStateFn   = HRESULT (WINAPI*)(void* self, DWORD state, DWORD value);
using GetTextureFn = HRESULT (WINAPI*)(void* self, DWORD stage, void** texture);
using SetTextureFn = HRESULT (WINAPI*)(void* self, DWORD stage, void* texture);

constexpr int kDevSlotCreateVertexBuffer = 23;
constexpr int kDevSlotCreateIndexBuffer  = 24;

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------

Load3DFn     g_load3d = nullptr;
void*        g_load3dTarget = nullptr;
void*        g_load3dResume = nullptr;

DrawSubsetFn g_origDrawSubset = nullptr;
std::unordered_set<void**> g_hookedVtables;

struct GpuPart {
    void* vb = nullptr;
    void* ib = nullptr;
    UINT indexCount = 0;
    UINT vertexCount = 0;
    bool index32 = true;
    bool attempted = false;
};

struct Replacement {
    std::wstring file;
    model::Mesh mesh;
    std::vector<GpuPart> gpu;   // parallel to mesh.parts
    bool indexByPrimitive = false;
    bool firstDrawLogged = false;
    unsigned drawLogs = 0;
    // Number of DrawSubset indices the retail model has.  Parts past this are
    // additions (e.g. a new object in Blender) and are drawn with the last
    // retail subset, since the engine will never call their index.
    uint32_t subsetCount = 0;
    // Textures created from the replacement's own material images, keyed by
    // material name + image index.  Nullptr entries cache a failed load.
    std::unordered_map<std::string, void*> textureCache;
    std::vector<void*> ownedTextures;
};

// What the game had bound to stage 0 the last time it drew a retail subset.
// A replacement part that keeps the retail slot inherits this automatically,
// but added geometry can ask for it by role (`*flooring`) or index
// (`*subsetN`), which is what makes the player's chosen floor/wallpaper follow
// a hand-authored object.
struct SubsetBinding {
    void* texture = nullptr;
    std::string path;
};

std::unordered_map<void*, std::shared_ptr<Replacement>> g_models;
std::unordered_map<void*, std::wstring> g_meshFiles;  // debug: mesh -> Load3D path
std::unordered_map<void*, unsigned> g_diagDraws;      // debug: logged subsets per mesh
std::unordered_map<void*, std::map<DWORD, SubsetBinding>> g_subsetBindings;
CRITICAL_SECTION g_cs;
bool g_csInit = false;
bool g_installed = false;
bool g_drawEnabled = true;
int  g_toggleVk = 0;
bool g_toggleDown = false;
uint64_t g_loads = 0;
uint64_t g_replacedDraws = 0;
// Material names already reported as skipped, so the log says it once.
std::unordered_set<std::string> g_skipLogged;
// Material names already reported as animated.
std::unordered_set<std::string> g_animLogged;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

std::wstring Lower(std::wstring s) {
    for (wchar_t& c : s) c = static_cast<wchar_t>(std::towlower(c));
    return s;
}

std::wstring AnsiToWide(const char* s) {
    if (!s || !*s) return std::wstring();
    const int n = MultiByteToWideChar(CP_ACP, 0, s, -1, nullptr, 0);
    if (n <= 1) return std::wstring();
    std::wstring w(static_cast<size_t>(n - 1), L'\0');
    MultiByteToWideChar(CP_ACP, 0, s, -1, &w[0], n);
    return w;
}

bool FileExists(const std::wstring& path) {
    const DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

std::string AsciiLower(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string BaseName(std::string path) {
    for (char& c : path) if (c == '\\') c = '/';
    const size_t slash = path.find_last_of('/');
    return (slash == std::string::npos) ? path : path.substr(slash + 1);
}

std::string ExtLower(const std::string& name) {
    const size_t dot = name.find_last_of('.');
    if (dot == std::string::npos) return std::string();
    return AsciiLower(name.substr(dot));
}

bool LooksLikeImageName(const std::string& name) {
    const std::string ext = ExtLower(name);
    return ext == ".bmp" || ext == ".tga" || ext == ".dds" || ext == ".png"
        || ext == ".jpg" || ext == ".jpeg";
}

// Materials the exporter writes from the .x keep their generated names.  They
// mean "this part is still retail" and inherit the live subset texture, so the
// player's floor/wallpaper swaps keep working.  A name an author typed is an
// explicit choice and may carry its own image.
bool IsGeneratedMaterialName(const std::string& name) {
    const std::string n = AsciiLower(name);
    return n.empty() || n.compare(0, 10, "material__") == 0
        || n == "xof_default" || n == "nohit" || n == "material";
}

// A material named in [Models] SkipMaterials is never drawn. The use case is
// water: a converted .x carries the retail `mizu` plane, but the engine draws
// that surface itself with the animated `waterfile:` frames, so a replacement
// plane textured with the static `water.bmp` sits on top of the animation and
// hides it. Skipping the replacement material leaves the engine's own water
// visible and the replacement only contributes the geometry around it.
//
// `[Models] AnimateMaterials` is the other side of the same decision: when the
// engine's water does not cover the replacement's layout, keeping the plane and
// binding the live sequence frames to it makes the mod's own geometry animate.
const std::string* PartMaterialName(const Replacement& rep, const Part& part) {
    if (part.materialIndex < 0 ||
        static_cast<size_t>(part.materialIndex) >= rep.mesh.materials.size()) {
        return nullptr;
    }
    const std::string& name =
        rep.mesh.materials[static_cast<size_t>(part.materialIndex)].name;
    return name.empty() ? nullptr : &name;
}

// The `#tag` an author put on the material, which is how a surface asks for a
// shader (`shop_window#glass`).  The loader has already split it off the name,
// so the exact-name rules above keep matching.
const std::string* PartMaterialTag(const Replacement& rep, const Part& part) {
    if (part.materialIndex < 0 ||
        static_cast<size_t>(part.materialIndex) >= rep.mesh.materials.size()) {
        return nullptr;
    }
    const std::string& tag =
        rep.mesh.materials[static_cast<size_t>(part.materialIndex)].tag;
    return tag.empty() ? nullptr : &tag;
}

// Tags the renderer will act on.  Everything else is reported once so a typo
// in Blender does not look like a shader that silently never runs.
bool KnownEffectTag(const std::string& tag) {
    static const char* kTags[] = { "glass", "floor", "godray", "hidden",
                                   "shimmer", "surface", "water" };
    for (const char* known : kTags) {
        if (AsciiLower(tag) == known) return true;
    }
    return false;
}

bool MaterialInList(const Replacement& rep, const Part& part,
                    const std::vector<std::wstring>& list) {
    if (list.empty()) return false;
    const std::string* name = PartMaterialName(rep, part);
    if (!name) return false;
    const std::wstring wide = Lower(AnsiToWide(name->c_str()));
    for (const std::wstring& item : list) {
        if (wide == item) return true;
    }
    return false;
}

bool MaterialSkipped(const Replacement& rep, const Part& part) {
    if (!MaterialInList(rep, part, Cfg().models.skipMaterials)) return false;
    const std::string* name = PartMaterialName(rep, part);
    if (name) {
        bool log = false;
        EnterCriticalSection(&g_cs);
        log = g_skipLogged.insert(AsciiLower(*name)).second;
        LeaveCriticalSection(&g_cs);
        if (log) LogAt(1, "models: skipping material %s", name->c_str());
    }
    return true;
}

// Animated material texture: the live frame for the current tick, or nullptr to
// resolve the part normally. The sequence is discovered by the texture seam when
// the engine loads the stage's frames (all 30 water images), so no manifest is
// needed for retail art; an authored sheet works through the same sequence rule.
void* AnimateMaterialTexture(const Replacement& rep, const Part& part) {
    if (!MaterialInList(rep, part, Cfg().models.animateMaterials)) return nullptr;
    if (MaterialInList(rep, part, Cfg().models.skipMaterials)) return nullptr;
    const std::wstring& hint = Cfg().models.animateSequence;
    const wchar_t* filter = hint.empty() ? nullptr : hint.c_str();

    const int count = tex::SequenceFrameCount(filter);
    if (count <= 0) return nullptr;
    const int fps = Cfg().models.animateFps > 0 ? Cfg().models.animateFps : 20;
    const int frame = static_cast<int>(
        (static_cast<uint64_t>(GetTickCount()) * static_cast<uint64_t>(fps) / 1000) %
        static_cast<uint64_t>(count));
    void* texture = tex::SequenceFrameTexture(filter, frame);
    if (!texture) return nullptr;

    bool log = false;
    const std::string* name = PartMaterialName(rep, part);
    if (name) {
        EnterCriticalSection(&g_cs);
        log = g_animLogged.insert(AsciiLower(*name)).second;
        LeaveCriticalSection(&g_cs);
        if (log) {
            LogAt(1, "models: material %s plays %d-frame sequence at %d fps",
                  name->c_str(), count, fps);
        }
    }
    return texture;
}

bool RoleMatchesPath(const std::string& path, const std::string& role) {
    std::string p = AsciiLower(path);
    for (char& c : p) if (c == '\\') c = '/';
    const std::string base = BaseName(p);
    if (role == "flooring" || role == "floor") {
        return p.find("/floor/") != std::string::npos
            || base.compare(0, 4, "yuka") == 0;
    }
    if (role == "walls" || role == "wall" || role == "wallpaper") {
        return p.find("/wall/") != std::string::npos
            || base.compare(0, 4, "kabe") == 0;
    }
    if (role == "ceiling" || role == "ceil") {
        return p.find("tenjou") != std::string::npos
            || p.find("/ceil") != std::string::npos;
    }
    if (role == "exterior" || role == "outside") {
        return p.find("soto") != std::string::npos
            || base.compare(0, 3, "bg_") == 0
            || p.find("/sky") != std::string::npos;
    }
    return false;
}

// <exe>\<overrideDir>\<x path with .x replaced by .glb/.gltf/.obj>
bool FindOverride(const char* gamePath, std::wstring& found) {
    found.clear();
    if (!gamePath || !*gamePath) return false;

    std::wstring rel = AnsiToWide(gamePath);
    for (wchar_t& c : rel) if (c == L'/') c = L'\\';
    while (!rel.empty() && (rel.front() == L'\\' || rel.front() == L'/')) {
        rel.erase(rel.begin());
    }

    const std::wstring base =
        ExeDir() + L"\\" + Cfg().models.overrideDir + L"\\" + rel;

    const size_t dot = base.find_last_of(L'.');
    const size_t slash = base.find_last_of(L"\\/");
    std::wstring stem = base;
    if (dot != std::wstring::npos && (slash == std::wstring::npos || dot > slash)) {
        stem = base.substr(0, dot);
    }

    for (const wchar_t* e : {L".glb", L".gltf", L".obj"}) {
        const std::wstring candidate = stem + e;
        if (FileExists(candidate)) {
            found = candidate;
            return true;
        }
    }
    return false;
}

void* GameDevice() {
    void* device = Device();
    if (device) return device;
    return *reinterpret_cast<void**>(Va(kDeviceGlobalVa));
}

// Debug only: the asset path LoadImage used for the texture the game has bound
// to stage 0 right now. Answers "which retail image does this subset use?".
std::string BoundTexturePath() {
    auto getTexture = reinterpret_cast<GetTextureFn>(
        RealDeviceSlot(d3d8::kSlotGetTexture));
    if (!getTexture) return std::string();
    void* texture = nullptr;
    if (FAILED(getTexture(GameDevice(), 0, &texture)) || !texture) {
        return std::string();
    }
    return tex::TexturePath(texture);
}

// Record what the game has bound to stage 0 as it draws each retail subset.
// The game binds the *player's* floor/wallpaper and the current time-of-day
// backdrop here, so this is the live source a replacement can ask for by role.
void RecordSubsetBinding(void* mesh, DWORD subset) {
    auto getTexture = reinterpret_cast<GetTextureFn>(
        RealDeviceSlot(d3d8::kSlotGetTexture));
    if (!getTexture) return;
    void* texture = nullptr;
    if (FAILED(getTexture(GameDevice(), 0, &texture)) || !texture) return;

    SubsetBinding binding;
    binding.texture = texture;
    binding.path = tex::TexturePath(texture);

    EnterCriticalSection(&g_cs);
    g_subsetBindings[mesh][subset] = std::move(binding);
    LeaveCriticalSection(&g_cs);
}

void* BindingTexture(const SubsetBinding& binding) {
    return (binding.texture && tex::IsLiveTexture(binding.texture))
        ? binding.texture : nullptr;
}

void* FindSubsetTexture(void* mesh, int subset) {
    if (subset < 0) return nullptr;
    void* result = nullptr;
    EnterCriticalSection(&g_cs);
    auto it = g_subsetBindings.find(mesh);
    if (it != g_subsetBindings.end()) {
        auto slot = it->second.find(static_cast<DWORD>(subset));
        if (slot != it->second.end()) result = BindingTexture(slot->second);
    }
    LeaveCriticalSection(&g_cs);
    return result;
}

void* FindNamedTexture(void* mesh, const std::string& name) {
    const std::string want = AsciiLower(BaseName(name));
    if (want.empty()) return nullptr;

    void* result = nullptr;
    EnterCriticalSection(&g_cs);
    auto it = g_subsetBindings.find(mesh);
    if (it != g_subsetBindings.end()) {
        for (const auto& entry : it->second) {
            if (AsciiLower(BaseName(entry.second.path)) != want) continue;
            result = BindingTexture(entry.second);
            if (result) break;
        }
    }
    LeaveCriticalSection(&g_cs);
    return result;
}

void* FindRoleTexture(void* mesh, const std::string& role) {
    void* result = nullptr;
    EnterCriticalSection(&g_cs);
    auto it = g_subsetBindings.find(mesh);
    if (it != g_subsetBindings.end()) {
        for (const auto& entry : it->second) {
            if (!RoleMatchesPath(entry.second.path, role)) continue;
            result = BindingTexture(entry.second);
            if (result) break;
        }
    }
    LeaveCriticalSection(&g_cs);
    return result;
}

void* CreateCachedImage(Replacement& rep, const std::string& key,
                        const std::vector<uint8_t>& data, std::string ext) {
    auto it = rep.textureCache.find(key);
    if (it != rep.textureCache.end()) return it->second;

    if (ext.empty()) {
        const size_t dot = key.find_last_of('.');
        if (dot != std::string::npos) ext = key.substr(dot);
    }
    void* created = tex::CreateTextureFromImage(data, AsciiLower(ext));
    rep.textureCache[key] = created;
    if (created) rep.ownedTextures.push_back(created);
    return created;
}

void* CreateCachedFile(Replacement& rep, const std::string& key,
                       const std::wstring& path) {
    auto it = rep.textureCache.find(key);
    if (it != rep.textureCache.end()) return it->second;

    void* created = tex::CreateTextureFromFile(path);
    rep.textureCache[key] = created;
    if (created) rep.ownedTextures.push_back(created);
    return created;
}

std::wstring JoinPath(const std::wstring& dir, const std::string& rel) {
    std::wstring path = dir + AnsiToWide(rel.c_str());
    for (wchar_t& c : path) if (c == L'/') c = L'\\';
    return path;
}

std::string MimeExtension(const std::string& mime) {
    if (mime.find("png") != std::string::npos) return ".png";
    if (mime.find("jpeg") != std::string::npos
        || mime.find("jpg") != std::string::npos) return ".jpg";
    if (mime.find("tga") != std::string::npos) return ".tga";
    if (mime.find("dds") != std::string::npos) return ".dds";
    if (mime.find("bmp") != std::string::npos) return ".bmp";
    return std::string();
}

// Resolve the material's own image, if it has one.  Packed GLB images are
// decoded directly; external URIs are looked up next to the .glb first, then
// (for author-named materials) among the textures the game currently has
// loaded, so naming a material after a retail file reuses it without shipping
// a copy.  `reuseRetailNames` is off for converter names: those must either
// use pixels the file actually ships or fall back to the live subset texture,
// never silently bind an unrelated texture that shares a retail file name.
void* ResolveMaterialTexture(void* mesh, Replacement& rep,
                             const model::Material& mat,
                             bool reuseRetailNames) {
    const std::string key = mat.name + "|" + std::to_string(mat.image)
        + (reuseRetailNames ? "|named" : "|own");
    auto cached = rep.textureCache.find(key);
    if (cached != rep.textureCache.end()) return cached->second;

    if (mat.image >= 0
        && static_cast<size_t>(mat.image) < rep.mesh.images.size()) {
        const model::Image& img = rep.mesh.images[static_cast<size_t>(mat.image)];
        // UseEmbeddedTextures=0 treats a packed image as absent: the pixels
        // are skipped and the material resolves like any external image, so a
        // geometry-only .glb still picks up the game's own textures.
        if (!img.data.empty() && Cfg().models.useEmbeddedTextures) {
            std::string ext = ExtLower(img.name);
            if (ext.empty()) ext = MimeExtension(img.mime);
            return CreateCachedImage(rep, key, img.data, ext);
        }
        if (!img.uri.empty() || !img.data.empty()) {
            // Packed images carry the original file name; resolve it the same
            // way an external URI would: next to the .glb, or as a name.
            // Blender's packer drops the extension, so try the mime-typed
            // extension too when the plain name is not on disk.
            std::vector<std::string> refs;
            const std::string ref = img.uri.empty() ? img.name : img.uri;
            if (!ref.empty()) refs.push_back(ref);
            if (refs.empty() || ExtLower(refs[0]).empty()) {
                const std::string ext = MimeExtension(img.mime);
                if (!ext.empty()) {
                    std::string stem = refs.empty() ? std::string() : refs[0];
                    const size_t dot = stem.find_last_of('.');
                    if (dot != std::string::npos) stem = stem.substr(0, dot);
                    refs.push_back(stem + ext);
                }
            }
            for (const std::string& candidate : refs) {
                if (reuseRetailNames) {
                    if (void* shared = FindNamedTexture(mesh, candidate))
                        return shared;
                }
                const std::wstring path =
                    JoinPath(rep.mesh.baseDir, candidate);
                if (FileExists(path))
                    return CreateCachedFile(rep, key, path);
                const std::wstring plain =
                    JoinPath(rep.mesh.baseDir, BaseName(candidate));
                if (FileExists(plain))
                    return CreateCachedFile(rep, key, plain);
            }
            rep.textureCache[key] = nullptr;
            return nullptr;
        }
    }

    // A material named after a texture file and with no image reference: reuse
    // a retail texture the game already loaded, if the file name matches.
    if (reuseRetailNames && LooksLikeImageName(mat.name)) {
        if (void* shared = FindNamedTexture(mesh, mat.name)) return shared;
        const std::wstring path = JoinPath(rep.mesh.baseDir, mat.name);
        if (FileExists(path)) return CreateCachedFile(rep, key, path);
        const std::wstring plain =
            JoinPath(rep.mesh.baseDir, BaseName(mat.name));
        if (FileExists(plain)) return CreateCachedFile(rep, key, plain);
    }

    rep.textureCache[key] = nullptr;
    return nullptr;
}

// `*subset1` -> the texture the game binds for retail subset 1.
// `*flooring` / `*walls` / `*ceiling` / `*exterior` -> the live texture whose
// retail path belongs to that category.
void* ResolveStarTexture(void* mesh, const std::string& name) {
    const std::string n = AsciiLower(name);
    if (n.compare(0, 7, "*subset") == 0) {
        return FindSubsetTexture(mesh, std::atoi(n.c_str() + 7));
    }
    return FindRoleTexture(mesh, n.substr(1));
}

// Texture a part should bind, or nullptr to inherit the game's current one.
// `liveSubset` is the texture the game has bound for the subset being drawn,
// or nullptr when it is not one the proxy tracks (e.g. a dungeon .x texture).
void* ChoosePartTexture(void* mesh, Replacement& rep, const Part& part,
                        bool extra, void* liveSubset) {
    if (part.materialIndex >= rep.mesh.materials.size()) return nullptr;
    const model::Material& mat = rep.mesh.materials[part.materialIndex];
    // A material listed in [Models] AnimateMaterials plays the live texture
    // sequence instead of its own static image (water on converted geometry).
    if (void* animated = AnimateMaterialTexture(rep, part)) return animated;
    if (!mat.name.empty() && mat.name[0] == '*') {
        return ResolveStarTexture(mesh, mat.name);
    }
    if (extra || !IsGeneratedMaterialName(mat.name)) {
        return ResolveMaterialTexture(mesh, rep, mat, /*reuseRetailNames=*/true);
    }
    // A converter name inherits the live subset texture while the game is
    // actually binding one, which is what keeps the player's floor/wallpaper
    // and the time-of-day exterior live.  If it is not live, use an image the
    // replacement ships (a Blender round-trip packs the original images), so a
    // trimmed dungeon model keeps its own textures instead of inheriting the
    // last thing that happened to be bound.
    if (liveSubset) return nullptr;
    return ResolveMaterialTexture(mesh, rep, mat, /*reuseRetailNames=*/false);
}

void ReleaseResource(void* resource) {
    if (!resource) return;
    void** vt = *reinterpret_cast<void***>(resource);
    if (vt && vt[2]) reinterpret_cast<ReleaseFn>(vt[2])(resource);
}

// ---------------------------------------------------------------------------
// Device buffers
// ---------------------------------------------------------------------------

// Creates a managed vertex buffer and index buffer for one part. Managed
// resources survive Reset, so no device-loss bookkeeping is needed.
bool EnsureGpuBuffers(void* device, Replacement& rep, size_t index) {
    if (index >= rep.gpu.size() || index >= rep.mesh.parts.size()) return false;
    GpuPart& gpu = rep.gpu[index];
    if (gpu.attempted) return gpu.vb != nullptr && gpu.ib != nullptr;
    gpu.attempted = true;

    const Part& part = rep.mesh.parts[index];
    if (part.vertices.empty() || part.indices.empty()) return false;

    auto createVb = reinterpret_cast<CreateVbFn>(RealDeviceSlot(kDevSlotCreateVertexBuffer));
    auto createIb = reinterpret_cast<CreateIbFn>(RealDeviceSlot(kDevSlotCreateIndexBuffer));
    if (!createVb || !createIb) return false;

    const UINT vbBytes = static_cast<UINT>(part.vertices.size() * kStride);
    void* vb = nullptr;
    if (FAILED(createVb(device, vbBytes, kUsageWriteOnly, kFvf, kPoolManaged, &vb)) || !vb) {
        LogAt(0, "models: CreateVertexBuffer(%u) failed", vbBytes);
        return false;
    }

    gpu.index32 = part.indices.size() > 0xFFFFu;
    const DWORD indexFormat = gpu.index32 ? kD3dFmtIndex32 : kD3dFmtIndex16;
    const UINT indexBytes = static_cast<UINT>(
        part.indices.size() * (gpu.index32 ? sizeof(uint32_t) : sizeof(uint16_t)));

    void* ib = nullptr;
    if (FAILED(createIb(device, indexBytes, kUsageWriteOnly, indexFormat,
                        kPoolManaged, &ib)) || !ib) {
        LogAt(0, "models: CreateIndexBuffer(%u) failed", indexBytes);
        ReleaseResource(vb);
        return false;
    }

    void** vbVt = *reinterpret_cast<void***>(vb);
    void** ibVt = *reinterpret_cast<void***>(ib);
    auto vbLock = vbVt ? reinterpret_cast<LockFn>(vbVt[11]) : nullptr;
    auto vbUnlock = vbVt ? reinterpret_cast<UnlockFn>(vbVt[12]) : nullptr;
    auto ibLock = ibVt ? reinterpret_cast<LockFn>(ibVt[11]) : nullptr;
    auto ibUnlock = ibVt ? reinterpret_cast<UnlockFn>(ibVt[12]) : nullptr;
    if (!vbLock || !vbUnlock || !ibLock || !ibUnlock) {
        ReleaseResource(vb);
        ReleaseResource(ib);
        return false;
    }

    void* vbData = nullptr;
    if (FAILED(vbLock(vb, 0, 0, &vbData, 0)) || !vbData) {
        ReleaseResource(vb);
        ReleaseResource(ib);
        return false;
    }
    std::memcpy(vbData, part.vertices.data(), vbBytes);
    vbUnlock(vb);

    void* ibData = nullptr;
    if (FAILED(ibLock(ib, 0, 0, &ibData, 0)) || !ibData) {
        ReleaseResource(vb);
        ReleaseResource(ib);
        return false;
    }
    if (gpu.index32) {
        std::memcpy(ibData, part.indices.data(),
                    part.indices.size() * sizeof(uint32_t));
    } else {
        auto* dst = static_cast<uint16_t*>(ibData);
        for (size_t i = 0; i < part.indices.size(); ++i) {
            dst[i] = static_cast<uint16_t>(part.indices[i]);
        }
    }
    ibUnlock(ib);

    gpu.vb = vb;
    gpu.ib = ib;
    gpu.indexCount = static_cast<UINT>(part.indices.size());
    gpu.vertexCount = static_cast<UINT>(part.vertices.size());
    return true;
}

void DrawPart(void* device, GpuPart& gpu, const Part& part, void* texture) {
    auto setFvf = reinterpret_cast<SetFvfFn>(
        RealDeviceSlot(d3d8::kSlotSetVertexShader));
    auto setStream = reinterpret_cast<SetStreamFn>(
        RealDeviceSlot(d3d8::kSlotSetStreamSource));
    auto setIndices = reinterpret_cast<SetIndicesFn>(
        RealDeviceSlot(d3d8::kSlotSetIndices));
    auto drawIndexed = reinterpret_cast<DrawIndexedFn>(
        RealDeviceSlot(d3d8::kSlotDrawIndexedPrimitive));
    auto drawUp = reinterpret_cast<DrawUpFn>(
        RealDeviceSlot(d3d8::kSlotDrawPrimitiveUP));
    auto getTexture = reinterpret_cast<GetTextureFn>(
        RealDeviceSlot(d3d8::kSlotGetTexture));
    auto setTexture = reinterpret_cast<SetTextureFn>(
        RealDeviceSlot(d3d8::kSlotSetTexture));

    // Material-named textures (a custom image, `*subsetN`, or a role) replace
    // stage 0 for this part only.  With no explicit texture the part inherits
    // whatever the game bound for the subset, which is what keeps the player's
    // floor/wallpaper and the time-of-day exterior live.
    void* previousTexture = nullptr;
    bool restoreTexture = false;
    if (texture && setTexture && getTexture
        && SUCCEEDED(getTexture(device, 0, &previousTexture))) {
        if (SUCCEEDED(setTexture(device, 0, texture))) restoreTexture = true;
    }

    // Some converted assets contain single-sided planes (window panes, decals)
    // whose authored winding is opposite to the retail subset. Optionally draw
    // the replacement two-sided so they do not vanish.
    auto getState = reinterpret_cast<GetStateFn>(
        RealDeviceSlot(d3d8::kSlotGetRenderState));
    auto setState = reinterpret_cast<SetStateFn>(
        RealDeviceSlot(d3d8::kSlotSetRenderState));
    DWORD prevCull = d3d8::kCullNone;
    bool restoreCull = false;
    if (Cfg().models.twoSided && getState && setState
        && SUCCEEDED(getState(device, d3d8::kRsCullMode, &prevCull))
        && prevCull != d3d8::kCullNone) {
        if (SUCCEEDED(setState(device, d3d8::kRsCullMode, d3d8::kCullNone))) {
            restoreCull = true;
        }
    }

    if (setFvf) setFvf(device, kFvf);

    if (gpu.vb && gpu.ib && setStream && setIndices && drawIndexed) {
        setStream(device, 0, gpu.vb, kStride);
        setIndices(device, gpu.ib, 0);
        drawIndexed(device, d3d8::kPtTriangleList, 0, gpu.vertexCount,
                    0, gpu.indexCount / 3);
    } else if (drawUp) {
        // Fallback: no managed buffers (creation failed). Stream-zero data is
        // copied per draw but needs no lifetime management.
        const DWORD indexFormat =
            (part.indices.size() > 0xFFFFu) ? kD3dFmtIndex32 : kD3dFmtIndex16;
        drawUp(device, d3d8::kPtTriangleList, 0,
               static_cast<UINT>(part.vertices.size()),
               static_cast<UINT>(part.indices.size() / 3),
               part.indices.data(), indexFormat,
               part.vertices.data(), kStride);
    }

    if (restoreTexture) setTexture(device, 0, previousTexture);
    if (restoreCull) setState(device, d3d8::kRsCullMode, prevCull);
}

// ---------------------------------------------------------------------------
// Diagnostic: retail mesh bounds, to confirm a replacement shares its space.
// ---------------------------------------------------------------------------

// The retail mesh object layout (retail 1.108):
//   +0x04 FVF, +0x24 device, +0x28 vertex buffer, +0x2C stride,
//   +0x30 vertex count, +0x3C index buffer, +0x58 face count.
// DrawSubset binds +0x28 with SetStreamSource and +0x3C with SetIndices, so
// locking +0x28 directly is the same data the retail draw uses.
bool RetailBounds(void* mesh, float outMin[3], float outMax[3], DWORD& count) {
    if (!mesh) return false;

    using GetNumFn = DWORD (__stdcall*)(void*);
    using LockVbFn = HRESULT (__stdcall*)(void*, UINT, UINT, void**, DWORD);
    using UnlockVbFn = HRESULT (__stdcall*)(void*);

    void** vt = *reinterpret_cast<void***>(mesh);
    if (!vt || !vt[5]) return false;
    count = reinterpret_cast<GetNumFn>(vt[5])(mesh);
    if (!count) return false;

    auto* base = static_cast<char*>(mesh);
    void* vb = *reinterpret_cast<void**>(base + 0x28);
    const DWORD stride = *reinterpret_cast<DWORD*>(base + 0x2c);
    if (!vb || stride < 12) return false;

    void** vbVt = *reinterpret_cast<void***>(vb);
    if (!vbVt || !vbVt[11] || !vbVt[12]) return false;

    void* data = nullptr;
    if (FAILED(reinterpret_cast<LockVbFn>(vbVt[11])(vb, 0, 0, &data, 0)) || !data) {
        return false;
    }
    const auto* p = static_cast<const uint8_t*>(data);
    const float* first = reinterpret_cast<const float*>(p);
    outMin[0] = outMax[0] = first[0];
    outMin[1] = outMax[1] = first[1];
    outMin[2] = outMax[2] = first[2];
    for (DWORD i = 1; i < count; ++i) {
        const float* v = reinterpret_cast<const float*>(p + static_cast<size_t>(i) * stride);
        for (int c = 0; c < 3; ++c) {
            if (v[c] < outMin[c]) outMin[c] = v[c];
            if (v[c] > outMax[c]) outMax[c] = v[c];
        }
    }
    reinterpret_cast<UnlockVbFn>(vbVt[12])(vb);
    return true;
}

// Summed absolute difference between two axis-aligned boxes.  Used to decide
// which axis interpretation of a replacement lands on the retail mesh's own
// geometry: only the right one can share its bounds.
double BoundsDistance(const float* amin, const float* amax,
                      const float* bmin, const float* bmax) {
    double d = 0.0;
    for (int i = 0; i < 3; ++i) {
        d += std::fabs(static_cast<double>(amin[i]) - static_cast<double>(bmin[i]));
        d += std::fabs(static_cast<double>(amax[i]) - static_cast<double>(bmax[i]));
    }
    return d;
}

void ReleaseReplacement(Replacement& rep) {
    for (GpuPart& gpu : rep.gpu) {
        ReleaseResource(gpu.vb);
        ReleaseResource(gpu.ib);
        gpu.vb = nullptr;
        gpu.ib = nullptr;
    }
    for (void* texture : rep.ownedTextures) {
        tex::ReleaseOwnedTexture(texture);
    }
    rep.ownedTextures.clear();
    rep.textureCache.clear();
}

// ---------------------------------------------------------------------------
// DrawSubset hook
// ---------------------------------------------------------------------------

std::shared_ptr<Replacement> FindReplacement(void* mesh) {
    if (!g_csInit) return nullptr;
    EnterCriticalSection(&g_cs);
    auto it = g_models.find(mesh);
    std::shared_ptr<Replacement> rep =
        (it != g_models.end()) ? it->second : nullptr;
    LeaveCriticalSection(&g_cs);
    return rep;
}

bool PartMatches(const Replacement& rep, const Part& part, size_t partIndex,
                 DWORD attribId) {
    // An explicit subset mapping (written by the exporter into node/primitive
    // extras) wins over any positional/material heuristic: it is exact and
    // survives a Blender re-export.
    if (part.subsetIndex >= 0) {
        return static_cast<uint32_t>(part.subsetIndex) == attribId;
    }
    if (rep.indexByPrimitive) {
        return partIndex == static_cast<size_t>(attribId);
    }
    return part.materialIndex == attribId;
}

HRESULT __stdcall Hook_DrawSubset(void* self, DWORD attribId) {
    if (!g_drawEnabled || !g_installed) {
        return g_origDrawSubset ? g_origDrawSubset(self, attribId) : S_OK;
    }

    if (Cfg().models.debug) {
        std::wstring name;
        bool log = false;
        EnterCriticalSection(&g_cs);
        unsigned& draws = g_diagDraws[self];
        if (draws < 60) {
            ++draws;
            log = true;
            auto it = g_meshFiles.find(self);
            if (it != g_meshFiles.end()) name = it->second;
        }
        LeaveCriticalSection(&g_cs);
        if (log) {
            const std::string path = BoundTexturePath();
            LogAt(2, "models: %ls subset %u texture %s",
                  name.empty() ? L"?" : name.c_str(),
                  static_cast<unsigned>(attribId),
                  path.empty() ? "(none)" : path.c_str());
        }
    }

    std::shared_ptr<Replacement> rep = FindReplacement(self);
    if (!rep) {
        return g_origDrawSubset ? g_origDrawSubset(self, attribId) : S_OK;
    }

    // Remember the live texture for this retail subset before replacing the
    // draw; added geometry and `*role` materials resolve against it.
    RecordSubsetBinding(self, attribId);
    void* liveSubset = FindSubsetTexture(
        self, static_cast<int>(attribId));

    if (rep->drawLogs < 60 && Cfg().models.debug) {
        ++rep->drawLogs;
        LogAt(2, "models: DrawSubset(%u) on %ls (parts=%zu)",
              static_cast<unsigned>(attribId), rep->file.c_str(),
              rep->mesh.parts.size());
    }

    // Collect the replacement primitives that belong to this subset.
    bool any = false;
    for (size_t i = 0; i < rep->mesh.parts.size(); ++i) {
        if (PartMatches(*rep, rep->mesh.parts[i], i, attribId)
            && !MaterialSkipped(*rep, rep->mesh.parts[i])) {
            any = true;
            break;
        }
    }

    // Parts past the retail subset count are additions (new objects) or
    // explicit out-of-range mappings.  The engine never calls their index, so
    // draw them once, at the last retail subset, with their own material.
    const bool drawExtras = rep->indexByPrimitive && rep->subsetCount > 0
        && attribId + 1 == rep->subsetCount;

    void* device = GameDevice();
    if (!any && !drawExtras) {
        // No geometry for this material. Either skip (full replacement) or
        // draw the retail subset (partial replacement).
        if (Lower(Cfg().models.missingSubsets) == L"original") {
            return g_origDrawSubset ? g_origDrawSubset(self, attribId) : S_OK;
        }
        return S_OK;
    }
    if (!device) {
        return g_origDrawSubset ? g_origDrawSubset(self, attribId) : S_OK;
    }

    for (size_t i = 0; i < rep->mesh.parts.size(); ++i) {
        const Part& part = rep->mesh.parts[i];
        if (!PartMatches(*rep, part, i, attribId)) continue;
        if (MaterialSkipped(*rep, part)) continue;
        if (!EnsureGpuBuffers(device, *rep, i)) continue;
        DrawPart(device, rep->gpu[i], part,
                 ChoosePartTexture(self, *rep, part, /*extra=*/false,
                                   liveSubset));
        ++g_replacedDraws;
    }

    if (drawExtras) {
        for (size_t i = 0; i < rep->mesh.parts.size(); ++i) {
            const Part& part = rep->mesh.parts[i];
            const bool extra = part.subsetIndex < 0
                ? (i >= rep->subsetCount)
                : (part.subsetIndex >= static_cast<int>(rep->subsetCount));
            if (!extra) continue;
            if (MaterialSkipped(*rep, part)) continue;
            if (!EnsureGpuBuffers(device, *rep, i)) continue;
            DrawPart(device, rep->gpu[i], part,
                     ChoosePartTexture(self, *rep, part, /*extra=*/true,
                                       liveSubset));
            ++g_replacedDraws;
        }
    }

    if (!rep->firstDrawLogged) {
        rep->firstDrawLogged = true;
        LogAt(1, "models: drawing replacement %ls (subset %u)",
              rep->file.c_str(), static_cast<unsigned>(attribId));
    }
    return S_OK;
}

// ---------------------------------------------------------------------------
// Load3D hook
// ---------------------------------------------------------------------------

void EnsureVtableHooked(void* mesh) {
    if (!mesh || !g_csInit) return;
    void** vt = *reinterpret_cast<void***>(mesh);
    if (!vt || !vt[kMeshSlotDrawSubset]) return;

    EnterCriticalSection(&g_cs);
    if (g_hookedVtables.insert(vt).second) {
        g_origDrawSubset = reinterpret_cast<DrawSubsetFn>(vt[kMeshSlotDrawSubset]);
        void* target = reinterpret_cast<void*>(&Hook_DrawSubset);
        if (patch::Write(reinterpret_cast<uintptr_t>(&vt[kMeshSlotDrawSubset]),
                         &target, sizeof(target))) {
            LogAt(1, "models: DrawSubset hooked at vtable %p (orig %p)",
                  static_cast<void*>(vt),
                  reinterpret_cast<void*>(g_origDrawSubset));
        } else {
            LogAt(0, "models: could not hook DrawSubset at vtable %p",
                  static_cast<void*>(vt));
        }
    }
    LeaveCriticalSection(&g_cs);
}

int __cdecl Hook_Load3D(void* out, char* filename, int arg3) {
    const int result = g_load3d ? g_load3d(out, filename, arg3) : 0;
    if (!result || !out) return result;
    if (!Cfg().models.enable || !g_drawEnabled) return result;

    void* mesh = *reinterpret_cast<void**>(out);
    const uint32_t subsetCount = *reinterpret_cast<uint32_t*>(
        static_cast<char*>(out) + 0x10);
    if (!mesh) return result;

    // The game destroys and reloads models as the shop layout, floor or day
    // changes, and D3D/CRT can hand a new mesh the address of an old one.  Any
    // replacement recorded for that address belongs to the dead mesh, so drop
    // it before deciding whether *this* load has an override.  Without this a
    // model that has no override at all can be drawn with the previous model's
    // geometry - which is exactly the kind of "some furniture is wrong
    // sometimes" that only shows up after a scene change.
    bool reusedAddress = false;
    {
        EnterCriticalSection(&g_cs);
        auto stale = g_models.find(mesh);
        if (stale != g_models.end()) {
            ReleaseReplacement(*stale->second);
            g_models.erase(stale);
            reusedAddress = true;
        }
        g_meshFiles.erase(mesh);
        g_diagDraws.erase(mesh);
        g_subsetBindings.erase(mesh);
        LeaveCriticalSection(&g_cs);
    }
    if (reusedAddress) {
        LogAt(2, "models: mesh %p reused by %s; dropped the stale replacement",
              mesh, filename ? filename : "?");
    }

    if (Cfg().models.debug && filename && *filename) {
        EnterCriticalSection(&g_cs);
        g_meshFiles[mesh] = AnsiToWide(filename);
        LeaveCriticalSection(&g_cs);
    }

    ++g_loads;
    EnsureVtableHooked(mesh);

    if (Cfg().models.debug) {
        void** vt = *reinterpret_cast<void***>(mesh);
        DWORD fvf = 0;
        if (vt && vt[kMeshSlotGetFvf]) {
            using GetFvfFn = DWORD (__stdcall*)(void*);
            fvf = reinterpret_cast<GetFvfFn>(vt[kMeshSlotGetFvf])(mesh);
        }
        LogAt(2, "models: Load3D %s -> mesh %p, %u subsets, fvf 0x%08X",
              filename ? filename : "?", mesh,
              static_cast<unsigned>(subsetCount), static_cast<unsigned>(fvf));
    }

    std::wstring file;
    if (!FindOverride(filename, file)) {
        if (Cfg().models.debug) {
            LogAt(2, "models: no override for %s", filename ? filename : "?");
        }
        return result;
    }

    model::Mesh loaded;
    std::string error;
    const std::wstring axisMode = Lower(Cfg().models.axis);
    bool usedZUp = (axisMode == L"z-up");
    if (!model::Load(file, loaded, error,
                     usedZUp ? model::Axis::ZUp : model::Axis::YUp)) {
        LogAt(0, "models: cannot load %ls: %s", file.c_str(), error.c_str());
        return result;
    }

    // Axis=auto: a Blender export made with "+Y Up" disabled holds the retail
    // model rotated -90 degrees about X.  Load that interpretation as well and
    // keep whichever lands on the retail mesh's own bounds; a wrong guess is
    // otherwise a silently empty-looking scene.
    if (!usedZUp && axisMode != L"y-up" && loaded.boundsValid) {
        float rmin[3] = {0, 0, 0}, rmax[3] = {0, 0, 0};
        DWORD retailVerts = 0;
        if (RetailBounds(mesh, rmin, rmax, retailVerts)) {
            model::Mesh alt;
            std::string altError;
            if (model::Load(file, alt, altError, model::Axis::ZUp) && alt.boundsValid) {
                const double yUpDist = BoundsDistance(loaded.boundsMin, loaded.boundsMax,
                                                      rmin, rmax);
                const double zUpDist = BoundsDistance(alt.boundsMin, alt.boundsMax,
                                                      rmin, rmax);
                if (zUpDist * 2.0 < yUpDist) {
                    loaded = std::move(alt);
                    usedZUp = true;
                }
            }
        }
    }

    auto rep = std::make_shared<Replacement>();
    rep->file = file;
    rep->mesh = std::move(loaded);
    rep->gpu.resize(rep->mesh.parts.size());
    rep->indexByPrimitive = (Lower(Cfg().models.indexMode) == L"primitive");
    rep->subsetCount = subsetCount;

    EnterCriticalSection(&g_cs);
    g_models[mesh] = rep;
    g_subsetBindings.erase(mesh);
    LeaveCriticalSection(&g_cs);

    LogAt(1, "models: %s -> %ls (%zu parts, %u retail subsets%s)",
          filename ? filename : "?", file.c_str(), rep->mesh.parts.size(),
          static_cast<unsigned>(subsetCount), usedZUp ? ", z-up axes" : "");

    // Report `#tag` requests once per tag, so an unknown one is visible rather
    // than looking like a shader that never fires.
    std::unordered_set<std::string> seenTags;
    for (const model::Part& part : rep->mesh.parts) {
        const std::string* tag = PartMaterialTag(*rep, part);
        if (!tag || !seenTags.insert(AsciiLower(*tag)).second) continue;
        const std::string* name = PartMaterialName(*rep, part);
        if (KnownEffectTag(*tag)) {
            LogAt(1, "models: material %s asks for the %s effect",
                  name ? name->c_str() : "?", tag->c_str());
        } else {
            LogAt(1, "models: material %s asks for unknown effect %s (ignored)",
                  name ? name->c_str() : "?", tag->c_str());
        }
    }

    // Which primitive lands on which retail subset is the whole contract, and
    // a Blender round-trip can quietly change it (primitive order follows the
    // object's material-slot order).  Log the mapping so a wrong export is
    // visible without guessing: subset, material name and size per part.
    if (Cfg().models.debug) {
        const size_t limit = rep->mesh.parts.size() < 80
            ? rep->mesh.parts.size() : 80;
        for (size_t i = 0; i < limit; ++i) {
            const Part& part = rep->mesh.parts[i];
            std::string material;
            if (part.materialIndex < rep->mesh.materials.size()) {
                material = rep->mesh.materials[part.materialIndex].name;
            }
            std::string image;
            if (part.materialIndex >= 0
                && static_cast<size_t>(part.materialIndex) < rep->mesh.materials.size()
                && rep->mesh.materials[static_cast<size_t>(part.materialIndex)].image >= 0) {
                const int idx = rep->mesh.materials[
                    static_cast<size_t>(part.materialIndex)].image;
                if (static_cast<size_t>(idx) < rep->mesh.images.size()) {
                    const model::Image& img = rep->mesh.images[static_cast<size_t>(idx)];
                    image = !img.data.empty()
                        ? std::string("image ") + img.name + " (packed)"
                        : (img.uri.empty() ? "image (empty)" : "image " + img.uri);
                }
            }
            if (part.subsetIndex >= 0) {
                LogAt(2, "models:   part %zu -> explicit subset %d, material \"%s\"%s%s, %zu verts",
                      i, part.subsetIndex, material.c_str(),
                      image.empty() ? "" : ", ", image.c_str(),
                      part.vertices.size());
            } else if (rep->indexByPrimitive) {
                LogAt(2, "models:   part %zu -> subset %zu (positional), material \"%s\"%s%s, %zu verts",
                      i, i, material.c_str(),
                      image.empty() ? "" : ", ", image.c_str(),
                      part.vertices.size());
            } else {
                LogAt(2, "models:   part %zu -> subset %zu (material index), material \"%s\"%s%s, %zu verts",
                      i, static_cast<size_t>(part.materialIndex),
                      material.c_str(),
                      image.empty() ? "" : ", ", image.c_str(),
                      part.vertices.size());
            }
        }
    }

    // Fewer primitives than retail subsets means the export lost the
    // per-material split: Blender writes a single primitive for a
    // multi-material object when "Materials" is disabled.  Positional mapping
    // then shifts every later subset, so say so instead of failing quietly.
    if (rep->mesh.parts.size() < subsetCount) {
        LogAt(1, "models: warning: %ls has %zu primitives but the retail mesh has "
                 "%u subsets - export from Blender with Materials enabled",
              file.c_str(), rep->mesh.parts.size(),
              static_cast<unsigned>(subsetCount));
    }

    if (Cfg().models.debug && rep->mesh.boundsValid) {
        float rmin[3] = {0, 0, 0}, rmax[3] = {0, 0, 0};
        DWORD retailVerts = 0;
        if (RetailBounds(mesh, rmin, rmax, retailVerts)) {
            LogAt(2, "models: retail bounds (%.3f %.3f %.3f)-(%.3f %.3f %.3f), %u verts",
                  rmin[0], rmin[1], rmin[2], rmax[0], rmax[1], rmax[2],
                  static_cast<unsigned>(retailVerts));
            LogAt(2, "models: repl   bounds (%.3f %.3f %.3f)-(%.3f %.3f %.3f)",
                  rep->mesh.boundsMin[0], rep->mesh.boundsMin[1], rep->mesh.boundsMin[2],
                  rep->mesh.boundsMax[0], rep->mesh.boundsMax[1], rep->mesh.boundsMax[2]);
        }
    }
    return result;
}

// ---------------------------------------------------------------------------
// Inline hook plumbing (mirrors texture_patch.cpp)
// ---------------------------------------------------------------------------

void EmitIndirectJmp(uint8_t* p, void** slot) {
    p[0] = 0xFF;
    p[1] = 0x25;
    const uint32_t addr = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(slot));
    std::memcpy(p + 2, &addr, 4);
}

bool InstallInline(uintptr_t runtimeVa, const uint8_t* prefix, size_t prefixLen,
                   size_t stolenLen, void** targetSlot, void** resumeSlot,
                   void** trampolineOut) {
    if (!prefix || prefixLen > stolenLen) return false;

    const uint8_t* original = reinterpret_cast<const uint8_t*>(runtimeVa);
    if (std::memcmp(original, prefix, prefixLen) != 0) {
        LogAt(0, "models: patch mismatch at 0x%08X",
              static_cast<unsigned>(runtimeVa));
        return false;
    }

    auto* code = static_cast<uint8_t*>(VirtualAlloc(
        nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!code) {
        LogAt(0, "models: VirtualAlloc(trampoline) failed: %lu", GetLastError());
        return false;
    }
    std::memcpy(code, original, stolenLen);
    EmitIndirectJmp(code + stolenLen, resumeSlot);

    uint8_t replacement[16] = {};
    EmitIndirectJmp(replacement, targetSlot);
    for (size_t i = 6; i < stolenLen; ++i) replacement[i] = 0x90;

    if (!patch::Write(runtimeVa, replacement, stolenLen)) {
        VirtualFree(code, 0, MEM_RELEASE);
        return false;
    }

    *trampolineOut = code;
    return true;
}

int KeyToVk(const std::wstring& key) {
    if (key.empty()) return 0;
    if (key[0] == L'f' && key.size() >= 2) {
        const int n = static_cast<int>(std::wcstol(key.c_str() + 1, nullptr, 10));
        if (n >= 1 && n <= 24) return VK_F1 + n - 1;
        return 0;
    }
    if (key.size() == 1) {
        const wchar_t c = key[0];
        if (c >= L'a' && c <= L'z') return static_cast<int>(c - L'a') + 'A';
        if (c >= L'0' && c <= L'9') return static_cast<int>(c);
    }
    return 0;
}

} // namespace

bool Enabled() {
    return g_installed && g_drawEnabled && Cfg().models.enable;
}

bool Install() {
    if (g_installed) return true;
    if (!Cfg().models.enable) {
        LogAt(2, "models: disabled ([Models] Enable=0)");
        return false;
    }
    if (!patch::KnownRetail()) {
        LogAt(0, "models: not retail 1.108; model hooks disabled");
        return false;
    }

    InitializeCriticalSection(&g_cs);
    g_csInit = true;
    g_toggleVk = KeyToVk(Cfg().models.toggleKey);

    g_load3dTarget = reinterpret_cast<void*>(&Hook_Load3D);
    g_load3dResume = reinterpret_cast<void*>(Va(kLoad3DResume));

    static const uint8_t kLoad3DHead[9] =
        {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0x44, 0x02, 0x00, 0x00};

    const bool ok = InstallInline(
        Va(kLoad3DVa), kLoad3DHead, sizeof(kLoad3DHead), sizeof(kLoad3DHead),
        &g_load3dTarget, &g_load3dResume,
        reinterpret_cast<void**>(&g_load3d));

    g_installed = ok;
    if (ok) {
        LogAt(1, "models: Load3D 0x%08X hooked (overrides from %ls\\%ls)",
              static_cast<unsigned>(kLoad3DVa), ExeDir().c_str(),
              Cfg().models.overrideDir.c_str());
    } else {
        LogAt(0, "models: Load3D hook install failed");
    }
    return g_installed;
}

void OnPresent() {
    if (!g_installed) return;
    if (!g_toggleVk) return;

    const bool down = (GetAsyncKeyState(g_toggleVk) & 0x8000) != 0;
    if (down && !g_toggleDown) {
        g_drawEnabled = !g_drawEnabled;
        LogAt(1, "models: replacements %s", g_drawEnabled ? "enabled" : "disabled");
    }
    g_toggleDown = down;
}

void Shutdown() {
    if (g_csInit) {
        EnterCriticalSection(&g_cs);
        for (auto& entry : g_models) {
            ReleaseReplacement(*entry.second);
        }
        g_models.clear();
        g_subsetBindings.clear();
        LeaveCriticalSection(&g_cs);
    }
    g_installed = false;
}

} // namespace model
} // namespace rec2
