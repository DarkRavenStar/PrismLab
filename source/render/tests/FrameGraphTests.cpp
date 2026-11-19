// source/render/tests/FrameGraphTests.cpp
// Host-free tests of the frame graph planning: culling, read-before-write validation, pass merging, load / store ops,
// attachment bytes, pool aliasing and reuse across frames, and the debug view.
#include <string>

#include <render/framegraph/FrameGraph.h>
#include <test/TestFramework.h>

using namespace render;

namespace
{
constexpr u32 TEXTURE_WIDTH = 256;
constexpr u32 TEXTURE_HEIGHT = 128;
constexpr u64 RGBA8_BYTES = static_cast<u64>(TEXTURE_WIDTH) * TEXTURE_HEIGHT * 4;
constexpr u64 RGBA16F_BYTES = static_cast<u64>(TEXTURE_WIDTH) * TEXTURE_HEIGHT * 8;

FrameGraphTextureDesc MakeTextureDesc(const char* name, FrameGraphTextureFormat format = FrameGraphTextureFormat::RGBA8)
{
    return { .m_DebugName = name, .m_Width = TEXTURE_WIDTH, .m_Height = TEXTURE_HEIGHT, .m_Format = format };
}

const FrameGraphDiagnostic* FindDiagnostic(const FrameGraph& graph, FrameGraphDiagnostic::Code code)
{
    for (const FrameGraphDiagnostic& d : graph.m_Diagnostics)
    {
        if (d.m_Code == code)
        {
            return &d;
        }
    }
    return nullptr;
}

// The material preview of the renderer: one forward pass into an imported colour target with a transient depth, then a readback.
void BuildPreviewGraph(FrameGraph& graph, bool hasReadback)
{
    ResetFrameGraph(graph);
    const FrameGraphTexture target = ImportTexture(graph, MakeTextureDesc("Preview"), false, 7);
    MarkOutput(graph, target);
    AddPass
    (
        graph,
        "Forward",
        [&](FrameGraphPassBuilder& builder)
        {
            WriteColorAttachment(builder, target, { .m_HasClear = true });
            const FrameGraphTexture depth =
                CreateTransientTexture(builder, MakeTextureDesc("Depth", FrameGraphTextureFormat::D32F));
            WriteDepthAttachment(builder, depth, { .m_HasClear = true, .m_ClearValue = { { 1.0f } } });
        },
        [](const FrameGraphPassContext&)
        {
        }
    );
    if (hasReadback)
    {
        AddPass
        (
            graph,
            "Readback",
            [&](FrameGraphPassBuilder& builder)
            {
                ReadbackTexture(builder, target);
            },
            [](const FrameGraphPassContext&)
            {
            }
        );
    }
}
}  // namespace

TEST_CASE(PreviewIsOneRenderPassAndStoresOnlyTheColour)
{
    FrameGraph graph;
    FrameGraphPool pool;
    BuildPreviewGraph(graph, true);
    TEST_REQUIRE(CompileFrameGraph(graph, pool));
    const FrameGraphStats& stats = graph.m_Stats;
    TEST_CHECK(stats.m_DeclaredPassCount == 2 && stats.m_CulledPassCount == 0);
    TEST_CHECK(stats.m_RenderPassCount == 1 && stats.m_CopyPassCount == 1);
    // Colour: cleared (no load), stored. Depth: cleared, never read later, so it stays in tile memory: no traffic.
    TEST_CHECK(stats.m_AttachmentBytes == RGBA8_BYTES);
    const FrameGraphCompiledPass& group = graph.m_CompiledPasses[0];
    TEST_REQUIRE(group.m_ColorAttachments.size() == 1 && group.m_HasDepth);
    TEST_CHECK
    (
        group.m_ColorAttachments[0].m_LoadOp == FrameGraphLoadOp::CLEAR &&
        group.m_ColorAttachments[0].m_StoreOp == FrameGraphStoreOp::STORE
    );
    TEST_CHECK
    (
        group.m_DepthAttachment.m_LoadOp == FrameGraphLoadOp::CLEAR &&
        group.m_DepthAttachment.m_StoreOp == FrameGraphStoreOp::DONT_CARE
    );
    TEST_CHECK(group.m_Width == TEXTURE_WIDTH && group.m_Height == TEXTURE_HEIGHT);
    TEST_CHECK(stats.m_TransientTextureCount == 1 && stats.m_UsedPoolSlotCount == 1);
}

