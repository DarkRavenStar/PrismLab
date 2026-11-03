// source/render/tests/framegraph_tests.cpp
// Host-free tests of the frame graph planning: culling, read-before-write validation, pass merging, load / store ops,
// attachment bytes, pool aliasing and reuse across frames, and the debug view.
#include <string>

#include <render/framegraph/framegraph.h>
#include <test/TestFramework.h>

using namespace render;

namespace
{
constexpr u32 W = 256;
constexpr u32 H = 128;
constexpr u64 RGBA8_BYTES = static_cast<u64>(W) * H * 4;
constexpr u64 RGBA16F_BYTES = static_cast<u64>(W) * H * 8;

FgTextureDesc Desc(const char* name, FgFormat format = FgFormat::RGBA8)
{
    return { .m_Name = name, .m_Width = W, .m_Height = H, .m_Format = format };
}

const FgDiagnostic* Find(const FrameGraph& graph, FgDiagnostic::Code code)
{
    for (const FgDiagnostic& d : graph.m_Diagnostics)
    {
        if (d.m_Code == code)
        {
            return &d;
        }
    }
    return nullptr;
}

// The material preview of the renderer: one forward pass into an imported colour target with a transient depth, then a readback.
void BuildPreview(FrameGraph& graph, bool readback)
{
    FgReset(graph);
    const FgTexture target = FgImport(graph, Desc("Preview"), false, 7);
    FgMarkOutput(graph, target);
    FgAddPass
    (
        graph,
        "Forward",
        [&](FgPassBuilder& b)
        {
            FgWriteColor(b, target, { .m_HasClear = true });
            const FgTexture depth = FgCreate(b, Desc("Depth", FgFormat::D32F));
            FgWriteDepth(b, depth, { .m_HasClear = true, .m_Clear = { { 1.0f } } });
        },
        [](const FgPassContext&)
        {
        }
    );
    if (readback)
    {
        FgAddPass
        (
            graph,
            "Readback",
            [&](FgPassBuilder& b)
            {
                FgReadback(b, target);
            },
            [](const FgPassContext&)
            {
            }
        );
    }
}
}  // namespace

TEST_CASE(PreviewIsOneRenderPassAndStoresOnlyTheColour)
{
    FrameGraph graph;
    FgPool pool;
    BuildPreview(graph, true);
    TEST_REQUIRE(FgCompile(graph, pool));
    const FgStats& s = graph.m_Stats;
    TEST_CHECK(s.m_PassesDeclared == 2 && s.m_PassesCulled == 0);
    TEST_CHECK(s.m_RenderPasses == 1 && s.m_CopyPasses == 1);
    // Colour: cleared (no load), stored. Depth: cleared, never read later, so it stays in tile memory: no traffic.
    TEST_CHECK(s.m_AttachmentBytes == RGBA8_BYTES);
    const FgGroup& group = graph.m_Groups[0];
    TEST_REQUIRE(group.m_Colors.size() == 1 && group.m_HasDepth);
    TEST_CHECK(group.m_Colors[0].m_Load == FgLoadOp::CLEAR && group.m_Colors[0].m_Store == FgStoreOp::STORE);
    TEST_CHECK(group.m_Depth.m_Load == FgLoadOp::CLEAR && group.m_Depth.m_Store == FgStoreOp::DONT_CARE);
    TEST_CHECK(group.m_Width == W && group.m_Height == H);
    TEST_CHECK(s.m_TransientTextures == 1 && s.m_PoolSlotsUsed == 1);
}

