// source/render/tests/MeshOptimizeTests.cpp
// Host-free tests of the meshoptimizer wrapper: the triangles stay the same, the cache and fetch figures improve, per-vertex
// streams follow the vertex reordering, LOD levels are valid, the job system gives the same result, and the importer runs it.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <vector>

#include <jobs/JobSystem.h>
#include <render/GltfImport.h>
#include <render/MeshOptimize.h>
#include <test/TestFramework.h>

using namespace render;

namespace
{
using PositionTriangle = std::array<std::array<f32, 3>, 3>;

// The set of triangles as sorted position triples: independent of vertex numbering and triangle order.
std::multiset<PositionTriangle> TriangleSet(const MeshGeometry& mesh)
{
    std::multiset<PositionTriangle> triangles;
    for (size_t i = 0; i + 2 < mesh.m_Indices.size(); i += 3)
    {
        PositionTriangle triangle;
        for (size_t corner = 0; corner < 3; ++corner)
        {
            const Vertex& vertex = mesh.m_Vertices[mesh.m_Indices[i + corner]];
            triangle[corner] = { vertex.m_Position[0], vertex.m_Position[1], vertex.m_Position[2] };
        }
        // Rotate so the smallest corner comes first: a triangle keeps its winding, only the starting corner is free.
        std::rotate(triangle.begin(), std::min_element(triangle.begin(), triangle.end()), triangle.end());
        triangles.insert(triangle);
    }
    return triangles;
}

// A sphere whose triangles and vertices are in a deliberately bad (shuffled, deterministic) order: what a file exported without
// optimisation looks like.
ModelPrimitive MakeShuffledSphere(u32 detail)
{
    ModelPrimitive primitive;
    primitive.m_Mesh = MakeMesh(MeshShape::SPHERE, detail);
    MeshGeometry& mesh = primitive.m_Mesh;
    u32 state = 2463534242u;
    const auto next = [&]()
    {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        return state;
    };
    const size_t vertexCount = mesh.m_Vertices.size();
    std::vector<u32> permutation(vertexCount);
    for (u32 i = 0; i < vertexCount; ++i)
    {
        permutation[i] = i;
    }
    for (size_t i = vertexCount - 1; i > 0; --i)
    {
        std::swap(permutation[i], permutation[next() % (i + 1)]);
    }
    std::vector<Vertex> shuffled(vertexCount);
    for (size_t i = 0; i < vertexCount; ++i)
    {
        shuffled[permutation[i]] = mesh.m_Vertices[i];
    }
    for (u32& index : mesh.m_Indices)
    {
        index = permutation[index];
    }
    mesh.m_Vertices.swap(shuffled);
    const size_t triangleCount = mesh.m_Indices.size() / 3;
    for (size_t i = triangleCount - 1; i > 0; --i)
    {
        const size_t other = next() % (i + 1);
        for (size_t corner = 0; corner < 3; ++corner)
        {
            std::swap(mesh.m_Indices[i * 3 + corner], mesh.m_Indices[other * 3 + corner]);
        }
    }
    // A second UV stream that depends only on the position, so a wrong reordering of it is visible.
    for (const Vertex& vertex : mesh.m_Vertices)
    {
        primitive.m_SecondUv.push_back(vertex.m_Position[0] * 0.5f + 0.5f);
        primitive.m_SecondUv.push_back(vertex.m_Position[1] * 0.25f);
    }
    return primitive;
}
}  // namespace

TEST_CASE(OptimizationKeepsTheTrianglesAndImprovesCacheAndFetch)
{
    ModelPrimitive primitive = MakeShuffledSphere(4);
    const std::multiset<PositionTriangle> before = TriangleSet(primitive.m_Mesh);
    const MeshQuality qualityBefore = AnalyzeMeshQuality(primitive.m_Mesh);
    OptimizePrimitive(primitive, {});
    const MeshQuality qualityAfter = AnalyzeMeshQuality(primitive.m_Mesh);
    TEST_CHECK(TriangleSet(primitive.m_Mesh) == before);  // same triangles, same winding
    TEST_CHECK(qualityAfter.m_AverageCacheMissesPerTriangle < qualityBefore.m_AverageCacheMissesPerTriangle * 0.5f);  // shuffled meshes sit near 3, optimised ones near 0.6
    TEST_CHECK(qualityAfter.m_ExtraVertexReadRatio <= qualityBefore.m_ExtraVertexReadRatio);
    TEST_CHECK(qualityAfter.m_VertexCount <= qualityBefore.m_VertexCount);
    std::printf("shuffled sphere, %u triangles: ACMR %.3f -> %.3f, overfetch %.3f -> %.3f\n", qualityBefore.m_IndexCount / 3, qualityBefore.m_AverageCacheMissesPerTriangle, qualityAfter.m_AverageCacheMissesPerTriangle, qualityBefore.m_ExtraVertexReadRatio, qualityAfter.m_ExtraVertexReadRatio);
}

