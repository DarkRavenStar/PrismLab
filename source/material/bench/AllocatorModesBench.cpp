// source/material/bench/AllocatorModesBench.cpp
// Benchmark of the two allocator modes (core::AllocatorMode PASSED and GLOBAL) on the systems that take allocators:
// the material compiler (Lower + Optimize on scratch) and the frame graph compiler (CompileFrameGraph on frame memory),
// plus allocation patterns on the core allocators alone. Results: engine/core/BENCHMARKS.md.
// Modes: passed = arenas for scratch and frame memory, HeapAllocator (mimalloc) for the rest; global = CrtHeapAllocator
// (malloc / free) everywhere. Per row: median and best time over --repeat runs, operator new calls per run,
// allocator calls per run and peak bytes (from a core::AllocationTracker in a separate counting run, so the timed runs
// carry no tracking cost).
// USAGE: prismlab_allocator_bench [--repeat N]     (build Release: cmake --build --preset msvc-release)
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <vector>

#include <core/Arena.h>
#include <core/Array.h>
#include <core/BinnedHeap.h>
#include <core/study/BlockPool.h>
#include <core/MemoryContext.h>
#include <core/study/StackAllocator.h>
#include <core/study/TrackingAllocator.h>
#include <material/Compiler.h>
#include <material/NodeCatalog.h>
#include <reflect/Registry.h>
#include <render/framegraph/FrameGraph.h>

// ---- operator new counting (this executable only): every std container allocation in both modes.
namespace
{
    std::atomic<u64> g_OperatorNewCount{ 0 };
}  // namespace

void* operator new(size_t size)
{
    g_OperatorNewCount.fetch_add(1, std::memory_order_relaxed);
    void* memory = std::malloc(size ? size : 1);
    if (!memory)
    {
        std::abort();
    }
    return memory;
}

void operator delete(void* memory) noexcept
{
    std::free(memory);
}

void operator delete(void* memory, size_t size) noexcept
{
    MARK_UNUSED(size);
    std::free(memory);
}

namespace
{
    constexpr u64 SCRATCH_RESERVE = 1ull << 30;  // address space per scratch arena; committed as used
    constexpr u64 FRAME_RESERVE = 256ull << 20;
    constexpr u32 SCRATCH_THREAD = 0;  // the main thread's slot
    constexpr u32 FRAME_GRAPH_PASS_COUNT = 64;
    constexpr u32 CORE_PATTERN_ALLOCATIONS = 100000;
    constexpr u32 CORE_PATTERN_MAX_SIZE = 256;
    constexpr u32 ARRAY_PUSH_COUNT = 1000000;
    // Block pool blocks leave room for the tracker's header in the counting run (48 bytes at alignment 16).
    constexpr u32 TRACKING_HEADER_ROOM = 64;

