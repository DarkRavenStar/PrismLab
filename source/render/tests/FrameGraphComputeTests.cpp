// source/render/tests/FrameGraphComputeTests.cpp
// Host-free tests of the frame graph's compute and transfer passes: buffers as graph resources, storage textures, culling of
// compute passes, read-before-write for buffers, and the derived barriers (read after write, write after read, write after write).
#include <string>

#include <render/framegraph/FrameGraph.h>
#include <test/TestFramework.h>

using namespace render;

namespace
{
constexpr u32 TEXTURE_WIDTH = 256;
constexpr u32 TEXTURE_HEIGHT = 128;
constexpr u64 BUFFER_BYTES = 64;

FrameGraphTextureDesc MakeTextureDesc(const char* name, FrameGraphTextureFormat format = FrameGraphTextureFormat::RGBA8)
{
    return { .m_DebugName = name, .m_Width = TEXTURE_WIDTH, .m_Height = TEXTURE_HEIGHT, .m_Format = format };
}

void Nothing(const FrameGraphPassContext&)
{
}

bool HasBarrier(const FrameGraph& graph, bool isBuffer, const char* name, u32 from, u32 to, FrameGraphHazard hazard)
{
    for (const FrameGraphBarrier& barrier : graph.m_Barriers)
    {
        const std::string& resourceName = barrier.m_IsBuffer ? graph.m_Buffers[barrier.m_Resource].m_NameStorage
                                                             : graph.m_Textures[barrier.m_Resource].m_NameStorage;
        if (barrier.m_IsBuffer == isBuffer && resourceName == name && barrier.m_FromCompiledPass == from &&
            barrier.m_ToCompiledPass == to && barrier.m_Hazard == hazard)
        {
            return true;
        }
    }
    return false;
}
}  // namespace

