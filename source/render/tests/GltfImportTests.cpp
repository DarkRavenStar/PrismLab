// source/render/tests/GltfImportTests.cpp
// Host-free tests of the glTF importer. The first tests use a tiny file embedded in this source (always runs). The last test
// walks real models from a local clone of Khronos' glTF-Sample-Assets when the environment variable PRISMLAB_GLTF_SAMPLES names
// its "Models" folder; without it that test prints a note and passes (the assets are never committed).
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

#include <core/TrackingAllocator.h>
#include <render/Cull.h>
#include <render/GltfImport.h>
#include <render/ImageDecode.h>
#include <render/ModelShowcase.h>
#include <test/TestFramework.h>

using namespace render;

namespace
{
// One triangle (positions (0,0,0) (1,0,0) (0,1,0), u16 indices) in a base64 buffer; node 0 is at x = 2 and has a child at y = 3
// with scale 2; the material is a rough red metal with an emissive factor.
const char* const TRIANGLE_GLTF = R"({
  "asset": { "version": "2.0", "copyright": "Test file, public domain" },
  "scene": 0,
  "scenes": [ { "nodes": [ 0 ] } ],
  "nodes": [
    { "mesh": 0, "translation": [ 2, 0, 0 ], "children": [ 1 ] },
    { "mesh": 0, "translation": [ 0, 3, 0 ], "scale": [ 2, 2, 2 ] }
  ],
  "meshes": [ { "primitives": [ { "attributes": { "POSITION": 0 }, "indices": 1, "material": 0 } ] } ],
  "materials": [ {
    "name": "red metal",
    "pbrMetallicRoughness": { "baseColorFactor": [ 0.8, 0.1, 0.1, 1 ], "metallicFactor": 0.9, "roughnessFactor": 0.35 },
    "emissiveFactor": [ 0.1, 0.2, 0.3 ]
  } ],
  "buffers": [ { "byteLength": 44,
    "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAABAAIAAAA=" } ],
  "bufferViews": [
    { "buffer": 0, "byteOffset": 0, "byteLength": 36, "target": 34962 },
    { "buffer": 0, "byteOffset": 36, "byteLength": 6, "target": 34963 }
  ],
  "accessors": [
    { "bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [ 0, 0, 0 ], "max": [ 1, 1, 0 ] },
    { "bufferView": 1, "componentType": 5123, "count": 3, "type": "SCALAR" }
  ]
})";

bool ImportGltfText(const char* text, ModelAsset& model, GltfReport& report)
{
    return ImportGltfMemory(reinterpret_cast<const u8*>(text), std::char_traits<char>::length(text), "", model, report);
}
}  // namespace

TEST_CASE(EmbeddedTriangleImportsGeometryMaterialAndHierarchy)
{
    ModelAsset model;
    GltfReport report;
    TEST_REQUIRE(ImportGltfText(TRIANGLE_GLTF, model, report));
    TEST_CHECK(report.m_Error.empty());
    TEST_CHECK(model.m_Copyright == "Test file, public domain");
    TEST_REQUIRE(model.m_Primitives.size() == 1);  // both nodes share one mesh: one primitive, two instances
    TEST_REQUIRE(model.m_Instances.size() == 2);
    const MeshGeometry& mesh = model.m_Primitives[0].m_Mesh;
    TEST_CHECK(mesh.m_Vertices.size() == 3 && mesh.m_Indices.size() == 3);
    TEST_CHECK(mesh.m_Vertices[1].m_Position[0] == 1.0f && mesh.m_Vertices[2].m_Position[1] == 1.0f);
    // No normals in the file: computed from the face, the triangle faces +Z.
    TEST_CHECK(std::fabs(mesh.m_Vertices[0].m_Normal[2] - 1.0f) < 1e-5f);
    // Row-major affine: translation in column 3. Child: parent translation + (0, 3, 0), scale 2.
    const core::Affine& parent = model.m_Instances[0].m_WorldFromLocal;
    const core::Affine& child = model.m_Instances[1].m_WorldFromLocal;
    TEST_CHECK(parent.m_Values[3] == 2.0f && parent.m_Values[0] == 1.0f);
    TEST_CHECK
    (
        child.m_Values[3] == 2.0f && child.m_Values[7] == 3.0f && child.m_Values[0] == 2.0f && child.m_Values[5] == 2.0f
    );
    TEST_REQUIRE(model.m_Materials.size() == 1);
    const ModelMaterial& material = model.m_Materials[0];
    TEST_CHECK(material.m_Name == "red metal" && model.m_Primitives[0].m_Material == 0);
    TEST_CHECK(material.m_BaseColor[0] == 0.8f && material.m_Metallic == 0.9f && material.m_Roughness == 0.35f);
    TEST_CHECK(material.m_Emissive[2] == 0.3f && material.m_AlphaMode == AlphaMode::OPAQUE_SURFACE);
    TEST_CHECK(model.m_BoundingSphere.m_Radius > 1.0f);
}

