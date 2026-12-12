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

struct Mesh {
    // One part per glTF primitive / OBJ material group, with retail-global
    // material indices so DrawSubset(i) can select the matching geometry.
    std::vector<Part> parts;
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
