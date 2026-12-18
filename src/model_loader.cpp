// Phase 4 model parsing.
//
// .glb/.gltf: the subset produced by recettear-re's tools/xfile_to_gltf.py
// (one glTF mesh per .x Mesh, one primitive per MeshMaterialList entry) plus
// enough of the general spec for a Blender export: triangle primitives, one
// buffer (GLB chunk or external .bin), float/ubyte/ushort accessors, and a node
// tree with a matrix or TRS transform. Material names and their base-colour
// images are parsed as well; the runtime uses the name (which survives a
// Blender round-trip) to decide between inheriting the game's live subset
// texture and binding a replacement image.
//
// .obj: a deliberately small triangle-mesh reader. It is the fallback for
// hand-authored geometry and does not need materials or smoothing groups.

#include "model_loader.h"

#include "json_min.h"

#include <DirectXMath.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace rec2 {
namespace model {
namespace {

bool ReadWholeFile(const std::wstring& path, std::string& out) {
    std::ifstream f(path.c_str(), std::ios::binary);
    if (!f) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return true;
}

uint32_t LoadU32(const std::string& b, size_t off) {
    return static_cast<uint32_t>(static_cast<unsigned char>(b[off]))
         | (static_cast<uint32_t>(static_cast<unsigned char>(b[off + 1])) << 8)
         | (static_cast<uint32_t>(static_cast<unsigned char>(b[off + 2])) << 16)
         | (static_cast<uint32_t>(static_cast<unsigned char>(b[off + 3])) << 24);
}

// ---------------------------------------------------------------------------
// glTF
// ---------------------------------------------------------------------------

bool UnpackGlb(const std::string& bytes, std::string& json, std::string& bin,
               std::string& error) {
    if (bytes.size() < 20 || bytes.compare(0, 4, "glTF") != 0) return false;
    const uint32_t version = LoadU32(bytes, 4);
    if (version != 2) {
        error = "GLB version is not 2";
        return false;
    }
    size_t off = 12;
    while (off + 8 <= bytes.size()) {
        const uint32_t len = LoadU32(bytes, off);
        const uint32_t type = LoadU32(bytes, off + 4);
        const size_t body = off + 8;
        if (body + len > bytes.size()) break;
        if (type == 0x4E4F534A) json = bytes.substr(body, len);        // 'JSON'
        else if (type == 0x004E4942) bin = bytes.substr(body, len);    // 'BIN\0'
        off = body + len;
    }
    if (json.empty()) {
        error = "GLB has no JSON chunk";
        return false;
    }
    return true;
}

int AttrIndex(const JsonValue* attrs, const char* name) {
    if (!attrs || attrs->type != JsonValue::Object) return -1;
    const JsonValue* v = attrs->find(name);
    if (!v || v->type != JsonValue::Number) return -1;
    return static_cast<int>(v->numberValue);
}

const JsonValue* Field(const JsonValue& v, const char* key) {
    return v.find(key);
}

std::string BaseName(std::string path) {
    for (char& c : path) if (c == '\\') c = '/';
    const size_t slash = path.find_last_of('/');
    return (slash == std::string::npos) ? path : path.substr(slash + 1);
}

std::vector<uint8_t> DecodeBase64(const std::string& text) {
    std::vector<uint8_t> out;
    out.reserve(text.size() * 3 / 4);
    unsigned value = 0;
    int bits = 0;
    for (char c : text) {
        if (c == '=' || c == '\n' || c == '\r' || c == ' ' || c == '\t') {
            if (c == '=') break;
            continue;
        }
        int v = -1;
        if (c >= 'A' && c <= 'Z') v = c - 'A';
        else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
        else if (c >= '0' && c <= '9') v = c - '0' + 52;
        else if (c == '+') v = 62;
        else if (c == '/') v = 63;
        if (v < 0) continue;
        value = (value << 6) | static_cast<unsigned>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<uint8_t>((value >> bits) & 0xFFu));
        }
    }
    return out;
}