// The Hi-Z frame: a forward pass, a pyramid of two levels built by compute passes from its depth, a compute culling pass that
// reads the pyramid and writes draw arguments, and a second forward pass that loads what the first drew and reads the arguments.
TEST_CASE(HizFrameDerivesOrderBarriersAndAttachmentOps)
{
    FrameGraph graph;
    FrameGraphPool pool;
    ResetFrameGraph(graph);
    const FrameGraphTexture target = ImportTexture(graph, MakeTextureDesc("Preview"), false, 1);
    MarkOutput(graph, target);
    const FrameGraphBuffer arguments = ImportBuffer(graph, { .m_DebugName = "Args", .m_Size = BUFFER_BYTES }, false, 2);
    const FrameGraphBuffer history = ImportBuffer(graph, { .m_DebugName = "History", .m_Size = BUFFER_BYTES }, true, 3);
    FrameGraphTexture depth;
    FrameGraphTexture level0;
    FrameGraphTexture level1;
    AddPass
    (
        graph,
        "Forward1",
        [&](FrameGraphPassBuilder& builder)
        {
            WriteColorAttachment(builder, target, { .m_HasClear = true });
            depth = CreateTransientTexture(builder, MakeTextureDesc("Depth", FrameGraphTextureFormat::D32F));
            WriteDepthAttachment(builder, depth, { .m_HasClear = true });
        },
        Nothing
    );
    AddPass
    (
        graph,
        "HizLevel0",
        [&](FrameGraphPassBuilder& builder)
        {
            SetPassType(builder, FrameGraphPassType::COMPUTE);
            SampleTexture(builder, depth);
            level0 = CreateTransientTexture(builder, MakeTextureDesc("Level0", FrameGraphTextureFormat::R32F));
            WriteStorageTexture(builder, level0);
        },
        Nothing
    );
    AddPass
    (
        graph,
        "HizLevel1",
        [&](FrameGraphPassBuilder& builder)
        {
            SetPassType(builder, FrameGraphPassType::COMPUTE);
            SampleTexture(builder, level0);
            level1 = CreateTransientTexture(builder, MakeTextureDesc("Level1", FrameGraphTextureFormat::R32F));
            WriteStorageTexture(builder, level1);
        },
        Nothing
    );
    AddPass
    (
        graph,
        "Cull2",
        [&](FrameGraphPassBuilder& builder)
        {
            SetPassType(builder, FrameGraphPassType::COMPUTE);
            ReadBuffer(builder, history);
            SampleTexture(builder, level1);
            WriteBuffer(builder, arguments);
        },
        Nothing
    );
    AddPass
    (
        graph,
        "Forward2",
        [&](FrameGraphPassBuilder& builder)
        {
            WriteColorAttachment(builder, target, { .m_KeepsContents = true });
            WriteDepthAttachment(builder, depth, { .m_KeepsContents = true });
            ReadBuffer(builder, arguments);
        },
        Nothing
    );
    TEST_REQUIRE(CompileFrameGraph(graph, pool));
    const FrameGraphStats& stats = graph.m_Stats;
    TEST_CHECK(stats.m_DeclaredPassCount == 5 && stats.m_CulledPassCount == 0);
    TEST_CHECK(stats.m_RenderPassCount == 2 && stats.m_ComputePassCount == 3 && stats.m_MergedPassCount == 0);
    TEST_REQUIRE(graph.m_CompiledPasses.size() == 5);
    TEST_CHECK(graph.m_CompiledPasses[1].m_Type == FrameGraphPassType::COMPUTE);
    // Depth: the first pass stores it (the pyramid reads it), the second one loads it.
    TEST_CHECK(graph.m_CompiledPasses[0].m_DepthAttachment.m_StoreOp == FrameGraphStoreOp::STORE);
    TEST_CHECK(graph.m_CompiledPasses[4].m_DepthAttachment.m_LoadOp == FrameGraphLoadOp::LOAD);
    TEST_CHECK(graph.m_CompiledPasses[4].m_ColorAttachments[0].m_LoadOp == FrameGraphLoadOp::LOAD);
    // What the order owes: read after write along the chain, and the draw arguments from the culling pass to the draw.
    TEST_CHECK(HasBarrier(graph, false, "Depth", 0, 1, FrameGraphHazard::READ_AFTER_WRITE));
    TEST_CHECK(HasBarrier(graph, false, "Level0", 1, 2, FrameGraphHazard::READ_AFTER_WRITE));
    TEST_CHECK(HasBarrier(graph, false, "Level1", 2, 3, FrameGraphHazard::READ_AFTER_WRITE));
    TEST_CHECK(HasBarrier(graph, true, "Args", 3, 4, FrameGraphHazard::READ_AFTER_WRITE));
    TEST_CHECK(HasBarrier(graph, false, "Preview", 0, 4, FrameGraphHazard::READ_AFTER_WRITE));
    TEST_CHECK(stats.m_BarrierCount == graph.m_Barriers.size() && stats.m_BufferCount == 2);
    const std::string text = DescribeFrameGraph(graph);
    TEST_CHECK(text.find("compute") != std::string::npos && text.find("barrier") != std::string::npos);
    const FrameGraphDebugView view = BuildDebugView(graph);
    TEST_CHECK(view.m_Passes[1].m_Type == FrameGraphPassType::COMPUTE && view.m_Buffers.size() == 2);
}

TEST_CASE(ComputePassesAreCulledUnlessTheyWriteSomethingThatLives)
{
    FrameGraph graph;
    FrameGraphPool pool;
    ResetFrameGraph(graph);
    const FrameGraphTexture target = ImportTexture(graph, MakeTextureDesc("Target"), false, 0);
    MarkOutput(graph, target);
    const FrameGraphBuffer table = ImportBuffer(graph, { .m_DebugName = "Table", .m_Size = BUFFER_BYTES }, true, 5);
    AddPass
    (
        graph,
        "Scratch",
        [&](FrameGraphPassBuilder& builder)
        {
            SetPassType(builder, FrameGraphPassType::COMPUTE);
            const FrameGraphTexture unused =
                CreateTransientTexture(builder, MakeTextureDesc("Unused", FrameGraphTextureFormat::R32F));
            WriteStorageTexture(builder, unused);
        },
        Nothing
    );
    AddPass
    (
        graph,
        "Update",
        [&](FrameGraphPassBuilder& builder)
        {
            SetPassType(builder, FrameGraphPassType::COMPUTE);
            WriteBuffer(builder, table);
        },
        Nothing
    );
    AddPass
    (
        graph,
        "Draw",
        [&](FrameGraphPassBuilder& builder)
        {
            WriteColorAttachment(builder, target, { .m_HasClear = true });
        },
        Nothing
    );
    TEST_REQUIRE(CompileFrameGraph(graph, pool));
    TEST_CHECK(graph.m_Passes[0].m_IsCulled);  // a storage texture nobody reads
    TEST_CHECK(!graph.m_Passes[1].m_IsCulled);  // an imported buffer outlives the frame
    TEST_CHECK(graph.m_Stats.m_ComputePassCount == 1 && graph.m_Stats.m_CulledPassCount == 1);
}

