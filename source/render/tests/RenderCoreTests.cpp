// source/render/tests/RenderCoreTests.cpp
// Host-free tests (no GPU, no window): meshes, frustum, culling, sort keys, draw stream and dirty rows.
#include <algorithm>
#include <cmath>
#include <vector>

#include <render/Cull.h>
#include <render/Mesh.h>
#include <render/SceneTables.h>
#include <render/StressScene.h>
#include <test/TestFramework.h>

using namespace render;

namespace
{
// A view looking down -Z from z = 10 with a 90 degree vertical field of view, near 0.1, far 100.
CullView MakeTestView(PassType pass = PassType::FORWARD)
{
    const core::Vec3 eye = { 0.0f, 0.0f, 10.0f };
    const core::Mat4 viewProjection = Multiply
    (
        core::Perspective(core::PI * 0.5f, 1.0f, 0.1f, 100.0f),
        LookAt(eye, { 0.0f, 0.0f, 0.0f }, { 0.0f, 1.0f, 0.0f })
    );
    return MakeCullView(viewProjection, eye, 100.0f, pass);
}

// Records the decoded stream as a list of draws with the mesh and pipeline in force.
struct DrawRecorder
{
    struct DrawCall
    {
        u32 m_Pipeline = 0;
        u32 m_Mesh = 0;
        u32 m_First = 0;
        u32 m_Count = 0;
    };

    u32 m_Pipeline = INVALID_ROW;
    u32 m_Mesh = INVALID_ROW;
    u32 m_SetPipelineCalls = 0;
    u32 m_SetMeshCalls = 0;
    std::vector<DrawCall> m_Draws;

    void SetPipeline(u32 id)
    {
        m_Pipeline = id;
        ++m_SetPipelineCalls;
    }
    void SetMesh(u32 id)
    {
        m_Mesh = id;
        ++m_SetMeshCalls;
    }
    void Draw(u32 first, u32 count)
    {
        m_Draws.push_back({ m_Pipeline, m_Mesh, first, count });
    }
};

constexpr u32 TEST_INSTANCE_COUNT = 4000;
}  // namespace

TEST_CASE(MeshesAreWellFormed)
{
    for (u32 s = 0; s < COUNT; ++s)
    {
        const MeshGeometry mesh = MakeMesh(static_cast<MeshShape>(s));
        TEST_CHECK(!mesh.m_Vertices.empty());
        TEST_CHECK(mesh.m_Indices.size() % 3 == 0);
        TEST_CHECK(mesh.m_BoundingSphere.m_Radius > 0.0f);
        for (const u32 index : mesh.m_Indices)
        {
            TEST_REQUIRE(index < mesh.m_Vertices.size());
        }
        for (const Vertex& v : mesh.m_Vertices)
        {
            const core::Vec3 n = { v.m_Normal[0], v.m_Normal[1], v.m_Normal[2] };
            TEST_CHECK(std::fabs(Length(n) - 1.0f) < 1e-3f);
            const core::Vec3 p = { v.m_Position[0], v.m_Position[1], v.m_Position[2] };
            TEST_CHECK(Length(p - mesh.m_BoundingSphere.m_Center) <= mesh.m_BoundingSphere.m_Radius + 1e-4f);
        }
    }
}

TEST_CASE(MeshWindingFacesOutwards)
{
    // For the convex shapes, every triangle's geometric normal agrees with the vertex normals (counter-clockwise front face).
    for (const MeshShape shape : { MeshShape::CUBE, MeshShape::SPHERE, MeshShape::CYLINDER })
    {
        const MeshGeometry mesh = MakeMesh(shape);
        for (size_t i = 0; i < mesh.m_Indices.size(); i += 3)
        {
            const Vertex& a = mesh.m_Vertices[mesh.m_Indices[i]];
            const Vertex& b = mesh.m_Vertices[mesh.m_Indices[i + 1]];
            const Vertex& c = mesh.m_Vertices[mesh.m_Indices[i + 2]];
            const core::Vec3 pa = { a.m_Position[0], a.m_Position[1], a.m_Position[2] };
            const core::Vec3 pb = { b.m_Position[0], b.m_Position[1], b.m_Position[2] };
            const core::Vec3 pc = { c.m_Position[0], c.m_Position[1], c.m_Position[2] };
            const core::Vec3 geometric = Cross(pb - pa, pc - pa);
            if (Length(geometric) < 1e-8f)
            {
                continue;  // degenerate triangle at a pole
            }
            TEST_CHECK(Dot(geometric, core::Vec3{ a.m_Normal[0], a.m_Normal[1], a.m_Normal[2] }) > 0.0f);
        }
    }
}