// Reads one accessor into `components` floats per element. Integer components
// are normalised to 0..1, matching the glTF `normalized` behaviour (the
// converter writes COLOR_0 as normalised ubyte for compactness).  Indices must
// pass normalize=false: they are integer identifiers, and scaling a 16-bit
// index by 1/65535 (as Blender's export needs for colours) collapses every
// triangle to (0,0,0).
bool ReadAccessor(const JsonValue& root, const std::string& buffer, int index,
                  int components, std::vector<float>& out, std::string& error,
                  bool normalize = true) {
    const JsonValue* accessors = Field(root, "accessors");
    const JsonValue* views = Field(root, "bufferViews");
    if (!accessors || !views || accessors->type != JsonValue::Array
        || views->type != JsonValue::Array) {
        error = "glTF has no accessors/bufferViews";
        return false;
    }
    if (index < 0 || static_cast<size_t>(index) >= accessors->arrayValue.size()) {
        error = "accessor index out of range";
        return false;
    }
    const JsonValue& acc = accessors->arrayValue[static_cast<size_t>(index)];

    const JsonValue* bvIndex = Field(acc, "bufferView");
    if (!bvIndex || bvIndex->type != JsonValue::Number) {
        error = "accessor has no bufferView";
        return false;
    }
    const int viewIndex = static_cast<int>(bvIndex->numberValue);
    if (viewIndex < 0 || static_cast<size_t>(viewIndex) >= views->arrayValue.size()) {
        error = "bufferView index out of range";
        return false;
    }
    const JsonValue& view = views->arrayValue[static_cast<size_t>(viewIndex)];
    if (const JsonValue* vb = Field(view, "buffer");
        vb && static_cast<int>(vb->numberValue) != 0) {
        error = "only the first buffer is supported";
        return false;
    }

    const JsonValue* ct = Field(acc, "componentType");
    const JsonValue* tv = Field(acc, "type");
    if (!ct || ct->type != JsonValue::Number || !tv || tv->type != JsonValue::String) {
        error = "accessor has no componentType/type";
        return false;
    }

    int ncomp = 0;
    if (tv->stringValue == "SCALAR") ncomp = 1;
    else if (tv->stringValue == "VEC2") ncomp = 2;
    else if (tv->stringValue == "VEC3") ncomp = 3;
    else if (tv->stringValue == "VEC4") ncomp = 4;
    else {
        error = "unsupported accessor type";
        return false;
    }

    const int componentType = static_cast<int>(ct->numberValue);
    size_t compSize = 0;
    double scale = 1.0;
    switch (componentType) {
    case 5120: compSize = 1; scale = 1.0 / 127.0; break;    // BYTE
    case 5121: compSize = 1; scale = 1.0 / 255.0; break;    // UNSIGNED_BYTE
    case 5122: compSize = 2; scale = 1.0 / 32767.0; break;  // SHORT
    case 5123: compSize = 2; scale = 1.0 / 65535.0; break;  // UNSIGNED_SHORT
    case 5125: compSize = 4; break;                         // UNSIGNED_INT
    case 5126: compSize = 4; break;                         // FLOAT
    default:
        error = "unsupported accessor component type";
        return false;
    }
    const bool normalized = normalize && componentType != 5126;

    const JsonValue* countV = Field(acc, "count");
    if (!countV || countV->type != JsonValue::Number) {
        error = "accessor has no count";
        return false;
    }
    const size_t count = static_cast<size_t>(countV->numberValue);
    const size_t viewOffset = Field(view, "byteOffset")
        ? static_cast<size_t>(Field(view, "byteOffset")->numberValue) : 0;
    const size_t accOffset = Field(acc, "byteOffset")
        ? static_cast<size_t>(Field(acc, "byteOffset")->numberValue) : 0;
    const JsonValue* strideV = Field(view, "byteStride");
    const size_t stride = (strideV && strideV->type == JsonValue::Number
                           && strideV->numberValue > 0)
        ? static_cast<size_t>(strideV->numberValue)
        : static_cast<size_t>(ncomp) * compSize;
    const size_t elementSize = static_cast<size_t>(ncomp) * compSize;
    if (count && viewOffset + accOffset + (count - 1) * stride + elementSize
                     > buffer.size()) {
        error = "accessor reads past the end of the buffer";
        return false;
    }

    out.assign(count * static_cast<size_t>(components), 0.0f);
    const unsigned char* base =
        reinterpret_cast<const unsigned char*>(buffer.data());
    for (size_t i = 0; i < count; ++i) {
        const unsigned char* p = base + viewOffset + accOffset + i * stride;
        const int n = (std::min)(ncomp, components);
        for (int c = 0; c < n; ++c) {
            double value = 0.0;
            switch (componentType) {
            case 5126: { float v; std::memcpy(&v, p + c * 4, 4); value = v; break; }
            case 5121: { value = p[c]; break; }
            case 5120: { value = static_cast<double>(static_cast<signed char>(p[c])); break; }
            case 5123: { unsigned short v; std::memcpy(&v, p + c * 2, 2); value = v; break; }
            case 5122: { short v; std::memcpy(&v, p + c * 2, 2); value = v; break; }
            case 5125: { unsigned int v; std::memcpy(&v, p + c * 4, 4); value = v; break; }
            default: break;
            }
            if (normalized) value *= scale;
            out[i * static_cast<size_t>(components) + c] = static_cast<float>(value);
        }
    }
    return true;
}

