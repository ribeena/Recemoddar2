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
};

struct Mesh {
    // One part per glTF primitive / OBJ material group, with retail-global
    // material indices so DrawSubset(i) can select the matching geometry.
    std::vector<Part> parts;
    float boundsMin[3] = {0, 0, 0};
    float boundsMax[3] = {0, 0, 0};
    bool boundsValid = false;
};

// Loads .glb / .gltf / .obj. Returns false and fills `error` on failure.
bool Load(const std::wstring& path, Mesh& mesh, std::string& error);

} // namespace model
} // namespace rec2