TEST_CASE(UnusedPassesAndTheirProducersAreCulled)
{
    FrameGraph graph;
    FrameGraphPool pool;
    ResetFrameGraph(graph);
    const FrameGraphTexture target = ImportTexture(graph, MakeTextureDesc("Target"), false, 0);
    MarkOutput(graph, target);
    FrameGraphTexture ao;
    FrameGraphTexture debug;
    AddPass
    (
        graph,
        "Depth",
        [&](FrameGraphPassBuilder& builder)
        {
            WriteColorAttachment
            (
                builder,
                CreateTransientTexture(builder, MakeTextureDesc("DepthColour")),
                { .m_HasClear = true }
            );
        },
        [](const FrameGraphPassContext&)
        {
        }
    );
    AddPass
    (
        graph,
        "Ssao",
        [&](FrameGraphPassBuilder& builder)
        {
            ao = CreateTransientTexture(builder, MakeTextureDesc("Ao"));
            WriteColorAttachment(builder, ao, { .m_HasClear = true });
        },
        [](const FrameGraphPassContext&)
        {
        }
    );
    AddPass
    (
        graph,
        "DebugView",
        [&](FrameGraphPassBuilder& builder)
        {
            SampleTexture(builder, ao);
            debug = CreateTransientTexture(builder, MakeTextureDesc("Debug"));
            WriteColorAttachment(builder, debug, { .m_HasClear = true });
        },
        [](const FrameGraphPassContext&)
        {
        }
    );
    AddPass
    (
        graph,
        "Main",
        [&](FrameGraphPassBuilder& builder)
        {
            WriteColorAttachment(builder, target, { .m_HasClear = true });
        },
        [](const FrameGraphPassContext&)
        {
        }
    );
    TEST_REQUIRE(CompileFrameGraph(graph, pool));
    TEST_CHECK
    (
        graph.m_Stats.m_DeclaredPassCount == 4 && graph.m_Stats.m_CulledPassCount == 3
    );  // only Main contributes
    TEST_CHECK
    (
        graph.m_Stats.m_RenderPassCount == 1 && graph.m_Stats.m_TransientTextureCount == 0 &&
        graph.m_Stats.m_UsedPoolSlotCount == 0
    );
}

TEST_CASE(AProducerOfAnOutputsInputSurvives)
{
    FrameGraph graph;
    FrameGraphPool pool;
    ResetFrameGraph(graph);
    const FrameGraphTexture target = ImportTexture(graph, MakeTextureDesc("Target"), false, 0);
    MarkOutput(graph, target);
    FrameGraphTexture hdr;
    AddPass
    (
        graph,
        "Scene",
        [&](FrameGraphPassBuilder& builder)
        {
            hdr = CreateTransientTexture(builder, MakeTextureDesc("Hdr", FrameGraphTextureFormat::RGBA16F));
            WriteColorAttachment(builder, hdr, { .m_HasClear = true });
        },
        [](const FrameGraphPassContext&)
        {
        }
    );
    AddPass
    (
        graph,
        "Tonemap",
        [&](FrameGraphPassBuilder& builder)
        {
            SampleTexture(builder, hdr);
            WriteColorAttachment(builder, target, {});
        },
        [](const FrameGraphPassContext&)
        {
        }
    );
    TEST_REQUIRE(CompileFrameGraph(graph, pool));
    TEST_CHECK(graph.m_Stats.m_CulledPassCount == 0 && graph.m_Stats.m_RenderPassCount == 2);
    // Scene: hdr cleared and stored (Tonemap samples it). Tonemap: target overwritten (no load), stored (output).
    TEST_CHECK(graph.m_Stats.m_AttachmentBytes == RGBA16F_BYTES + RGBA8_BYTES);
    TEST_CHECK(graph.m_CompiledPasses[0].m_ColorAttachments[0].m_StoreOp == FrameGraphStoreOp::STORE);
    TEST_CHECK(graph.m_CompiledPasses[1].m_ColorAttachments[0].m_LoadOp == FrameGraphLoadOp::DONT_CARE);
}