DirectX::XMMATRIX NodeLocalMatrix(const JsonValue& node) {
    using namespace DirectX;
    if (const JsonValue* m = Field(node, "matrix");
        m && m->type == JsonValue::Array && m->arrayValue.size() >= 16) {
        float mf[16];
        for (int i = 0; i < 16; ++i)
            mf[i] = static_cast<float>(m->arrayValue[static_cast<size_t>(i)].numberValue);
        // glTF stores column-major; loading those bytes as a row-major float4x4
        // gives the row-vector matrix DirectXMath uses (no transpose needed).
        return XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(mf));
    }
    XMMATRIX local = XMMatrixIdentity();
    if (const JsonValue* s = Field(node, "scale");
        s && s->type == JsonValue::Array && s->arrayValue.size() >= 3) {
        local = XMMatrixScaling(
            static_cast<float>(s->arrayValue[0].numberValue),
            static_cast<float>(s->arrayValue[1].numberValue),
            static_cast<float>(s->arrayValue[2].numberValue));
    }
    if (const JsonValue* r = Field(node, "rotation");
        r && r->type == JsonValue::Array && r->arrayValue.size() >= 4) {
        const XMVECTOR q = XMVectorSet(
            static_cast<float>(r->arrayValue[0].numberValue),
            static_cast<float>(r->arrayValue[1].numberValue),
            static_cast<float>(r->arrayValue[2].numberValue),
            static_cast<float>(r->arrayValue[3].numberValue));
        local = XMMatrixMultiply(local, XMMatrixRotationQuaternion(q));
    }
    if (const JsonValue* t = Field(node, "translation");
        t && t->type == JsonValue::Array && t->arrayValue.size() >= 3) {
        local = XMMatrixMultiply(local, XMMatrixTranslation(
            static_cast<float>(t->arrayValue[0].numberValue),
            static_cast<float>(t->arrayValue[1].numberValue),
            static_cast<float>(t->arrayValue[2].numberValue)));
    }
    return local;
}

void AddBounds(Mesh& mesh, float x, float y, float z) {
    if (!mesh.boundsValid) {
        mesh.boundsMin[0] = mesh.boundsMax[0] = x;
        mesh.boundsMin[1] = mesh.boundsMax[1] = y;
        mesh.boundsMin[2] = mesh.boundsMax[2] = z;
        mesh.boundsValid = true;
        return;
    }
    mesh.boundsMin[0] = (std::min)(mesh.boundsMin[0], x);
    mesh.boundsMin[1] = (std::min)(mesh.boundsMin[1], y);
    mesh.boundsMin[2] = (std::min)(mesh.boundsMin[2], z);
    mesh.boundsMax[0] = (std::max)(mesh.boundsMax[0], x);
    mesh.boundsMax[1] = (std::max)(mesh.boundsMax[1], y);
    mesh.boundsMax[2] = (std::max)(mesh.boundsMax[2], z);
}

uint32_t ToD3DColor(float r, float g, float b) {
    auto clamp = [](float v) {
        if (v <= 0.0f) return 0u;
        if (v >= 1.0f) return 255u;
        return static_cast<unsigned>(v * 255.0f + 0.5f);
    };
    return 0xFF000000u | (clamp(r) << 16) | (clamp(g) << 8) | clamp(b);
}