TEST_CASE(GltfImportAndImageDecodeUseThePassedAllocator)
{
    core::AllocationTracker tracker{ .m_Parent = core::HeapAllocator(), .m_Name = "gltf" };
    GltfImportOptions options;
    options.m_Allocator = core::TrackingAllocator(tracker);
    ModelAsset model;
    GltfReport report;
    const char* text = TRIANGLE_GLTF;
    TEST_REQUIRE(ImportGltfMemory(reinterpret_cast<const u8*>(text), std::char_traits<char>::length(text), "", model, report, options));
    TEST_CHECK(core::GetAllocationStats(tracker).m_AllocationCount > 0);  // cgltf's data and the base64 buffer came from it
    TEST_CHECK(core::ReportLeaks(tracker, false) == 0);  // and all of it went back

    // A 2x2 RGBA PNG: stb_image's scratch and pixel memory come from the allocator too.
    static const u8 PNG_2X2[] = { 0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x02, 0x08, 0x06, 0x00, 0x00, 0x00, 0x72, 0xb6, 0x0d, 0x24, 0x00, 0x00, 0x00, 0x10, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9c, 0x63, 0xf8, 0xcf, 0xc0, 0xf0, 0x1f, 0x0a, 0x21, 0x14, 0x00, 0x45, 0xcc, 0x07, 0xf9, 0x66, 0xcb, 0xff, 0x39, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82 };
    core::AllocationTracker imageTracker{ .m_Parent = core::HeapAllocator(), .m_Name = "stb_image" };
    u32 width = 0;
    u32 height = 0;
    std::vector<u8> rgba;
    TEST_REQUIRE(DecodeLdrImage(PNG_2X2, sizeof(PNG_2X2), width, height, rgba, core::TrackingAllocator(imageTracker)));
    TEST_CHECK(width == 2 && height == 2 && rgba.size() == 16 && rgba[0] == 255 && rgba[5] == 255);
    TEST_CHECK(core::GetAllocationStats(imageTracker).m_AllocationCount > 0);
    TEST_CHECK(core::ReportLeaks(imageTracker, false) == 0);
}

TEST_CASE(PunctualLightsImportAsWorldSpaceLights)
{
    // The triangle file plus a sun and a spot, both turned so that their local -Z points down.
    std::string text = TRIANGLE_GLTF;
    const auto replace = [&](const char* from, const char* to)
    {
        const size_t at = text.find(from);
        TEST_REQUIRE(at != std::string::npos);
        text.replace(at, std::char_traits<char>::length(from), to);
    };
    replace("\"scenes\": [ { \"nodes\": [ 0 ] } ],", "\"scenes\": [ { \"nodes\": [ 0, 2, 3 ] } ],"
                                                   "\"extensionsUsed\": [ \"KHR_lights_punctual\" ],"
                                                   "\"extensions\": { \"KHR_lights_punctual\": { \"lights\": ["
                                                   "{ \"type\": \"directional\", \"color\": [ 1, 0.5, 0.25 ], \"intensity\": 3 },"
                                                   "{ \"type\": \"spot\", \"intensity\": 40, \"range\": 12,"
                                                   " \"spot\": { \"innerConeAngle\": 0.2, \"outerConeAngle\": 0.5 } } ] } },");
    replace("\"scale\": [ 2, 2, 2 ] }",
            "\"scale\": [ 2, 2, 2 ] },"
            "{ \"rotation\": [ -0.70710678, 0, 0, 0.70710678 ], \"extensions\": { \"KHR_lights_punctual\": { \"light\": 0 } } },"
            "{ \"translation\": [ 0, 5, 1 ], \"rotation\": [ -0.70710678, 0, 0, 0.70710678 ],"
            " \"extensions\": { \"KHR_lights_punctual\": { \"light\": 1 } } }");
    ModelAsset model;
    GltfReport report;
    TEST_REQUIRE(ImportGltfText(text.c_str(), model, report));
    TEST_REQUIRE(model.m_Lights.size() == 2);
    const LightRecord& sun = model.m_Lights[0];
    TEST_CHECK(sun.m_Type == LightType::DIRECTIONAL);
    TEST_CHECK(std::fabs(sun.m_Direction.m_Y + 1.0f) < 1e-4f && std::fabs(sun.m_Direction.m_X) < 1e-4f);
    TEST_CHECK(sun.m_Intensity == 3.0f && sun.m_Color[1] == 0.5f);
    TEST_CHECK(sun.m_CastsShadow);
    const LightRecord& spot = model.m_Lights[1];
    TEST_CHECK(spot.m_Type == LightType::SPOT);
    TEST_CHECK(std::fabs(spot.m_Position.m_Y - 5.0f) < 1e-4f && std::fabs(spot.m_Position.m_Z - 1.0f) < 1e-4f);
    TEST_CHECK(std::fabs(spot.m_Direction.m_Y + 1.0f) < 1e-4f);
    TEST_CHECK(spot.m_Range == 12.0f && spot.m_InnerConeAngle == 0.2f && spot.m_OuterConeAngle == 0.5f);
    TEST_CHECK(!spot.m_CastsShadow);
    TEST_CHECK(model.m_Instances.size() == 2);  // lights add no geometry
}

