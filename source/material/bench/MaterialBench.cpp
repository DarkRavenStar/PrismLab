// source/material/bench/MaterialBench.cpp
// Compile-time benchmark of the material compiler: lower + optimise + HLSL for chains of 20, 200 and 2000 nodes,
// then one DXC compile (DXIL and SPIR-V) of the 200-node material when DXC is found. Results: source/material/README.md.
// USAGE: prismlab_material_bench [--repeat N]
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <jobs/JobSystem.h>
#include <material/Compiler.h>
#include <material/HlslBackend.h>
#include <material/NodeCatalog.h>
#include <material/ShaderService.h>
#include <reflect/Registry.h>

using namespace material;

namespace
{
double NowSeconds()
{
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// A chain: uv -> texture -> (Multiply colour, MixColor, ...) repeated, plus float math on a side chain, into a surface.
void BuildChain(graph::Graph& g, const NodeCatalog& catalog, u32 nodeCount)
{
    auto add = [&](const char* kind)
    {
        graph::NodeHandle n;
        AddMaterialNode(g, catalog, FindKind(catalog, kind), &n);
        return n;
    };
    auto linkSockets = [&](graph::NodeHandle a, u32 out, graph::NodeHandle b, u32 in)
    {
        graph::AddLink
        (
            g,
            graph::FindSocket(g, a, graph::Direction::OUTPUT, out),
            graph::FindSocket(g, b, graph::Direction::INPUT, in),
            nullptr
        );
    };
    const graph::NodeHandle uv = add("TextureCoordinate");
    graph::NodeHandle color = add("ImageTexture");
    linkSockets(uv, 0, color, 0);
    graph::NodeHandle scalar = add("Value");
    for (u32 i = 0; i + 6 < nodeCount; i += 2)
    {
        const graph::NodeHandle mix = add(i % 4 == 0 ? "MixColor" : "MultiplyColor");
        linkSockets(color, 0, mix, i % 4 == 0 ? 1 : 0);
        color = mix;
        const graph::NodeHandle math = add(i % 3 == 0 ? "Add" : (i % 3 == 1 ? "Multiply" : "Power"));
        linkSockets(scalar, 0, math, 0);
        scalar = math;
    }
    const graph::NodeHandle clamp = add("Clamp");
    linkSockets(scalar, 0, clamp, 0);
    const graph::NodeHandle surface = add("OpenPbrSurface");
    linkSockets(color, 0, surface, 0);
    linkSockets(clamp, 0, surface, 2);
    const graph::NodeHandle output = add("MaterialOutput");
    linkSockets(surface, 0, output, 0);
}
}  // namespace

int main(int argc, char** argv)
{
    int repeat = 20;
    for (int i = 1; i + 1 < argc; ++i)
    {
        if (std::strcmp(argv[i], "--repeat") == 0)
        {
            repeat = std::atoi(argv[i + 1]);
        }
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
    std::string hlsl200;
    std::printf
    (
        "%-8s %-10s %-10s %-10s %-10s %-8s %-8s\n",
        "nodes",
        "lower ms",
        "opt ms",
        "hlsl ms",
        "total ms",
        "instrs",
        "hlsl KB"
    );
    for (u32 nodes : { 20u, 200u, 2000u })
    {
        graph::Graph g = graph::CreateGraph({ .m_TypeRules = MakeTypeRules(), .m_ShouldRecordHistory = false });
        BuildChain(g, catalogue, nodes);
        double lower = 1e9;
        double optimizeSeconds = 1e9;
        double emit = 1e9;
        u32 instructions = 0;
        size_t bytes = 0;
        for (int r = 0; r < repeat; ++r)
        {
            Ir ir;
            std::vector<Diagnostic> diagnostics;
            double t0 = NowSeconds();
            if (!Lower(g, catalogue, {}, {}, ir, diagnostics))
            {
                std::printf("lower failed: %s\n", diagnostics.empty() ? "?" : diagnostics[0].m_Message.c_str());
                return 1;
            }
            double t1 = NowSeconds();
            Optimize(ir);
            double t2 = NowSeconds();
            const std::string text = EmitHlsl(ir);
            double t3 = NowSeconds();
            lower = std::min(lower, t1 - t0);
            optimizeSeconds = std::min(optimizeSeconds, t2 - t1);
            emit = std::min(emit, t3 - t2);
            instructions = ir.Count();
            bytes = text.size();
            if (nodes == 200)
            {
                hlsl200 = text;
            }
        }
        std::printf
        (
            "%-8u %-10.3f %-10.3f %-10.3f %-10.3f %-8u %-8.1f\n",
            graph::NodeCount(g),
            lower * 1e3,
            optimizeSeconds * 1e3,
            emit * 1e3,
            (lower + optimizeSeconds + emit) * 1e3,
            instructions,
            static_cast<double>(bytes) / 1024.0
        );
        graph::DestroyGraph(g);
    }
    if (FindDxc().empty())
    {
        std::printf("DXC not found: no shader compile timing\n");
        return 0;
    }
    jobs::JobSystem compileJobs({ .m_WorkerThreadCount = 1, .m_BlockingThreadCount = 1 });
    ShaderService* service = ShaderServiceCreate({}, &compileJobs);
    for (ShaderTarget target : { ShaderTarget::DXIL, ShaderTarget::SPIRV })
    {
        double best = 1e9;
        for (int r = 0; r < 3; ++r)
        {
            const double t0 = NowSeconds();
            SubmitShader
            (
                *service,
                { .m_Key = static_cast<u64>(r + 1),
                  .m_Hlsl = hlsl200 + "\n// run " + std::to_string(r) + "\n",
                  .m_Target = target }
            );
            WaitIdle(*service);
            best = std::min(best, NowSeconds() - t0);
        }
        std::printf
        (
            "dxc %s, 200-node material: %.1f ms (best of 3, process start included)\n",
            target == ShaderTarget::DXIL ? "DXIL " : "SPIR-V",
            best * 1e3
        );
    }
    ShaderServiceDestroy(service);
    return 0;
}