TEST_CASE(FrustumAcceptsAndRejectsSpheres)
{
    const CullView view = MakeTestView();
    TEST_CHECK(IsSphereInFrustum(view.m_Frustum, { { 0, 0, 0 }, 1.0f }));
    TEST_CHECK(IsSphereInFrustum(view.m_Frustum, { { 0, 0, -90 }, 1.0f }));
    TEST_CHECK(!IsSphereInFrustum(view.m_Frustum, { { 0, 0, -120 }, 1.0f }));  // beyond far
    TEST_CHECK(!IsSphereInFrustum(view.m_Frustum, { { 0, 0, 20 }, 1.0f }));  // behind the camera
    TEST_CHECK(!IsSphereInFrustum(view.m_Frustum, { { 100, 0, 0 }, 1.0f }));  // far to the right
    TEST_CHECK(IsSphereInFrustum(view.m_Frustum, { { 10.5f, 0, 0 }, 1.0f })
    );  // straddles the right plane (edge at x = 10)
    TEST_CHECK(!IsSphereInFrustum(view.m_Frustum, { { 0, -100, 0 }, 1.0f }));
}

TEST_CASE(DirtyRangesMergeAndClip)
{
    DirtyRows dirty;
    std::vector<RowRange> ranges;
    CollectDirtyRanges(dirty, 1000, ranges);
    TEST_CHECK(ranges.empty());
    MarkDirty(dirty, 0);
    MarkDirty(dirty, DIRTY_BLOCK_ROWS + 3);  // the next block: merges with block 0
    MarkDirty(dirty, DIRTY_BLOCK_ROWS * 3);  // block 3: a separate run
    CollectDirtyRanges(dirty, 3 * DIRTY_BLOCK_ROWS + 10, ranges);
    TEST_REQUIRE(ranges.size() == 2);
    TEST_CHECK(ranges[0].m_First == 0 && ranges[0].m_Count == 2 * DIRTY_BLOCK_ROWS);
    TEST_CHECK(ranges[1].m_First == 3 * DIRTY_BLOCK_ROWS && ranges[1].m_Count == 10);  // clipped to the row count
    ClearDirty(dirty);
    CollectDirtyRanges(dirty, 3 * DIRTY_BLOCK_ROWS + 10, ranges);
    TEST_CHECK(ranges.empty());
}

TEST_CASE(StaleMeshHandleIsRejected)
{
    MeshTable meshes = CreateMeshTable(4);
    const MeshHandle mesh = AddMesh(meshes, MakeMesh(MeshShape::CUBE));
    MaterialTable materials = CreateMaterialTable(4);
    const MaterialHandle material = AddMaterial(materials, {});
    InstanceTable instances;
    TEST_CHECK
    (
        AddInstance
        (
            instances,
            meshes,
            { .m_Mesh = mesh, .m_Material = material, .m_WorldFromLocal = core::Affine{} }
        ) == 0
    );
    core::FreeHandle(meshes.m_Pool, mesh);
    TEST_CHECK
    (
        AddInstance
        (
            instances,
            meshes,
            { .m_Mesh = mesh, .m_Material = material, .m_WorldFromLocal = core::Affine{} }
        ) == INVALID_ROW
    );
    DestroyMaterialTable(materials);
    DestroyMeshTable(meshes);
}

