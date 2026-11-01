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

#include <render/cull.h>
#include <render/device.h>
#include <render/gpu_cull.h>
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

    DestroyStressScene(scene);
    DestroyGpuCuller(culler);
    DestroyDevice(device);
    std::printf("%s (%u failed checks)\n", g_Failures == 0 ? "PASS" : "FAIL", g_Failures);
    return g_Failures == 0 ? 0 : 1;
}