TEST_CASE(ReadBeforeWriteIsAnError)
{
    FrameGraph graph;
    FrameGraphPool pool;
    ResetFrameGraph(graph);
    const FrameGraphTexture target = ImportTexture(graph, MakeTextureDesc("Target"), false, 0);
    MarkOutput(graph, target);
    FrameGraphTexture blur;
    // The reader is declared before the writer: declaration order is the timeline, so this reads nothing.
    AddPass
    (
        graph,
        "Compose",
        [&](FrameGraphPassBuilder& builder)
        {
            blur = CreateTransientTexture(builder, MakeTextureDesc("Blur"));
            WriteColorAttachment(builder, target, {});
            SampleTexture(builder, blur);
        },
        [](const FrameGraphPassContext&)
        {
        }
    );
    AddPass
    (
        graph,
        "Blur",
        [&](FrameGraphPassBuilder& builder)
        {
            WriteColorAttachment(builder, blur, { .m_HasClear = true });
        },
        [](const FrameGraphPassContext&)
        {
        }
    );
    TEST_CHECK(!CompileFrameGraph(graph, pool));
    const FrameGraphDiagnostic* diagnostic = FindDiagnostic(graph, FrameGraphDiagnostic::Code::READ_BEFORE_WRITE);
    TEST_REQUIRE(diagnostic != nullptr);
    TEST_CHECK(diagnostic->m_PassName == "Compose" && diagnostic->m_TextureName == "Blur");
    TEST_CHECK(graph.m_Stats.m_ErrorCount >= 1);
}

TEST_CASE(LoadingATextureNobodyWroteIsAnError)
{
    FrameGraph graph;
    FrameGraphPool pool;
    ResetFrameGraph(graph);
    const FrameGraphTexture target =
        ImportTexture(graph, MakeTextureDesc("Target"), false, 0);  // no content before the frame
    MarkOutput(graph, target);
    AddPass
    (
        graph,
        "Overlay",
        [&](FrameGraphPassBuilder& builder)
        {
            WriteColorAttachment(builder, target, { .m_KeepsContents = true });
        },
        [](const FrameGraphPassContext&)
        {
        }
    );
    TEST_CHECK(!CompileFrameGraph(graph, pool));
    TEST_CHECK(FindDiagnostic(graph, FrameGraphDiagnostic::Code::READ_BEFORE_WRITE) != nullptr);

    ResetFrameGraph(graph);
    const FrameGraphTexture persistent =
        ImportTexture(graph, MakeTextureDesc("Target"), true, 0);  // a persistent target that keeps its pixels
    MarkOutput(graph, persistent);
    AddPass
    (
        graph,
        "Overlay",
        [&](FrameGraphPassBuilder& builder)
        {
            WriteColorAttachment(builder, persistent, { .m_KeepsContents = true });
        },
        [](const FrameGraphPassContext&)
        {
        }
    );
    TEST_CHECK(CompileFrameGraph(graph, pool));
    TEST_CHECK(graph.m_CompiledPasses[0].m_ColorAttachments[0].m_LoadOp == FrameGraphLoadOp::LOAD);
    TEST_CHECK(graph.m_Stats.m_AttachmentBytes == 2 * RGBA8_BYTES);  // loaded and stored
}

