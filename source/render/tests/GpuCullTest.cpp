// source/render/tests/GpuCullTest.cpp
// The GPU-driven tier against the CPU path: for the stress scene, the compute culling must produce the same visible
// set as render::CullInstances, the same per-mesh counts, offsets that are the prefix sum of those counts, and one indirect
// draw per mesh slot that points at its bucket. Also a pass-mask filter and an empty view.
//   prismlab_render_gpu_cull_test [--backend direct3d12|vulkan] [--instances N]     exit 0 = pass, 1 = fail, 77 = skipped
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include <render/Cull.h>
#include <render/Device.h>
#include <render/GpuCuller.h>
#include <render/ParticleSystem.h>
#include <render/Renderer.h>
#include <render/StressScene.h>

using namespace render;

namespace
{
constexpr int EXIT_SKIPPED = 77;
u32 g_FailureCount = 0;

void Check(bool ok, const char* what)
{
    std::printf("  %s: %s\n", what, ok ? "ok" : "FAIL");
    g_FailureCount += ok ? 0u : 1u;
}

// Runs the GPU cull for `view` over the scene and returns the decoded result.
bool RunGpuCull(Device& device, GpuCuller& culler, const StressScene& scene, const CullView& view, GpuCullReadback& out)
{
    if (!BeginFrame(device))
    {
        return false;
    }
    std::vector<RowRange> noDirtyRanges;
    UploadCullTables(culler, scene.m_Meshes, scene.m_Instances, true, noDirtyRanges);
    GpuCullReadbackBytes rawReadback;
    const bool recorded = RecordGpuCull(culler, view);
    QueueGpuCullReadback(culler, rawReadback);
    const bool done = EndFrame(device, {}, nullptr);
    out = DecodeGpuCull(culler, rawReadback);
    return recorded && done;
}

// Per-instance materials through both paths: the 32 material variants of the stress scene are chosen per instance by the
// shader (material id in the instance record, parameters in a storage buffer), so the CPU path (sorted by material) and the GPU
// path (unsorted buckets) must draw the same picture up to rare depth ties.
constexpr u32 TEST_WORKER_COUNT = 2;  // workers of the test's own job system

void CompareRenderedPaths(Device& device, const char* shaderDirectory, u32 instances)
{
    std::printf("CPU path versus GPU path picture, %u instances with 32 material variants\n", instances);
    ShaderBlobs blobs;
    constexpr u32 SIZE = 192;
    jobs::JobSystem jobSystem(TEST_WORKER_COUNT);
    const RenderContext renderContext{ .m_Jobs = &jobSystem };
    Renderer renderer;
    if (!LoadShaderBlobs(shaderDirectory, blobs) || !CreateRenderer(renderer, device, SIZE, SIZE, blobs, renderContext) ||
        !EnableGpuCulling(renderer, shaderDirectory))
    {
        Check(false, "renderer with GPU culling created");
        return;
    }
    StressScene scene;
    CreateStressScene(scene, { .m_InstanceCount = instances, .m_MaterialVariantCount = 32 }, 1.0f);
    const CullView cullView =
        MakeCullView(scene.m_ViewProjection, scene.m_CameraPosition, scene.m_FarDistance, PassType::FORWARD);
    ViewParameters view;
    view.m_ViewProjection = scene.m_ViewProjection;
    view.m_CameraPosition = scene.m_CameraPosition;
    std::vector<u8> cpuImage;
    std::vector<u8> gpuImage;
    FrameStats stats;
    renderer.m_CullMode = CullMode::CPU;
    Check
    (
        RenderScene(renderer, scene.m_Meshes, scene.m_Materials, scene.m_Instances, cullView, view, stats, &cpuImage),
        "CPU path renders"
    );
    renderer.m_CullMode = CullMode::GPU;
    Check
    (
        RenderScene(renderer, scene.m_Meshes, scene.m_Materials, scene.m_Instances, cullView, view, stats, &gpuImage),
        "GPU path renders"
    );
    Check(cpuImage.size() == gpuImage.size() && !cpuImage.empty(), "both pictures have the same size");
    u64 sum = 0;
    u32 offPixelCount = 0;
    u32 coloredPixelCount = 0;
    for (size_t p = 0; p + 3 < cpuImage.size() && p < gpuImage.size(); p += 4)
    {
        u32 worst = 0;
        for (u32 c = 0; c < 3; ++c)
        {
            const u32 d =
                static_cast<u32>(std::abs(static_cast<int>(cpuImage[p + c]) - static_cast<int>(gpuImage[p + c])));
            sum += d;
            worst = std::max(worst, d);
        }
        offPixelCount += worst > 24 ? 1u : 0u;
        coloredPixelCount += (cpuImage[p] != cpuImage[p + 1] || cpuImage[p + 1] != cpuImage[p + 2]) ? 1u : 0u;
    }
    const f64 pixels = static_cast<f64>(SIZE) * SIZE;
    const f64 mean = static_cast<f64>(sum) / (pixels * 3.0);
    std::printf
    (
        "    mean channel difference %.3f, pixels off by more than 24: %.3f %%, coloured pixels %u\n",
        mean,
        offPixelCount / pixels * 100.0,
        coloredPixelCount
    );
    Check(mean < 1.5 && offPixelCount / pixels < 0.01, "the two paths draw the same picture");
    Check(coloredPixelCount > 1000, "and the picture shows the colour variants (not a flat image)");
    DestroyStressScene(scene);
    DestroyRenderer(renderer);
}

// GPU particles: the simulation, the live list and the indirect draw arguments come out of compute kernels. After a number of
// steps some particles are alive but not all; the instance count of the draw command equals the live counter; the run is
// deterministic (a second system gives the same count); a respawn probability of zero keeps everything dead.
void CheckParticles(Device& device, const char* shaderDirectory)
{
    std::printf("GPU particles\n");
    constexpr u32 CAPACITY = 20000;
    constexpr u32 SPHERE_DISC_COUNT = 40;
    u32 liveCounts[2] = {};
    u32 indirectInstanceCount = 0;
    for (u32 run = 0; run < 2; ++run)
    {
        ParticleSystem particles;
        if (!CreateParticles
            (
                particles,
                device,
                { .m_Capacity = CAPACITY, .m_RespawnProbability = 0.2f },
                shaderDirectory
            ))
        {
            Check(false, "particle system created");
            return;
        }
        std::vector<u8> drawArguments;
        bool ok = true;
        for (u32 step = 0; step < SPHERE_DISC_COUNT && ok; ++step)
        {
            ok = BeginFrame(device) && RecordParticles(particles, 1.0f / 60.0f, true);
            if (step + 1 == SPHERE_DISC_COUNT)
            {
                QueueBufferReadback
                (
                    device,
                    particles.m_DrawArguments,
                    sizeof(DrawIndexedArguments),
                    &drawArguments
                );
            }
            ok = EndFrame(device, {}, nullptr) && ok;
        }
        Check(ok, "forty steps recorded and submitted");
        liveCounts[run] = ParticleLiveCount(particles);
        if (run == 0 && drawArguments.size() >= sizeof(DrawIndexedArguments))
        {
            DrawIndexedArguments command;
            std::memcpy(&command, drawArguments.data(), sizeof command);
            indirectInstanceCount = command.m_InstanceCount;
            Check(command.m_IndexCount == 6, "the draw command draws quads (6 indices)");
        }
        DestroyParticles(particles);
    }
    std::printf("    live after %u steps: %u of %u\n", SPHERE_DISC_COUNT, liveCounts[0], CAPACITY);
    Check(liveCounts[0] > 100 && liveCounts[0] < CAPACITY, "some, but not all, particles are alive");
    Check(indirectInstanceCount == liveCounts[0], "the draw command instance count equals the live counter");
    Check(liveCounts[0] == liveCounts[1], "two runs give the same live count (deterministic)");
    ParticleSystem silent;
    if (CreateParticles(silent, device, { .m_Capacity = CAPACITY, .m_RespawnProbability = 0.0f }, shaderDirectory))
    {
        for (u32 step = 0; step < 5; ++step)
        {
            BeginFrame(device);
            RecordParticles(silent, 1.0f / 60.0f, true);
            EndFrame(device, {}, nullptr);
        }
        Check(ParticleLiveCount(silent) == 0, "a respawn probability of zero keeps every particle dead");
        DestroyParticles(silent);
    }
}
}  // namespace

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const char* backend = nullptr;
    u32 disabledTiers = 0;  // --disable-tier: forced tier fallbacks (native Vulkan)
    u32 instanceCount = 20000;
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
        else if (std::strcmp(argv[i], "--instances") == 0 && i + 1 < argc)
        {
            instanceCount = static_cast<u32>(std::atoi(argv[++i]));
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
    GpuCuller culler;
    if (!CreateGpuCuller(culler, device, shaderDirectory))
    {
        std::printf("SKIP: compute culling shaders missing or compute pipelines not available\n");
        DestroyDevice(device);
        return EXIT_SKIPPED;
    }
    std::printf("GPU culling on %s, %u instances\n", GetBackendName(device), instanceCount);
    StressScene scene;
    CreateStressScene(scene, { .m_InstanceCount = instanceCount }, 16.0f / 9.0f);
    const CullView view =
        MakeCullView(scene.m_ViewProjection, scene.m_CameraPosition, scene.m_FarDistance, PassType::FORWARD);

    // CPU reference: visible rows in row order, grouped by mesh.
    std::vector<u32> cpuRows;
    CullInstances(scene.m_Instances, view, cpuRows);
    u32 meshSlotCount = 0;
    for (u32 i = 0; i < scene.m_Meshes.m_Pool.m_Slots.m_Capacity; ++i)
    {
        meshSlotCount = core::IsSlotInUse(scene.m_Meshes.m_Pool.m_Slots, i) ? i + 1 : meshSlotCount;
    }
    std::vector<std::vector<u32>> cpuPerMesh(meshSlotCount);
    for (const u32 row : cpuRows)
    {
        cpuPerMesh[scene.m_Instances.m_Mesh[row]].push_back(row);
    }

    GpuCullReadback gpuReadback;
    Check
    (
        RunGpuCull(device, culler, scene, view, gpuReadback),
        "four compute passes recorded, submitted and read back"
    );
    Check(gpuReadback.m_Total == cpuRows.size(), "the visible count equals the CPU's");
    std::printf("    visible %zu of %u\n", cpuRows.size(), instanceCount);
    Check(gpuReadback.m_Counts.size() == meshSlotCount, "one counter per mesh slot");
    bool countsEqual = gpuReadback.m_Counts.size() == meshSlotCount;
    bool setsEqual = gpuReadback.m_Counts.size() == meshSlotCount;
    bool offsetsEqual = gpuReadback.m_Offsets.size() == meshSlotCount;
    bool argsEqual = gpuReadback.m_DrawInstanceCounts.size() == meshSlotCount;
    u32 running = 0;
    for (u32 meshSlot = 0; meshSlot < meshSlotCount && countsEqual && offsetsEqual && argsEqual; ++meshSlot)
    {
        countsEqual &= gpuReadback.m_Counts[meshSlot] == cpuPerMesh[meshSlot].size();
        offsetsEqual &= gpuReadback.m_Offsets[meshSlot] == running;
        argsEqual &= gpuReadback.m_DrawInstanceCounts[meshSlot] == cpuPerMesh[meshSlot].size() &&
                     gpuReadback.m_DrawFirstInstances[meshSlot] == running;
        if (countsEqual && running + gpuReadback.m_Counts[meshSlot] <= gpuReadback.m_Visible.size())
        {
            std::vector<u32> bucket
            (
                gpuReadback.m_Visible.begin() + running,
                gpuReadback.m_Visible.begin() + running + gpuReadback.m_Counts[meshSlot]
            );
            std::sort(bucket.begin(), bucket.end());  // the order inside a bucket is not deterministic; the set is
            setsEqual &= bucket == cpuPerMesh[meshSlot];
        }
        else
        {
            setsEqual = false;
        }
        running += gpuReadback.m_Counts[meshSlot];
    }
    Check(countsEqual, "per-mesh counts equal the CPU's");
    Check(offsetsEqual, "offsets are the prefix sum of the counts");
    Check(setsEqual, "the set of visible rows of every mesh equals the CPU's (all instances, not just the count)");
    Check(argsEqual, "indirect draw arguments: instance count and first instance per mesh");
    u32 nonEmptySlots = 0;
    for (const std::vector<u32>& rows : cpuPerMesh)
    {
        nonEmptySlots += rows.empty() ? 0u : 1u;
    }
    Check(gpuReadback.m_DrawCount == nonEmptySlots, "the GPU-written draw count equals the non-empty mesh slots");
    Check(gpuReadback.m_AreTrailingDrawsEmpty, "draws after the count have zero instances (the no-count fallback)");

    // A pass nobody draws in: everything is culled.
    const CullView depthView =
        MakeCullView(scene.m_ViewProjection, scene.m_CameraPosition, scene.m_FarDistance, PassType::DEPTH);
    GpuCullReadback emptyReadback;
    Check
    (
        RunGpuCull(device, culler, scene, depthView, emptyReadback) && emptyReadback.m_Total == 0,
        "a pass mask nobody has draws nothing"
    );

    // Nothing inside the frustum.
    CullView emptyView = view;
    for (u32 p = 0; p < 6; ++p)
    {
        emptyView.m_Frustum.m_Planes[p][3] = -1e9f;
    }
    Check
    (
        RunGpuCull(device, culler, scene, emptyView, emptyReadback) && emptyReadback.m_Total == 0,
        "an empty frustum draws nothing"
    );

    // Rows removed on the CPU leave the GPU result too (mask 0).
    for (u32 row = 0; row < instanceCount; row += 3)
    {
        RemoveInstance(scene.m_Instances, row);
    }
    std::vector<u32> cpuAfter;
    CullInstances(scene.m_Instances, view, cpuAfter);
    GpuCullReadback after;
    Check
    (
        RunGpuCull(device, culler, scene, view, after) && after.m_Total == cpuAfter.size(),
        "after removing a third of the rows the counts still agree"
    );

    CompareRenderedPaths(device, shaderDirectory, instanceCount);
    CheckParticles(device, shaderDirectory);
    // PRISMLAB_PLANNED_BARRIERS=1 (the *_planned test): every planned layout agreed with the backend's own tracking.
    Check(device.m_PlannedLayoutMismatchCount == 0, "planned transitions agree with the backend's texture layouts");
    DestroyStressScene(scene);
    DestroyGpuCuller(culler);
    DestroyDevice(device);
    std::printf("%s (%u failed checks)\n", g_FailureCount == 0 ? "PASS" : "FAIL", g_FailureCount);
    return g_FailureCount == 0 ? 0 : 1;
}