TEST_CASE(SecondUvStreamFollowsTheVertexReordering)
{
    ModelPrimitive primitive = MakeShuffledSphere(3);
    OptimizePrimitive(primitive, {});
    TEST_REQUIRE(primitive.m_SecondUv.size() == primitive.m_Mesh.m_Vertices.size() * 2);
    bool isConsistent = true;
    for (size_t i = 0; i < primitive.m_Mesh.m_Vertices.size(); ++i)
    {
        const Vertex& vertex = primitive.m_Mesh.m_Vertices[i];
        isConsistent = isConsistent && std::fabs(primitive.m_SecondUv[i * 2] - (vertex.m_Position[0] * 0.5f + 0.5f)) < 1e-6f &&
                       std::fabs(primitive.m_SecondUv[i * 2 + 1] - vertex.m_Position[1] * 0.25f) < 1e-6f;
    }
    TEST_CHECK(isConsistent);
}

TEST_CASE(LodLevelsShrinkAndStayValid)
{
    ModelPrimitive primitive = MakeShuffledSphere(4);
    MeshOptimizeOptions options;
    options.m_LodCount = 3;
    options.m_LodTargetError = 0.2f;
    OptimizePrimitive(primitive, options);
    TEST_REQUIRE(!primitive.m_Lods.empty());
    u32 previousCount = static_cast<u32>(primitive.m_Mesh.m_Indices.size());
    f32 previousError = 0.0f;
    for (const MeshLod& lod : primitive.m_Lods)
    {
        TEST_CHECK(lod.m_IndexCount < previousCount && lod.m_IndexCount % 3 == 0);
        TEST_CHECK(lod.m_Error >= previousError);
        TEST_REQUIRE(lod.m_FirstIndex + lod.m_IndexCount <= primitive.m_LodIndices.size());
        for (u32 i = 0; i < lod.m_IndexCount; ++i)
        {
            TEST_CHECK(primitive.m_LodIndices[lod.m_FirstIndex + i] < primitive.m_Mesh.m_Vertices.size());
        }
        previousCount = lod.m_IndexCount;
        previousError = lod.m_Error;
    }
    std::printf("sphere LODs: %zu indices, levels:", primitive.m_Mesh.m_Indices.size());
    for (const MeshLod& lod : primitive.m_Lods)
    {
        std::printf(" %u (error %.3f)", lod.m_IndexCount, lod.m_Error);
    }
    std::printf("\n");
}

TEST_CASE(SelectLodUsesTheCoarsestLevelUnderThePixelError)
{
    ModelPrimitive primitive;
    primitive.m_Lods = { { .m_FirstIndex = 0, .m_IndexCount = 300, .m_Error = 0.01f },
                         { .m_FirstIndex = 300, .m_IndexCount = 150, .m_Error = 0.05f },
                         { .m_FirstIndex = 450, .m_IndexCount = 60, .m_Error = 0.2f } };
    const f32 pixelsPerUnit = 1000.0f;  // a 1080-line view with a 55 degree field of view
    TEST_CHECK(SelectLod(primitive, 1.0f, 1.0f, pixelsPerUnit) == 0);  // near: even the first level shows an error of 10 pixels
    TEST_CHECK(SelectLod(primitive, 1.0f, 12.0f, pixelsPerUnit) == 1);  // 0.01 * 1000 / 12 = 0.8 px, 0.05 -> 4 px
    TEST_CHECK(SelectLod(primitive, 1.0f, 60.0f, pixelsPerUnit) == 2);
    TEST_CHECK(SelectLod(primitive, 1.0f, 1000.0f, pixelsPerUnit) == 3);  // far: the coarsest
    TEST_CHECK(SelectLod(primitive, 4.0f, 60.0f, pixelsPerUnit) < SelectLod(primitive, 1.0f, 60.0f, pixelsPerUnit) + 1);
    ModelPrimitive none;
    TEST_CHECK(SelectLod(none, 1.0f, 100.0f, pixelsPerUnit) == 0);
}