TEST_CASE(BrokenInputIsAnErrorNotACrash)
{
    ModelAsset model;
    GltfReport report;
    TEST_CHECK(!ImportGltfText("this is not glTF", model, report));
    TEST_CHECK(!report.m_Error.empty());
    TEST_CHECK(!ImportGltfFile("no/such/file.glb", model, report));
    TEST_CHECK(report.m_Error.find("cannot read") != std::string::npos);
    // Valid JSON, but no mesh in the scene.
    TEST_CHECK(!ImportGltfText(R"({ "asset": { "version": "2.0" }, "scenes": [ { } ], "scene": 0 })", model, report));
}

TEST_CASE(SampleModelsFromTheLocalKhronosCloneImport)
{
    const char* root = std::getenv("PRISMLAB_GLTF_SAMPLES");
    if (root == nullptr)
    {
        std::printf("    PRISMLAB_GLTF_SAMPLES is not set: sample-model import not exercised\n");
        return;
    }
    // Models with their licence as recorded in the sample assets' own README (checked 2026-11-02, see source/render/README.md
    // "Test assets"): Box, BoxTextured, Avocado, MetalRoughSpheres, FlightHelmet, BoomBox, WaterBottle are CC-BY 4.0 or CC0;
    // DamagedHelmet is excluded because part of its history is CC-BY-NC.
    const char* const MODELS[] = { "Box/glTF-Binary/Box.glb",
                                   "BoxTextured/glTF-Binary/BoxTextured.glb",
                                   "Avocado/glTF-Binary/Avocado.glb",
                                   "MetalRoughSpheres/glTF-Binary/MetalRoughSpheres.glb",
                                   "BoomBox/glTF-Binary/BoomBox.glb",
                                   "WaterBottle/glTF-Binary/WaterBottle.glb",
                                   "FlightHelmet/glTF/FlightHelmet.gltf" };
    for (const char* relativePath : MODELS)
    {
        const std::string path = std::string(root) + "/" + relativePath;
        ModelAsset model;
        GltfReport report;
        const bool ok = ImportGltfFile(path.c_str(), model, report);
        std::printf("    %s: %s", relativePath, ok ? "ok" : report.m_Error.c_str());
        if (ok)
        {
            u64 triangles = 0;
            u32 decodedImageCount = 0;
            for (const ModelInstance& instance : model.m_Instances)
            {
                triangles += model.m_Primitives[instance.m_Primitive].m_Mesh.m_Indices.size() / 3;
            }
            for (const ModelImage& image : model.m_Images)
            {
                decodedImageCount += image.m_Rgba.empty() ? 0u : 1u;
            }
            std::printf
            (
                " (%zu primitives, %zu instances, %llu triangles, %u of %zu images decoded, %zu warnings)",
                model.m_Primitives.size(),
                model.m_Instances.size(),
                static_cast<unsigned long long>(triangles),
                decodedImageCount,
                model.m_Images.size(),
                report.m_Warnings.size()
            );
        }
        std::printf("\n");
        if (std::FILE* probe = std::fopen(path.c_str(), "rb"))
        {
            std::fclose(probe);
            TEST_CHECK(ok);  // a model that exists must import; one absent from this clone is skipped
            TEST_CHECK(!ok || model.m_BoundingSphere.m_Radius > 0.0f);
        }
    }
}

TEST_CASE(ShowcaseMakesCopiesOfModelsWithMaterialVariants)
{
    const ModelAsset grid = MakeMaterialGridModel(3, 2);  // 6 instances of one sphere mesh, 6 materials
    StressScene scene;
    const StressDesc desc = { .m_InstanceCount = 50, .m_MaterialVariantCount = 4 };
    TEST_REQUIRE(CreateModelShowcase(scene, { &grid }, desc, 1.0f));
    TEST_CHECK(InstanceRowCount(scene.m_Instances) == 50 * 6);  // every copy brings all instances of the model
    TEST_CHECK(scene.m_Meshes.m_Pool.m_Count == 1);  // one mesh shared by all copies
    std::vector<u32> visible;
    const CullView view =
        MakeCullView(scene.m_ViewProjection, scene.m_CameraPosition, scene.m_FarDistance, PassType::FORWARD);
    CullInstances(scene.m_Instances, view, visible);
    TEST_CHECK(!visible.empty());
    // Tint variants differ: two copies of the same grid cell with different variants have different base colours.
    u32 distinct = 0;
    f32 firstBaseColor[3] = {};
    for (u32 row = 0; row < InstanceRowCount(scene.m_Instances); row += 6)
    {
        const MaterialRecord& material = scene.m_Materials.m_Pool.m_Items[scene.m_Instances.m_Material[row]];
        if (row == 0)
        {
            std::copy(material.m_BaseColor, material.m_BaseColor + 3, firstBaseColor);
        }
        distinct +=
            (material.m_BaseColor[0] != firstBaseColor[0] || material.m_BaseColor[1] != firstBaseColor[1]) ? 1u : 0u;
    }
    TEST_CHECK(distinct > 5);
    TEST_CHECK(!CreateModelShowcase(scene, {}, desc, 1.0f));  // no models: refused
    DestroyStressScene(scene);
}