TEST_CASE(RemovedRowsAreReused)
{
    MeshTable meshes = CreateMeshTable(4);
    const MeshHandle mesh = AddMesh(meshes, MakeMesh(MeshShape::CUBE));
    MaterialTable materials = CreateMaterialTable(4);
    const MaterialHandle material = AddMaterial(materials, {});
    InstanceTable instances;
    const u32 a =
        AddInstance(instances, meshes, { .m_Mesh = mesh, .m_Material = material, .m_WorldFromLocal = core::Affine{} });
    const u32 b =
        AddInstance(instances, meshes, { .m_Mesh = mesh, .m_Material = material, .m_WorldFromLocal = core::Affine{} });
    TEST_CHECK(a == 0 && b == 1 && LiveInstanceCount(instances) == 2);
    RemoveInstance(instances, a);
    TEST_CHECK(LiveInstanceCount(instances) == 1);
    std::vector<u32> visible;
    CullInstances(instances, MakeTestView(), visible);
    TEST_REQUIRE(visible.size() == 1);
    TEST_CHECK(visible[0] == b);  // the removed row has pass mask 0
    TEST_CHECK
    (
        AddInstance
        (
            instances,
            meshes,
            { .m_Mesh = mesh, .m_Material = material, .m_WorldFromLocal = core::Affine{} }
        ) == a
    );  // reused, row ids stay put
    DestroyMaterialTable(materials);
    DestroyMeshTable(meshes);
}

TEST_CASE(CullMatchesTheBruteForceTest)
{
    StressScene scene;
    CreateStressScene(scene, { .m_InstanceCount = TEST_INSTANCE_COUNT }, 1.0f);
    const CullView view =
        MakeCullView(scene.m_ViewProjection, scene.m_CameraPosition, scene.m_FarDistance, PassType::FORWARD);
    std::vector<u32> visible;
    CullInstances(scene.m_Instances, view, visible);
    std::vector<u32> expected;
    for (u32 row = 0; row < InstanceRowCount(scene.m_Instances); ++row)
    {
        const core::Sphere sphere = {
            { scene.m_Instances.m_BoundsX[row], scene.m_Instances.m_BoundsY[row], scene.m_Instances.m_BoundsZ[row] },
            scene.m_Instances.m_BoundsRadius[row],
        };
        if (IsSphereInFrustum(view.m_Frustum, sphere))
        {
            expected.push_back(row);
        }
    }
    TEST_CHECK(visible == expected);
    TEST_CHECK(!visible.empty() && visible.size() < TEST_INSTANCE_COUNT);  // the camera sees part of the scene
    DestroyStressScene(scene);
}

TEST_CASE(PassMaskFiltersInstances)
{
    StressScene scene;
    CreateStressScene(scene, { .m_InstanceCount = 500 }, 1.0f);
    const CullView depth =
        MakeCullView(scene.m_ViewProjection, scene.m_CameraPosition, scene.m_FarDistance, PassType::DEPTH);
    std::vector<u32> visible;
    CullInstances(scene.m_Instances, depth, visible);
    TEST_CHECK(visible.empty());  // the stress scene draws in the forward pass only
    DestroyStressScene(scene);
}

TEST_CASE(SortKeyFieldsRoundTrip)
{
    const u64 key =
        MakeSortKey({ .m_Pass = 2, .m_Pipeline = 7, .m_Mesh = 1234, .m_Material = 4321, .m_NormalizedDepth = 0.5f });
    TEST_CHECK(SortKeyPipeline(key) == 7);
    TEST_CHECK(SortKeyMesh(key) == 1234);
    TEST_CHECK
    (
        MakeSortKey({ .m_Mesh = 1 }) > MakeSortKey({ .m_Mesh = 0, .m_Material = 65535, .m_NormalizedDepth = 1.0f })
    );  // mesh outranks material and depth
    TEST_CHECK
    (
        MakeSortKey({ .m_NormalizedDepth = 0.2f }) < MakeSortKey({ .m_NormalizedDepth = 0.3f })
    );  // nearer sorts first
}

TEST_CASE(RadixSortIsStableAndMatchesStdSort)
{
    std::vector<DrawItem> items;
    u32 state = 7;
    for (u32 i = 0; i < 20000; ++i)
    {
        state = state * 1664525u + 1013904223u;
        // Few distinct keys, so ties are common and stability matters; high bits set to exercise every digit.
        items.push_back({ .m_Key = (static_cast<u64>(state >> 20) << 40) | (state & 0xff), .m_InstanceRow = i });
    }
    std::vector<DrawItem> expected = items;
    std::stable_sort
    (
        expected.begin(),
        expected.end(),
        [](const DrawItem& a, const DrawItem& b)
        {
            return a.m_Key < b.m_Key;
        }
    );
    std::vector<DrawItem> scratch;
    SortDrawItems(items, scratch);
    TEST_REQUIRE(items.size() == expected.size());
    bool same = true;
    for (size_t i = 0; i < items.size(); ++i)
    {
        same = same && items[i].m_Key == expected[i].m_Key && items[i].m_InstanceRow == expected[i].m_InstanceRow;
    }
    TEST_CHECK(same);
}

