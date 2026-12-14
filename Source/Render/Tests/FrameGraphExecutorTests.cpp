// Source/Render/Tests/FrameGraphExecutorTests.cpp
// Host-free tests of the frame graph executor's plan walk: they need no GPU because every texture is imported (no pool slot
// is created) and no pass opens a render pass, so ExecuteFrameGraph never calls the device.
//   - every readback pass runs its callback, at its place in the plan, and every readback texture is reported in order
//     (before, the executor skipped COPY callbacks and kept only the last readback).
#include <vector>

#include "doctest/doctest.h"

#include "Render/Device.h"
#include "Render/FrameGraph/FrameGraphExecutor.h"

using namespace render;

namespace
{
	constexpr u32 TEXTURE_SIZE = 16;
	// Arbitrary handles of imported textures; never resolved by a device in this test.
	constexpr TextureHandle FIRST_HANDLE = { .m_Index = 3, .m_Generation = 1 };
	constexpr TextureHandle SECOND_HANDLE = { .m_Index = 5, .m_Generation = 1 };

	FrameGraphTextureDesc MakeTextureDesc(const char* name)
	{
		return
		{ .m_DebugName = name,
				 .m_Width = TEXTURE_SIZE,
				 .m_Height = TEXTURE_SIZE,
				 .m_Format = TextureFormat::RGBA8 };
	}

	// A compute pass that writes `texture` as a storage image and records nothing (no device call).
	void AddWritePass(
		FrameGraph& graph,
		const char* name,
		FrameGraphTexture texture,
		std::vector<u32>& order,
		u32 id
	)
	{
		AddPass
		(
			graph,
			name,
			[texture](FrameGraphPassBuilder& builder)
			{
				SetPassType(builder, FrameGraphPassType::COMPUTE);
				WriteStorageTexture(builder, texture);
			},
			[&order, id](const FrameGraphPassContext&)
			{
				order.push_back(id);
			}
		);
	}

	void AddReadbackPass(
		FrameGraph& graph,
		const char* name,
		FrameGraphTexture texture,
		std::vector<u32>& order,
		u32 id
	)
	{
		AddPass
		(
			graph,
			name,
			[texture](FrameGraphPassBuilder& builder)
			{
				ReadbackTexture(builder, texture);
			},
			[&order, id](const FrameGraphPassContext&)
			{
				order.push_back(id);
			}
		);
	}
} // namespace

TEST_CASE("EveryReadbackPassRunsItsCallbackAndIsReported")
{
	FrameGraph graph;
	FrameGraphPool pool;
	FrameGraphGPUPool gpuPool;
	Device device; // no backend: the walk below must not reach it
	ResetFrameGraph(graph);
	const FrameGraphTexture first =
		ImportTexture(graph, MakeTextureDesc("First"), false, PackTextureHandle(FIRST_HANDLE));

	const FrameGraphTexture second =
		ImportTexture(graph, MakeTextureDesc("Second"), false, PackTextureHandle(SECOND_HANDLE));

	constexpr u32 WRITE_FIRST = 1;
	constexpr u32 READ_FIRST = 2;
	constexpr u32 WRITE_SECOND = 3;
	constexpr u32 READ_SECOND = 4;
	std::vector<u32> order;
	AddWritePass(graph, "WriteFirst", first, order, WRITE_FIRST);
	AddReadbackPass(graph, "ReadFirst", first, order, READ_FIRST);
	AddWritePass(graph, "WriteSecond", second, order, WRITE_SECOND);
	AddReadbackPass(graph, "ReadSecond", second, order, READ_SECOND);
	REQUIRE(CompileFrameGraph(graph, pool));
	REQUIRE(graph.m_Stats.m_CopyPassCount == 2);
	const FrameGraphExecuteResult result =
		ExecuteFrameGraph(graph, pool, gpuPool, device, RenderContext{});

	CHECK(result.m_Ok);
	CHECK((order == std::vector<u32>{ WRITE_FIRST, READ_FIRST, WRITE_SECOND, READ_SECOND }));
	REQUIRE(result.m_ReadbackTextures.size() == 2);
	CHECK
	(
		(result.m_ReadbackTextures[0] == FIRST_HANDLE &&
		 result.m_ReadbackTextures[1] == SECOND_HANDLE)
	);

	// what EndFrame copies: the last one, as before
	CHECK(result.m_ReadbackTexture == SECOND_HANDLE);
}

TEST_CASE("BufferReadbackWithoutADestinationIsNotQueued")
{
	Device device; // no backend: queueing a readback only looks the buffer up
	constexpr u32 BUFFER_BYTES = 16;
	device.m_Buffers = core::CreateHandlePool<BufferResource>(1, core::HeapAllocator());
	const BufferHandle buffer =
		core::AllocateHandle(device.m_Buffers, BufferResource{ .m_Size = BUFFER_BYTES });

	REQUIRE_FALSE(core::IsNullHandle(buffer));
	QueueBufferReadback(device, buffer, BUFFER_BYTES, nullptr);
	CHECK(device.m_BufferReadbacks.empty()); // nothing for EndFrame to write through
	std::vector<u8> bytes;
	QueueBufferReadback(device, buffer, BUFFER_BYTES, &bytes);
	CHECK(device.m_BufferReadbacks.size() == 1); // the same request with a destination is accepted
	core::DestroyHandlePool(device.m_Buffers);
}
