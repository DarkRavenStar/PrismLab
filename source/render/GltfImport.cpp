// source/render/GltfImport.cpp
// glTF 2.0 importer on cgltf and stb_image; see GltfImport.h for what is and is not imported.
#include "GltfImport.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <utility>

#define CGLTF_IMPLEMENTATION
#include <cgltf/cgltf.h>

#include "ImageDecode.h"

namespace render
{
namespace
{
struct ImportContext
{
    const cgltf_data* m_Gltf = nullptr;
    std::string m_BaseDirectory;
    GltfReport* m_Report = nullptr;
    ModelAsset* m_Model = nullptr;
    std::map<std::pair<const cgltf_mesh*, u32>, u32>
        m_PrimitiveIndex;  // (mesh, primitive number) -> ModelAsset primitive
};

void Warn(ImportContext& context, const std::string& text)
{
    context.m_Report->m_Warnings.push_back(text);
}

// Reads a whole file; false when it cannot be opened.
bool ReadFileBytes(const std::string& path, std::vector<u8>& bytes)
{
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (file == nullptr)
    {
        return false;
    }
    std::fseek(file, 0, SEEK_END);
    const long size = std::ftell(file);
    std::fseek(file, 0, SEEK_SET);
    bytes.resize(size > 0 ? static_cast<size_t>(size) : 0);
    const size_t got = bytes.empty() ? 0 : std::fread(bytes.data(), 1, bytes.size(), file);
    std::fclose(file);
    return got == bytes.size();
}

u32 IndexOfImage(const ImportContext& context, const cgltf_image* image)
{
    return image == nullptr ? NO_INDEX : static_cast<u32>(image - context.m_Gltf->images);
}

u32 TextureImageIndex(const ImportContext& context, const cgltf_texture_view& view)
{
    return view.texture == nullptr ? NO_INDEX : IndexOfImage(context, view.texture->image);
}

// Marks an image as colour data (sRGB) when a material uses it as base colour or emissive.
void MarkSrgb(ImportContext& context, u32 imageIndex)
{
    if (imageIndex != NO_INDEX)
    {
        context.m_Model->m_Images[imageIndex].m_IsSrgb = true;
    }
}

void ImportMaterials(ImportContext& context)
{
    const cgltf_data& data = *context.m_Gltf;
    for (cgltf_size i = 0; i < data.materials_count; ++i)
    {
        const cgltf_material& source = data.materials[i];
        ModelMaterial material;
        material.m_Name = source.name != nullptr ? source.name : "";
        if (source.has_pbr_metallic_roughness)
        {
            const cgltf_pbr_metallic_roughness& pbr = source.pbr_metallic_roughness;
            std::memcpy(material.m_BaseColor, pbr.base_color_factor, sizeof material.m_BaseColor);
            material.m_Metallic = pbr.metallic_factor;
            material.m_Roughness = pbr.roughness_factor;
            material.m_BaseColorImage = TextureImageIndex(context, pbr.base_color_texture);
            material.m_MetallicRoughnessImage = TextureImageIndex(context, pbr.metallic_roughness_texture);
        }
        else
        {
            // The specification's default when the block is absent: white, fully metallic and rough (factors above).
            Warn
            (
                context,
                "material '" + material.m_Name +
                    "' has no metallic-roughness block (specular-glossiness is not imported)"
            );
        }
        std::memcpy(material.m_Emissive, source.emissive_factor, sizeof material.m_Emissive);
        material.m_NormalImage = TextureImageIndex(context, source.normal_texture);
        material.m_NormalScale = source.normal_texture.scale;
        material.m_OcclusionImage = TextureImageIndex(context, source.occlusion_texture);
        material.m_OcclusionStrength = source.occlusion_texture.scale;
        material.m_EmissiveImage = TextureImageIndex(context, source.emissive_texture);
        material.m_AlphaCutoff = source.alpha_cutoff;
        material.m_IsDoubleSided = source.double_sided != 0;
        switch (source.alpha_mode)
        {
            case cgltf_alpha_mode_mask:
                material.m_AlphaMode = AlphaMode::MASK;
                break;
            case cgltf_alpha_mode_blend:
                material.m_AlphaMode = AlphaMode::BLEND;
                break;
            default:
                material.m_AlphaMode = AlphaMode::OPAQUE_SURFACE;
                break;
        }
        context.m_Model->m_Materials.push_back(material);
    }
}

// Decodes the bytes of image `index` (embedded in a buffer view, a data URI or a file next to the model) into RGBA8.
void ImportImage(ImportContext& context, cgltf_size index)
{
    const cgltf_image& source = context.m_Gltf->images[index];
    ModelImage& image = context.m_Model->m_Images[index];
    std::vector<u8> bytes;
    void* allocated = nullptr;
    const u8* encoded = nullptr;
    size_t encodedSize = 0;
    if (source.buffer_view != nullptr)
    {
        encoded = static_cast<const u8*>(source.buffer_view->buffer->data) + source.buffer_view->offset;
        encodedSize = source.buffer_view->size;
    }
    else if (source.uri != nullptr && std::strncmp(source.uri, "data:", 5) == 0)
    {
        const char* comma = std::strchr(source.uri, ',');
        if (comma != nullptr)
        {
            const size_t base64Length = std::strlen(comma + 1);
            const size_t padding = (base64Length >= 1 && comma[base64Length] == '=' ? 1u : 0u) +
                                   (base64Length >= 2 && comma[base64Length - 1] == '=' ? 1u : 0u);
            const cgltf_size decodedSize = base64Length / 4 * 3 - padding;
            cgltf_options options = {};
            if (cgltf_load_buffer_base64(&options, decodedSize, comma + 1, &allocated) == cgltf_result_success)
            {
                encoded = static_cast<const u8*>(allocated);
                encodedSize = decodedSize;
            }
        }
    }
    else if (source.uri != nullptr)
    {
        std::string relative = source.uri;
        cgltf_decode_uri(relative.data());
        relative.resize(std::strlen(relative.c_str()));
        if (ReadFileBytes(context.m_BaseDirectory + relative, bytes))
        {
            encoded = bytes.data();
            encodedSize = bytes.size();
        }
    }
    if (encoded != nullptr && encodedSize != 0)
    {
        DecodeLdrImage(encoded, encodedSize, image.m_Width, image.m_Height, image.m_Rgba);
    }
    std::free(allocated);
    if (image.m_Rgba.empty())
    {
        Warn
        (
            context,
            std::string("image ") + std::to_string(index) + " (" + (source.uri != nullptr ? "uri" : "embedded") +
                ") could not be decoded (only PNG and JPEG are supported)"
        );
    }
}

// Adds the vertex normals of a mesh that came without them: the area-weighted average of the faces around each vertex.
void ComputeNormals(MeshGeometry& mesh)
{
    for (Vertex& vertex : mesh.m_Vertices)
    {
        vertex.m_Normal[0] = vertex.m_Normal[1] = vertex.m_Normal[2] = 0.0f;
    }
    for (size_t i = 0; i + 2 < mesh.m_Indices.size(); i += 3)
    {
        Vertex& a = mesh.m_Vertices[mesh.m_Indices[i]];
        Vertex& b = mesh.m_Vertices[mesh.m_Indices[i + 1]];
        Vertex& c = mesh.m_Vertices[mesh.m_Indices[i + 2]];
        const core::Vec3 pa = { a.m_Position[0], a.m_Position[1], a.m_Position[2] };
        const core::Vec3 pb = { b.m_Position[0], b.m_Position[1], b.m_Position[2] };
        const core::Vec3 pc = { c.m_Position[0], c.m_Position[1], c.m_Position[2] };
        const core::Vec3 faceNormal = Cross(pb - pa, pc - pa);  // its length is twice the triangle area: the weight
        for (Vertex* vertex : { &a, &b, &c })
        {
            vertex->m_Normal[0] += faceNormal.m_X;
            vertex->m_Normal[1] += faceNormal.m_Y;
            vertex->m_Normal[2] += faceNormal.m_Z;
        }
    }
    for (Vertex& vertex : mesh.m_Vertices)
    {
        const core::Vec3 normal = core::Normalize({ vertex.m_Normal[0], vertex.m_Normal[1], vertex.m_Normal[2] });
        vertex.m_Normal[0] = normal.m_X;
        vertex.m_Normal[1] = normal.m_Y;
        vertex.m_Normal[2] = normal.m_Z;
    }
}

// Converts one glTF primitive; false (with a warning) when it is not an indexed or plain triangle list.
bool ImportPrimitive(ImportContext& context, const cgltf_primitive& source, ModelPrimitive& primitive)
{
    if (source.type != cgltf_primitive_type_triangles)
    {
        Warn(context, "a primitive that is not a triangle list was skipped");
        return false;
    }
    const cgltf_accessor* positions = nullptr;
    const cgltf_accessor* normals = nullptr;
    const cgltf_accessor* uvs = nullptr;
    for (cgltf_size a = 0; a < source.attributes_count; ++a)
    {
        const cgltf_attribute& attribute = source.attributes[a];
        if (attribute.type == cgltf_attribute_type_position)
        {
            positions = attribute.data;
        }
        else if (attribute.type == cgltf_attribute_type_normal)
        {
            normals = attribute.data;
        }
        else if (attribute.type == cgltf_attribute_type_texcoord && attribute.index == 0)
        {
            uvs = attribute.data;
        }
    }
    if (positions == nullptr || positions->count == 0)
    {
        Warn(context, "a primitive without positions was skipped");
        return false;
    }
    const cgltf_size vertexCount = positions->count;
    std::vector<f32> values(vertexCount * 4);
    MeshGeometry& mesh = primitive.m_Mesh;
    mesh.m_Vertices.resize(vertexCount);
    cgltf_accessor_unpack_floats(positions, values.data(), vertexCount * 3);
    for (cgltf_size v = 0; v < vertexCount; ++v)
    {
        std::memcpy(mesh.m_Vertices[v].m_Position, &values[v * 3], 3 * sizeof(f32));
    }
    if (normals != nullptr && normals->count == vertexCount)
    {
        cgltf_accessor_unpack_floats(normals, values.data(), vertexCount * 3);
        for (cgltf_size v = 0; v < vertexCount; ++v)
        {
            std::memcpy(mesh.m_Vertices[v].m_Normal, &values[v * 3], 3 * sizeof(f32));
        }
    }
    if (uvs != nullptr && uvs->count == vertexCount)
    {
        cgltf_accessor_unpack_floats(uvs, values.data(), vertexCount * 2);
        for (cgltf_size v = 0; v < vertexCount; ++v)
        {
            std::memcpy(mesh.m_Vertices[v].m_Uv, &values[v * 2], 2 * sizeof(f32));
        }
    }
    if (source.indices != nullptr)
    {
        mesh.m_Indices.resize(source.indices->count);
        for (cgltf_size i = 0; i < source.indices->count; ++i)
        {
            mesh.m_Indices[i] = static_cast<u32>(cgltf_accessor_read_index(source.indices, i));
        }
    }
    else
    {
        mesh.m_Indices.resize(vertexCount);
        for (cgltf_size i = 0; i < vertexCount; ++i)
        {
            mesh.m_Indices[i] = static_cast<u32>(i);
        }
    }
    mesh.m_Indices.resize(mesh.m_Indices.size() / 3 * 3);
    for (const u32 index : mesh.m_Indices)
    {
        if (index >= vertexCount)
        {
            Warn(context, "a primitive with an out-of-range index was skipped");
            return false;
        }
    }
    if (normals == nullptr || normals->count != vertexCount)
    {
        ComputeNormals(mesh);
    }
    ComputeBoundingSphere(mesh);
    primitive.m_Material =
        source.material != nullptr ? static_cast<u32>(source.material - context.m_Gltf->materials) : NO_INDEX;
    return true;
}

// Row-major Affine from the column-major 4x4 matrix cgltf returns.
core::Affine AffineFromColumnMajor(const f32 (&columnMajor)[16])
{
    core::Affine affine;
    for (u32 row = 0; row < 3; ++row)
    {
        for (u32 column = 0; column < 4; ++column)
        {
            affine.m_Values[row * 4 + column] = columnMajor[column * 4 + row];
        }
    }
    return affine;
}

// KHR_lights_punctual: the light sits at the node's origin and shines along the node's local -Z.
void ImportNodeLight(ImportContext& context, const cgltf_node& node)
{
    if (node.light->type == cgltf_light_type_invalid)
    {
        Warn(context, "a light of unknown type was ignored");
        return;
    }
    f32 world[16];
    cgltf_node_transform_world(&node, world);
    const core::Affine worldFromLocal = AffineFromColumnMajor(world);
    LightRecord light;
    light.m_Type = node.light->type == cgltf_light_type_directional ? LightType::DIRECTIONAL
                   : node.light->type == cgltf_light_type_point     ? LightType::POINT
                                                                    : LightType::SPOT;
    light.m_Color[0] = node.light->color[0];
    light.m_Color[1] = node.light->color[1];
    light.m_Color[2] = node.light->color[2];
    light.m_Intensity = node.light->intensity;
    light.m_Range = node.light->range;
    light.m_InnerConeAngle = node.light->spot_inner_cone_angle;
    light.m_OuterConeAngle = node.light->spot_outer_cone_angle;
    light.m_Position = core::TransformPoint(worldFromLocal, { 0.0f, 0.0f, 0.0f });
    const core::Vec3 along = { -worldFromLocal.m_Values[2], -worldFromLocal.m_Values[6], -worldFromLocal.m_Values[10] };
    light.m_Direction = core::Normalize(along);
    light.m_CastsShadow = light.m_Type == LightType::DIRECTIONAL;
    context.m_Model->m_Lights.push_back(light);
}

void ImportNode(ImportContext& context, const cgltf_node& node)
{
    if (node.light != nullptr)
    {
        ImportNodeLight(context, node);
    }
    if (node.mesh != nullptr)
    {
        f32 world[16];
        cgltf_node_transform_world(&node, world);
        const core::Affine worldFromLocal = AffineFromColumnMajor(world);
        for (cgltf_size p = 0; p < node.mesh->primitives_count; ++p)
        {
            const std::pair<const cgltf_mesh*, u32> key = { node.mesh, static_cast<u32>(p) };
            u32 primitiveIndex = NO_INDEX;
            const auto found = context.m_PrimitiveIndex.find(key);
            if (found != context.m_PrimitiveIndex.end())
            {
                primitiveIndex = found->second;
            }
            else
            {
                ModelPrimitive primitive;
                if (ImportPrimitive(context, node.mesh->primitives[p], primitive))
                {
                    primitiveIndex = static_cast<u32>(context.m_Model->m_Primitives.size());
                    context.m_Model->m_Primitives.push_back(std::move(primitive));
                }
                context.m_PrimitiveIndex[key] = primitiveIndex;
            }
            if (primitiveIndex != NO_INDEX)
            {
                context.m_Model->m_Instances.push_back({ .m_Primitive = primitiveIndex,
                                                         .m_WorldFromLocal = worldFromLocal });
            }
        }
    }
    if (node.skin != nullptr)
    {
        Warn(context, "a skin was ignored (the mesh is drawn in its bind pose)");
    }
    for (cgltf_size c = 0; c < node.children_count; ++c)
    {
        ImportNode(context, *node.children[c]);
    }
}

std::string DirectoryOf(const char* path)
{
    std::string directory = path;
    const size_t slash = directory.find_last_of("/\\");
    return slash == std::string::npos ? std::string() : directory.substr(0, slash + 1);
}

bool ImportParsed(ImportContext& context, const cgltf_data& data)
{
    context.m_Gltf = &data;
    ModelAsset& model = *context.m_Model;
    if (data.asset.copyright != nullptr)
    {
        model.m_Copyright = data.asset.copyright;
    }
    model.m_Images.resize(data.images_count);
    ImportMaterials(context);
    for (cgltf_size i = 0; i < model.m_Materials.size(); ++i)
    {
        MarkSrgb(context, model.m_Materials[i].m_BaseColorImage);
        MarkSrgb(context, model.m_Materials[i].m_EmissiveImage);
    }
    for (cgltf_size i = 0; i < data.images_count; ++i)
    {
        ImportImage(context, i);
    }
    const cgltf_scene* scene = data.scene != nullptr ? data.scene : (data.scenes_count > 0 ? &data.scenes[0] : nullptr);
    if (scene != nullptr)
    {
        for (cgltf_size n = 0; n < scene->nodes_count; ++n)
        {
            ImportNode(context, *scene->nodes[n]);
        }
    }
    else
    {
        for (cgltf_size n = 0; n < data.nodes_count; ++n)
        {
            if (data.nodes[n].parent == nullptr)
            {
                ImportNode(context, data.nodes[n]);
            }
        }
    }
    if (data.animations_count > 0)
    {
        Warn(context, "animations were ignored");
    }
    if (model.m_Instances.empty())
    {
        context.m_Report->m_Error = "the file contains no triangle mesh";
        return false;
    }
    ComputeModelBounds(model);
    return true;
}
}  // namespace

bool ImportGltfMemory(const u8* data, u64 size, const char* baseDirectory, ModelAsset& model, GltfReport& report)
{
    model = ModelAsset{};
    report = GltfReport{};
    cgltf_options options = {};
    cgltf_data* parsed = nullptr;
    if (cgltf_parse(&options, data, static_cast<cgltf_size>(size), &parsed) != cgltf_result_success)
    {
        report.m_Error = "not a valid glTF file";
        return false;
    }
    ImportContext context;
    context.m_BaseDirectory = baseDirectory != nullptr ? baseDirectory : "";
    context.m_Report = &report;
    context.m_Model = &model;
    // cgltf wants a file path to resolve relative buffer URIs; a placeholder name in the directory does the job.
    const std::string fakePath = context.m_BaseDirectory + "model.gltf";
    bool ok = false;
    if (cgltf_load_buffers(&options, parsed, fakePath.c_str()) != cgltf_result_success)
    {
        report.m_Error = "a buffer of the glTF file could not be loaded";
    }
    else if (cgltf_validate(parsed) != cgltf_result_success)
    {
        report.m_Error = "the glTF file failed validation";
    }
    else
    {
        ok = ImportParsed(context, *parsed);
    }
    cgltf_free(parsed);
    return ok;
}

bool ImportGltfFile(const char* path, ModelAsset& model, GltfReport& report)
{
    std::vector<u8> bytes;
    if (path == nullptr || !ReadFileBytes(path, bytes))
    {
        report = GltfReport{};
        report.m_Error = std::string("cannot read ") + (path != nullptr ? path : "(null)");
        return false;
    }
    const bool ok = ImportGltfMemory(bytes.data(), bytes.size(), DirectoryOf(path).c_str(), model, report);
    if (ok)
    {
        const std::string name = path;
        const size_t slash = name.find_last_of("/\\");
        model.m_Name = slash == std::string::npos ? name : name.substr(slash + 1);
    }
    return ok;
}
}  // namespace render