TEST_CASE(DrawStreamGroupsByMeshAndIsDeltaEncoded)
{
    StressScene scene;
    CreateStressScene(scene, { .m_InstanceCount = TEST_INSTANCE_COUNT }, 1.0f);
    const CullView view =
        MakeCullView(scene.m_ViewProjection, scene.m_CameraPosition, scene.m_FarDistance, PassType::FORWARD);
    FrameScratch scratch;
    DrawList stream;
    FrameStats stats;
    PrepareDrawStream(scene.m_Instances, scene.m_Materials, view, scratch, stream, stats);
    TEST_CHECK(stats.m_InstancesVisible == stream.m_InstanceRows.size());

    DrawRecorder recorder;
    RunDrawList(stream, recorder);
    TEST_CHECK(recorder.m_Draws.size() == stream.m_DrawCount);
    TEST_CHECK(stream.m_DrawCount <= COUNT);  // one draw per mesh: material does not split draws
    TEST_CHECK(recorder.m_SetPipelineCalls == 1);  // one pipeline, set once
    TEST_CHECK(recorder.m_SetMeshCalls == stream.m_DrawCount);
    u32 expectedFirst = 0;
    for (const DrawRecorder::DrawCall& draw : recorder.m_Draws)
    {
        TEST_CHECK(draw.m_First == expectedFirst);  // delta encoding: first instance = running total
        expectedFirst += draw.m_Count;
        for (u32 i = 0; i < draw.m_Count; ++i)
        {
            const u32 row = stream.m_InstanceRows[draw.m_First + i];
            TEST_REQUIRE(scene.m_Instances.m_Mesh[row] == draw.m_Mesh);
        }
    }
    TEST_CHECK(expectedFirst == stats.m_InstancesVisible);
    TEST_CHECK(CountStreamTriangles(stream, scene.m_Meshes) > 0);
    DestroyStressScene(scene);
}

TEST_CASE(EmptyViewMakesAnEmptyStream)
{
    StressScene scene;
    CreateStressScene(scene, { .m_InstanceCount = 100 }, 1.0f);
    CullView view =
        MakeCullView(scene.m_ViewProjection, scene.m_CameraPosition, scene.m_FarDistance, PassType::FORWARD);
    for (u32 p = 0; p < 6; ++p)
    {
        view.m_Frustum.m_Planes[p][3] = -1e9f;  // nothing is inside
    }
    FrameScratch scratch;
    DrawList stream;
    FrameStats stats;
    PrepareDrawStream(scene.m_Instances, scene.m_Materials, view, scratch, stream, stats);
    TEST_CHECK(stream.m_Words.empty() && stats.m_InstancesVisible == 0 && stats.m_DrawCalls == 0);
    DestroyStressScene(scene);
}

TEST_CASE(SortDrawItemsUsesTheCallersHistogramAndMatchesTheOtherOverload)
{
    std::vector<DrawItem> first;
    for (u32 i = 0; i < 300; ++i)
    {
        DrawItem item{};
        item.m_Key = (static_cast<u64>(i) * 2654435761ull) ^ (static_cast<u64>(i) << 40);
        item.m_InstanceRow = i;
        first.push_back(item);
    }
    std::vector<DrawItem> second = first;
    std::vector<DrawItem> scratch;
    std::vector<u32> histogram;
    SortDrawItems(first, scratch, histogram);
    TEST_CHECK(!histogram.empty());  // the counting scratch lives in the caller's vector now, not in a thread_local
    std::vector<DrawItem> scratchTwo;
    SortDrawItems(second, scratchTwo);
    bool same = first.size() == second.size();
    for (size_t i = 0; same && i < first.size(); ++i)
    {
        same = first[i].m_Key == second[i].m_Key && first[i].m_InstanceRow == second[i].m_InstanceRow;
    }
    TEST_CHECK(same);
}