// glTF material names and their base-colour images.  The name is the portable
// part of a Blender round-trip (extras are dropped unless custom properties
// are enabled), so the name is what carries author intent:
//
//   *flooring / *walls / *ceiling / *exterior   live retail texture by role
//   *subsetN                                    live texture of retail subset N
//   wood.bmp / textures/wood.png                that image (packed or on disk)
//   Material__... / xof_default / nohit         converter-generated: inherit
//
// Images are read from the GLB binary chunk or a data URI; external URIs are
// resolved at draw time against the .glb's directory and the game's live
// textures.
void ParseMaterials(const JsonValue& root, const std::string& buffer, Mesh& mesh) {
    const JsonValue* images = Field(root, "images");
    if (images && images->type == JsonValue::Array) {
        const JsonValue* views = Field(root, "bufferViews");
        for (size_t i = 0; i < images->arrayValue.size(); ++i) {
            const JsonValue& src = images->arrayValue[i];
            Image img;
            if (const JsonValue* n = Field(src, "name");
                n && n->type == JsonValue::String) {
                img.name = n->stringValue;
            }
            if (const JsonValue* m = Field(src, "mimeType");
                m && m->type == JsonValue::String) {
                img.mime = m->stringValue;
            }
            if (const JsonValue* uri = Field(src, "uri");
                uri && uri->type == JsonValue::String) {
                const std::string& u = uri->stringValue;
                if (u.compare(0, 5, "data:") == 0) {
                    const size_t comma = u.find(',');
                    const size_t semi = u.find(';');
                    if (semi != std::string::npos && comma != std::string::npos
                        && semi < comma && img.mime.empty()) {
                        img.mime = u.substr(5, semi - 5);
                    }
                    if (comma != std::string::npos) {
                        img.data = DecodeBase64(u.substr(comma + 1));
                    }
                } else {
                    img.uri = u;
                }
                if (img.name.empty()) img.name = BaseName(u);
            } else if (const JsonValue* bv = Field(src, "bufferView");
                       bv && bv->type == JsonValue::Number) {
                const int vi = static_cast<int>(bv->numberValue);
                if (views && views->type == JsonValue::Array && vi >= 0
                    && static_cast<size_t>(vi) < views->arrayValue.size()) {
                    const JsonValue& view = views->arrayValue[static_cast<size_t>(vi)];
                    const size_t off = Field(view, "byteOffset")
                        ? static_cast<size_t>(Field(view, "byteOffset")->numberValue) : 0;
                    const size_t len = Field(view, "byteLength")
                        ? static_cast<size_t>(Field(view, "byteLength")->numberValue) : 0;
                    if (len && off + len <= buffer.size()) {
                        const auto* begin = reinterpret_cast<const uint8_t*>(
                            buffer.data()) + off;
                        img.data.assign(begin, begin + len);
                    }
                }
            }
            if (img.name.empty()) img.name = "image" + std::to_string(i);
            mesh.images.push_back(std::move(img));
        }
    }

    std::vector<int> textureImage;
    if (const JsonValue* textures = Field(root, "textures");
        textures && textures->type == JsonValue::Array) {
        for (const JsonValue& t : textures->arrayValue) {
            const JsonValue* s = Field(t, "source");
            textureImage.push_back((s && s->type == JsonValue::Number)
                ? static_cast<int>(s->numberValue) : -1);
        }
    }

    if (const JsonValue* materials = Field(root, "materials");
        materials && materials->type == JsonValue::Array) {
        for (size_t i = 0; i < materials->arrayValue.size(); ++i) {
            const JsonValue& src = materials->arrayValue[i];
            Material mat;
            if (const JsonValue* n = Field(src, "name");
                n && n->type == JsonValue::String) {
                mat.name = n->stringValue;
            }
            if (mat.name.empty()) mat.name = "material" + std::to_string(i);
            // A `#tag` suffix names the effect the surface wants.  Split it off
            // here so every name-based rule (SkipMaterials, AnimateMaterials)
            // keeps seeing the base name.  A material name that is only a tag
            // (`#glass`) keeps an empty base and is matched by tag alone.
            const size_t hash = mat.name.find('#');
            if (hash != std::string::npos) {
                mat.tag = mat.name.substr(hash + 1);
                mat.name.resize(hash);
                const size_t first = mat.tag.find_first_not_of(" \t");
                const size_t last = mat.tag.find_last_not_of(" \t");
                mat.tag = first == std::string::npos ? std::string()
                                                     : mat.tag.substr(first, last - first + 1);
            }
            if (const JsonValue* mode = Field(src, "alphaMode");
                mode && mode->type == JsonValue::String) {
                mat.blend = mode->stringValue == "BLEND";
                mat.mask = mode->stringValue == "MASK";
            }
            if (const JsonValue* pbr = Field(src, "pbrMetallicRoughness");
                pbr && pbr->type == JsonValue::Object) {
                if (const JsonValue* bt = Field(*pbr, "baseColorTexture");
                    bt && bt->type == JsonValue::Object) {
                    const JsonValue* ti = Field(*bt, "index");
                    if (ti && ti->type == JsonValue::Number) {
                        const int t = static_cast<int>(ti->numberValue);
                        if (t >= 0 && static_cast<size_t>(t) < textureImage.size()) {
                            mat.image = textureImage[static_cast<size_t>(t)];
                        }
                    }
                }
            }
            mesh.materials.push_back(std::move(mat));
        }
    }
}

