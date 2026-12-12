// Regression test for the Phase 4 glTF loader.
//
// The loader originally treated every integer accessor as normalised, which is
// right for packed colour bytes but wrong for indices: a 16-bit index scaled by
// 1/65535 becomes 0, so every triangle collapses to (0,0,0) and the replacement
// renders nothing at all while its bounds still look correct.  The converter
// hides that by writing 32-bit indices (scale 1.0), so it only shows up with a
// Blender export.
//
// This builds a tiny .glb in the Blender style -- a TRS node, one mesh with two
// primitives, USHORT/USHORT indices, normalised packed-byte and float VEC3
// colours -- loads it, and checks the parsed result.

#include "model_loader.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

void Check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        ++g_failures;
    } else {
        std::printf("ok:   %s\n", what);
    }
}

void CheckNear(float got, float want, const char* what) {
    if (std::fabs(got - want) > 1e-4f) {
        std::printf("FAIL: %s (got %f, want %f)\n", what, got, want);
        ++g_failures;
    } else {
        std::printf("ok:   %s\n", what);
    }
}

void AppendFloat(std::vector<unsigned char>& b, float v) {
    unsigned char bytes[4];
    std::memcpy(bytes, &v, 4);
    b.insert(b.end(), bytes, bytes + 4);
}

void AppendU16(std::vector<unsigned char>& b, unsigned v) {
    b.push_back(static_cast<unsigned char>(v & 0xFF));
    b.push_back(static_cast<unsigned char>((v >> 8) & 0xFF));
}

void AppendU32(std::vector<unsigned char>& b, unsigned v) {
    for (int i = 0; i < 4; ++i)
        b.push_back(static_cast<unsigned char>((v >> (8 * i)) & 0xFF));
}

const float kQuad[4][3] = {{0, 0, 0}, {1, 0, 0}, {1, 1, 0}, {0, 1, 0}};
const unsigned char kByteColor[4] = {128, 64, 255, 255};   // normalised VEC4
const float kFloatColor[3] = {128.0f / 255.0f, 64.0f / 255.0f, 1.0f};

// Builds one quad at x + offset, returning the byte width of its vertex data.
void WriteQuad(std::vector<unsigned char>& bin, float xOffset, bool floatColor) {
    for (const auto& p : kQuad) {
        AppendFloat(bin, p[0] + xOffset);
        AppendFloat(bin, p[1]);
        AppendFloat(bin, p[2]);
    }
    for (int i = 0; i < 4; ++i) {  // normals
        AppendFloat(bin, 0);
        AppendFloat(bin, 0);
        AppendFloat(bin, 1);
    }
    for (int i = 0; i < 4; ++i) {  // uvs
        AppendFloat(bin, kQuad[i][0]);
        AppendFloat(bin, kQuad[i][1]);
    }
    for (int i = 0; i < 4; ++i) {
        if (floatColor) {
            AppendFloat(bin, kFloatColor[0]);
            AppendFloat(bin, kFloatColor[1]);
            AppendFloat(bin, kFloatColor[2]);
        } else {
            bin.insert(bin.end(), kByteColor, kByteColor + 4);
        }
    }
}

