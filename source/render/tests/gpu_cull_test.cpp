// source/render/tests/gpu_cull_test.cpp
// The GPU-driven tier (stage R3) against the CPU path: for the stress scene, the compute culling must produce the same visible
// set as render::CullInstances, the same per-mesh counts, offsets that are the prefix sum of those counts, and one indirect
// draw per mesh slot that points at its bucket. Also a pass-mask filter and an empty view.
//   prismlab_render_gpu_cull_test [--backend direct3d12|vulkan] [--instances N]     exit 0 = pass, 1 = fail, 77 = skipped
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include <SDL3/SDL_gpu.h>
#include <render/cull.h>
#include <render/device.h>
#include <render/gpu_cull.h>
#include <render/particles.h>
#include <render/renderer.h>
#include <render/stress.h>

using namespace render;

namespace
{
constexpr int EXIT_SKIPPED = 77;
u32 g_Failures = 0;

void Check(bool ok, const char* what)
{
    std::printf("  %s: %s\n", what, ok ? "ok" : "FAIL");
    g_Failures += ok ? 0u : 1u;
}

// Runs the GPU cull for `view` over the scene and returns the decoded result.
bool RunGpuCull(Device& device, GpuCuller& culler, const StressScene& scene, const CullView& view, GpuCullReadback& out)
{
    if (!BeginFrame(device))
    {
        return false;
    }
    std::vector<RowRange> none;
    UploadCullTables(culler, scene.m_Meshes, scene.m_Instances, true, none);
    GpuCullRaw raw;
    const bool recorded = RecordGpuCull(culler, view);
    QueueGpuCullReadback(culler, raw);
    const bool done = EndFrame(device, {}, nullptr);
    out = DecodeGpuCull(culler, raw);
    return recorded && done;
}

// Per-instance materials through both paths: the 32 material variants of the stress scene are chosen per instance by the
// shader (material id in the instance record, parameters in a storage buffer), so the CPU path (sorted by material) and the GPU
// path (unsorted buckets) must draw the same picture up to rare depth ties.
void CompareRenderedPaths(Device& device, const char* shaderDirectory, u32 instances)
{
    std::printf("CPU path versus GPU path picture, %u instances with 32 material variants\n", instances);
    ShaderBlobs blobs;
    constexpr u32 SIZE = 192;
    Renderer renderer;
    if (!LoadShaderBlobs(shaderDirectory, blobs) || !CreateRenderer(renderer, device, SIZE, SIZE, blobs) ||
        !EnableGpuCulling(renderer, shaderDirectory))
    {
        Check(false, "renderer with GPU culling created");
        return;
    }
    StressScene scene;
    CreateStressScene(scene, { .m_Count = instances, .m_MaterialVariants = 32 }, 1.0f);
    const CullView cull =
        MakeCullView(scene.m_ViewProj, scene.m_CameraPosition, scene.m_FarDistance, PassKind::FORWARD);
    ViewParams view;
    view.m_ViewProj = scene.m_ViewProj;
    view.m_CameraPosition = scene.m_CameraPosition;
    std::vector<u8> cpuImage;
    std::vector<u8> gpuImage;
    FrameStats stats;
    renderer.m_CullMode = CullMode::CPU;
    Check
    (
        RenderScene(renderer, scene.m_Meshes, scene.m_Materials, scene.m_Instances, cull, view, stats, &cpuImage),
        "CPU path renders"
    );
    renderer.m_CullMode = CullMode::GPU;
    Check
    (
        RenderScene(renderer, scene.m_Meshes, scene.m_Materials, scene.m_Instances, cull, view, stats, &gpuImage),
        "GPU path renders"
    );
    Check(cpuImage.size() == gpuImage.size() && !cpuImage.empty(), "both pictures have the same size");
    u64 sum = 0;
    u32 off = 0;
    u32 coloured = 0;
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
        off += worst > 24 ? 1u : 0u;
        coloured += (cpuImage[p] != cpuImage[p + 1] || cpuImage[p + 1] != cpuImage[p + 2]) ? 1u : 0u;
    }
    const f64 pixels = static_cast<f64>(SIZE) * SIZE;
    const f64 mean = static_cast<f64>(sum) / (pixels * 3.0);
    std::printf
    (
        "    mean channel difference %.3f, pixels off by more than 24: %.3f %%, coloured pixels %u\n",
        mean,
        off / pixels * 100.0,
        coloured
    );
    Check(mean < 1.5 && off / pixels < 0.01, "the two paths draw the same picture");
    Check(coloured > 1000, "and the picture shows the colour variants (not a flat image)");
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
    constexpr u32 STEPS = 40;
    u32 liveCounts[2] = {};
    u32 argsInstanceCount = 0;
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
        std::vector<u8> args;
        bool ok = true;
        for (u32 step = 0; step < STEPS && ok; ++step)
        {
            ok = BeginFrame(device) && RecordParticles(particles, 1.0f / 60.0f, true);
            if (step + 1 == STEPS)
            {
                QueueBufferReadback(device, particles.m_Args, sizeof(SDL_GPUIndexedIndirectDrawCommand), &args);
            }
            ok = EndFrame(device, {}, nullptr) && ok;
        }
        Check(ok, "forty steps recorded and submitted");
        liveCounts[run] = ParticleLiveCount(particles);
        if (run == 0 && args.size() >= sizeof(SDL_GPUIndexedIndirectDrawCommand))
        {
            SDL_GPUIndexedIndirectDrawCommand command;
            std::memcpy(&command, args.data(), sizeof command);
            argsInstanceCount = command.num_instances;
            Check(command.num_indices == 6, "the draw command draws quads (6 indices)");
        }
        DestroyParticles(particles);
    }
    std::printf("    live after %u steps: %u of %u\n", STEPS, liveCounts[0], CAPACITY);
    Check(liveCounts[0] > 100 && liveCounts[0] < CAPACITY, "some, but not all, particles are alive");
    Check(argsInstanceCount == liveCounts[0], "the draw command instance count equals the live counter");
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
    u32 instances = 20000;
    for (int i = 1; i < argc; ++i)
    {
        if (std::strcmp(argv[i], "--backend") == 0 && i + 1 < argc)
        {
            backend = argv[++i];
        }
        else if (std::strcmp(argv[i], "--instances") == 0 && i + 1 < argc)
        {
            instances = static_cast<u32>(std::atoi(argv[++i]));
        }
    }
    Device device;
    if (!CreateDevice(device, { .m_PreferredDriver = backend, .m_Debug = false }))
    {
        std::printf("SKIP: no GPU device\n");
        return EXIT_SKIPPED;
    }
    char shaderDir[512];
    DefaultShaderDirectory(shaderDir, sizeof shaderDir);
    GpuCuller culler;
    if (!CreateGpuCuller(culler, device, shaderDir))
    {
        std::printf("SKIP: compute culling shaders missing or compute pipelines not available\n");
        DestroyDevice(device);
        return EXIT_SKIPPED;
    }
    std::printf("GPU culling on %s, %u instances\n", device.m_Caps.m_Driver, instances);
    StressScene scene;
    CreateStressScene(scene, { .m_Count = instances }, 16.0f / 9.0f);
    const CullView view =
        MakeCullView(scene.m_ViewProj, scene.m_CameraPosition, scene.m_FarDistance, PassKind::FORWARD);

    // CPU reference: visible rows in row order, grouped by mesh.
    std::vector<u32> cpuRows;
    CullInstances(scene.m_Instances, view, cpuRows);
    u32 meshSlots = 0;
    for (u32 i = 0; i < scene.m_Meshes.m_Pool.capacity; ++i)
    {
        meshSlots = scene.m_Meshes.m_Pool.inUse[i] ? i + 1 : meshSlots;
    }
    std::vector<std::vector<u32>> cpuPerMesh(meshSlots);
    for (const u32 row : cpuRows)
    {
        cpuPerMesh[scene.m_Instances.m_Mesh[row]].push_back(row);
    }

    GpuCullReadback gpu;
    Check(RunGpuCull(device, culler, scene, view, gpu), "four compute passes recorded, submitted and read back");
    Check(gpu.m_Total == cpuRows.size(), "the visible count equals the CPU's");
    std::printf("    visible %zu of %u\n", cpuRows.size(), instances);
    Check(gpu.m_Counts.size() == meshSlots, "one counter per mesh slot");
    bool countsEqual = gpu.m_Counts.size() == meshSlots;
    bool setsEqual = gpu.m_Counts.size() == meshSlots;
    bool offsetsEqual = gpu.m_Offsets.size() == meshSlots;
    bool argsEqual = gpu.m_ArgsInstanceCount.size() == meshSlots;
    u32 running = 0;
    for (u32 m = 0; m < meshSlots && countsEqual && offsetsEqual && argsEqual; ++m)
    {
        countsEqual &= gpu.m_Counts[m] == cpuPerMesh[m].size();
        offsetsEqual &= gpu.m_Offsets[m] == running;
        argsEqual &= gpu.m_ArgsInstanceCount[m] == cpuPerMesh[m].size() && gpu.m_ArgsFirstInstance[m] == running;
        if (countsEqual && running + gpu.m_Counts[m] <= gpu.m_Visible.size())
        {
            std::vector<u32> bucket(gpu.m_Visible.begin() + running, gpu.m_Visible.begin() + running + gpu.m_Counts[m]);
            std::sort(bucket.begin(), bucket.end());  // the order inside a bucket is not deterministic; the set is
            setsEqual &= bucket == cpuPerMesh[m];
        }
        else
        {
            setsEqual = false;
        }
        running += gpu.m_Counts[m];
    }
    Check(countsEqual, "per-mesh counts equal the CPU's");
    Check(offsetsEqual, "offsets are the prefix sum of the counts");
    Check(setsEqual, "the set of visible rows of every mesh equals the CPU's (all instances, not just the count)");
    Check(argsEqual, "indirect draw arguments: instance count and first instance per mesh");

    // A pass nobody draws in: everything is culled.
    const CullView depthView =
        MakeCullView(scene.m_ViewProj, scene.m_CameraPosition, scene.m_FarDistance, PassKind::DEPTH);
    GpuCullReadback none;
    Check
    (
        RunGpuCull(device, culler, scene, depthView, none) && none.m_Total == 0,
        "a pass mask nobody has draws nothing"
    );

    // Nothing inside the frustum.
    CullView empty = view;
    for (u32 p = 0; p < 6; ++p)
    {
        empty.m_Frustum.m_Planes[p][3] = -1e9f;
    }
    Check(RunGpuCull(device, culler, scene, empty, none) && none.m_Total == 0, "an empty frustum draws nothing");

    // Rows removed on the CPU leave the GPU result too (mask 0).
    for (u32 row = 0; row < instances; row += 3)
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

    CompareRenderedPaths(device, shaderDir, instances);
    CheckParticles(device, shaderDir);
    DestroyStressScene(scene);
    DestroyGpuCuller(culler);
    DestroyDevice(device);
    std::printf("%s (%u failed checks)\n", g_Failures == 0 ? "PASS" : "FAIL", g_Failures);
    return g_Failures == 0 ? 0 : 1;
}