TEST_CASE(SamplingWhatThePassWritesIsAFeedbackLoop)
{
    FrameGraph graph;
    FrameGraphPool pool;
    ResetFrameGraph(graph);
    const FrameGraphTexture target = ImportTexture(graph, MakeTextureDesc("Target"), true, 0);
    MarkOutput(graph, target);
    AddPass
    (
        graph,
        "Smear",
        [&](FrameGraphPassBuilder& builder)
        {
            SampleTexture(builder, target);
            WriteColorAttachment(builder, target, {});
        },
        [](const FrameGraphPassContext&)
        {
        }
    );
    TEST_CHECK(!CompileFrameGraph(graph, pool));
    TEST_CHECK(FindDiagnostic(graph, FrameGraphDiagnostic::Code::FEEDBACK_LOOP) != nullptr);
}

TEST_CASE(AdjacentPassesWithTheSameAttachmentsMerge)
{
    const auto build = [](FrameGraph& graph, bool secondClears, bool secondSamples)
    {
        ResetFrameGraph(graph);
        const FrameGraphTexture target = ImportTexture(graph, MakeTextureDesc("Target"), false, 0);
        MarkOutput(graph, target);
        FrameGraphTexture depth;
        AddPass
        (
            graph,
            "Opaque",
            [&](FrameGraphPassBuilder& builder)
            {
                WriteColorAttachment(builder, target, { .m_HasClear = true });
                depth = CreateTransientTexture(builder, MakeTextureDesc("Depth", FrameGraphTextureFormat::D32F));
                WriteDepthAttachment(builder, depth, { .m_HasClear = true });
            },
            [](const FrameGraphPassContext&)
            {
            }
        );
        AddPass
        (
            graph,
            "Overlay",
            [&](FrameGraphPassBuilder& builder)
            {
                WriteColorAttachment(builder, target, { .m_KeepsContents = !secondClears, .m_HasClear = secondClears });
                WriteDepthAttachment(builder, depth, { .m_KeepsContents = true });
                if (secondSamples)
                {
                    SampleTexture(builder, target);
                }
            },
            [](const FrameGraphPassContext&)
            {
            }
        );
    };
    FrameGraph graph;
    FrameGraphPool pool;
    build(graph, false, false);
    TEST_REQUIRE(CompileFrameGraph(graph, pool));
    TEST_CHECK(graph.m_Stats.m_RenderPassCount == 1 && graph.m_Stats.m_MergedPassCount == 1);
    TEST_CHECK(graph.m_CompiledPasses[0].m_DeclaredPasses.size() == 2);
    // One render pass: the colour is cleared once and stored once, the depth never leaves tile memory.
    TEST_CHECK(graph.m_Stats.m_AttachmentBytes == RGBA8_BYTES);

    build(graph, true, false);  // the second pass clears: it cannot continue the first one
    TEST_REQUIRE(CompileFrameGraph(graph, pool));
    TEST_CHECK(graph.m_Stats.m_RenderPassCount == 2 && graph.m_Stats.m_MergedPassCount == 0);

    build(graph, false, true);  // the second pass samples the attachment: the first must be finished and stored
    TEST_CHECK(!CompileFrameGraph(graph, pool));  // sampling and writing one texture is a feedback loop
    TEST_CHECK(FindDiagnostic(graph, FrameGraphDiagnostic::Code::FEEDBACK_LOOP) != nullptr);
}