std::string BuildJson() {
    // Buffer layout, in bytes.  Each quad is 4*3 pos + 4*3 nrm + 4*2 uv + colours.
    const int kByteQuad = 48 + 48 + 32 + 16;
    const int kFloatQuad = 48 + 48 + 32 + 48;
    const int posB = 0;
    const int nrmB = posB + 48;
    const int uvB = nrmB + 48;
    const int colB = uvB + 32;
    const int idxB = colB + 16;             // 6 * ushort
    const int posF = idxB + 12;
    const int nrmF = posF + 48;
    const int uvF = nrmF + 48;
    const int colF = uvF + 32;
    const int idxF = colF + 48;             // 6 * uint
    (void)kByteQuad;
    (void)kFloatQuad;

    std::string j;
    j += "{\"asset\":{\"version\":\"2.0\"},";
    j += "\"scene\":0,\"scenes\":[{\"nodes\":[0]}],";
    j += "\"nodes\":[{\"name\":\"Frame_Test/Quad\",\"mesh\":0,";
    j += "\"translation\":[10,20,30],\"scale\":[1,1,1]}],";
    j += "\"meshes\":[{\"name\":\"Quad\",\"primitives\":[";
    j += "{\"attributes\":{\"POSITION\":0,\"NORMAL\":1,\"TEXCOORD_0\":2,\"COLOR_0\":3},";
    j += "\"indices\":4,\"material\":0},";
    j += "{\"attributes\":{\"POSITION\":5,\"NORMAL\":6,\"TEXCOORD_0\":7,\"COLOR_0\":8},";
    j += "\"indices\":9,\"material\":1}]}],";
    j += "\"materials\":[{\"name\":\"*flooring\"},";
    j += "{\"name\":\"wood.bmp\",\"pbrMetallicRoughness\":";
    j += "{\"baseColorTexture\":{\"index\":0}}}],";
    j += "\"textures\":[{\"source\":0}],";
    j += "\"images\":[{\"name\":\"wood.bmp\",";
    j += "\"uri\":\"data:image/png;base64,AAECAwQ=\"}],";
    j += "\"accessors\":[";
    j += "{\"bufferView\":0,\"componentType\":5126,\"count\":4,\"type\":\"VEC3\"},";
    j += "{\"bufferView\":1,\"componentType\":5126,\"count\":4,\"type\":\"VEC3\"},";
    j += "{\"bufferView\":2,\"componentType\":5126,\"count\":4,\"type\":\"VEC2\"},";
    j += "{\"bufferView\":3,\"componentType\":5121,\"count\":4,\"type\":\"VEC4\",\"normalized\":true},";
    j += "{\"bufferView\":4,\"componentType\":5123,\"count\":6,\"type\":\"SCALAR\"},";
    j += "{\"bufferView\":5,\"componentType\":5126,\"count\":4,\"type\":\"VEC3\"},";
    j += "{\"bufferView\":6,\"componentType\":5126,\"count\":4,\"type\":\"VEC3\"},";
    j += "{\"bufferView\":7,\"componentType\":5126,\"count\":4,\"type\":\"VEC2\"},";
    j += "{\"bufferView\":8,\"componentType\":5126,\"count\":4,\"type\":\"VEC3\"},";
    j += "{\"bufferView\":9,\"componentType\":5125,\"count\":6,\"type\":\"SCALAR\"}";
    j += "],\"bufferViews\":[";
    const int offs[][2] = {{posB, 48}, {nrmB, 48}, {uvB, 32}, {colB, 16}, {idxB, 12},
                           {posF, 48}, {nrmF, 48}, {uvF, 32}, {colF, 48}, {idxF, 24}};
    for (int i = 0; i < 10; ++i) {
        if (i) j += ",";
        j += "{\"buffer\":" + std::to_string(0) + ",\"byteOffset\":" +
             std::to_string(offs[i][0]) + ",\"byteLength\":" +
             std::to_string(offs[i][1]) + "}";
    }
    j += "],\"buffers\":[{\"byteLength\":" +
         std::to_string(idxF + 24) + "}]}";
    return j;
}

