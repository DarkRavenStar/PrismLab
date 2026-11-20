// source/render/tests/OcclusionGpuTest.cpp
// Hi-Z occlusion culling on the GPU is conservative: it never culls an instance the picture shows.
// A wall of cubes hides a field of spheres that reaches far past the wall's edges; the camera turns frame by frame, so hidden
// spheres come into view (disocclusion) while the visibility history is stale. Two renderers draw the same frames, one with
// frustum culling only and one with two-phase occlusion; the pictures must match, and the statistics must add up:
//   * frame 0 (empty history, so phase 1 draws nothing and there is no depth to hide anything behind): everything in the
//     frustum is drawn and nothing is reported occluded;
//   * the second frame of a static view draws what frame 0 drew (history = everything), now with a full pyramid: occluded > 0;
//   * from the third frame of a static view on, the history holds only the not-hidden instances: drawn + occluded = the CPU's
//     frustum-visible count, exactly (a repeat after a turn too, as the history of the frame before is the same view);
//   * every frame after the first: occluded > 0 (the test does cull), drawn between "frustum - occluded" and "frustum".
//   prismlab_render_occlusion_test [--backend vulkan|sdlgpu|direct3d12|sdlgpu-vulkan] [--disable-tier bindless,...|all]     exit 0 = pass, 1 = fail, 77 = skipped
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include <render/Cull.h>
#include <render/Device.h>
#include <render/GpuCuller.h>
#include <render/Mesh.h>
#include <jobs/JobSystem.h>
#include <render/Renderer.h>
#include <render/RenderSystems.h>
#include <render/SceneTables.h>

using namespace render;