TEST_CASE(TransientsWithDisjointLifetimesShareAPoolSlot)
{
    FrameGraph graph;
    FrameGraphPool pool;
    ResetFrameGraph(graph);
    const FrameGraphTexture target = ImportTexture(graph, MakeTextureDesc("Target"), false, 0);
    MarkOutput(graph, target);
    FrameGraphTexture a;
    FrameGraphTexture b;
    FrameGraphTexture c;
    AddPass
    (
        graph,
        "P1",
        [&](FrameGraphPassBuilder& builder)
        {
            a = CreateTransientTexture(builder, MakeTextureDesc("A"));
            WriteColorAttachment(builder, a, { .m_HasClear = true });
        },
        [](const FrameGraphPassContext&)
        {
        }
    );
    AddPass
    (
        graph,
        "P2",
        [&](FrameGraphPassBuilder& builder)
        {
            SampleTexture(builder, a);
            b = CreateTransientTexture(builder, MakeTextureDesc("B"));
            WriteColorAttachment(builder, b, { .m_HasClear = true });
        },
        [](const FrameGraphPassContext&)
        {
        }
    );
    AddPass
    (
        graph,
        "P3",
        [&](FrameGraphPassBuilder& builder)
        {
            SampleTexture(builder, b);
            c = CreateTransientTexture(builder, MakeTextureDesc("C"));
            WriteColorAttachment(builder, c, { .m_HasClear = true });
        },
        [](const FrameGraphPassContext&)
        {
        }
    );
    AddPass
    (
        graph,
        "P4",
        [&](FrameGraphPassBuilder& builder)
        {
            SampleTexture(builder, c);
            WriteColorAttachment(builder, target, {});
        },
        [](const FrameGraphPassContext&)
        {
        }
    );
    TEST_REQUIRE(CompileFrameGraph(graph, pool));
    TEST_CHECK(graph.m_Stats.m_TransientTextureCount == 3);
    TEST_CHECK(graph.m_Stats.m_UsedPoolSlotCount == 2);  // A and C never live at the same time
    TEST_CHECK(graph.m_Stats.m_PoolBytesUsed == 2 * RGBA8_BYTES && graph.m_Stats.m_TransientBytes == 3 * RGBA8_BYTES);
    TEST_CHECK(graph.m_Textures[a.m_Index].m_PoolSlot == graph.m_Textures[c.m_Index].m_PoolSlot);
    TEST_CHECK(graph.m_Textures[a.m_Index].m_PoolSlot != graph.m_Textures[b.m_Index].m_PoolSlot);
}

TEST_CASE(AReadbackSourceIsNeverAliasedByALaterPass)
{
    // The copy to the CPU runs in EndFrame, after every pass: a later transient of the same size and format must not take
    // over the readback source's slot, or its pixels would reach the CPU instead.
    FrameGraph graph;
    FrameGraphPool pool;
    ResetFrameGraph(graph);
    const FrameGraphTexture target = ImportTexture(graph, MakeTextureDesc("Target"), false, 0);
    MarkOutput(graph, target);
    FrameGraphTexture readBack;
    FrameGraphTexture later;
    AddPass
    (
        graph,
        "Draw",
        [&](FrameGraphPassBuilder& builder)
        {
            readBack = CreateTransientTexture(builder, MakeTextureDesc("ReadBack"));
            WriteColorAttachment(builder, readBack, { .m_HasClear = true });
        },
        [](const FrameGraphPassContext&)
        {
        }
    );
    AddPass
    (
        graph,
        "Readback",
        [&](FrameGraphPassBuilder& builder)
        {
            ReadbackTexture(builder, readBack);
        },
        [](const FrameGraphPassContext&)
        {
        }
    );
    AddPass
    (
        graph,
        "Later",
        [&](FrameGraphPassBuilder& builder)
        {
            later = CreateTransientTexture(builder, MakeTextureDesc("Later"));
            WriteColorAttachment(builder, later, { .m_HasClear = true });
        },
        [](const FrameGraphPassContext&)
        {
        }
    );
    AddPass
    (
        graph,
        "Final",
        [&](FrameGraphPassBuilder& builder)
        {
            SampleTexture(builder, later);
            WriteColorAttachment(builder, target, {});
        },
        [](const FrameGraphPassContext&)
        {
        }
    );
    TEST_REQUIRE(CompileFrameGraph(graph, pool));
    const FrameGraphTextureRecord& readBackRecord = graph.m_Textures[readBack.m_Index];
    TEST_CHECK(readBackRecord.m_LastCompiledPass == static_cast<i32>(graph.m_CompiledPasses.size()) - 1);
    TEST_CHECK(readBackRecord.m_PoolSlot != graph.m_Textures[later.m_Index].m_PoolSlot);
    TEST_CHECK(graph.m_Stats.m_UsedPoolSlotCount == 2);
}