TEST_CASE(UnusedPassesAndTheirProducersAreCulled)
{
    FrameGraph graph;
    FgPool pool;
    FgReset(graph);
    const FgTexture target = FgImport(graph, Desc("Target"), false, 0);
    FgMarkOutput(graph, target);
    FgTexture ao;
    FgTexture debug;
    FgAddPass
    (
        graph,
        "Depth",
        [&](FgPassBuilder& b)
        {
            FgWriteColor(b, FgCreate(b, Desc("DepthColour")), { .m_HasClear = true });
        },
        [](const FgPassContext&)
        {
        }
    );
    FgAddPass
    (
        graph,
        "Ssao",
        [&](FgPassBuilder& b)
        {
            ao = FgCreate(b, Desc("Ao"));
            FgWriteColor(b, ao, { .m_HasClear = true });
        },
        [](const FgPassContext&)
        {
        }
    );
    FgAddPass
    (
        graph,
        "DebugView",
        [&](FgPassBuilder& b)
        {
            FgSample(b, ao);
            debug = FgCreate(b, Desc("Debug"));
            FgWriteColor(b, debug, { .m_HasClear = true });
        },
        [](const FgPassContext&)
        {
        }
    );
    FgAddPass
    (
        graph,
        "Main",
        [&](FgPassBuilder& b)
        {
            FgWriteColor(b, target, { .m_HasClear = true });
        },
        [](const FgPassContext&)
        {
        }
    );
    TEST_REQUIRE(FgCompile(graph, pool));
    TEST_CHECK(graph.m_Stats.m_PassesDeclared == 4 && graph.m_Stats.m_PassesCulled == 3);  // only Main contributes
    TEST_CHECK
    (
        graph.m_Stats.m_RenderPasses == 1 && graph.m_Stats.m_TransientTextures == 0 &&
        graph.m_Stats.m_PoolSlotsUsed == 0
    );
}

TEST_CASE(AProducerOfAnOutputsInputSurvives)
{
    FrameGraph graph;
    FgPool pool;
    FgReset(graph);
    const FgTexture target = FgImport(graph, Desc("Target"), false, 0);
    FgMarkOutput(graph, target);
    FgTexture hdr;
    FgAddPass
    (
        graph,
        "Scene",
        [&](FgPassBuilder& b)
        {
            hdr = FgCreate(b, Desc("Hdr", FgFormat::RGBA16F));
            FgWriteColor(b, hdr, { .m_HasClear = true });
        },
        [](const FgPassContext&)
        {
        }
    );
    FgAddPass
    (
        graph,
        "Tonemap",
        [&](FgPassBuilder& b)
        {
            FgSample(b, hdr);
            FgWriteColor(b, target, {});
        },
        [](const FgPassContext&)
        {
        }
    );
    TEST_REQUIRE(FgCompile(graph, pool));
    TEST_CHECK(graph.m_Stats.m_PassesCulled == 0 && graph.m_Stats.m_RenderPasses == 2);
    // Scene: hdr cleared and stored (Tonemap samples it). Tonemap: target overwritten (no load), stored (output).
    TEST_CHECK(graph.m_Stats.m_AttachmentBytes == RGBA16F_BYTES + RGBA8_BYTES);
    TEST_CHECK(graph.m_Groups[0].m_Colors[0].m_Store == FgStoreOp::STORE);
    TEST_CHECK(graph.m_Groups[1].m_Colors[0].m_Load == FgLoadOp::DONT_CARE);
}

TEST_CASE(ReadBeforeWriteIsAnError)
{
    FrameGraph graph;
    FgPool pool;
    FgReset(graph);
    const FgTexture target = FgImport(graph, Desc("Target"), false, 0);
    FgMarkOutput(graph, target);
    FgTexture blur;
    // The reader is declared before the writer: declaration order is the timeline, so this reads nothing.
    FgAddPass
    (
        graph,
        "Compose",
        [&](FgPassBuilder& b)
        {
            blur = FgCreate(b, Desc("Blur"));
            FgWriteColor(b, target, {});
            FgSample(b, blur);
        },
        [](const FgPassContext&)
        {
        }
    );
    FgAddPass
    (
        graph,
        "Blur",
        [&](FgPassBuilder& b)
        {
            FgWriteColor(b, blur, { .m_HasClear = true });
        },
        [](const FgPassContext&)
        {
        }
    );
    TEST_CHECK(!FgCompile(graph, pool));
    const FgDiagnostic* d = Find(graph, FgDiagnostic::Code::READ_BEFORE_WRITE);
    TEST_REQUIRE(d != nullptr);
    TEST_CHECK(d->m_Pass == "Compose" && d->m_Texture == "Blur");
    TEST_CHECK(graph.m_Stats.m_Errors >= 1);
}

