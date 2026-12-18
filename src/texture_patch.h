#pragma once

#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

namespace rec2 {
namespace tex {

// Installs the Phase 3 texture seam:
//   * an inline hook on LoadImage (0x47193C), which is the game's only texture
//     loader and ends in D3DXCreateTextureFromFileInMemoryEx, and
//   * an inline hook on Texture_ReleaseGroup (0x471905), so our replacement
//     textures are freed at the same lifetime boundary as the originals.
//
// Idempotent. Returns true if the hooks are live.
bool Install();

bool Enabled();

// Pre-call hook for IDirect3DDevice8::SetTexture (slot 61). Rewrites the
// texture argument to our replacement when the game binds an overridden image.
void BeforeSetTexture(DWORD* frame);

// Filtering class of the texture currently bound to stage 0, derived from the
// asset path LoadImage saw. Used by the per-texture filter overrides.
enum class FilterClass { Other, Character, Item, Mesh };
FilterClass BoundFilterClass();

// Final texture object bound to stage 0 (after override/atlas shims). Used by
// the wide-mode 2D batcher to identify the asset behind a vertex batch.
void* BoundTexture();

// Asset path LoadImage used for this texture object, or "" if unknown. Lets the
// model debug log show which retail image a DrawSubset is drawing with.
std::string TexturePath(void* texture);

// True when the object is one of our replacement textures (an override file was
// loaded), not a retail texture the game created. Full-screen UI backdrops use
// this to decide whether to show the whole texture or retail's sub-rectangle.
bool IsReplacementTexture(void* texture);

// Pixel size of a bound D3D8 texture's level 0; false when unavailable.
bool TextureSize(void* texture, int& width, int& height);

// Retail sheet this replacement stands in for (the sizes LoadImage reported).
// A replacement that is an exact 2x/4x enlargement of that sheet keeps the
// retail UV layout, so a screen-space rule must sample the game's sub-rectangle
// instead of stretching the whole (mostly unused) sheet. False for retail
// textures and for replacements loaded without a source size.
bool ReplacementRetailSize(void* texture, int& width, int& height);

// Phase 4 material textures: create a texture from image bytes packed in a
// .glb (or read from a mod file). `extension` is the lower-case extension
// including the dot (".png", ".tga", ...); content sniffing covers the common
// formats when it is empty. The caller owns the result and must release it
// with ReleaseOwnedTexture().
void* CreateTextureFromImage(const std::vector<uint8_t>& data,
                             const std::string& extension);
void* CreateTextureFromFile(const std::wstring& path);
void ReleaseOwnedTexture(void* texture);

// Create a MANAGED texture from raw RGBA8 pixels (top-down, tight rows).
// The caller owns the result and must release it with ReleaseOwnedTexture.
void* CreateTextureFromRgba(int width, int height, const uint8_t* rgba);

// Decode an image file to RGBA8, top-down, tight rows.  Returns false for an
// unsupported or unreadable file.  Used by the sprite atlas to build
// retail-order per-frame sheets from the atlas PNG's pixels.
bool DecodeImageFile(const std::wstring& path, int& width, int& height,
                     std::vector<uint8_t>& rgba);

// True while the engine still holds this retail texture. Material roles record
// the texture the game binds for a retail subset, and that binding can outlive
// the screen; check before re-binding it later.
bool IsLiveTexture(void* texture);

// Animated texture sequences: the engine loads every frame of a numbered series
// (dungeon water: bmp/umi/umi_00000..29). These expose the live frame textures
// so a replacement model material can play the same animation, which the engine
// only draws for its own water surfaces. `hint` is a lower-case substring of the
// sequence's asset pattern (e.g. L"umi"); empty picks the longest sequence
// currently loaded. `SequenceFrameCount` is 0 until the frames have been loaded.
int SequenceFrameCount(const wchar_t* hint);
void* SequenceFrameTexture(const wchar_t* hint, int frame);

// Called once per presented frame; drives the leak sweep.
void OnPresent();

struct Stats {
    unsigned loaded = 0;    // LoadImage calls seen
    unsigned matched = 0;   // LoadImage calls that found an override file
    unsigned replaced = 0;  // overrides turned into a live D3D8 texture
    unsigned failed = 0;    // override found but decode/create failed
    unsigned released = 0;  // override textures freed with their group
    unsigned swept = 0;     // override textures freed by the leak sweep
};

const Stats& GetStats();

} // namespace tex
} // namespace rec2