bool WriteGlb(const char* path) {
    std::vector<unsigned char> bin;
    WriteQuad(bin, 0.0f, false);
    const unsigned idxByte = 0, idxFloat = 1;
    const unsigned short kIndices[6] = {0, 1, 2, 0, 2, 3};
    for (unsigned i = 0; i < 6; ++i) AppendU16(bin, kIndices[i]);
    WriteQuad(bin, 2.0f, true);
    for (unsigned i = 0; i < 6; ++i) AppendU32(bin, kIndices[i]);
    (void)idxByte;
    (void)idxFloat;

    std::string json = BuildJson();
    while (json.size() % 4) json += ' ';
    while (bin.size() % 4) bin.push_back(0);

    const unsigned total = 12 + 8 + static_cast<unsigned>(json.size()) +
                           8 + static_cast<unsigned>(bin.size());
    std::vector<unsigned char> glb;
    auto u32 = [&glb](unsigned v) { AppendU32(glb, v); };
    u32(0x46546C67);  // "glTF"
    u32(2);
    u32(total);
    u32(static_cast<unsigned>(json.size()));
    u32(0x4E4F534A);  // "JSON"
    glb.insert(glb.end(), json.begin(), json.end());
    u32(static_cast<unsigned>(bin.size()));
    u32(0x004E4942);  // "BIN\0"
    glb.insert(glb.end(), bin.begin(), bin.end());

    std::FILE* f = std::fopen(path, "wb");
    if (!f) return false;
    std::fwrite(glb.data(), 1, glb.size(), f);
    std::fclose(f);
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    // `loader_test.exe <file.glb>` inspects a real asset the way the runtime
    // does: parts, their subset mapping, material names and bounds.  Used to
    // check an exporter/converter output before it goes into the game.
    if (argc > 1) {
        std::wstring path;
        for (const char* p = argv[1]; p && *p; ++p) {
            path.push_back(static_cast<wchar_t>(
                static_cast<unsigned char>(*p)));
        }
        rec2::model::Mesh mesh;
        std::string error;
        if (!rec2::model::Load(path, mesh, error,
                               rec2::model::Axis::YUp)) {
            std::printf("FAIL: %s: %s\n", argv[1], error.c_str());
            return 1;
        }
        std::printf("%s\n", argv[1]);
        std::printf("  parts=%zu materials=%zu images=%zu bounds=%s\n",
                    mesh.parts.size(), mesh.materials.size(),
                    mesh.images.size(), mesh.boundsValid ? "yes" : "no");
        if (mesh.boundsValid) {
            std::printf("  bounds (%.3f %.3f %.3f)-(%.3f %.3f %.3f)\n",
                        mesh.boundsMin[0], mesh.boundsMin[1],
                        mesh.boundsMin[2], mesh.boundsMax[0],
                        mesh.boundsMax[1], mesh.boundsMax[2]);
        }
        const size_t limit = mesh.parts.size() < 80 ? mesh.parts.size() : 80;
        for (size_t i = 0; i < limit; ++i) {
            const rec2::model::Part& part = mesh.parts[i];
            const char* material = "";
            char image[160] = "image none";
            if (part.materialIndex < mesh.materials.size()) {
                const rec2::model::Material& mat =
                    mesh.materials[part.materialIndex];
                material = mat.name.c_str();
                if (mat.image >= 0 &&
                    static_cast<size_t>(mat.image) < mesh.images.size()) {
                    const rec2::model::Image& img =
                        mesh.images[static_cast<size_t>(mat.image)];
                    if (!img.data.empty()) {
                        std::snprintf(image, sizeof(image),
                                      "image %d packed %zu B", mat.image,
                                      img.data.size());
                    } else if (!img.uri.empty()) {
                        std::snprintf(image, sizeof(image), "image %d uri %s",
                                      mat.image, img.uri.c_str());
                    } else {
                        std::snprintf(image, sizeof(image), "image %d empty",
                                      mat.image);
                    }
                }
            }
            std::printf("  part %zu subset %d material \"%s\" %s verts %zu "
                        "indices %zu\n",
                        i, part.subsetIndex, material, image,
                        part.vertices.size(), part.indices.size());
        }
        return 0;
    }

    const char* path = "loader_test.glb";
    if (!WriteGlb(path)) {
        std::printf("FAIL: cannot write %s\n", path);
        return 1;
    }

    rec2::model::Mesh mesh;
    std::string error;
    if (!rec2::model::Load(std::wstring(L"loader_test.glb"), mesh, error)) {
        std::printf("FAIL: load: %s\n", error.c_str());
        return 1;
    }

    Check(mesh.parts.size() == 2, "two primitives become two parts");
    if (mesh.parts.size() == 2) {
        const rec2::model::Part& a = mesh.parts[0];
        const rec2::model::Part& b = mesh.parts[1];

        // If indices were normalised, they would all be 0.
        const unsigned want[6] = {0, 1, 2, 0, 2, 3};
        bool indicesOk = a.indices.size() == 6 && b.indices.size() == 6;
        for (int i = 0; indicesOk && i < 6; ++i)
            indicesOk = a.indices[i] == want[i] && b.indices[i] == want[i];
        Check(indicesOk, "USHORT and UINT indices are read as integers");

        Check(a.vertices.size() == 4, "vertex count");
        CheckNear(a.vertices[0].x, 10.0f, "TRS translation applied to x");
        CheckNear(a.vertices[0].y, 20.0f, "TRS translation applied to y");
        CheckNear(a.vertices[0].z, -30.0f, "Z negated into retail space");
        CheckNear(b.vertices[0].x, 12.0f, "second primitive offset preserved");

        // Both encodings describe the same colour.
        Check(a.vertices[0].diffuse == 0xFF8040FFu, "packed ubyte COLOR_0");
        Check(b.vertices[0].diffuse == 0xFF8040FFu, "float VEC3 COLOR_0");

        CheckNear(a.vertices[1].nx, 0.0f, "normal x");
        CheckNear(a.vertices[1].ny, 0.0f, "normal y");
        CheckNear(a.vertices[1].nz, -1.0f, "normal z negated");
    }

    Check(mesh.materials.size() == 2, "two materials are parsed");
    if (mesh.materials.size() == 2) {
        Check(mesh.materials[0].name == "*flooring", "material name preserved");
        Check(mesh.materials[0].image == -1, "role material has no image");
        Check(mesh.materials[1].name == "wood.bmp", "texture material name");
        Check(mesh.materials[1].image == 0, "material points at its image");
        Check(mesh.parts.size() == 2 && mesh.parts[1].materialIndex == 1,
              "primitive material index preserved");
    }

    Check(mesh.images.size() == 1, "image parsed");
    if (mesh.images.size() == 1) {
        const rec2::model::Image& img = mesh.images[0];
        Check(img.name == "wood.bmp", "image name");
        Check(img.data.size() == 5, "data URI decoded");
        bool bytesOk = img.data.size() == 5;
        for (size_t i = 0; bytesOk && i < img.data.size(); ++i)
            bytesOk = img.data[i] == static_cast<uint8_t>(i);
        Check(bytesOk, "data URI bytes");
    }

    std::remove(path);
    if (g_failures) {
        std::printf("%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("loader test passed\n");
    return 0;
}