TEST_CASE(LoadingATextureNobodyWroteIsAnError)
{
    FrameGraph graph;
    FgPool pool;
    FgReset(graph);
    const FgTexture target = FgImport(graph, Desc("Target"), false, 0);  // no content before the frame
    FgMarkOutput(graph, target);
    FgAddPass
    (
        graph,
        "Overlay",
        [&](FgPassBuilder& b)
        {
            FgWriteColor(b, target, { .m_LoadPrevious = true });
        },
        [](const FgPassContext&)
        {
        }
    );
    TEST_CHECK(!FgCompile(graph, pool));
    TEST_CHECK(Find(graph, FgDiagnostic::Code::READ_BEFORE_WRITE) != nullptr);

    FgReset(graph);
    const FgTexture persistent = FgImport(graph, Desc("Target"), true, 0);  // a persistent target that keeps its pixels
    FgMarkOutput(graph, persistent);
    FgAddPass
    (
        graph,
        "Overlay",
        [&](FgPassBuilder& b)
        {
            FgWriteColor(b, persistent, { .m_LoadPrevious = true });
        },
        [](const FgPassContext&)
        {
        }
    );
    TEST_CHECK(FgCompile(graph, pool));
    TEST_CHECK(graph.m_Groups[0].m_Colors[0].m_Load == FgLoadOp::LOAD);
    TEST_CHECK(graph.m_Stats.m_AttachmentBytes == 2 * RGBA8_BYTES);  // loaded and stored
}

TEST_CASE(SamplingWhatThePassWritesIsAFeedbackLoop)
{
    FrameGraph graph;
    FgPool pool;
    FgReset(graph);
    const FgTexture target = FgImport(graph, Desc("Target"), true, 0);
    FgMarkOutput(graph, target);
    FgAddPass
    (
        graph,
        "Smear",
        [&](FgPassBuilder& b)
        {
            FgSample(b, target);
            FgWriteColor(b, target, {});
        },
        [](const FgPassContext&)
        {
        }
    );
    TEST_CHECK(!FgCompile(graph, pool));
    TEST_CHECK(Find(graph, FgDiagnostic::Code::FEEDBACK_LOOP) != nullptr);
}

TEST_CASE(AdjacentPassesWithTheSameAttachmentsMerge)
{
    const auto build = [](FrameGraph& graph, bool secondClears, bool secondSamples)
    {
        FgReset(graph);
        const FgTexture target = FgImport(graph, Desc("Target"), false, 0);
        FgMarkOutput(graph, target);
        FgTexture depth;
        FgAddPass
        (
            graph,
            "Opaque",
            [&](FgPassBuilder& b)
            {
                FgWriteColor(b, target, { .m_HasClear = true });
                depth = FgCreate(b, Desc("Depth", FgFormat::D32F));
                FgWriteDepth(b, depth, { .m_HasClear = true });
            },
            [](const FgPassContext&)
            {
            }
        );
        FgAddPass
        (
            graph,
            "Overlay",
            [&](FgPassBuilder& b)
            {
                FgWriteColor(b, target, { .m_LoadPrevious = !secondClears, .m_HasClear = secondClears });
                FgWriteDepth(b, depth, { .m_LoadPrevious = true });
                if (secondSamples)
                {
                    FgSample(b, target);
                }
            },
            [](const FgPassContext&)
            {
            }
        );
    };
    FrameGraph graph;
    FgPool pool;
    build(graph, false, false);
    TEST_REQUIRE(FgCompile(graph, pool));
    TEST_CHECK(graph.m_Stats.m_RenderPasses == 1 && graph.m_Stats.m_PassesMerged == 1);
    TEST_CHECK(graph.m_Groups[0].m_Passes.size() == 2);
    // One render pass: the colour is cleared once and stored once, the depth never leaves tile memory.
    TEST_CHECK(graph.m_Stats.m_AttachmentBytes == RGBA8_BYTES);

    build(graph, true, false);  // the second pass clears: it cannot continue the first one
    TEST_REQUIRE(FgCompile(graph, pool));
    TEST_CHECK(graph.m_Stats.m_RenderPasses == 2 && graph.m_Stats.m_PassesMerged == 0);

    build(graph, false, true);  // the second pass samples the attachment: the first must be finished and stored
    TEST_CHECK(!FgCompile(graph, pool));  // sampling and writing one texture is a feedback loop
    TEST_CHECK(Find(graph, FgDiagnostic::Code::FEEDBACK_LOOP) != nullptr);
}