TEST_CASE(DifferentFormatsOrSizesDoNotShareASlot)
{
    FrameGraph graph;
    FrameGraphPool pool;
    ResetFrameGraph(graph);
    const FrameGraphTexture target = ImportTexture(graph, MakeTextureDesc("Target"), false, 0);
    MarkOutput(graph, target);
    FrameGraphTexture a;
    FrameGraphTexture b;
    AddPass
    (
        graph,
        "P1",
        [&](FrameGraphPassBuilder& builder)
        {
            a = CreateTransientTexture(builder, MakeTextureDesc("A"));
            WriteColorAttachment(builder, a, { .m_HasClear = true });
        },
        [](const FrameGraphPassContext&)
        {
        }
    );
    AddPass
    (
        graph,
        "P2",
        [&](FrameGraphPassBuilder& builder)
        {
            SampleTexture(builder, a);
            b = CreateTransientTexture(builder, MakeTextureDesc("B", FrameGraphTextureFormat::RGBA16F));
            WriteColorAttachment(builder, b, { .m_HasClear = true });
        },
        [](const FrameGraphPassContext&)
        {
        }
    );
    AddPass
    (
        graph,
        "P3",
        [&](FrameGraphPassBuilder& builder)
        {
            SampleTexture(builder, b);
            WriteColorAttachment(builder, target, {});
        },
        [](const FrameGraphPassContext&)
        {
        }
    );
    TEST_REQUIRE(CompileFrameGraph(graph, pool));
    TEST_CHECK(graph.m_Stats.m_UsedPoolSlotCount == 2);
}