    double NowSeconds()
    {
        return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    struct Timing
    {
        double m_MedianMs = 0.0;
        double m_BestMs = 0.0;
    };

    template <typename Function>
    Timing Measure(int repeat, Function&& run)
    {
        std::vector<double> samples;
        samples.reserve(static_cast<size_t>(repeat));
        for (int r = 0; r < repeat; ++r)
        {
            const double start = NowSeconds();
            run();
            samples.push_back((NowSeconds() - start) * 1e3);
        }
        std::sort(samples.begin(), samples.end());
        return Timing{ .m_MedianMs = samples[samples.size() / 2], .m_BestMs = samples.front() };
    }

    struct Counts
    {
        u64 m_OperatorNew = 0;
        u64 m_AllocatorCalls = 0;  // Allocate calls that reached the allocator passed to the system
        u64 m_PeakBytes = 0;  // peak live bytes requested through that allocator
    };

    void PrintHeader()
    {
        std::printf("%-34s %-9s %10s %10s %12s %12s %12s\n", "case", "memory", "median ms", "best ms", "new/run",
                    "alloc/run", "peak KiB");
    }

    // `memory` names the mode (passed, global) or, for the core patterns, the allocator.
    void PrintRow(const char* name, const char* memory, Timing timing, Counts counts)
    {
        std::printf("%-34s %-9s %10.3f %10.3f %12llu %12llu %12.1f\n", name, memory,
                    timing.m_MedianMs, timing.m_BestMs, static_cast<unsigned long long>(counts.m_OperatorNew),
                    static_cast<unsigned long long>(counts.m_AllocatorCalls),
                    static_cast<double>(counts.m_PeakBytes) / 1024.0);
    }

    // ---- material compiler: the chain of MaterialBench.cpp.
    void BuildChain(graph::Graph& g, const material::NodeCatalog& catalog, u32 nodeCount)
    {
        auto add = [&](const char* kind)
        {
            graph::NodeHandle n;
            material::AddMaterialNode(g, catalog, material::FindNodeType(catalog, kind), &n);
            return n;
        };
        auto linkSockets = [&](graph::NodeHandle a, u32 out, graph::NodeHandle b, u32 in)
        {
            graph::AddLink(g, graph::FindSocket(g, a, graph::Direction::OUTPUT, out),
                           graph::FindSocket(g, b, graph::Direction::INPUT, in), nullptr);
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

    bool CompileMaterial(graph::Graph& g, const material::NodeCatalog& catalog, core::Allocator scratch)
    {
        material::Ir ir;
        std::vector<material::Diagnostic> diagnostics;
        if (!material::Lower(g, catalog, {}, {}, ir, diagnostics, scratch))
        {
            return false;
        }
        material::Optimize(ir, scratch);
        return ir.Count() > 0;
    }

    // ---- frame graph: a deferred-style chain of passes (shadow, G-buffer, lighting, post chain, some culled).
    void BuildFrameGraph(render::FrameGraph& graph)
    {
        render::ResetFrameGraph(graph);
        const render::FrameGraphTexture backBuffer =
            render::ImportTexture(graph, { .m_DebugName = "BackBuffer", .m_Width = 1920, .m_Height = 1080 }, false, 1);
        render::MarkOutput(graph, backBuffer);
        render::FrameGraphTexture previous{};
        for (u32 p = 0; p < FRAME_GRAPH_PASS_COUNT; ++p)
        {
            const bool isLast = p + 1 == FRAME_GRAPH_PASS_COUNT;
            render::AddPass(
                graph, "Pass",
                [&](render::FrameGraphPassBuilder& builder)
                {
                    if (render::IsValid(previous))
                    {
                        render::SampleTexture(builder, previous);
                    }
                    if (isLast)
                    {
                        render::WriteColorAttachment(builder, backBuffer, {});
                        return;
                    }
                    const render::FrameGraphTexture color = render::CreateTransientTexture(
                        builder, { .m_DebugName = "Color", .m_Width = 1920, .m_Height = 1080,
                                   .m_Format = render::FrameGraphTextureFormat::RGBA16F });
                    render::WriteColorAttachment(builder, color, { .m_HasClear = true });
                    if (p % 4 == 0)
                    {
                        const render::FrameGraphTexture depth = render::CreateTransientTexture(
                            builder, { .m_DebugName = "Depth", .m_Width = 1920, .m_Height = 1080,
                                       .m_Format = render::FrameGraphTextureFormat::D32F });
                        render::WriteDepthAttachment(builder, depth, { .m_HasClear = true });
                    }
                    // Every eighth pass writes a texture nobody reads: culled.
                    previous = p % 8 == 7 ? previous : color;
                },
                [](const render::FrameGraphPassContext&)
                {
                });
        }
    }

    // ---- core patterns: CORE_PATTERN_ALLOCATIONS blocks of 16..256 bytes, then free in reverse order.
    void AllocateAndFreeMany(core::Allocator allocator, void** blocks, const u32* sizes)
    {
        for (u32 i = 0; i < CORE_PATTERN_ALLOCATIONS; ++i)
        {
            blocks[i] = core::Allocate(allocator, sizes[i], 16);
        }
        for (u32 i = CORE_PATTERN_ALLOCATIONS; i > 0; --i)
        {
            core::Free(allocator, blocks[i - 1], sizes[i - 1], 16);
        }
    }

    void PushMany(core::Allocator allocator)
    {
        core::Array<u32> values(allocator);
        for (u32 i = 0; i < ARRAY_PUSH_COUNT; ++i)
        {
            core::Push(values, i);
        }
    }

    // Runs `body(allocator)` once through a tracker around `allocator` and once more to count operator new.
    template <typename Body>
    Counts Count(core::Allocator allocator, Body&& body)
    {
        core::AllocationTracker tracker{ .m_Parent = allocator };
        body(core::TrackingAllocator(tracker));
        Counts counts;
        counts.m_AllocatorCalls = tracker.m_Stats.m_AllocationCount;
        counts.m_PeakBytes = tracker.m_Stats.m_PeakBytes;
        const u64 before = g_OperatorNewCount.load();
        body(allocator);
        counts.m_OperatorNew = g_OperatorNewCount.load() - before;
        return counts;
    }
}  // namespace

int main(int argc, char** argv)
{
    int repeat = 50;
    for (int i = 1; i + 1 < argc; ++i)
    {
        if (std::strcmp(argv[i], "--repeat") == 0)
        {
            repeat = std::max(1, std::atoi(argv[i + 1]));
        }
    }
    reflect::Registry registry = reflect::MakeRegistry();
    material::RegisterNodeRecords(registry);
    material::NodeCatalog catalogue;
    std::string errors;
    if (!material::BuildNodeCatalog(registry, catalogue, &errors))
    {
        std::printf("%s", errors.c_str());
        return 1;
    }
    core::ScratchArenas scratchArenas;
    if (!core::CreateScratchArenas(scratchArenas, core::HeapAllocator(), 1, SCRATCH_RESERVE))
    {
        std::printf("cannot reserve scratch memory\n");
        return 1;
    }
    core::FrameArenas frameArenas = core::CreateFrameArenas(FRAME_RESERVE);
    std::printf("repeat %d; HeapAllocator = %s; global = CrtHeapAllocator (malloc / free)\n", repeat,
                core::HeapAllocatorName());
    PrintHeader();
    bool isOk = true;

    for (u32 nodes : { 200u, 2000u })
    {
        graph::Graph g = graph::CreateGraph({ .m_TypeRules = material::MakeTypeRules(), .m_ShouldRecordHistory = false });
        BuildChain(g, catalogue, nodes);
        char name[64];
        std::snprintf(name, sizeof(name), "material Lower+Optimize %u nodes", nodes);
        for (core::AllocatorMode mode : { core::AllocatorMode::PASSED, core::AllocatorMode::GLOBAL })
        {
            const core::MemoryContext memory{ .m_Mode = mode, .m_Persistent = core::HeapAllocator(), .m_Frames = &frameArenas, .m_Scratch = &scratchArenas };
            const Timing timing = Measure(repeat,
                                          [&]
                                          {
                                              core::ScratchScope scratch(memory, SCRATCH_THREAD);
                                              isOk = CompileMaterial(g, catalogue, scratch.m_Allocator) && isOk;
                                          });
            core::ScratchScope scratch(memory, SCRATCH_THREAD);
            const Counts counts = Count(scratch.m_Allocator,
                                        [&](core::Allocator allocator)
                                        {
                                            isOk = CompileMaterial(g, catalogue, allocator) && isOk;
                                        });
            PrintRow(name, core::AllocatorModeName(mode), timing, counts);
        }
        graph::DestroyGraph(g);
    }

    {
        render::FrameGraph graph;
        render::FrameGraphPool pool;
        for (core::AllocatorMode mode : { core::AllocatorMode::PASSED, core::AllocatorMode::GLOBAL })
        {
            const core::MemoryContext memory{ .m_Mode = mode, .m_Persistent = core::HeapAllocator(), .m_Frames = &frameArenas, .m_Scratch = &scratchArenas };
            BuildFrameGraph(graph);
            const Timing timing = Measure(repeat,
                                          [&]
                                          {
                                              core::BeginFrame(frameArenas);
                                              isOk = render::CompileFrameGraph(graph, pool, core::GetFrameAllocator(memory)) && isOk;
                                          });
            core::BeginFrame(frameArenas);
            const Counts counts = Count(core::GetFrameAllocator(memory),
                                        [&](core::Allocator allocator)
                                        {
                                            isOk = render::CompileFrameGraph(graph, pool, allocator) && isOk;
                                        });
            PrintRow("CompileFrameGraph 64 passes", core::AllocatorModeName(mode), timing, counts);
        }
    }

    {
        std::vector<void*> blocks(CORE_PATTERN_ALLOCATIONS);
        std::vector<u32> sizes(CORE_PATTERN_ALLOCATIONS);
        u32 state = 12345;
        for (u32& size : sizes)
        {
            state = state * 1664525u + 1013904223u;  // LCG (Numerical Recipes): fixed sizes every run
            size = 16 + (state >> 8) % (CORE_PATTERN_MAX_SIZE - 16);
        }
        core::Arena& arena = core::GetScratchArena(scratchArenas, SCRATCH_THREAD);
        core::StackAllocator stack = core::CreateStackAllocator(64ull << 20, core::PageAllocator());
        core::BlockPool pool = core::CreateBlockPool(CORE_PATTERN_MAX_SIZE + TRACKING_HEADER_ROOM, 16, CORE_PATTERN_ALLOCATIONS,
                                                     core::PageAllocator());
        struct Named
        {
            const char* m_Memory;
            core::Allocator m_Allocator;
        };
        core::BinnedHeap binnedHeap;
        core::InitBinnedHeap(binnedHeap);
        const Named allocators[] = {
            { "crt", core::CrtHeapAllocator() },
            { "mimalloc", core::MimallocHeapAllocator() },
            { "binned", core::BinnedHeapAllocator(binnedHeap) },
            { "arena", core::ArenaAllocator(arena) },
            { "stack", core::StackBackAllocator(stack) },
            { "pool", core::BlockPoolAllocator(pool) },
        };
        for (const Named& named : allocators)
        {
            const Timing timing = Measure(repeat,
                                          [&]
                                          {
                                              core::ArenaScope scope(arena);
                                              AllocateAndFreeMany(named.m_Allocator, blocks.data(), sizes.data());
                                              core::RewindStack(stack, core::StackMark{ .m_End = core::StackEnd::BACK });
                                          });
            const Counts counts = Count(named.m_Allocator,
                                        [&](core::Allocator allocator)
                                        {
                                            core::ArenaScope scope(arena);
                                            AllocateAndFreeMany(allocator, blocks.data(), sizes.data());
                                            core::RewindStack(stack, core::StackMark{ .m_End = core::StackEnd::BACK });
                                        });
            PrintRow("100k alloc+free 16..256 B", named.m_Memory, timing, counts);
        }
        const Named arrayAllocators[] = {
            { "arena", core::ArenaAllocator(arena) },
            { "mimalloc", core::MimallocHeapAllocator() },
            { "binned", core::BinnedHeapAllocator(binnedHeap) },
            { "crt", core::CrtHeapAllocator() },
        };
        for (const Named& named : arrayAllocators)
        {
            const core::Allocator allocator = named.m_Allocator;
            const Timing timing = Measure(repeat,
                                          [&]
                                          {
                                              core::ArenaScope scope(arena);
                                              PushMany(allocator);
                                          });
            const Counts counts = Count(allocator,
                                        [&](core::Allocator inner)
                                        {
                                            core::ArenaScope scope(arena);
                                            PushMany(inner);
                                        });
            PrintRow("Array<u32> push 1M", named.m_Memory, timing, counts);
        }
        core::DestroyBinnedHeap(binnedHeap);
        core::DestroyBlockPool(pool);
        core::DestroyStackAllocator(stack);
    }

    std::printf("scratch arena peak %.1f KiB, frame arena peak %.1f KiB\n",
                static_cast<double>(scratchArenas.m_Arenas[0].m_PeakUsedSize) / 1024.0,
                static_cast<double>(std::max(frameArenas.m_Arenas[0].m_PeakUsedSize,
                                             frameArenas.m_Arenas[1].m_PeakUsedSize)) / 1024.0);
    core::DestroyFrameArenas(frameArenas);
    core::DestroyScratchArenas(scratchArenas);
    if (!isOk)
    {
        std::printf("a compile failed\n");
        return 1;
    }
    return 0;
}