TEST_CASE(TransientsWithDisjointLifetimesShareAPoolSlot)
{
    FrameGraph graph;
    FgPool pool;
    FgReset(graph);
    const FgTexture target = FgImport(graph, Desc("Target"), false, 0);
    FgMarkOutput(graph, target);
    FgTexture a;
    FgTexture b;
    FgTexture c;
    FgAddPass
    (
        graph,
        "P1",
        [&](FgPassBuilder& p)
        {
            a = FgCreate(p, Desc("A"));
            FgWriteColor(p, a, { .m_HasClear = true });
        },
        [](const FgPassContext&)
        {
        }
    );
    FgAddPass
    (
        graph,
        "P2",
        [&](FgPassBuilder& p)
        {
            FgSample(p, a);
            b = FgCreate(p, Desc("B"));
            FgWriteColor(p, b, { .m_HasClear = true });
        },
        [](const FgPassContext&)
        {
        }
    );
    FgAddPass
    (
        graph,
        "P3",
        [&](FgPassBuilder& p)
        {
            FgSample(p, b);
            c = FgCreate(p, Desc("C"));
            FgWriteColor(p, c, { .m_HasClear = true });
        },
        [](const FgPassContext&)
        {
        }
    );
    FgAddPass
    (
        graph,
        "P4",
        [&](FgPassBuilder& p)
        {
            FgSample(p, c);
            FgWriteColor(p, target, {});
        },
        [](const FgPassContext&)
        {
        }
    );
    TEST_REQUIRE(FgCompile(graph, pool));
    TEST_CHECK(graph.m_Stats.m_TransientTextures == 3);
    TEST_CHECK(graph.m_Stats.m_PoolSlotsUsed == 2);  // A and C never live at the same time
    TEST_CHECK(graph.m_Stats.m_PoolBytesUsed == 2 * RGBA8_BYTES && graph.m_Stats.m_TransientBytes == 3 * RGBA8_BYTES);
    TEST_CHECK(graph.m_Textures[a.m_Index].m_Slot == graph.m_Textures[c.m_Index].m_Slot);
    TEST_CHECK(graph.m_Textures[a.m_Index].m_Slot != graph.m_Textures[b.m_Index].m_Slot);
}

TEST_CASE(DifferentFormatsOrSizesDoNotShareASlot)
{
    FrameGraph graph;
    FgPool pool;
    FgReset(graph);
    const FgTexture target = FgImport(graph, Desc("Target"), false, 0);
    FgMarkOutput(graph, target);
    FgTexture a;
    FgTexture b;
    FgAddPass
    (
        graph,
        "P1",
        [&](FgPassBuilder& p)
        {
            a = FgCreate(p, Desc("A"));
            FgWriteColor(p, a, { .m_HasClear = true });
        },
        [](const FgPassContext&)
        {
        }
    );
    FgAddPass
    (
        graph,
        "P2",
        [&](FgPassBuilder& p)
        {
            FgSample(p, a);
            b = FgCreate(p, Desc("B", FgFormat::RGBA16F));
            FgWriteColor(p, b, { .m_HasClear = true });
        },
        [](const FgPassContext&)
        {
        }
    );
    FgAddPass
    (
        graph,
        "P3",
        [&](FgPassBuilder& p)
        {
            FgSample(p, b);
            FgWriteColor(p, target, {});
        },
        [](const FgPassContext&)
        {
        }
    );
    TEST_REQUIRE(FgCompile(graph, pool));
    TEST_CHECK(graph.m_Stats.m_PoolSlotsUsed == 2);
}

