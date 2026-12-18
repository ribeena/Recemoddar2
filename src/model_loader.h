#pragma once

// Phase 4: replace the *draw* of a static .x scene mesh with geometry parsed
// from a .glb or .obj. The original .x is still loaded and used for collision,
// so the replacement only has to be in the same local coordinate space.

#include <cstdint>
#include <string>
#include <vector>

namespace rec2 {
namespace model {

// The retail scene mesh FVF is XYZ | NORMAL | DIFFUSE | TEX1 = 0x152.
constexpr uint32_t kVertexFvf = 0x152;
constexpr uint32_t kVertexStride = 36;

#pragma pack(push, 4)
struct Vertex {
    float x, y, z;
    float nx, ny, nz;
    uint32_t diffuse;  // D3DCOLOR (A8R8G8B8)
    float u, v;
};
#pragma pack(pop)

static_assert(sizeof(Vertex) == kVertexStride, "Vertex must match the FVF");

struct Part {
    std::vector<Vertex> vertices;
    std::vector<uint32_t> indices;
    uint32_t materialIndex = 0;
    std::string name;
    // Retail DrawSubset index this part replaces.  -1 = unknown (match by
    // position/material).  Populated from the node's `extras.subsetStart`
    // when the exporter (or a Blender re-export that preserves custom
    // properties) wrote it.
    int subsetIndex = -1;
};

// One glTF image.  Blender can pack the bytes into the GLB (`data`) or leave a
// relative `uri`; both are kept so the runtime can create a replacement
// texture without needing the original game archive.
struct Image {
    std::string name;
    std::string uri;            // relative path / data URI (empty if packed)
    std::string mime;           // image/png, image/jpeg, ...
    std::vector<uint8_t> data;  // packed bytes (empty for external images)
};

struct Material {
    std::string name;
    // Authoring tag: `shop_window#glass`.  The suffix after `#` asks the
    // runtime for the `glass` effect; `name` keeps the base name so exact-name
    // rules (SkipMaterials, AnimateMaterials) still match.  Empty when the
    // material has no tag.
    std::string tag;
    // Index into Mesh::images, or -1.  The name is the authoring channel: a
    // material called `*flooring` asks for the game's live floor texture, and
    // a material called `wood.bmp` asks for that texture by file name.
    int image = -1;
    // glTF `alphaMode`: BLEND draws after the opaque pass without depth writes,
    // MASK is cut out with alpha test.  The retail .x materials map onto the
    // same split, so a converter can carry the distinction through.
    bool blend = false;
    bool mask = false;
};

struct Mesh {
    // One part per glTF primitive / OBJ material group, with retail-global
    // material indices so DrawSubset(i) can select the matching geometry.
    std::vector<Part> parts;
    std::vector<Material> materials;
    std::vector<Image> images;
    // Directory the model was loaded from, for relative image URIs.
    std::wstring baseDir;
    float boundsMin[3] = {0, 0, 0};
    float boundsMax[3] = {0, 0, 0};
    bool boundsValid = false;
};

// Coordinate axes the replacement was authored in.
//   yUp = a standard glTF export (Blender's "+Y Up" option enabled, the
//         default).  The loader only negates Z to reach the retail space.
//   zUp = Blender's own Z-up axes (the glTF exporter's "+Y Up" disabled).
//         Such a file is the Y-up model rotated -90 degrees about X, so the
//         loader first rotates the world position back before the Z negation.
enum class Axis { YUp, ZUp };

// Loads .glb / .gltf / .obj. Returns false and fills `error` on failure.
bool Load(const std::wstring& path, Mesh& mesh, std::string& error,
          Axis axis = Axis::YUp);

} // namespace model
} // namespace rec2