// A -> B -> C -> target, each sampled by the next pass only: A and C are never alive at the same time, so the aliasing plan
// lets them share bytes, while B overlaps both in time and must sit apart from each.
TEST_CASE(AliasingSharesMemoryBetweenDisjointLifetimesOnly)
{
    FrameGraph graph;
    FrameGraphPool pool;
    ResetFrameGraph(graph);
    const FrameGraphTexture target = ImportTexture(graph, MakeTextureDesc("Target"), false, 0);
    MarkOutput(graph, target);
    FrameGraphTexture a;
    FrameGraphTexture b;
    FrameGraphTexture c;
    AddPass
    (
        graph,
        "P1",
        [&](FrameGraphPassBuilder& builder)
        {
            a = CreateTransientTexture(builder, MakeTextureDesc("A"));
            WriteColorAttachment(builder, a, { .m_HasClear = true });
        },
        [](const FrameGraphPassContext&)
        {
        }
    );
    AddPass
    (
        graph,
        "P2",
        [&](FrameGraphPassBuilder& builder)
        {
            SampleTexture(builder, a);
            b = CreateTransientTexture(builder, MakeTextureDesc("B", FrameGraphTextureFormat::RGBA16F));
            WriteColorAttachment(builder, b, { .m_HasClear = true });
        },
        [](const FrameGraphPassContext&)
        {
        }
    );
    AddPass
    (
        graph,
        "P3",
        [&](FrameGraphPassBuilder& builder)
        {
            SampleTexture(builder, b);
            c = CreateTransientTexture(builder, MakeTextureDesc("C", FrameGraphTextureFormat::RGBA32F));
            WriteColorAttachment(builder, c, { .m_HasClear = true });
        },
        [](const FrameGraphPassContext&)
        {
        }
    );
    AddPass
    (
        graph,
        "P4",
        [&](FrameGraphPassBuilder& builder)
        {
            SampleTexture(builder, c);
            WriteColorAttachment(builder, target, {});
        },
        [](const FrameGraphPassContext&)
        {
        }
    );
    TEST_REQUIRE(CompileFrameGraph(graph, pool));
    TEST_REQUIRE(pool.m_Slots.size() == 3);
    const auto slotOf = [&](FrameGraphTexture texture)
    {
        return static_cast<size_t>(graph.m_Textures[texture.m_Index].m_PoolSlot);
    };
    std::vector<u64> bytes(pool.m_Slots.size());
    for (size_t slot = 0; slot < pool.m_Slots.size(); ++slot)
    {
        bytes[slot] = TextureBytes(pool.m_Slots[slot].m_Desc);
    }
    const std::vector<u64> alignments(pool.m_Slots.size(), 256);
    const FrameGraphAliasingPlan plan = PlanAliasing(graph, bytes, alignments);
    const auto overlaps = [&](size_t x, size_t y)
    {
        return plan.m_Offsets[x] < plan.m_Offsets[y] + bytes[y] && plan.m_Offsets[y] < plan.m_Offsets[x] + bytes[x];
    };
    TEST_CHECK(plan.m_IsPlaced[slotOf(a)] && plan.m_IsPlaced[slotOf(b)] && plan.m_IsPlaced[slotOf(c)]);
    TEST_CHECK(!overlaps(slotOf(a), slotOf(b)));
    TEST_CHECK(!overlaps(slotOf(b), slotOf(c)));
    TEST_CHECK(overlaps(slotOf(a), slotOf(c)));  // disjoint lifetimes: the smaller one sits inside the larger one's bytes
    TEST_CHECK(plan.m_TotalBytes < plan.m_UnaliasedBytes);
    TEST_CHECK(plan.m_TotalBytes == bytes[slotOf(c)] + bytes[slotOf(b)]);
    for (size_t slot = 0; slot < pool.m_Slots.size(); ++slot)
    {
        TEST_CHECK(plan.m_Offsets[slot] % 256 == 0);
    }
}

TEST_CASE(ThePoolPersistsAcrossFramesAndTrimsIdleSlots)
{
    FrameGraph graph;
    FrameGraphPool pool;
    BuildPreviewGraph(graph, false);
    TEST_REQUIRE(CompileFrameGraph(graph, pool));
    TEST_CHECK(pool.m_Slots.size() == 1);
    for (int frame = 0; frame < 5; ++frame)
    {
        BuildPreviewGraph(graph, false);
        TEST_REQUIRE(CompileFrameGraph(graph, pool));
        TEST_CHECK
        (
            pool.m_Slots.size() == 1 && graph.m_Textures[1].m_PoolSlot == 0
        );  // the same slot every frame: no growth
    }
    // A frame without the depth (its pass culled) leaves the slot idle; it is released after FRAME_GRAPH_POOL_IDLE_FRAMES.
    for (u32 frame = 0; frame <= FRAME_GRAPH_POOL_IDLE_FRAMES + 1; ++frame)
    {
        ResetFrameGraph(graph);
        const FrameGraphTexture target = ImportTexture(graph, MakeTextureDesc("Preview"), false, 0);
        MarkOutput(graph, target);
        AddPass
        (
            graph,
            "Clear",
            [&](FrameGraphPassBuilder& builder)
            {
                WriteColorAttachment(builder, target, { .m_HasClear = true });
            },
            [](const FrameGraphPassContext&)
            {
            }
        );
        TEST_REQUIRE(CompileFrameGraph(graph, pool));
    }
    const std::vector<u32> released = TrimPool(pool);
    TEST_REQUIRE(released.size() == 1);
    TEST_CHECK(released[0] == 0 && !pool.m_Slots[0].m_IsAlive);
    // A new transient takes over the released slot instead of growing the pool.
    BuildPreviewGraph(graph, false);
    TEST_REQUIRE(CompileFrameGraph(graph, pool));
    TEST_CHECK(pool.m_Slots.size() == 1 && pool.m_Slots[0].m_IsAlive);
}

