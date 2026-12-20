// Source/Render/Tests/FrameGraphExecutorTests.cpp
// Host-free tests of the frame graph executor's plan walk: they need no GPU because every texture is imported (no pool slot
// is created) and no pass opens a render pass, so ExecuteFrameGraph never calls the device.
//   - every readback pass runs its callback, at its place in the plan, and every readback texture is reported in order
//     (before, the executor skipped COPY callbacks and kept only the last readback).

#include <vector>

#include "doctest/doctest.h"

#include "Render/Device.h"
#include "Render/FrameGraph/FrameGraphExecutor.h"

namespace rg = render;

namespace
{
	constexpr u32 TEXTURE_SIZE = 16;
	// Arbitrary handles of imported textures; never resolved by a device in this test.
	constexpr rg::TextureHandle FIRST_HANDLE = { .m_Index = 3, .m_Generation = 1 };
	constexpr rg::TextureHandle SECOND_HANDLE = { .m_Index = 5, .m_Generation = 1 };

	rg::FrameGraphTextureDesc MakeTextureDesc(const char* name)
	{
		return
		{
			.m_DebugName = name,
			.m_Width = TEXTURE_SIZE,
			.m_Height = TEXTURE_SIZE,
			.m_Format = rg::TextureFormat::RGBA8,
		};
	}

	// A compute pass that writes `texture` as a storage image and records nothing (no device call).
	void AddWritePass(rg::FrameGraph& graph, const char* name, rg::FrameGraphTexture texture, std::vector<u32>& order, u32 id)
	{
		rg::AddPass
		(
			graph,
			name,
			[texture](rg::FrameGraphPassBuilder& builder)
			{
				rg::SetPassType(builder, rg::FrameGraphPassType::COMPUTE);
				rg::WriteStorageTexture(builder, texture);
			},
			[&order, id](const rg::FrameGraphPassContext&)
			{
				order.push_back(id);
			}
		);
	}

	void AddReadbackPass(
		rg::FrameGraph& graph,
		const char* name,
		rg::FrameGraphTexture texture,
		std::vector<u32>& order,
		u32 id
	)
	{
		rg::AddPass
		(
			graph,
			name,
			[texture](rg::FrameGraphPassBuilder& builder)
			{
				rg::ReadbackTexture(builder, texture);
			},
			[&order, id](const rg::FrameGraphPassContext&)
			{
				order.push_back(id);
			}
		);
	}
} // namespace

TEST_CASE("EveryReadbackPassRunsItsCallbackAndIsReported")
{
	rg::FrameGraph graph;
	rg::FrameGraphPool pool;
	rg::FrameGraphGPUPool gpuPool;
	rg::Device device; // no backend: the walk below must not reach it
	rg::ResetFrameGraph(graph);
	const rg::FrameGraphTexture first =
		rg::ImportTexture(graph, MakeTextureDesc("First"), false, rg::PackTextureHandle(FIRST_HANDLE));

	const rg::FrameGraphTexture second =
		rg::ImportTexture(graph, MakeTextureDesc("Second"), false, rg::PackTextureHandle(SECOND_HANDLE));

	constexpr u32 WRITE_FIRST = 1;
	constexpr u32 READ_FIRST = 2;
	constexpr u32 WRITE_SECOND = 3;
	constexpr u32 READ_SECOND = 4;
	std::vector<u32> order;
	AddWritePass(graph, "WriteFirst", first, order, WRITE_FIRST);
	AddReadbackPass(graph, "ReadFirst", first, order, READ_FIRST);
	AddWritePass(graph, "WriteSecond", second, order, WRITE_SECOND);
	AddReadbackPass(graph, "ReadSecond", second, order, READ_SECOND);
	REQUIRE(rg::CompileFrameGraph(graph, pool));
	REQUIRE(graph.m_Stats.m_CopyPassCount == 2);
	const rg::FrameGraphExecuteResult result = rg::ExecuteFrameGraph(graph, pool, gpuPool, device, rg::RenderContext{});

	CHECK(result.m_Ok);
	CHECK((order == std::vector<u32>{ WRITE_FIRST, READ_FIRST, WRITE_SECOND, READ_SECOND }));
	REQUIRE(result.m_ReadbackTextures.size() == 2);
	CHECK((result.m_ReadbackTextures[0] == FIRST_HANDLE &&
		result.m_ReadbackTextures[1] == SECOND_HANDLE));

	// what EndFrame copies: the last one, as before
	CHECK(result.m_ReadbackTexture == SECOND_HANDLE);
}

TEST_CASE("BufferReadbackWithoutADestinationIsNotQueued")
{
	rg::Device device; // no backend: queueing a readback only looks the buffer up
	constexpr u32 BUFFER_BYTES = 16;
	device.m_Buffers = core::CreateHandlePool<rg::BufferResource>(1, core::HeapAllocator());
	const rg::BufferHandle buffer = core::AllocateHandle(device.m_Buffers, rg::BufferResource{ .m_Size = BUFFER_BYTES });

	REQUIRE_FALSE(core::IsNullHandle(buffer));
	rg::QueueBufferReadback(device, buffer, BUFFER_BYTES, nullptr);
	CHECK(device.m_BufferReadbacks.empty()); // nothing for EndFrame to write through
	std::vector<u8> bytes;
	rg::QueueBufferReadback(device, buffer, BUFFER_BYTES, &bytes);
	CHECK(device.m_BufferReadbacks.size() == 1); // the same request with a destination is accepted
	core::DestroyHandlePool(device.m_Buffers);
}

// A pool slot is a compute storage texture only when the graph declared it so, and never when it is transient (lazily
// allocated memory allows attachment usage only) or multisampled. The device texture is described here without a device.
TEST_CASE("ATransientOrMultisampledSlotIsNeverAComputeStorageTexture")
{
	rg::FrameGraphTextureDesc writable = MakeTextureDesc("Writable");
	writable.m_Format = rg::TextureFormat::R32F;
	writable.m_IsComputeWritable = true;

	const rg::TextureDesc stored = rg::MakeSlotTextureDesc("Stored", writable, false);
	CHECK(stored.m_IsComputeWritable);
	CHECK(!stored.m_IsTransient);

	// a transient slot gets attachment usage only
	const rg::TextureDesc transient = rg::MakeSlotTextureDesc("Transient", writable, true);
	CHECK(!transient.m_IsComputeWritable);
	CHECK(transient.m_IsTransient);

	rg::FrameGraphTextureDesc multisampled = writable;
	multisampled.m_SampleCount = 4;
	CHECK(!rg::MakeSlotTextureDesc("Multisampled", multisampled, false).m_IsComputeWritable);

	// undeclared stays undeclared, whatever the format
	rg::FrameGraphTextureDesc plain = MakeTextureDesc("Plain");
	plain.m_Format = rg::TextureFormat::R32F;
	CHECK(!rg::MakeSlotTextureDesc("Plain", plain, false).m_IsComputeWritable);
}
