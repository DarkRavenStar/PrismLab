// source/material/bench/DxcBench.cpp
// Where the time of a shader compile goes: the dxc child process against dxcompiler loaded into this process, for the
// 200-node material, DXIL and SPIR-V, cold and warm, with 1, 2 and 4 compiles at the same time (blocking threads of the
// job system). Results: source/material/BENCHMARKS.md.
// USAGE: prismlab_material_dxc_bench [--repeat N] [--batch K]     (N repeats of the warm batch, best taken; K compiles per batch)
// Every compile gets a distinct text (a trailing comment) so no cache can answer it.
// Cold = the first compile after the service is created (in process: includes loading dxcompiler.dll and creating the
// first compiler instance); the operating system's file cache is not dropped, so a cold child process is cold for the
// process, not for the disk. Warm = batches after that.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <numeric>
#include <string>
#include <vector>

#include <jobs/JobSystem.h>
#include <material/Compiler.h>
#include <material/HlslBackend.h>
#include <material/NodeCatalog.h>
#include <material/ShaderService.h>
#include <reflect/Registry.h>

#include "ChainMaterial.h"

using namespace material;
using namespace material::bench;

namespace
{
constexpr u32 NODE_COUNT = 200;
constexpr u32 WORKER_COUNTS[] = { 1, 2, 4 };
constexpr u32 STARTUP_SAMPLES = 15;
constexpr double MILLISECONDS = 1e3;

double Median(std::vector<double> values)
{
    std::sort(values.begin(), values.end());
    return values.empty() ? 0.0 : values[values.size() / 2];
}

struct BatchTiming
{
    double m_WallMilliseconds = 0.0;  // submit of the first to the end of the last
    double m_MeanCompileMilliseconds = 0.0;  // mean of ShaderResult::m_CompileMilliseconds
    bool m_IsOk = false;
};

// Compiles `count` distinct texts at the same time (as many as the service's blocking threads allow).
BatchTiming CompileBatch(ShaderService& service, const std::string& hlsl, ShaderTarget target, u32 count, u32 seed)
{
    const double start = NowSeconds();
    for (u32 i = 0; i < count; ++i)
    {
        SubmitShader
        (
            service,
            { .m_Key = seed + i, .m_Hlsl = hlsl + "\n// batch " + std::to_string(seed + i) + "\n", .m_Target = target }
        );
    }
    WaitIdle(service);
    BatchTiming timing;
    timing.m_WallMilliseconds = (NowSeconds() - start) * MILLISECONDS;
    timing.m_IsOk = true;
    double sum = 0.0;
    for (u32 i = 0; i < count; ++i)
    {
        ShaderResult result;
        QueryShader(service, seed + i, target, &result);
        timing.m_IsOk = timing.m_IsOk && result.m_State == ShaderState::READY;
        sum += static_cast<double>(result.m_CompileMilliseconds);
    }
    timing.m_MeanCompileMilliseconds = sum / count;
    if (!timing.m_IsOk)
    {
        ShaderResult failed;
        QueryShader(service, seed, target, &failed);
        std::printf("compile failed: %s\n", failed.m_Error.c_str());
    }
    return timing;
}
}  // namespace