TEST_CASE(TheDebugViewListsPassesResourcesAndLifetimes)
{
    FrameGraph graph;
    FrameGraphPool pool;
    ResetFrameGraph(graph);
    const FrameGraphTexture target = ImportTexture(graph, MakeTextureDesc("Target"), false, 0);
    MarkOutput(graph, target);
    FrameGraphTexture a;
    FrameGraphTexture b;
    FrameGraphTexture c;
    AddPass
    (
        graph,
        "P1",
        [&](FrameGraphPassBuilder& builder)
        {
            a = CreateTransientTexture(builder, MakeTextureDesc("A"));
            WriteColorAttachment(builder, a, { .m_HasClear = true });
        },
        [](const FrameGraphPassContext&)
        {
        }
    );
    AddPass
    (
        graph,
        "P2",
        [&](FrameGraphPassBuilder& builder)
        {
            SampleTexture(builder, a);
            b = CreateTransientTexture(builder, MakeTextureDesc("B"));
            WriteColorAttachment(builder, b, { .m_HasClear = true });
        },
        [](const FrameGraphPassContext&)
        {
        }
    );
    AddPass
    (
        graph,
        "P3",
        [&](FrameGraphPassBuilder& builder)
        {
            SampleTexture(builder, b);
            c = CreateTransientTexture(builder, MakeTextureDesc("C"));
            WriteColorAttachment(builder, c, { .m_HasClear = true });
        },
        [](const FrameGraphPassContext&)
        {
        }
    );
    AddPass
    (
        graph,
        "P4",
        [&](FrameGraphPassBuilder& builder)
        {
            SampleTexture(builder, c);
            WriteColorAttachment(builder, target, {});
        },
        [](const FrameGraphPassContext&)
        {
        }
    );
    AddPass
    (
        graph,
        "Unused",
        [&](FrameGraphPassBuilder& builder)
        {
            WriteColorAttachment
            (
                builder,
                CreateTransientTexture(builder, MakeTextureDesc("Nothing")),
                { .m_HasClear = true }
            );
        },
        [](const FrameGraphPassContext&)
        {
        }
    );
    TEST_REQUIRE(CompileFrameGraph(graph, pool));
    const FrameGraphDebugView view = BuildDebugView(graph);
    TEST_REQUIRE(view.m_Passes.size() == 5 && view.m_Textures.size() == 5 && view.m_CompiledPasses.size() == 4);
    TEST_CHECK(view.m_Passes[4].m_Name == "Unused" && view.m_Passes[4].m_IsCulled);
    TEST_CHECK
    (
        view.m_Passes[1].m_Reads.size() == 1 && view.m_Passes[1].m_Reads[0] == "A" &&
        view.m_Passes[1].m_Writes[0] == "B"
    );
    const FrameGraphDebugTexture& textureA = view.m_Textures[1];
    TEST_CHECK
    (
        textureA.m_Name == "A" && textureA.m_FirstCompiledPass == 0 && textureA.m_LastCompiledPass == 1 &&
        !textureA.m_IsImported
    );
    TEST_REQUIRE(textureA.m_SharesSlotWith.size() == 1);
    TEST_CHECK(textureA.m_SharesSlotWith[0] == "C");
    TEST_CHECK(view.m_Textures[0].m_IsImported && view.m_Textures[0].m_IsOutput);
    TEST_CHECK(view.m_Textures[4].m_FirstCompiledPass == -1);  // "Nothing": its only user was culled
    const std::string text = DescribeFrameGraph(graph);
    TEST_CHECK(text.find("Unused") != std::string::npos && text.find("CULLED") != std::string::npos);
    TEST_CHECK(text.find("shares with C") != std::string::npos);
    TEST_CHECK(text.find("1 culled") != std::string::npos);
}