void CollectGltfNode(const JsonValue& root, const std::string& buffer,
                     int nodeIndex, const DirectX::XMMATRIX& parent,
                     Mesh& mesh, std::string& error, bool& failed,
                     Axis axis) {
    using namespace DirectX;
    const JsonValue* nodes = Field(root, "nodes");
    const JsonValue* meshes = Field(root, "meshes");
    if (!nodes || nodes->type != JsonValue::Array) return;
    if (nodeIndex < 0 || static_cast<size_t>(nodeIndex) >= nodes->arrayValue.size())
        return;
    const JsonValue& node = nodes->arrayValue[static_cast<size_t>(nodeIndex)];
    const XMMATRIX world = XMMatrixMultiply(NodeLocalMatrix(node), parent);

    if (meshes && meshes->type == JsonValue::Array) {
        const JsonValue* mi = Field(node, "mesh");
        if (mi && mi->type == JsonValue::Number) {
            const int meshIndex = static_cast<int>(mi->numberValue);
            if (meshIndex >= 0 && static_cast<size_t>(meshIndex) < meshes->arrayValue.size()) {
                const JsonValue& gm = meshes->arrayValue[static_cast<size_t>(meshIndex)];
                const JsonValue* prims = Field(gm, "primitives");
                if (prims && prims->type == JsonValue::Array && !prims->arrayValue.empty()) {
                    // The retail loader bakes vertex positions only: it does
                    // not reverse index order for mirrored (negative
                    // determinant) frames, and the game's cull state is set for
                    // the retail winding.  Keep the source winding.
                    std::string nodeName;
                    if (const JsonValue* nm = Field(node, "name");
                        nm && nm->type == JsonValue::String) {
                        nodeName = nm->stringValue;
                    }

                    // The exporter numbers every primitive with the retail
                    // DrawSubset index it replaces and also records where the
                    // mesh's primitives begin on the node.  The position is
                    // the primary contract: the exporter emits primitives in
                    // each mesh's MeshMaterialList order, which is exactly the
                    // engine's subset order, so `IndexMode=primitive` maps
                    // DrawSubset(n) to part n even when a Blender re-export
                    // drops `extras`.  When the extras are present (custom
                    // properties enabled) they are an exact override.
                    int nodeSubsetStart = -1;
                    if (const JsonValue* ex = Field(node, "extras");
                        ex && ex->type == JsonValue::Object) {
                        if (const JsonValue* ss = Field(*ex, "subsetStart");
                            ss && ss->type == JsonValue::Number) {
                            nodeSubsetStart = static_cast<int>(ss->numberValue);
                        }
                    }
                    int primSubset = nodeSubsetStart;

                    for (const JsonValue& prim : prims->arrayValue) {
                        const JsonValue* mode = Field(prim, "mode");
                        if (mode && mode->type == JsonValue::Number
                            && static_cast<int>(mode->numberValue) != 4) {
                            continue;  // only triangles
                        }

                        // Primitive-level override of the subset index (a
                        // Blender re-export may place it here instead of on
                        // the node).  Otherwise advance the node's start.
                        if (const JsonValue* ex = Field(prim, "extras");
                            ex && ex->type == JsonValue::Object) {
                            if (const JsonValue* ss = Field(*ex, "subsetStart");
                                ss && ss->type == JsonValue::Number) {
                                primSubset = static_cast<int>(ss->numberValue);
                            }
                        }

                        const JsonValue* attrs = Field(prim, "attributes");
                        std::vector<float> positions, normals, uvs, colors;
                        const int posAcc = AttrIndex(attrs, "POSITION");
                        if (posAcc < 0 || !ReadAccessor(root, buffer, posAcc, 3, positions, error)) {
                            failed = true;
                            return;
                        }
                        const int nrmAcc = AttrIndex(attrs, "NORMAL");
                        if (nrmAcc >= 0 && !ReadAccessor(root, buffer, nrmAcc, 3, normals, error)) {
                            failed = true;
                            return;
                        }
                        const int uvAcc = AttrIndex(attrs, "TEXCOORD_0");
                        if (uvAcc >= 0 && !ReadAccessor(root, buffer, uvAcc, 2, uvs, error)) {
                            failed = true;
                            return;
                        }
                        const int colAcc = AttrIndex(attrs, "COLOR_0");
                        if (colAcc >= 0) {
                            std::vector<float> rgba;
                            if (ReadAccessor(root, buffer, colAcc, 4, rgba, error)) {
                                const size_t n = positions.size() / 3;
                                colors.resize(n * 3);
                                for (size_t i = 0; i < n; ++i) {
                                    colors[i * 3] = rgba[i * 4];
                                    colors[i * 3 + 1] = rgba[i * 4 + 1];
                                    colors[i * 3 + 2] = rgba[i * 4 + 2];
                                }
                            } else {
                                error.clear();  // colour is optional; leave it white
                            }
                        }
                        const size_t nverts = positions.size() / 3;

                        Part part;
                        part.name = nodeName;
                        part.subsetIndex = (primSubset >= 0) ? primSubset : -1;
                        if (primSubset >= 0) ++primSubset;
                        if (const JsonValue* mat = Field(prim, "material");
                            mat && mat->type == JsonValue::Number) {
                            part.materialIndex = static_cast<uint32_t>(mat->numberValue);
                        }

                        std::vector<float> indices;
                        const JsonValue* idxV = Field(prim, "indices");
                        if (idxV && idxV->type == JsonValue::Number) {
                            if (!ReadAccessor(root, buffer,
                                              static_cast<int>(idxV->numberValue),
                                              1, indices, error, /*normalize=*/false)) {
                                failed = true;
                                return;
                            }
                        } else {
                            indices.resize(nverts);
                            for (size_t i = 0; i < nverts; ++i)
                                indices[i] = static_cast<float>(i);
                        }
                        if (indices.size() % 3) {
                            error = "index count is not a multiple of three";
                            failed = true;
                            return;
                        }

                        part.vertices.resize(nverts);
                        // A Blender Z-up export stores the model rotated by
                        // R = (x, -z, y).  Applying R^-1 = (x, z, -y) before the
                        // retail Z negation restores the Y-up retail space.
                        const bool zUp = (axis == Axis::ZUp);
                        for (size_t i = 0; i < nverts; ++i) {
                            XMVECTOR p = XMVectorSet(positions[i * 3],
                                                     positions[i * 3 + 1],
                                                     positions[i * 3 + 2], 1.0f);
                            p = XMVector3TransformCoord(p, world);
                            if (zUp) {
                                p = XMVectorSet(XMVectorGetX(p), XMVectorGetZ(p),
                                                -XMVectorGetY(p), 1.0f);
                            }
                            XMFLOAT3 pos;
                            XMStoreFloat3(&pos, p);
                            pos.z = -pos.z;  // right-handed -> retail left-handed
                            AddBounds(mesh, pos.x, pos.y, pos.z);

                            Vertex& v = part.vertices[i];
                            v.x = pos.x; v.y = pos.y; v.z = pos.z;

                            if (normals.size() >= (i + 1) * 3) {
                                XMVECTOR n = XMVectorSet(normals[i * 3],
                                                         normals[i * 3 + 1],
                                                         normals[i * 3 + 2], 0.0f);
                                n = XMVector3TransformNormal(n, world);
                                if (zUp) {
                                    n = XMVectorSet(XMVectorGetX(n), XMVectorGetZ(n),
                                                    -XMVectorGetY(n), 0.0f);
                                }
                                XMFLOAT3 nrm;
                                XMStoreFloat3(&nrm, XMVector3Normalize(n));
                                v.nx = nrm.x; v.ny = nrm.y; v.nz = -nrm.z;
                            } else {
                                v.nx = 0.0f; v.ny = 0.0f; v.nz = 1.0f;
                            }
                            if (uvs.size() >= (i + 1) * 2) {
                                v.u = uvs[i * 2];
                                v.v = uvs[i * 2 + 1];
                            } else {
                                v.u = 0.0f; v.v = 0.0f;
                            }
                            if (colors.size() >= (i + 1) * 3) {
                                v.diffuse = ToD3DColor(colors[i * 3],
                                                       colors[i * 3 + 1],
                                                       colors[i * 3 + 2]);
                            } else {
                                v.diffuse = 0xFFFFFFFFu;
                            }
                        }

                        part.indices.reserve(indices.size());
                        for (size_t i = 0; i < indices.size(); i += 3) {
                            uint32_t a = static_cast<uint32_t>(indices[i]);
                            uint32_t b = static_cast<uint32_t>(indices[i + 1]);
                            uint32_t c = static_cast<uint32_t>(indices[i + 2]);
                            if (a >= nverts || b >= nverts || c >= nverts) {
                                error = "index out of range";
                                failed = true;
                                return;
                            }
                            part.indices.push_back(a);
                            part.indices.push_back(b);
                            part.indices.push_back(c);
                        }
                        if (!part.indices.empty()) mesh.parts.push_back(std::move(part));
                    }
                }
            }
        }
    }

    if (const JsonValue* children = Field(node, "children");
        children && children->type == JsonValue::Array) {
        for (const JsonValue& c : children->arrayValue) {
            if (c.type == JsonValue::Number) {
                CollectGltfNode(root, buffer, static_cast<int>(c.numberValue),
                                world, mesh, error, failed, axis);
                if (failed) return;
            }
        }
    }
}