int main(int argc, char** argv)
{
    u32 repeat = 5;
    u32 batch = 16;
    for (int i = 1; i + 1 < argc; ++i)
    {
        if (std::strcmp(argv[i], "--repeat") == 0)
        {
            repeat = static_cast<u32>(std::atoi(argv[i + 1]));
        }
        else if (std::strcmp(argv[i], "--batch") == 0)
        {
            batch = static_cast<u32>(std::atoi(argv[i + 1]));
        }
    }
    const std::string dxc = FindDxc();
    if (dxc.empty())
    {
        std::printf("DXC not found: nothing to measure\n");
        return 0;
    }
    reflect::Registry registry = reflect::MakeRegistry();
    RegisterNodeRecords(registry);
    NodeCatalog catalogue;
    std::string errors;
    if (!BuildNodeCatalog(registry, catalogue, &errors))
    {
        std::printf("%s", errors.c_str());
        return 1;
    }
    graph::Graph g = graph::CreateGraph({ .m_TypeRules = MakeTypeRules(), .m_ShouldRecordHistory = false });
    BuildChain(g, catalogue, NODE_COUNT);
    Ir ir;
    std::vector<Diagnostic> diagnostics;
    if (!Lower(g, catalogue, {}, {}, ir, diagnostics))
    {
        std::printf("lower failed\n");
        return 1;
    }
    Optimize(ir);
    HlslOptions options;
    options.m_DeclareTextures = true;  // self-contained text: the renderer's own declarations are not here
    const std::string hlsl = EmitHlsl(ir, options);
    graph::DestroyGraph(g);
    std::printf
    (
        "material: %u nodes, %u instructions, %.1f KB of HLSL\n",
        NODE_COUNT,
        ir.Count(),
        static_cast<double>(hlsl.size()) / 1024.0
    );
    std::printf("dxc: %s\n", dxc.c_str());
    std::printf("in-process DXC built: %s\n\n", IsInProcessBuilt() ? "yes" : "no");

    // Process start-up alone: `dxc -?` loads dxcompiler.dll, prints the help and exits.
    std::vector<double> startups;
    const double firstStartup = MeasureDxcStartup(dxc);
    for (u32 i = 0; i < STARTUP_SAMPLES; ++i)
    {
        startups.push_back(MeasureDxcStartup(dxc));
    }
    std::printf
    (
        "dxc process start-up (dxc -?): first %.1f ms, warm median %.1f ms, min %.1f ms (%u runs)\n\n",
        firstStartup,
        Median(startups),
        *std::min_element(startups.begin(), startups.end()),
        STARTUP_SAMPLES
    );

    std::printf
    (
        "%-10s %-7s %-7s %9s %12s %12s %12s %10s\n",
        "mode",
        "target",
        "workers",
        "cold ms",
        "warm 1st ms",
        "warm wall ms",
        "ms/compile",
        "mean call"
    );
    for (const bool isInProcess : { false, true })
    {
        if (isInProcess && !IsInProcessBuilt())
        {
            continue;
        }
        for (const ShaderTarget target : { ShaderTarget::DXIL, ShaderTarget::SPIRV })
        {
            for (const u32 workers : WORKER_COUNTS)
            {
                jobs::JobSystem jobSystem({ .m_WorkerThreadCount = 1, .m_BlockingThreadCount = workers });
                const double createStart = NowSeconds();
                ShaderService* service = ShaderServiceCreate({ .m_UseInProcessCompiler = isInProcess }, &jobSystem);
                std::string reason;
                if (isInProcess && !IsInProcess(*service, &reason))
                {
                    std::printf("in-process DXC not loaded: %s\n", reason.c_str());
                    ShaderServiceDestroy(service);
                    break;
                }
                // Cold: the first compile of this service (the library load of the in-process path counts).
                const BatchTiming cold = CompileBatch(*service, hlsl, target, 1, 1000);
                const double coldMilliseconds = (NowSeconds() - createStart) * MILLISECONDS;
                // Warm: batches of `batch` compiles; the first one separately (second compile on every instance), then the best.
                u32 seed = 2000;
                const BatchTiming first = CompileBatch(*service, hlsl, target, batch, seed);
                seed += batch;
                BatchTiming best = first;
                for (u32 r = 0; r < repeat; ++r)
                {
                    const BatchTiming timing = CompileBatch(*service, hlsl, target, batch, seed);
                    seed += batch;
                    if (timing.m_WallMilliseconds < best.m_WallMilliseconds)
                    {
                        best = timing;
                    }
                }
                std::printf
                (
                    "%-10s %-7s %-7u %9.1f %12.1f %12.1f %12.2f %10.1f%s\n",
                    isInProcess ? "in-process" : "process",
                    target == ShaderTarget::DXIL ? "DXIL" : "SPIR-V",
                    workers,
                    coldMilliseconds,
                    first.m_WallMilliseconds,
                    best.m_WallMilliseconds,
                    best.m_WallMilliseconds / batch,
                    best.m_MeanCompileMilliseconds,
                    cold.m_IsOk && first.m_IsOk && best.m_IsOk ? "" : "  FAILED"
                );
                if (isInProcess)
                {
                    std::printf("           (compiler instances created: %u)\n", InProcessInstanceCount(*service));
                }
                ShaderServiceDestroy(service);
            }
        }
    }
    std::printf
    (
        "\ncold = service creation to the end of its first compile; warm 1st = first batch of %u; warm wall = best of "
        "%u batches of %u; mean call = mean time inside the compile call.\n",
        batch,
        repeat,
        batch
    );
    return 0;
}