TEST_CASE(BufferReadBeforeWriteIsAnErrorUnlessItHasContent)
{
    FrameGraph graph;
    FrameGraphPool pool;
    ResetFrameGraph(graph);
    const FrameGraphBuffer empty = ImportBuffer(graph, { .m_DebugName = "Empty", .m_Size = BUFFER_BYTES }, false, 1);
    const FrameGraphBuffer filled = ImportBuffer(graph, { .m_DebugName = "Filled", .m_Size = BUFFER_BYTES }, true, 2);
    const FrameGraphBuffer out = ImportBuffer(graph, { .m_DebugName = "Out", .m_Size = BUFFER_BYTES }, false, 3);
    AddPass
    (
        graph,
        "Reader",
        [&](FrameGraphPassBuilder& builder)
        {
            SetPassType(builder, FrameGraphPassType::COMPUTE);
            ReadBuffer(builder, empty);
            ReadBuffer(builder, filled);
            WriteBuffer(builder, out);
        },
        Nothing
    );
    TEST_CHECK(!CompileFrameGraph(graph, pool));
    TEST_REQUIRE(graph.m_Diagnostics.size() == 1);
    TEST_CHECK(graph.m_Diagnostics[0].m_Code == FrameGraphDiagnostic::Code::READ_BEFORE_WRITE);
    TEST_CHECK(graph.m_Diagnostics[0].m_Message.find("Empty") != std::string::npos);
}

TEST_CASE(ReadsBeforeAWriteOwnTheWriteAfterRead)
{
    FrameGraph graph;
    FrameGraphPool pool;
    ResetFrameGraph(graph);
    const FrameGraphBuffer history = ImportBuffer(graph, { .m_DebugName = "History", .m_Size = BUFFER_BYTES }, true, 1);
    for (const char* name : { "ReadsA", "ReadsB" })
    {
        AddPass
        (
            graph,
            name,
            [&](FrameGraphPassBuilder& builder)
            {
                SetPassType(builder, FrameGraphPassType::COMPUTE);
                ReadBuffer(builder, history);
                MarkSideEffect(builder);
            },
            Nothing
        );
    }
    AddPass
    (
        graph,
        "Writes",
        [&](FrameGraphPassBuilder& builder)
        {
            SetPassType(builder, FrameGraphPassType::COMPUTE);
            WriteBuffer(builder, history);
        },
        Nothing
    );
    TEST_REQUIRE(CompileFrameGraph(graph, pool));
    TEST_CHECK(HasBarrier(graph, true, "History", 0, 2, FrameGraphHazard::WRITE_AFTER_READ));
    TEST_CHECK(HasBarrier(graph, true, "History", 1, 2, FrameGraphHazard::WRITE_AFTER_READ));
    TEST_CHECK(graph.m_Barriers.size() == 2);
}

TEST_CASE(ASampledTextureThatTheSamePassStorageWritesIsAFeedbackLoop)
{
    FrameGraph graph;
    FrameGraphPool pool;
    ResetFrameGraph(graph);
    AddPass
    (
        graph,
        "Loop",
        [&](FrameGraphPassBuilder& builder)
        {
            SetPassType(builder, FrameGraphPassType::COMPUTE);
            MarkSideEffect(builder);
            const FrameGraphTexture level =
                CreateTransientTexture(builder, MakeTextureDesc("Level", FrameGraphTextureFormat::R32F));
            WriteStorageTexture(builder, level);
            SampleTexture(builder, level);
        },
        Nothing
    );
    TEST_CHECK(!CompileFrameGraph(graph, pool));
    bool hasFeedbackLoop = false;  // (the same sample is also a read before any earlier pass wrote the level)
    for (const FrameGraphDiagnostic& diagnostic : graph.m_Diagnostics)
    {
        hasFeedbackLoop |= diagnostic.m_Code == FrameGraphDiagnostic::Code::FEEDBACK_LOOP;
    }
    TEST_CHECK(hasFeedbackLoop);
}