namespace
{
constexpr int EXIT_SKIPPED = 77;
constexpr u32 TEST_WORKER_COUNT = 2;  // workers of the test's own job system
constexpr u32 IMAGE_SIZE = 192;
constexpr f32 FIELD_OF_VIEW = 1.0f;
constexpr f32 NEAR_PLANE = 0.1f;
constexpr f32 FAR_PLANE = 100.0f;
constexpr f32 WALL_DISTANCE = 10.0f;
constexpr u32 TURN_FRAME_COUNT = 9;
u32 g_FailureCount = 0;

void Check(bool ok, const char* what)
{
    std::printf("  %s: %s\n", what, ok ? "ok" : "FAIL");
    g_FailureCount += ok ? 0u : 1u;
}

core::Affine MakeBox(f32 x, f32 y, f32 z, f32 sx, f32 sy, f32 sz)
{
    core::Affine a;
    a.m_Values[0] = sx;
    a.m_Values[3] = x;
    a.m_Values[5] = sy;
    a.m_Values[7] = y;
    a.m_Values[10] = sz;
    a.m_Values[11] = z;
    return a;
}

struct OcclusionScene
{
    MeshTable m_Meshes;
    MaterialTable m_Materials;
    InstanceTable m_Instances;
    u32 m_WallCount = 0;
    u32 m_HiddenCount = 0;
};

void BuildScene(OcclusionScene& scene)
{
    scene.m_Meshes = CreateMeshTable();
    scene.m_Materials = CreateMaterialTable();
    const MeshHandle cube = AddMesh(scene.m_Meshes, MakeMesh(MeshShape::CUBE));
    const MeshHandle sphere = AddMesh(scene.m_Meshes, MakeMesh(MeshShape::SPHERE));
    MaterialRecord wallMaterial;
    wallMaterial.m_BaseColor[0] = 0.5f;
    wallMaterial.m_BaseColor[1] = 0.5f;
    wallMaterial.m_BaseColor[2] = 0.55f;
    MaterialRecord redMaterial;
    redMaterial.m_BaseColor[0] = 0.9f;
    redMaterial.m_BaseColor[1] = 0.2f;
    redMaterial.m_BaseColor[2] = 0.2f;
    MaterialRecord greenMaterial;
    greenMaterial.m_BaseColor[0] = 0.2f;
    greenMaterial.m_BaseColor[1] = 0.8f;
    greenMaterial.m_BaseColor[2] = 0.3f;
    const MaterialHandle wall = AddMaterial(scene.m_Materials, wallMaterial);
    const MaterialHandle red = AddMaterial(scene.m_Materials, redMaterial);
    const MaterialHandle green = AddMaterial(scene.m_Materials, greenMaterial);
    scene.m_Instances = {};
    // The wall: 13 x 8 cubes of 3 units, a seamless slab from x = -19.5 to 19.5 at WALL_DISTANCE.
    for (i32 column = -6; column <= 6; ++column)
    {
        for (i32 row = -4; row < 4; ++row)
        {
            AddInstance
            (
                scene.m_Instances,
                scene.m_Meshes,
                { .m_Mesh = cube,
                  .m_Material = wall,
                  .m_WorldFromLocal = MakeBox(column * 3.0f, row * 3.0f + 1.5f, -WALL_DISTANCE, 3.0f, 3.0f, 1.0f) }
            );
            ++scene.m_WallCount;
        }
    }
    // Behind the wall: two layers of a wide field of spheres. The ones past the wall's edges are visible once the camera turns.
    for (i32 column = -10; column <= 10; ++column)
    {
        for (i32 row = -3; row <= 3; ++row)
        {
            for (u32 layer = 0; layer < 2; ++layer)
            {
                AddInstance
                (
                    scene.m_Instances,
                    scene.m_Meshes,
                    { .m_Mesh = sphere,
                      .m_Material = red,
                      .m_WorldFromLocal = MakeBox(column * 7.0f, row * 6.0f, -22.0f - 12.0f * layer, 2.0f, 2.0f, 2.0f) }
                );
                ++scene.m_HiddenCount;
            }
        }
    }
    // In front of the wall: always visible, and they cover part of the wall.
    for (u32 i = 0; i < 12; ++i)
    {
        const f32 angle = 0.5f * static_cast<f32>(i);
        AddInstance
        (
            scene.m_Instances,
            scene.m_Meshes,
            { .m_Mesh = sphere,
              .m_Material = green,
              .m_WorldFromLocal = MakeBox(2.5f * std::cos(angle), 2.0f * std::sin(angle), -5.0f, 1.0f, 1.0f, 1.0f) }
        );
    }
}

core::Mat4 MakeCamera(f32 yaw)
{
    const core::Vec3 eye = { 0.0f, 0.0f, 0.0f };
    const core::Vec3 target = { std::sin(yaw) * 10.0f, 0.0f, -std::cos(yaw) * 10.0f };
    return core::Multiply
    (
        core::Perspective(FIELD_OF_VIEW, 1.0f, NEAR_PLANE, FAR_PLANE),
        core::LookAt(eye, target, { 0.0f, 1.0f, 0.0f })
    );
}

bool MakeRenderer(Renderer& renderer, Device& device, const char* shaderDirectory, bool usesOcclusion, const RenderContext& context)
{
    ShaderBlobs blobs;
    if (!LoadShaderBlobs(shaderDirectory, blobs) || !CreateRenderer(renderer, device, IMAGE_SIZE, IMAGE_SIZE, blobs, context) ||
        !EnableGpuCulling(renderer, shaderDirectory))
    {
        return false;
    }
    renderer.m_CullMode = CullMode::GPU;
    renderer.m_Occlusion.m_IsEnabled = usesOcclusion;
    return true;
}

struct FrameResult
{
    std::vector<u8> m_Image;
    FrameStats m_Stats;
    u32 m_FrustumCount = 0;
    bool m_Ok = false;
};

FrameResult RenderFrame(Renderer& renderer, OcclusionScene& scene, f32 yaw)
{
    FrameResult result;
    const core::Mat4 camera = MakeCamera(yaw);
    const CullView cullView = MakeCullView(camera, { 0.0f, 0.0f, 0.0f }, FAR_PLANE, PassType::FORWARD);
    std::vector<u32> frustumRows;
    CullInstances(scene.m_Instances, cullView, frustumRows);
    result.m_FrustumCount = static_cast<u32>(frustumRows.size());
    ViewParameters view;
    view.m_ViewProjection = camera;
    view.m_CameraPosition = { 0.0f, 0.0f, 0.0f };
    result.m_Ok = RenderScene
    (
        renderer,
        scene.m_Meshes,
        scene.m_Materials,
        scene.m_Instances,
        cullView,
        view,
        result.m_Stats,
        &result.m_Image
    );
    return result;
}

// Mean channel difference and the share of pixels that differ clearly. The two paths order a mesh's instances differently
// (atomics), so exact depth ties may resolve differently on a few edge pixels.
void ComparePictures(const std::vector<u8>& a, const std::vector<u8>& b, f64& mean, f64& offShare)
{
    u64 sum = 0;
    u32 offCount = 0;
    for (size_t p = 0; p + 3 < a.size() && p < b.size(); p += 4)
    {
        u32 worst = 0;
        for (u32 c = 0; c < 3; ++c)
        {
            const u32 d = static_cast<u32>(std::abs(static_cast<int>(a[p + c]) - static_cast<int>(b[p + c])));
            sum += d;
            worst = std::max(worst, d);
        }
        offCount += worst > 24 ? 1u : 0u;
    }
    const f64 pixels = static_cast<f64>(IMAGE_SIZE) * IMAGE_SIZE;
    mean = static_cast<f64>(sum) / (pixels * 3.0);
    offShare = offCount / pixels;
}
}  // namespace

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const char* backend = nullptr;
    u32 disabledTiers = 0;
    for (int i = 1; i < argc; ++i)
    {
        if (std::strcmp(argv[i], "--backend") == 0 && i + 1 < argc)
        {
            backend = argv[++i];
        }
        else if (std::strcmp(argv[i], "--disable-tier") == 0 && i + 1 < argc)
        {
            disabledTiers |= ParseTierList(argv[++i]);
        }
    }
    Device device;
    if (!CreateDevice(device, { .m_Backend = backend, .m_DisabledTiers = disabledTiers, .m_IsDebugMode = false }))
    {
        std::printf("SKIP: no GPU device\n");
        return EXIT_SKIPPED;
    }
    char shaderDirectory[512];
    DefaultShaderDirectory(shaderDirectory, sizeof shaderDirectory);
    jobs::JobSystem jobSystem(TEST_WORKER_COUNT);
    const RenderContext renderContext{ .m_Jobs = &jobSystem };
    Renderer plain;
    Renderer occluding;
    if (!MakeRenderer(plain, device, shaderDirectory, false, renderContext))
    {
        std::printf("SKIP: shaders missing or compute pipelines not available\n");
        DestroyDevice(device);
        return EXIT_SKIPPED;
    }
    Check(MakeRenderer(occluding, device, shaderDirectory, true, renderContext), "renderer with occlusion culling created");
    std::printf("Hi-Z occlusion on %s\n", GetBackendName(device));
    OcclusionScene scene;
    BuildScene(scene);

    // Turn the camera: frame 0 is the empty history, frames 1 and 2 repeat frame 1's view, then the view turns on.
    struct Step
    {
        f32 m_Yaw;
        bool m_IsRepeat;  // same view as the frame before
    };
    std::vector<Step> steps = { { 0.0f, false }, { 0.0f, true }, { 0.0f, true } };
    for (u32 i = 1; i <= TURN_FRAME_COUNT; ++i)
    {
        steps.push_back({ 0.14f * static_cast<f32>(i), false });
    }
    steps.push_back({ 0.14f * TURN_FRAME_COUNT, true });
    bool isEveryPictureEqual = true;
    bool isEveryFrameCulling = true;
    bool areCountsConsistent = true;
    bool isIdentityExact = true;
    bool isFirstFrameDrawingAll = true;
    u32 totalOccluded = 0;
    u32 totalDrawn = 0;
    u32 totalFrustum = 0;
    f64 worstMean = 0.0;
    f64 worstOffShare = 0.0;
    for (size_t frame = 0; frame < steps.size(); ++frame)
    {
        const FrameResult reference = RenderFrame(plain, scene, steps[frame].m_Yaw);
        const FrameResult test = RenderFrame(occluding, scene, steps[frame].m_Yaw);
        Check(reference.m_Ok && test.m_Ok, "both frames render");
        f64 mean = 0.0;
        f64 offShare = 0.0;
        ComparePictures(reference.m_Image, test.m_Image, mean, offShare);
        worstMean = std::max(worstMean, mean);
        worstOffShare = std::max(worstOffShare, offShare);
        const FrameStats& s = test.m_Stats;
        std::printf
        (
            "    frame %zu yaw %.2f: frustum %u (reference %u), drawn %u, occluded %u, compute passes %u, mean diff "
            "%.3f, off %.4f %%\n",
            frame,
            steps[frame].m_Yaw,
            test.m_FrustumCount,
            reference.m_Stats.m_InstancesVisible,
            s.m_InstancesVisible,
            s.m_InstancesOccluded,
            s.m_ComputePasses,
            mean,
            offShare * 100.0
        );
        isEveryPictureEqual &= mean < 0.5 && offShare < 0.001;
        isEveryFrameCulling &= frame == 0 || s.m_InstancesOccluded > 0;
        areCountsConsistent &= reference.m_Stats.m_InstancesVisible == test.m_FrustumCount;
        areCountsConsistent &= s.m_InstancesVisible + s.m_InstancesOccluded >= test.m_FrustumCount &&
                               s.m_InstancesVisible <= test.m_FrustumCount;
        if (frame == 0)
        {
            isFirstFrameDrawingAll &= s.m_InstancesVisible == test.m_FrustumCount && s.m_InstancesOccluded == 0;
        }
        else if (steps[frame].m_IsRepeat && frame >= 2)
        {
            isIdentityExact &= s.m_InstancesVisible + s.m_InstancesOccluded == test.m_FrustumCount;
        }
        totalOccluded += s.m_InstancesOccluded;
        totalDrawn += s.m_InstancesVisible;
        totalFrustum += test.m_FrustumCount;
    }
    Check(isEveryPictureEqual, "every picture equals the frustum-only picture (nothing visible was culled)");
    std::printf
    (
        "    worst mean difference %.3f, worst share of clearly different pixels %.4f %%\n",
        worstMean,
        worstOffShare * 100.0
    );
    Check
    (
        areCountsConsistent,
        "drawn instances lie between 'frustum - occluded' and 'frustum', and match the CPU's frustum count"
    );
    Check
    (
        isFirstFrameDrawingAll,
        "frame 0 (no history, no depth yet) draws everything in the frustum and hides nothing"
    );
    Check
    (
        isIdentityExact,
        "repeated frames from the third of a static view: drawn + occluded equals the frustum-visible count exactly"
    );
    Check(isEveryFrameCulling, "the test culls: every frame after the first has occluded instances");
    std::printf("    over all frames: frustum %u, drawn %u, occluded %u\n", totalFrustum, totalDrawn, totalOccluded);
    Check(totalDrawn < totalFrustum, "with occlusion fewer instances are drawn than the frustum alone passes");
    // PRISMLAB_PLANNED_BARRIERS=1 (the *_planned test): every planned layout agreed with the backend's own tracking.
    Check(device.m_PlannedLayoutMismatchCount == 0, "planned transitions agree with the backend's texture layouts");

    DestroyRenderer(occluding);
    DestroyRenderer(plain);
    DestroyMeshTable(scene.m_Meshes);
    DestroyMaterialTable(scene.m_Materials);
    DestroyDevice(device);
    std::printf("%s (%u failed checks)\n", g_FailureCount == 0 ? "PASS" : "FAIL", g_FailureCount);
    return g_FailureCount == 0 ? 0 : 1;
}