bool LoadGltf(const std::wstring& path, Mesh& mesh, std::string& error, Axis axis) {
    std::string bytes;
    if (!ReadWholeFile(path, bytes)) {
        error = "cannot open file";
        return false;
    }

    std::string jsonText, glbBin;
    if (!UnpackGlb(bytes, jsonText, glbBin, error)) {
        if (!error.empty()) return false;
        jsonText = std::move(bytes);
    }

    JsonParser parser(jsonText);
    JsonValue root = parser.parse();
    if (root.type != JsonValue::Object) {
        error = parser.ok() ? "not a glTF JSON object" : ("JSON parse failed: " + parser.error());
        return false;
    }

    std::string buffer = std::move(glbBin);
    if (buffer.empty()) {
        const JsonValue* buffers = Field(root, "buffers");
        if (!buffers || buffers->type != JsonValue::Array || buffers->arrayValue.empty()) {
            error = "glTF has no buffer";
            return false;
        }
        const JsonValue* uri = Field(buffers->arrayValue[0], "uri");
        if (!uri || uri->type != JsonValue::String) {
            error = "glTF buffer has no URI";
            return false;
        }
        if (uri->stringValue.compare(0, 5, "data:") == 0) {
            error = "embedded data URI buffers are unsupported (export a .glb)";
            return false;
        }
        std::wstring dir = path;
        const size_t slash = dir.find_last_of(L"\\/");
        dir = (slash == std::wstring::npos) ? L"" : dir.substr(0, slash + 1);
        std::wstring bufferPath = dir;
        for (char c : uri->stringValue) bufferPath += static_cast<wchar_t>(
            static_cast<unsigned char>(c));
        if (!ReadWholeFile(bufferPath, buffer)) {
            error = "cannot open external buffer";
            return false;
        }
    }

    std::vector<int> roots;
    ParseMaterials(root, buffer, mesh);
    const JsonValue* nodes = Field(root, "nodes");
    if (const JsonValue* scenes = Field(root, "scenes");
        scenes && scenes->type == JsonValue::Array) {
        const JsonValue* sceneIndex = Field(root, "scene");
        const int index = (sceneIndex && sceneIndex->type == JsonValue::Number)
            ? static_cast<int>(sceneIndex->numberValue) : 0;
        if (index >= 0 && static_cast<size_t>(index) < scenes->arrayValue.size()) {
            if (const JsonValue* rn = Field(scenes->arrayValue[static_cast<size_t>(index)], "nodes");
                rn && rn->type == JsonValue::Array) {
                for (const JsonValue& n : rn->arrayValue)
                    if (n.type == JsonValue::Number) roots.push_back(static_cast<int>(n.numberValue));
            }
        }
    }
    if (roots.empty() && nodes && nodes->type == JsonValue::Array) {
        for (size_t i = 0; i < nodes->arrayValue.size(); ++i)
            roots.push_back(static_cast<int>(i));
    }

    bool failed = false;
    // glTF is right-handed (Y up, +Z towards the viewer); retail's .x data is
    // left-handed (Y up, +Z away).  Negate Z per vertex below to land in the
    // retail vertex space.  (Negating one axis does not change which faces the
    // retail cull mode keeps, so the source winding is preserved.)
    for (int r : roots) {
        CollectGltfNode(root, buffer, r, DirectX::XMMatrixIdentity(), mesh, error, failed, axis);
        if (failed) return false;
    }
    if (mesh.parts.empty()) {
        error = "glTF has no drawable triangle geometry";
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// OBJ
// ---------------------------------------------------------------------------

struct ObjCorner {
    int v = 0;  // 1-based, may be negative
    int t = 0;
    int n = 0;
};

ObjCorner ParseCorner(const std::string& token) {
    ObjCorner c;
    int part = 0;
    size_t start = 0;
    for (size_t i = 0; i <= token.size(); ++i) {
        if (i == token.size() || token[i] == '/') {
            if (i > start) {
                const int value = std::atoi(token.substr(start, i - start).c_str());
                if (part == 0) c.v = value;
                else if (part == 1) c.t = value;
                else if (part == 2) c.n = value;
            }
            ++part;
            start = i + 1;
        }
    }
    return c;
}

int ResolveIndex(int value, size_t count) {
    if (value > 0) return value - 1;
    if (value < 0) return static_cast<int>(count) + value;
    return -1;
}

bool LoadObj(const std::wstring& path, Mesh& mesh, std::string& error, Axis axis) {
    std::ifstream f(path.c_str());
    if (!f) {
        error = "cannot open file";
        return false;
    }

    std::vector<float> positions, normals, uvs;
    Part current;
    current.materialIndex = 0;
    uint32_t group = 0;
    int lastGroup = -1;

    std::string line;
    while (std::getline(f, line)) {
        if (line.empty() || line[0] == '#') continue;
        std::istringstream ls(line);
        std::string tag;
        ls >> tag;
        if (tag == "v") {
            float x = 0, y = 0, z = 0;
            ls >> x >> y >> z;
            if (axis == Axis::ZUp) {  // Blender Z-up -> Y-up
                const float ny = -z;
                z = y;
                y = ny;
            }
            // OBJ is right-handed like glTF; retail's .x space is left-handed.
            z = -z;
            positions.push_back(x); positions.push_back(y); positions.push_back(z);
            AddBounds(mesh, x, y, z);
        } else if (tag == "vn") {
            float x = 0, y = 0, z = 0;
            ls >> x >> y >> z;
            if (axis == Axis::ZUp) {
                const float ny = -z;
                z = y;
                y = ny;
            }
            normals.push_back(x); normals.push_back(y); normals.push_back(-z);
        } else if (tag == "vt") {
            float u = 0, v = 0;
            ls >> u >> v;
            uvs.push_back(u); uvs.push_back(v);
        } else if (tag == "usemtl" || tag == "g" || tag == "o") {
            // A new material/group starts a new draw subset. `o` is only a
            // group boundary when it follows a use of geometry with no `g`.
            const int next = static_cast<int>(group) + ((lastGroup >= 0) ? 1 : 0);
            group = static_cast<uint32_t>(next);
            lastGroup = static_cast<int>(group);
            if (!current.indices.empty()) {
                mesh.parts.push_back(std::move(current));
                current = Part{};
            }
            current.materialIndex = group;
        } else if (tag == "f") {
            std::vector<ObjCorner> corners;
            std::string token;
            while (ls >> token) corners.push_back(ParseCorner(token));
            if (corners.size() < 3) continue;
            auto emit = [&](const ObjCorner& c) {
                Vertex v{};
                const int vi = ResolveIndex(c.v, positions.size() / 3);
                if (vi >= 0 && static_cast<size_t>(vi) * 3 + 2 < positions.size()) {
                    v.x = positions[vi * 3];
                    v.y = positions[vi * 3 + 1];
                    v.z = positions[vi * 3 + 2];
                }
                const int ni = ResolveIndex(c.n, normals.size() / 3);
                if (ni >= 0 && static_cast<size_t>(ni) * 3 + 2 < normals.size()) {
                    v.nx = normals[ni * 3];
                    v.ny = normals[ni * 3 + 1];
                    v.nz = normals[ni * 3 + 2];
                } else {
                    v.nz = 1.0f;
                }
                const int ti = ResolveIndex(c.t, uvs.size() / 2);
                if (ti >= 0 && static_cast<size_t>(ti) * 2 + 1 < uvs.size()) {
                    v.u = uvs[ti * 2];
                    v.v = uvs[ti * 2 + 1];
                }
                v.diffuse = 0xFFFFFFFFu;
                current.indices.push_back(static_cast<uint32_t>(current.vertices.size()));
                current.vertices.push_back(v);
            };
            // Fan-triangulate polygons. The Z mirror below is applied to the
            // vertices, so the source winding stays as authored.
            for (size_t i = 1; i + 1 < corners.size(); ++i) {
                emit(corners[0]);
                emit(corners[i]);
                emit(corners[i + 1]);
            }
        }
    }
    if (!current.indices.empty()) mesh.parts.push_back(std::move(current));
    if (mesh.parts.empty()) {
        error = "OBJ has no triangle faces";
        return false;
    }
    for (auto& p : mesh.parts) {
        if (p.name.empty()) p.name = "obj-group";
    }
    return true;
}

} // namespace

bool Load(const std::wstring& path, Mesh& mesh, std::string& error, Axis axis) {
    mesh = Mesh{};
    error.clear();

    const size_t slash = path.find_last_of(L"\\/");
    mesh.baseDir = (slash == std::wstring::npos)
        ? std::wstring() : path.substr(0, slash + 1);

    std::wstring lowered = path;
    for (wchar_t& c : lowered) c = static_cast<wchar_t>(std::towlower(c));

    const bool obj = lowered.size() >= 4 &&
        lowered.compare(lowered.size() - 4, 4, L".obj") == 0;
    if (obj) return LoadObj(path, mesh, error, axis);
    return LoadGltf(path, mesh, error, axis);
}

} // namespace model
} // namespace rec2
