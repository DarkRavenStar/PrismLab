// source/render/tests/AssetJobTests.cpp
// Proves glTF import is a real user of the shared job system: a model imported at any worker count equals the one imported
// inline, and the job system's ParallelFor item counter moves by exactly one item per primitive. An importer that converted
// its primitives in a plain loop would leave the counter at zero and fail here.
#include <cstring>
#include <string>
#include <vector>

#include <jobs/JobSystem.h>
#include <render/GltfImport.h>
#include <test/TestFramework.h>

using namespace render;

namespace
{
constexpr u32 WORKER_COUNTS[] = { 0, 1, 8 };
constexpr u32 TRIANGLE_MESH_COUNT = 40;  // meshes sharing the accessors of one triangle, each its own primitive
constexpr u32 GLTF_MODE_LINES = 1;  // a primitive that is not a triangle list: skipped with a warning

// A scene of TRIANGLE_MESH_COUNT triangle meshes (one node each, spread along x), then one line mesh that is skipped.
std::string MakeManyPrimitivesGltf()
{
    std::string text =
        R"({ "asset": { "version": "2.0" }, "scene": 0, "scenes": [ { "nodes": [)";
    const u32 nodeCount = TRIANGLE_MESH_COUNT + 1;
    for (u32 i = 0; i < nodeCount; ++i)
    {
        text += (i == 0 ? " " : ", ") + std::to_string(i);
    }
    text += " ] } ], \"nodes\": [";
    for (u32 i = 0; i < nodeCount; ++i)
    {
        text += std::string(i == 0 ? " " : ", ") + "{ \"mesh\": " + std::to_string(i) + ", \"translation\": [ " +
                std::to_string(i) + ", 0, 0 ] }";
    }
    text += " ], \"meshes\": [";
    for (u32 i = 0; i < nodeCount; ++i)
    {
        const bool isLines = i == TRIANGLE_MESH_COUNT;
        text += std::string(i == 0 ? " " : ", ") + R"({ "primitives": [ { "attributes": { "POSITION": 0 }, "indices": 1)" +
                (isLines ? ", \"mode\": " + std::to_string(GLTF_MODE_LINES) : std::string()) + " } ] }";
    }
    text += R"( ], "buffers": [ { "byteLength": 44,
    "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAABAAIAAAA=" } ],
  "bufferViews": [ { "buffer": 0, "byteOffset": 0, "byteLength": 36, "target": 34962 },
                   { "buffer": 0, "byteOffset": 36, "byteLength": 6, "target": 34963 } ],
  "accessors": [ { "bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [ 0, 0, 0 ], "max": [ 1, 1, 0 ] },
                 { "bufferView": 1, "componentType": 5123, "count": 3, "type": "SCALAR" } ] })";
    return text;
}

bool SameModel(const ModelAsset& a, const ModelAsset& b)
{
    if (a.m_Primitives.size() != b.m_Primitives.size() || a.m_Instances.size() != b.m_Instances.size())
    {
        return false;
    }
    for (size_t i = 0; i < a.m_Primitives.size(); ++i)
    {
        const MeshGeometry& meshA = a.m_Primitives[i].m_Mesh;
        const MeshGeometry& meshB = b.m_Primitives[i].m_Mesh;
        if (meshA.m_Vertices.size() != meshB.m_Vertices.size() || meshA.m_Indices != meshB.m_Indices ||
            std::memcmp(meshA.m_Vertices.data(), meshB.m_Vertices.data(), meshA.m_Vertices.size() * sizeof(Vertex)) != 0)
        {
            return false;
        }
    }
    for (size_t i = 0; i < a.m_Instances.size(); ++i)
    {
        if (a.m_Instances[i].m_Primitive != b.m_Instances[i].m_Primitive ||
            std::memcmp(&a.m_Instances[i].m_WorldFromLocal, &b.m_Instances[i].m_WorldFromLocal, sizeof(core::Affine)) != 0)
        {
            return false;
        }
    }
    return true;
}
}  // namespace

TEST_CASE(GltfPrimitivesConvertOnTheJobSystemAndEqualTheInlineImport)
{
    const std::string text = MakeManyPrimitivesGltf();
    const auto import = [&](jobs::JobSystem* jobSystem, ModelAsset& model, GltfReport& report)
    {
        return ImportGltfMemory(reinterpret_cast<const u8*>(text.data()), text.size(), "", model, report, { .m_Jobs = jobSystem });
    };

    ModelAsset reference;
    GltfReport referenceReport;
    TEST_REQUIRE(import(nullptr, reference, referenceReport));
    TEST_CHECK(reference.m_Primitives.size() == TRIANGLE_MESH_COUNT);
    TEST_CHECK(reference.m_Instances.size() == TRIANGLE_MESH_COUNT);  // the line mesh and its instance are gone
    TEST_CHECK(referenceReport.m_Warnings.size() == 1);

    for (const u32 workers : WORKER_COUNTS)
    {
        jobs::JobSystem jobSystem(workers);
        const jobs::JobStats before = jobSystem.Stats();
        ModelAsset model;
        GltfReport report;
        TEST_REQUIRE(import(&jobSystem, model, report));
        const jobs::JobStats after = jobSystem.Stats();
        TEST_CHECK(SameModel(model, reference));
        TEST_CHECK(report.m_Warnings == referenceReport.m_Warnings);
        // One item per unique primitive for the conversion, the skipped one included; the file has no images and no normal maps (no
        // tangent tasks); the mesh optimisation then adds one item per primitive that was kept.
        TEST_CHECK(after.m_ParallelForItemCount - before.m_ParallelForItemCount == TRIANGLE_MESH_COUNT + 1 + TRIANGLE_MESH_COUNT);
    }
}