TEST_CASE(ModelOptimizationGivesTheSameResultWithAndWithoutJobs)
{
    const auto makeModel = []()
    {
        ModelAsset model;
        for (u32 detail = 1; detail <= 5; ++detail)
        {
            model.m_Primitives.push_back(MakeShuffledSphere(detail));
        }
        return model;
    };
    ModelAsset serial = makeModel();
    ModelAsset parallel = makeModel();
    MeshOptimizeOptions options;
    options.m_LodCount = 2;
    options.m_LodTargetError = 0.2f;
    jobs::JobSystem jobSystem({ .m_WorkerThreadCount = 3 });
    const OptimizeReport serialReport = OptimizeModel(serial, options, nullptr);
    const OptimizeReport parallelReport = OptimizeModel(parallel, options, &jobSystem);
    TEST_REQUIRE(serial.m_Primitives.size() == parallel.m_Primitives.size());
    for (size_t i = 0; i < serial.m_Primitives.size(); ++i)
    {
        TEST_CHECK(serial.m_Primitives[i].m_Mesh.m_Indices == parallel.m_Primitives[i].m_Mesh.m_Indices);
        TEST_CHECK(serial.m_Primitives[i].m_LodIndices == parallel.m_Primitives[i].m_LodIndices);
        TEST_CHECK(serial.m_Primitives[i].m_SecondUv == parallel.m_Primitives[i].m_SecondUv);
    }
    TEST_CHECK(serialReport.m_After.m_AverageCacheMissesPerTriangle == parallelReport.m_After.m_AverageCacheMissesPerTriangle);
    TEST_CHECK(serialReport.m_Before.m_AverageCacheMissesPerTriangle > serialReport.m_After.m_AverageCacheMissesPerTriangle && serialReport.m_LodLevelCount > 0);
}

namespace
{
std::string Base64(const std::vector<u8>& bytes)
{
    static const char ALPHABET[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string text;
    for (size_t i = 0; i < bytes.size(); i += 3)
    {
        const u32 chunk = (static_cast<u32>(bytes[i]) << 16) | (i + 1 < bytes.size() ? static_cast<u32>(bytes[i + 1]) << 8 : 0u) |
                          (i + 2 < bytes.size() ? static_cast<u32>(bytes[i + 2]) : 0u);
        text += ALPHABET[(chunk >> 18) & 63];
        text += ALPHABET[(chunk >> 12) & 63];
        text += i + 1 < bytes.size() ? ALPHABET[(chunk >> 6) & 63] : '=';
        text += i + 2 < bytes.size() ? ALPHABET[chunk & 63] : '=';
    }
    return text;
}
}  // namespace

TEST_CASE(ImporterOptimizesMeshesUnlessAskedNot)
{
    // Two triangles forming a quad, with the vertices listed in the order of last use: indices 0 1 2, 2 1 3.
    const f32 positions[12] = { 1, 1, 0, 0, 1, 0, 1, 0, 0, 0, 0, 0 };
    const u16 indices[6] = { 0, 1, 2, 2, 1, 3 };
    std::vector<u8> buffer(60);
    std::memcpy(buffer.data(), positions, 48);
    std::memcpy(buffer.data() + 48, indices, 12);
    const std::string quad = std::string(R"({
      "asset": { "version": "2.0" }, "scene": 0, "scenes": [ { "nodes": [ 0 ] } ], "nodes": [ { "mesh": 0 } ],
      "meshes": [ { "primitives": [ { "attributes": { "POSITION": 0 }, "indices": 1 } ] } ],
      "buffers": [ { "byteLength": 60, "uri": "data:application/octet-stream;base64,)") + Base64(buffer) + R"(" } ],
      "bufferViews": [ { "buffer": 0, "byteOffset": 0, "byteLength": 48 }, { "buffer": 0, "byteOffset": 48, "byteLength": 12 } ],
      "accessors": [
        { "bufferView": 0, "componentType": 5126, "count": 4, "type": "VEC3", "min": [ 0, 0, 0 ], "max": [ 1, 1, 0 ] },
        { "bufferView": 1, "componentType": 5123, "count": 6, "type": "SCALAR" } ] })";
    ModelAsset optimized;
    ModelAsset plain;
    GltfReport optimizedReport;
    GltfReport plainReport;
    const u8* bytes = reinterpret_cast<const u8*>(quad.data());
    TEST_REQUIRE(ImportGltfMemory(bytes, quad.size(), "", optimized, optimizedReport));
    TEST_REQUIRE(ImportGltfMemory(bytes, quad.size(), "", plain, plainReport, { .m_IsMeshOptimized = false }));
    TEST_CHECK(TriangleSet(optimized.m_Primitives[0].m_Mesh) == TriangleSet(plain.m_Primitives[0].m_Mesh));
    TEST_CHECK(optimizedReport.m_MeshOptimization.m_PrimitiveCount == 1);
    TEST_CHECK(plainReport.m_MeshOptimization.m_PrimitiveCount == 0);  // not run
}