TEST_CASE(ThePoolPersistsAcrossFramesAndTrimsIdleSlots)
{
    FrameGraph graph;
    FgPool pool;
    BuildPreview(graph, false);
    TEST_REQUIRE(FgCompile(graph, pool));
    TEST_CHECK(pool.m_Slots.size() == 1);
    for (int frame = 0; frame < 5; ++frame)
    {
        BuildPreview(graph, false);
        TEST_REQUIRE(FgCompile(graph, pool));
        TEST_CHECK
        (
            pool.m_Slots.size() == 1 && graph.m_Textures[1].m_Slot == 0
        );  // the same slot every frame: no growth
    }
    // A frame without the depth (its pass culled) leaves the slot idle; it is released after FG_POOL_IDLE_FRAMES.
    for (u32 frame = 0; frame <= FG_POOL_IDLE_FRAMES + 1; ++frame)
    {
        FgReset(graph);
        const FgTexture target = FgImport(graph, Desc("Preview"), false, 0);
        FgMarkOutput(graph, target);
        FgAddPass
        (
            graph,
            "Clear",
            [&](FgPassBuilder& b)
            {
                FgWriteColor(b, target, { .m_HasClear = true });
            },
            [](const FgPassContext&)
            {
            }
        );
        TEST_REQUIRE(FgCompile(graph, pool));
    }
    const std::vector<u32> released = FgTrimPool(pool);
    TEST_REQUIRE(released.size() == 1);
    TEST_CHECK(released[0] == 0 && !pool.m_Slots[0].m_Alive);
    // A new transient takes over the released slot instead of growing the pool.
    BuildPreview(graph, false);
    TEST_REQUIRE(FgCompile(graph, pool));
    TEST_CHECK(pool.m_Slots.size() == 1 && pool.m_Slots[0].m_Alive);
}

TEST_CASE(TheDebugViewListsPassesResourcesAndLifetimes)
{
    FrameGraph graph;
    FgPool pool;
    FgReset(graph);
    const FgTexture target = FgImport(graph, Desc("Target"), false, 0);
    FgMarkOutput(graph, target);
    FgTexture a;
    FgTexture b;
    FgTexture c;
    FgAddPass
    (
        graph,
        "P1",
        [&](FgPassBuilder& p)
        {
            a = FgCreate(p, Desc("A"));
            FgWriteColor(p, a, { .m_HasClear = true });
        },
        [](const FgPassContext&)
        {
        }
    );
    FgAddPass
    (
        graph,
        "P2",
        [&](FgPassBuilder& p)
        {
            FgSample(p, a);
            b = FgCreate(p, Desc("B"));
            FgWriteColor(p, b, { .m_HasClear = true });
        },
        [](const FgPassContext&)
        {
        }
    );
    FgAddPass
    (
        graph,
        "P3",
        [&](FgPassBuilder& p)
        {
            FgSample(p, b);
            c = FgCreate(p, Desc("C"));
            FgWriteColor(p, c, { .m_HasClear = true });
        },
        [](const FgPassContext&)
        {
        }
    );
    FgAddPass
    (
        graph,
        "P4",
        [&](FgPassBuilder& p)
        {
            FgSample(p, c);
            FgWriteColor(p, target, {});
        },
        [](const FgPassContext&)
        {
        }
    );
    FgAddPass
    (
        graph,
        "Unused",
        [&](FgPassBuilder& p)
        {
            FgWriteColor(p, FgCreate(p, Desc("Nothing")), { .m_HasClear = true });
        },
        [](const FgPassContext&)
        {
        }
    );
    TEST_REQUIRE(FgCompile(graph, pool));
    const FgDebugView view = FgBuildDebugView(graph);
    TEST_REQUIRE(view.m_Passes.size() == 5 && view.m_Resources.size() == 5 && view.m_Groups.size() == 4);
    TEST_CHECK(view.m_Passes[4].m_Name == "Unused" && view.m_Passes[4].m_Culled);
    TEST_CHECK
    (
        view.m_Passes[1].m_Reads.size() == 1 && view.m_Passes[1].m_Reads[0] == "A" &&
        view.m_Passes[1].m_Writes[0] == "B"
    );
    const FgDebugResource& ra = view.m_Resources[1];
    TEST_CHECK(ra.m_Name == "A" && ra.m_FirstGroup == 0 && ra.m_LastGroup == 1 && !ra.m_Imported);
    TEST_REQUIRE(ra.m_SharesSlotWith.size() == 1);
    TEST_CHECK(ra.m_SharesSlotWith[0] == "C");
    TEST_CHECK(view.m_Resources[0].m_Imported && view.m_Resources[0].m_Output);
    TEST_CHECK(view.m_Resources[4].m_FirstGroup == -1);  // "Nothing": its only user was culled
    const std::string text = FgDescribe(graph);
    TEST_CHECK(text.find("Unused") != std::string::npos && text.find("CULLED") != std::string::npos);
    TEST_CHECK(text.find("shares with C") != std::string::npos);
    TEST_CHECK(text.find("1 culled") != std::string::npos);
}
