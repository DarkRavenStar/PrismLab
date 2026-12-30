// Source/Render/FrameGraph/FrameGraph.cpp
// Frame graph: declaration and compile (cull, merge, ops, lifetimes, pool slots). The checks, the barriers, the shared memory
// and the report are in FrameGraphChecks.cpp, FrameGraphBarriers.cpp, FrameGraphAliasing.cpp and FrameGraphReport.cpp.

#include "FrameGraph.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <functional>
#include <span>
#include <utility>

#include "../RenderSystems.h"
#include "FrameGraphParts.h"

#include "Core/Array.h"
#include "Core/Assert.h"
#include "Jobs/JobSystem.h"
#include "Profile/Profile.h"

namespace render
{
	// ------------------------------------------------------------------------------------------------ declaring
	FrameGraphStorage::FrameGraphStorage(FrameGraphStorage&& other) noexcept
		: m_Arena(other.m_Arena)
		, m_Destructors(std::move(other.m_Destructors))
	{
		other.m_Arena = {};
		other.m_Destructors.clear();
	}

	FrameGraphStorage& FrameGraphStorage::operator=(FrameGraphStorage&& other) noexcept
	{
		if (this != &other)
		{
			this->~FrameGraphStorage();
			new (this) FrameGraphStorage(std::move(other));
		}

		return *this;
	}

	FrameGraphStorage::~FrameGraphStorage()
	{
		// reverse order of registration: a later object may refer to an earlier one
		for (size_t i = m_Destructors.size(); i > 0; --i)
		{
			m_Destructors[i - 1].m_Destroy(m_Destructors[i - 1].m_Object);
		}

		m_Destructors.clear();
		core::DestroyArena(m_Arena);
	}

	void* AllocateFrameGraphStorage(render::FrameGraph& graph, u64 size, u64 alignment, void (*destroy)(void* object))
	{
		FrameGraphStorage& storage = graph.m_Storage;

		if (storage.m_Arena.m_Base == nullptr)
		{
			storage.m_Arena = core::CreateVirtualArena(FRAME_GRAPH_STORAGE_RESERVE_BYTES);

			if (storage.m_Arena.m_Base == nullptr)
			{
				return nullptr;
			}
		}

		void* memory = core::AllocateFromArena(storage.m_Arena, size, alignment);

		if (memory != nullptr && destroy != nullptr)
		{
			storage.m_Destructors.push_back({ .m_Destroy = destroy, .m_Object = memory });
		}

		return memory;
	}

	// Every array is cleared, not freed: a steady frame declares into the capacity the last one left. The storage is rewound
	// after the destructors of the callables that need one have run.
	void ResetFrameGraph(render::FrameGraph& graph)
	{
		graph.m_Textures.clear();
		graph.m_Buffers.clear();
		graph.m_Passes.clear();
		graph.m_PassColorAttachments.clear();
		graph.m_PassSampledTextures.clear();
		graph.m_PassCreatedTextures.clear();
		graph.m_PassReadBuffers.clear();
		graph.m_PassWriteBuffers.clear();
		graph.m_PassStorageReadTextures.clear();
		graph.m_PassStorageWriteTextures.clear();
		graph.m_Barriers.clear();
		graph.m_Transitions.clear();
		graph.m_FirstExitTransition = 0;
		graph.m_Outputs.clear();
		graph.m_CompiledPasses.clear();
		graph.m_CompiledDeclaredPasses.clear();
		graph.m_CompiledColorAttachments.clear();
		graph.m_CompiledSampledTextures.clear();
		graph.m_Diagnostics.clear();
		graph.m_Stats = {};
		graph.m_IsCompiled = false;
		FrameGraphStorage& storage = graph.m_Storage;

		// reverse order of registration: a later object may refer to an earlier one
		for (size_t i = storage.m_Destructors.size(); i > 0; --i)
		{
			storage.m_Destructors[i - 1].m_Destroy(storage.m_Destructors[i - 1].m_Object);
		}

		storage.m_Destructors.clear();
		core::ResetArena(storage.m_Arena);
	}

} // namespace render

namespace
{
	// A copy of `name` in the graph's storage ("" for null, or when the storage is full).
	const char* CopyName(render::FrameGraph& graph, const char* name)
	{
		if (name == nullptr || name[0] == 0)
		{
			return "";
		}

		const u64 length = std::strlen(name);
		char* copy = static_cast<char*>(AllocateFrameGraphStorage(graph, length + 1, 1, nullptr));

		if (copy == nullptr)
		{
			return "";
		}

		std::memcpy(copy, name, length + 1);

		return copy;
	}

	render::FrameGraphTexture AddTexture
	(
		render::FrameGraph& graph,
		const render::FrameGraphTextureDesc& desc,
		bool isImported,
		bool hasContent,
		u64 userData
	)
	{
		render::FrameGraphTextureRecord record;
		record.m_Desc = desc;
		record.m_Desc.m_DebugName = CopyName(graph, desc.m_DebugName);
		record.m_IsImported = isImported;
		record.m_HasContent = hasContent;
		record.m_ExternalHandle = userData;
		graph.m_Textures.push_back(record);

		return { static_cast<u32>(graph.m_Textures.size() - 1) };
	}

	// Whether the builder's pass is the newest one and may still declare. An older builder used after the next BeginPass
	// declares nothing: the pass is marked instead, in every build type, so that compile reports it.
	bool IsOpenForDeclaration(const render::FrameGraphPassBuilder& builder)
	{
		if (builder.m_PassIndex + 1 != builder.m_Graph->m_Passes.size())
		{
			builder.m_Graph->m_Passes[builder.m_PassIndex].m_HasLateDeclaration = true;

			return false;
		}

		return true;
	}

	// Appends one row to `rows` for the newest pass's range `range`. Only the newest pass may declare: its rows must stay
	// contiguous (an older builder used after the next BeginPass would interleave them). Such a row is dropped and the
	// pass is marked, in every build type, so that compile reports it.
	template <typename Row>
	void AppendPassRow
	(
		const render::FrameGraphPassBuilder& builder,
		std::vector<Row>& rows,
		render::FrameGraphRange& range,
		const Row& row
	)
	{
		if (!IsOpenForDeclaration(builder))
		{
			return;
		}

		if (range.m_Count == 0)
		{
			range.m_First = static_cast<u32>(rows.size());
		}

		CORE_ASSERT(range.m_First + range.m_Count == rows.size());
		rows.push_back(row);
		++range.m_Count;
	}

	// Appends one row to the newest compiled pass's range (compile builds the compiled passes in order, so only the newest grows).
	template <typename Row>
	void AppendCompiledRow(std::vector<Row>& rows, render::FrameGraphRange& range, const Row& row)
	{
		if (range.m_Count == 0)
		{
			range.m_First = static_cast<u32>(rows.size());
		}

		CORE_ASSERT(range.m_First + range.m_Count == rows.size());
		rows.push_back(row);
		++range.m_Count;
	}

	render::FrameGraphPassRecord& BuilderPass(const render::FrameGraphPassBuilder& builder)
	{
		return builder.m_Graph->m_Passes[builder.m_PassIndex];
	}

} // namespace

namespace render
{

	render::FrameGraphTexture ImportTexture
	(
		render::FrameGraph& graph,
		const render::FrameGraphTextureDesc& desc,
		bool hasContent,
		u64 userData
	)
	{
		return AddTexture(graph, desc, true, hasContent, userData);
	}

	render::FrameGraphBuffer ImportBuffer
	(
		render::FrameGraph& graph,
		const FrameGraphBufferDesc& desc,
		bool hasContent,
		u64 externalHandle
	)
	{
		render::FrameGraphBufferRecord record;
		record.m_Desc = desc;
		record.m_Desc.m_DebugName = CopyName(graph, desc.m_DebugName);
		record.m_HasContent = hasContent;
		record.m_ExternalHandle = externalHandle;
		graph.m_Buffers.push_back(record);

		return { static_cast<u32>(graph.m_Buffers.size() - 1) };
	}

	void MarkOutput(render::FrameGraph& graph, render::FrameGraphTexture texture)
	{
		graph.m_Outputs.push_back(texture);
	}

	render::FrameGraphPassBuilder BeginPass(render::FrameGraph& graph, const char* name)
	{
		render::FrameGraphPassRecord pass;
		pass.m_Name = CopyName(graph, name);
		graph.m_Passes.push_back(pass);

		return { .m_Graph = &graph, .m_PassIndex = static_cast<u32>(graph.m_Passes.size() - 1) };
	}

	void SetPassExecute(render::FrameGraphPassBuilder& builder, FrameGraphExecuteFunction execute, void* userData)
	{
		render::FrameGraphPassRecord& pass = BuilderPass(builder);
		pass.m_Execute = execute;
		pass.m_ExecuteData = userData;
	}

	void SetPassPrepare(render::FrameGraphPassBuilder& builder, FrameGraphPrepareFunction prepare, void* userData)
	{
		render::FrameGraphPassRecord& pass = BuilderPass(builder);
		pass.m_Prepare = prepare;
		pass.m_PrepareData = userData;
	}

	// Runs the prepare function of each declared pass of `group` (a job with a job system); returns how many ran.
	static u32 RunGroupPrepares
	(
		const render::FrameGraph& graph,
		const render::FrameGraphCompiledPass& group,
		const RenderContext& context,
		jobs::Counter& counter
	)
	{
		u32 preparedCount = 0;

		for (const u32 passIndex : render::GetRows(graph.m_CompiledDeclaredPasses, group.m_DeclaredPasses))
		{
			const render::FrameGraphPassRecord* pass = &graph.m_Passes[passIndex];

			if (pass->m_Prepare == nullptr)
			{
				continue;
			}

			++preparedCount;

			if (context.m_Jobs == nullptr)
			{
				pass->m_Prepare(pass->m_PrepareData);
				continue;
			}

			// The job name is a literal: the profiler keeps the pointer, and pass names die with the frame's graph.
			jobs::Submit
			(
				*context.m_Jobs,
				"render::FrameGraphPrepare",
				&counter,
				[pass]()
				{
					pass->m_Prepare(pass->m_PrepareData);
				}
			);
		}

		return preparedCount;
	}

	u32 RunFrameGraphPrepares(const render::FrameGraph& graph, const RenderContext& context)
	{
		PROFILE_ZONE("render::RunFrameGraphPrepares");

		if (!graph.m_IsCompiled || graph.m_Stats.m_ErrorCount != 0)
		{
			return 0;
		}

		u32 preparedCount = 0;
		jobs::Counter counter;

		// The compiled passes hold exactly the passes that survived culling, so a culled pass is never looked at.
		for (const render::FrameGraphCompiledPass& group : graph.m_CompiledPasses)
		{
			preparedCount += RunGroupPrepares(graph, group, context, counter);
		}

		if (context.m_Jobs != nullptr)
		{
			jobs::Wait(*context.m_Jobs, counter);
		}

		return preparedCount;
	}

	render::FrameGraphTexture CreateTransientTexture
	(
		render::FrameGraphPassBuilder& builder,
		const render::FrameGraphTextureDesc& desc
	)
	{
		const render::FrameGraphTexture texture = AddTexture(*builder.m_Graph, desc, false, false, 0);
		AppendPassRow(builder, builder.m_Graph->m_PassCreatedTextures, BuilderPass(builder).m_CreatedTextures, texture);

		return texture;
	}

	void WriteColorAttachment
	(
		render::FrameGraphPassBuilder& builder,
		render::FrameGraphTexture texture,
		const render::FrameGraphAttachmentDesc& desc
	)
	{
		const render::FrameGraphAttachment attachment = { .m_Texture = texture, .m_Desc = desc };
		AppendPassRow(builder, builder.m_Graph->m_PassColorAttachments, BuilderPass(builder).m_ColorAttachments, attachment);
	}

	void WriteDepthAttachment
	(
		render::FrameGraphPassBuilder& builder,
		render::FrameGraphTexture texture,
		const render::FrameGraphAttachmentDesc& desc
	)
	{
		// a late declaration is dropped and reported, like the row declarations
		if (!IsOpenForDeclaration(builder))
		{
			return;
		}

		builder.m_Graph->m_Passes[builder.m_PassIndex].m_DepthAttachment =
		{
			.m_Texture = texture,
			.m_Desc = desc,
		};
	}

	void SampleTexture(render::FrameGraphPassBuilder& builder, render::FrameGraphTexture texture)
	{
		AppendPassRow(builder, builder.m_Graph->m_PassSampledTextures, BuilderPass(builder).m_SampledTextures, texture);
	}

	void ReadbackTexture(render::FrameGraphPassBuilder& builder, render::FrameGraphTexture texture)
	{
		// a late declaration is dropped and reported, like the row declarations
		if (!IsOpenForDeclaration(builder))
		{
			return;
		}

		render::FrameGraphPassRecord& pass = builder.m_Graph->m_Passes[builder.m_PassIndex];
		pass.m_Type = render::FrameGraphPassType::COPY;
		pass.m_ReadbackSource = texture;
		// the CPU wants the pixels: the pass and its producers are never culled
		pass.m_HasSideEffect = true;
	}

	void MarkSideEffect(render::FrameGraphPassBuilder& builder)
	{
		// a late declaration is dropped and reported, like the row declarations
		if (!IsOpenForDeclaration(builder))
		{
			return;
		}

		builder.m_Graph->m_Passes[builder.m_PassIndex].m_HasSideEffect = true;
	}

	void SetPassType(render::FrameGraphPassBuilder& builder, render::FrameGraphPassType type)
	{
		// a late declaration is dropped and reported, like the row declarations
		if (!IsOpenForDeclaration(builder))
		{
			return;
		}

		builder.m_Graph->m_Passes[builder.m_PassIndex].m_Type = type;
	}

	void ReadBuffer(render::FrameGraphPassBuilder& builder, render::FrameGraphBuffer buffer)
	{
		AppendPassRow(builder, builder.m_Graph->m_PassReadBuffers, BuilderPass(builder).m_ReadBuffers, buffer);
	}

	void WriteBuffer(render::FrameGraphPassBuilder& builder, render::FrameGraphBuffer buffer)
	{
		AppendPassRow(builder, builder.m_Graph->m_PassWriteBuffers, BuilderPass(builder).m_WriteBuffers, buffer);
	}

	void ReadStorageTexture(render::FrameGraphPassBuilder& builder, render::FrameGraphTexture texture)
	{
		AppendPassRow(builder, builder.m_Graph->m_PassStorageReadTextures, BuilderPass(builder).m_StorageReadTextures, texture);
	}

	void WriteStorageTexture(render::FrameGraphPassBuilder& builder, render::FrameGraphTexture texture)
	{
		AppendPassRow
		(
			builder,
			builder.m_Graph->m_PassStorageWriteTextures,
			BuilderPass(builder).m_StorageWriteTextures,
			texture
		);
	}

	// ------------------------------------------------------------------------------------------------ compiling

	// Error path only. `pass` and `texture` already live in the graph's storage (or are literals); the message is formatted and
	// copied there, so the row stays plain data.
	void AddDiagnostic
	(
		render::FrameGraph& graph,
		render::FrameGraphDiagnostic::Code code,
		const char* pass,
		const char* texture,
		const char* format,
		...
	)
	{
		constexpr size_t DIAGNOSTIC_MESSAGE_BYTES = 256; // longer messages are cut
		char message[DIAGNOSTIC_MESSAGE_BYTES];
		va_list arguments;
		va_start(arguments, format);
		std::vsnprintf(message, sizeof(message), format, arguments);
		va_end(arguments);
		graph.m_Diagnostics.push_back
		(
			{
				.m_Code = code,
				.m_PassName = pass,
				.m_TextureName = texture,
				.m_Message = CopyName(graph, message),
			}
		);
	}

	// Every compile failure ends the same way: one diagnostic, and the error count.
	void FailCompile(render::FrameGraph& graph, const char* message)
	{
		AddDiagnostic(graph, render::FrameGraphDiagnostic::Code::OUT_OF_MEMORY, "", "", "%s", message);
		graph.m_Stats.m_ErrorCount = static_cast<u32>(graph.m_Diagnostics.size());
	}
} // namespace render

namespace
{
	bool Contains(std::span<const render::FrameGraphTexture> list, render::FrameGraphTexture texture)
	{
		for (const render::FrameGraphTexture t : list)
		{
			if (SameTexture(t, texture))
			{
				return true;
			}
		}

		return false;
	}

	// Size, format, sample count and storage usage: what a pool slot's texture is made for (a multisampled texture never shares a
	// slot with a single-sample one of the same size; a compute-writable one never shares with a plain one).
	bool HaveSameSizeAndFormat(const render::FrameGraphTextureDesc& a, const render::FrameGraphTextureDesc& b)
	{
		return a.m_Width == b.m_Width &&
			a.m_Height == b.m_Height &&
			a.m_Format == b.m_Format &&
			a.m_SampleCount == b.m_SampleCount &&
			a.m_IsComputeWritable == b.m_IsComputeWritable;
	}

	// A total order over size, format and sample count (names do not take part), for the binary search of the free slot groups.
	bool IsOrderedBeforeBySizeAndFormat(const render::FrameGraphTextureDesc& a, const render::FrameGraphTextureDesc& b)
	{
		if (a.m_Width != b.m_Width)
		{
			return a.m_Width < b.m_Width;
		}

		if (a.m_Height != b.m_Height)
		{
			return a.m_Height < b.m_Height;
		}

		if (a.m_Format != b.m_Format)
		{
			return a.m_Format < b.m_Format;
		}

		if (a.m_SampleCount != b.m_SampleCount)
		{
			return a.m_SampleCount < b.m_SampleCount;
		}

		return a.m_IsComputeWritable < b.m_IsComputeWritable;
	}

	// ------------------------------------------------------------------------------------------------ free pool slots
	//
	// Compile gives each transient, in the order of first use, a pool slot:
	//   - The lowest-numbered free slot of its size and format, else the lowest-numbered released slot, else a new one.
	//   - First uses only move forward, so a slot that is free stays free until it is taken.
	//   - The free slots are kept in one min-heap per size and format.
	//   - The taken ones are in a heap ordered by the compiled pass they are busy until.
	//   - So no transient has to look through the whole pool.

	// The free slots of one size and format: a min-heap of slot indices (the lowest on top) in rows
	// [m_FirstRow, m_FirstRow + m_FreeCount) of FreeSlotLists::m_FreeRows.
	struct FreeSlotGroup
	{
		render::FrameGraphTextureDesc m_Desc; // size and format; the name is not used
		u32 m_FirstRow = 0;
		// the slots of this size and format the pool had plus the transients that may add one
		u32 m_RowCapacity = 0;
		u32 m_FreeCount = 0;
	};

	struct BusySlot
	{
		i32 m_BusyUntilCompiledPass = -1;
		u32 m_Slot = 0;
		u32 m_Group = 0;
	};

	// The temporaries of one compile's slot assignment, all in the frame allocator.
	struct FreeSlotLists
	{
		explicit FreeSlotLists(core::Allocator frame)
			: m_Groups(frame)
			, m_FreeRows(frame)
			, m_BusySlots(frame)
			, m_ReleasedSlots(frame)
		{
		}

		// ordered by IsOrderedBeforeBySizeAndFormat, one per pair a transient has
		core::Array<FreeSlotGroup> m_Groups;
		core::Array<u32> m_FreeRows; // the heaps of all groups
		core::Array<BusySlot> m_BusySlots; // a min-heap: the slot that is free first on top
		core::Array<u32> m_ReleasedSlots; // slots without a texture (TrimPool), ascending
		u32 m_NextReleasedSlot = 0;
	};

	bool IsFreeLater(const BusySlot& a, const BusySlot& b)
	{
		return a.m_BusyUntilCompiledPass > b.m_BusyUntilCompiledPass;
	}

	// The group of `desc`'s size and format, or the group count when no transient has them.
	u32 FindFreeSlotGroup(const FreeSlotLists& lists, const render::FrameGraphTextureDesc& desc)
	{
		const FreeSlotGroup* found = std::lower_bound
		(
			lists.m_Groups.begin(),
			lists.m_Groups.end(),
			desc,
			[](const FreeSlotGroup& group, const render::FrameGraphTextureDesc& wanted)
			{
				return IsOrderedBeforeBySizeAndFormat(group.m_Desc, wanted);
			}
		);

		if (found == lists.m_Groups.end())
		{
			return static_cast<u32>(lists.m_Groups.m_Count);
		}

		const bool isSameGroup = HaveSameSizeAndFormat(found->m_Desc, desc);

		if (!isSameGroup)
		{
			return static_cast<u32>(lists.m_Groups.m_Count);
		}

		return static_cast<u32>(found - lists.m_Groups.begin());
	}

	bool ReserveFreeSlotLists(FreeSlotLists& lists, size_t transientCount, size_t slotCount)
	{
		const bool hasGroups = core::Reserve(lists.m_Groups, transientCount);

		if (!hasGroups)
		{
			return false;
		}

		const bool hasBusySlots = core::Reserve(lists.m_BusySlots, transientCount);

		if (!hasBusySlots)
		{
			return false;
		}

		const bool hasReleasedSlots = core::Reserve(lists.m_ReleasedSlots, slotCount);

		return hasReleasedSlots;
	}

	// Whether the group written last (none while `groupCount` is 0) has the size and format of `group`, so the two add up.
	bool IsMergedIntoPreviousGroup(const FreeSlotLists& lists, u64 groupCount, const FreeSlotGroup& group)
	{
		if (groupCount == 0)
		{
			return false;
		}

		return HaveSameSizeAndFormat(lists.m_Groups[groupCount - 1].m_Desc, group.m_Desc);
	}

	// Sorts the pool as it enters the frame (every slot free) into the lists. False when the allocator is out of memory.
	bool BuildFreeSlotLists
	(
		const render::FrameGraph& graph,
		const render::FrameGraphPool& pool,
		std::span<const u32> transients,
		FreeSlotLists& lists,
		u64& operationCount
	)
	{
		const bool isReserved = ReserveFreeSlotLists(lists, transients.size(), pool.m_Slots.size());

		if (!isReserved)
		{
			return false;
		}

		for (const u32 transient : transients)
		{
			core::PushReserved(lists.m_Groups, { .m_Desc = graph.m_Textures[transient].m_Desc, .m_RowCapacity = 1 });
		}

		std::sort
		(
			lists.m_Groups.begin(),
			lists.m_Groups.end(),
			[](const FreeSlotGroup& a, const FreeSlotGroup& b)
			{
				return IsOrderedBeforeBySizeAndFormat(a.m_Desc, b.m_Desc);
			}
		);

		// One group per size and format: the equal rows are neighbours now and add up.
		u64 groupCount = 0;

		for (const FreeSlotGroup& group : lists.m_Groups)
		{
			const bool isMerged = IsMergedIntoPreviousGroup(lists, groupCount, group);

			if (isMerged)
			{
				lists.m_Groups[groupCount - 1].m_RowCapacity += group.m_RowCapacity;
				continue;
			}

			lists.m_Groups[groupCount] = group;
			++groupCount;
		}

		lists.m_Groups.m_Count = groupCount;
		const u32 slotCount = static_cast<u32>(pool.m_Slots.size());

		for (u32 s = 0; s < slotCount; ++s)
		{
			if (!pool.m_Slots[s].m_IsAlive)
			{
				core::PushReserved(lists.m_ReleasedSlots, s);
				continue;
			}

			const u32 group = FindFreeSlotGroup(lists, pool.m_Slots[s].m_Desc);

			if (group < lists.m_Groups.m_Count)
			{
				++lists.m_Groups[group].m_RowCapacity;
			}
		}

		u32 rowCount = 0;

		for (FreeSlotGroup& group : lists.m_Groups)
		{
			group.m_FirstRow = rowCount;
			rowCount += group.m_RowCapacity;
		}

		if (!core::SetCount(lists.m_FreeRows, rowCount))
		{
			return false;
		}

		// Pushed in ascending order, so every group's rows are a valid min-heap as they are.
		for (u32 s = 0; s < slotCount; ++s)
		{
			if (!pool.m_Slots[s].m_IsAlive)
			{
				continue;
			}

			const u32 groupIndex = FindFreeSlotGroup(lists, pool.m_Slots[s].m_Desc);

			if (groupIndex < lists.m_Groups.m_Count)
			{
				FreeSlotGroup& group = lists.m_Groups[groupIndex];
				lists.m_FreeRows[group.m_FirstRow + group.m_FreeCount] = s;
				++group.m_FreeCount;
			}
		}

		operationCount += transients.size() + slotCount;

		return true;
	}

	// Moves every slot whose last user ran before `firstCompiledPass` back to the free slots of its group.
	void ReleaseFinishedSlots(FreeSlotLists& lists, i32 firstCompiledPass, u64& operationCount)
	{
		while (lists.m_BusySlots.m_Count != 0 &&
			lists.m_BusySlots[0].m_BusyUntilCompiledPass < firstCompiledPass)
		{
			std::pop_heap(lists.m_BusySlots.begin(), lists.m_BusySlots.end(), IsFreeLater);
			const BusySlot finished = lists.m_BusySlots[lists.m_BusySlots.m_Count - 1];
			--lists.m_BusySlots.m_Count;
			FreeSlotGroup& group = lists.m_Groups[finished.m_Group];
			CORE_ASSERT(group.m_FreeCount < group.m_RowCapacity);
			u32* rows = lists.m_FreeRows.m_Items + group.m_FirstRow;
			rows[group.m_FreeCount] = finished.m_Slot;
			++group.m_FreeCount;
			std::push_heap(rows, rows + group.m_FreeCount, std::greater<u32>());
			++operationCount;
		}
	}

	// The slot a transient of group `groupIndex` takes over, or -1 when the pool has to grow.
	i32 TakeFreeSlot(FreeSlotLists& lists, u32 groupIndex, u64& operationCount)
	{
		++operationCount;
		FreeSlotGroup& group = lists.m_Groups[groupIndex];

		if (group.m_FreeCount != 0)
		{
			u32* rows = lists.m_FreeRows.m_Items + group.m_FirstRow;
			std::pop_heap(rows, rows + group.m_FreeCount, std::greater<u32>());
			--group.m_FreeCount;

			return static_cast<i32>(rows[group.m_FreeCount]);
		}

		if (lists.m_NextReleasedSlot < lists.m_ReleasedSlots.m_Count) // a released slot: take it over
		{
			return static_cast<i32>(lists.m_ReleasedSlots[lists.m_NextReleasedSlot++]);
		}

		return -1;
	}

	// False when the allocator is out of memory (it cannot be: BuildFreeSlotLists reserved a row per transient).
	bool MarkSlotBusy(FreeSlotLists& lists, const BusySlot& busy)
	{
		if (!core::Push(lists.m_BusySlots, busy))
		{
			return false;
		}

		std::push_heap(lists.m_BusySlots.begin(), lists.m_BusySlots.end(), IsFreeLater);

		return true;
	}

	render::LoadOp DeriveLoadOp(const render::FrameGraphAttachmentDesc& desc)
	{
		if (desc.m_KeepsContents)
		{
			return render::LoadOp::LOAD;
		}

		return desc.m_HasClear ? render::LoadOp::CLEAR : render::LoadOp::DONT_CARE;
	}

	// Clears the last compile's output and the per-compile marks on every pass, texture and buffer.
	void ResetCompileState(render::FrameGraph& graph)
	{
		graph.m_CompiledPasses.clear();
		graph.m_CompiledDeclaredPasses.clear();
		graph.m_CompiledColorAttachments.clear();
		graph.m_CompiledSampledTextures.clear();
		graph.m_Diagnostics.clear();
		graph.m_Barriers.clear();
		graph.m_Transitions.clear();
		graph.m_FirstExitTransition = 0;
		graph.m_Stats = {};
		const u32 passCount = static_cast<u32>(graph.m_Passes.size());
		const u32 textureCount = static_cast<u32>(graph.m_Textures.size());
		graph.m_Stats.m_DeclaredPassCount = passCount;

		for (render::FrameGraphTextureRecord& t : graph.m_Textures)
		{
			t.m_IsOutput = false;
			t.m_FirstCompiledPass = t.m_LastCompiledPass = t.m_PoolSlot = -1;
		}

		for (render::FrameGraphBufferRecord& b : graph.m_Buffers)
		{
			b.m_FirstCompiledPass = b.m_LastCompiledPass = -1;
		}

		graph.m_Stats.m_BufferCount = static_cast<u32>(graph.m_Buffers.size());

		for (render::FrameGraphPassRecord& p : graph.m_Passes)
		{
			p.m_IsCulled = true;
			p.m_CompiledPass = -1;
		}

		for (const render::FrameGraphTexture outputTexture : graph.m_Outputs)
		{
			if (outputTexture.m_Index < textureCount)
			{
				graph.m_Textures[outputTexture.m_Index].m_IsOutput = true;
			}
		}
	}

	bool ReserveCompileScratchBuffers(render::CompileState& s, u64 largestPassTextureCount)
	{
		const bool hasReads = core::Reserve(s.m_Reads, largestPassTextureCount);

		if (!hasReads)
		{
			return false;
		}

		const bool hasWrites = core::Reserve(s.m_Writes, largestPassTextureCount);

		if (!hasWrites)
		{
			return false;
		}

		const bool hasWanted = core::SetCount(s.m_IsTextureWanted, s.m_TextureCount);

		if (!hasWanted)
		{
			return false;
		}

		const bool hasTextureWriters = core::SetCount(s.m_TextureWriters, s.m_TextureCount);

		if (!hasTextureWriters)
		{
			return false;
		}

		const bool hasBufferWriters = core::SetCount(s.m_BufferWriters, s.m_Graph.m_Buffers.size());

		if (!hasBufferWriters)
		{
			return false;
		}

		const bool hasLastReaders = core::SetCount(s.m_LastReadingCompiledPass, s.m_TextureCount, -1);

		if (!hasLastReaders)
		{
			return false;
		}

		const bool hasTransients = core::Reserve(s.m_Transients, s.m_TextureCount);

		return hasTransients;
	}

	// Reserves every temporary list for the largest pass or the whole graph; false (with a diagnostic) when the frame is full.
	bool ReserveCompileScratch(render::CompileState& s)
	{
		render::FrameGraph& graph = s.m_Graph;
		// depth attachment + readback source
		constexpr u64 OTHER_PASS_TEXTURE_COUNT = 2;
		// a colour attachment names its own texture and may name a resolve target as well
		constexpr u64 TEXTURES_PER_COLOR_ATTACHMENT = 2;
		u64 largestPassTextureCount = OTHER_PASS_TEXTURE_COUNT;

		for (const render::FrameGraphPassRecord& p : graph.m_Passes)
		{
			const u64 colorTextureCount = TEXTURES_PER_COLOR_ATTACHMENT * p.m_ColorAttachments.m_Count;
			const u64 count = static_cast<u64>(p.m_SampledTextures.m_Count) + p.m_StorageReadTextures.m_Count +
				p.m_StorageWriteTextures.m_Count + colorTextureCount + OTHER_PASS_TEXTURE_COUNT;
			largestPassTextureCount = count > largestPassTextureCount ? count : largestPassTextureCount;
		}

		const bool isReserved = ReserveCompileScratchBuffers(s, largestPassTextureCount);

		if (!isReserved)
		{
			FailCompile(graph, "out of frame memory while compiling");

			return false;
		}

		return true;
	}

	// 1. culling: decide which passes are needed.
	//
	// A pass is needed when:
	//   - It has a side effect, or writes an output or a buffer.
	//   - Or it writes a texture that a needed later pass reads.
	//     Declaration order is the timeline: only writers declared before the reader count.
	//
	// How it works:
	//   - One walk from the last pass to the first finds them.
	//   - Every pass that could read a pass's work is decided before the pass itself.
	//   - m_IsTextureWanted marks the textures the needed passes read.
	//   - A mark is never cleared, because every earlier writer counts, not only the last one.
	//   - Buffers have no mark: they are imported and outlive the frame, so every pass that writes one is needed.
	void CullPasses(render::CompileState& s)
	{
		render::FrameGraph& graph = s.m_Graph;

		for (u32 i = s.m_PassCount; i-- > 0;)
		{
			render::FrameGraphPassRecord& p = graph.m_Passes[i];
			bool needed = p.m_HasSideEffect || p.m_WriteBuffers.m_Count != 0;
			CollectWrites(s, p);

			for (const render::FrameGraphTexture w : s.m_Writes)
			{
				needed |= graph.m_Textures[w.m_Index].m_IsOutput ||
					s.m_IsTextureWanted[w.m_Index] != 0;
			}

			if (!needed)
			{
				continue;
			}

			p.m_IsCulled = false;
			CollectReads(s, p);

			for (const render::FrameGraphTexture r : s.m_Reads)
			{
				s.m_IsTextureWanted[r.m_Index] = 1;
			}
		}

		for (const render::FrameGraphPassRecord& p : graph.m_Passes)
		{
			graph.m_Stats.m_CulledPassCount += p.m_IsCulled ? 1u : 0u;
		}
	}

	// Appends the sampled textures of a declared pass to a compiled pass.
	void AppendSampledTextures
	(
		render::FrameGraph& graph,
		render::FrameGraphCompiledPass& compiledPass,
		const render::FrameGraphPassRecord& p
	)
	{
		for (const render::FrameGraphTexture t : render::GetRows(graph.m_PassSampledTextures, p.m_SampledTextures))
		{
			AppendCompiledRow(graph.m_CompiledSampledTextures, compiledPass.m_SampledTextures, t);
		}
	}

	// A copy pass is its own compiled pass, sized by its source.
	void AppendCopyPass(render::FrameGraph& graph, render::FrameGraphPassRecord& p, u32 i)
	{
		render::FrameGraphCompiledPass compiledPass;
		compiledPass.m_Type = render::FrameGraphPassType::COPY;
		AppendCompiledRow(graph.m_CompiledDeclaredPasses, compiledPass.m_DeclaredPasses, i);
		compiledPass.m_ReadbackSource = p.m_ReadbackSource;
		const render::FrameGraphTextureDesc& readbackDesc = graph.m_Textures[p.m_ReadbackSource.m_Index].m_Desc;
		compiledPass.m_Width = readbackDesc.m_Width;
		compiledPass.m_Height = readbackDesc.m_Height;
		p.m_CompiledPass = static_cast<i32>(graph.m_CompiledPasses.size());
		graph.m_CompiledPasses.push_back(std::move(compiledPass));
		++graph.m_Stats.m_CopyPassCount;
	}

	// A compute or transfer pass is its own compiled pass.
	void AppendComputeOrTransferPass(render::FrameGraph& graph, render::FrameGraphPassRecord& p, u32 i)
	{
		// Never merged: the callback records its own work between the render passes around it.
		render::FrameGraphCompiledPass compiledPass;
		compiledPass.m_Type = p.m_Type;
		AppendCompiledRow(graph.m_CompiledDeclaredPasses, compiledPass.m_DeclaredPasses, i);
		AppendSampledTextures(graph, compiledPass, p);
		p.m_CompiledPass = static_cast<i32>(graph.m_CompiledPasses.size());
		graph.m_CompiledPasses.push_back(std::move(compiledPass));

		if (p.m_Type == render::FrameGraphPassType::COMPUTE)
		{
			++graph.m_Stats.m_ComputePassCount;
		}
		else
		{
			++graph.m_Stats.m_TransferPassCount;
		}
	}

	// Whether `buffer` is in `list`.
	bool ContainsBuffer(std::span<const render::FrameGraphBuffer> list, render::FrameGraphBuffer buffer)
	{
		for (const render::FrameGraphBuffer b : list)
		{
			if (b.m_Index == buffer.m_Index)
			{
				return true;
			}
		}

		return false;
	}

	// True when `p` reads a buffer `earlier` writes, or writes a buffer `earlier` reads or writes.
	bool HasBufferHazardWithPass
	(
		const render::FrameGraph& graph,
		const render::FrameGraphPassRecord& earlier,
		const render::FrameGraphPassRecord& p
	)
	{
		const std::span<const render::FrameGraphBuffer> reads = render::GetRows(graph.m_PassReadBuffers, p.m_ReadBuffers);
		const std::span<const render::FrameGraphBuffer> writes = render::GetRows(graph.m_PassWriteBuffers, p.m_WriteBuffers);
		const std::span<const render::FrameGraphBuffer> earlierReads =
			render::GetRows(graph.m_PassReadBuffers, earlier.m_ReadBuffers);

		const std::span<const render::FrameGraphBuffer> earlierWrites =
			render::GetRows(graph.m_PassWriteBuffers, earlier.m_WriteBuffers);

		for (const render::FrameGraphBuffer b : reads)
		{
			if (ContainsBuffer(earlierWrites, b))
			{
				return true;
			}
		}

		for (const render::FrameGraphBuffer b : writes)
		{
			const bool wasRead = ContainsBuffer(earlierReads, b);
			const bool wasWritten = ContainsBuffer(earlierWrites, b);

			if (wasRead || wasWritten)
			{
				return true;
			}
		}

		return false;
	}

	// True when `p` has a buffer hazard with a pass already in compiled pass `last`. The buffer transitions of a merged
	// pass are recorded once, before it, so such a pair needs the barrier between two render passes and must not merge.
	bool HasBufferHazardWithGroup
	(
		const render::FrameGraph& graph,
		const render::FrameGraphCompiledPass& last,
		const render::FrameGraphPassRecord& p
	)
	{
		for (const u32 declaredIndex : render::GetRows(graph.m_CompiledDeclaredPasses, last.m_DeclaredPasses))
		{
			const bool hasHazard = HasBufferHazardWithPass(graph, graph.m_Passes[declaredIndex], p);

			if (hasHazard)
			{
				return true;
			}
		}

		return false;
	}

	// True when render pass `p` has the attachments of `last`, keeps what it drew, samples none of them and has no buffer hazard
	// with the passes already in `last`.
	bool CanMergeIntoPass
	(
		const render::FrameGraph& graph,
		const render::FrameGraphCompiledPass& last,
		const render::FrameGraphPassRecord& p
	)
	{
		const render::FrameGraphPassRecord& firstPass =
			graph.m_Passes[graph.m_CompiledDeclaredPasses[last.m_DeclaredPasses.m_First]];
		const std::span<const render::FrameGraphAttachment> firstColors =
			render::GetRows(graph.m_PassColorAttachments, firstPass.m_ColorAttachments);

		const std::span<const render::FrameGraphAttachment> colors =
			render::GetRows(graph.m_PassColorAttachments, p.m_ColorAttachments);

		const render::FrameGraphAttachment& firstDepthAttachment = firstPass.m_DepthAttachment;
		const render::FrameGraphAttachment& depthAttachment = p.m_DepthAttachment;
		const bool hasSameColorCount = firstColors.size() == colors.size();
		const bool isSameDepthTexture = SameTexture(firstDepthAttachment.m_Texture, depthAttachment.m_Texture);
		const bool isSameDepthResolve =
			SameTexture(firstDepthAttachment.m_Desc.m_ResolveTarget, depthAttachment.m_Desc.m_ResolveTarget);

		bool hasSameAttachments = hasSameColorCount && isSameDepthTexture && isSameDepthResolve;

		bool keepsContents = IsValid(depthAttachment.m_Texture)
			? depthAttachment.m_Desc.m_KeepsContents
			: true;

		// The resolve happens once, when the merged render pass ends: every pass in it must name the same target.
		for (size_t c = 0; hasSameAttachments && c < colors.size(); ++c)
		{
			hasSameAttachments = SameTexture(firstColors[c].m_Texture, colors[c].m_Texture) &&
				SameTexture(firstColors[c].m_Desc.m_ResolveTarget, colors[c].m_Desc.m_ResolveTarget);

			keepsContents &= colors[c].m_Desc.m_KeepsContents;
		}

		bool samplesAttachment = false;

		for (const render::FrameGraphTexture t : render::GetRows(graph.m_PassSampledTextures, p.m_SampledTextures))
		{
			for (const render::FrameGraphAttachment& c :
				 render::GetRows(graph.m_PassColorAttachments, firstPass.m_ColorAttachments))
			{
				// a resolve target holds the result only after the render pass has ended
				samplesAttachment |= SameTexture(t, c.m_Texture) || SameTexture(t, c.m_Desc.m_ResolveTarget);
			}

			samplesAttachment |=
				SameTexture(t, firstDepthAttachment.m_Texture) ||
				SameTexture(t, firstDepthAttachment.m_Desc.m_ResolveTarget);
		}

		// a buffer hazard with a pass already in the group also keeps the two passes apart
		const bool hasBufferHazard = HasBufferHazardWithGroup(graph, last, p);

		return hasSameAttachments && keepsContents && !samplesAttachment && !hasBufferHazard;
	}

	// Adds render pass `p` (declared index i) to the newest compiled pass.
	void MergeIntoLastPass(render::CompileState& s, render::FrameGraphPassRecord& p, u32 i)
	{
		render::FrameGraph& graph = s.m_Graph;
		CORE_ASSERT_MESSAGE(!graph.m_CompiledPasses.empty(), "a merge needs a compiled pass to merge into");

		render::FrameGraphCompiledPass& lastCompiledPass = graph.m_CompiledPasses.back();
		// The last compiled pass is the newest, so its rows are still the tails of the compiled arrays.
		AppendCompiledRow(graph.m_CompiledDeclaredPasses, lastCompiledPass.m_DeclaredPasses, i);

		for (const render::FrameGraphTexture t : render::GetRows(graph.m_PassSampledTextures, p.m_SampledTextures))
		{
			s.m_OperationCount += lastCompiledPass.m_SampledTextures.m_Count;

			if (!Contains(render::GetRows(graph.m_CompiledSampledTextures, lastCompiledPass.m_SampledTextures), t))
			{
				AppendCompiledRow(graph.m_CompiledSampledTextures, lastCompiledPass.m_SampledTextures, t);
			}
		}

		p.m_CompiledPass = static_cast<i32>(graph.m_CompiledPasses.size() - 1);
		++graph.m_Stats.m_MergedPassCount;
	}

	// A render pass that could not be merged starts a compiled pass of its own: attachment plans and size.
	void AppendRenderPass(render::FrameGraph& graph, render::FrameGraphPassRecord& p, u32 i)
	{
		render::FrameGraphCompiledPass compiledPass;
		compiledPass.m_Type = render::FrameGraphPassType::RENDER;
		AppendCompiledRow(graph.m_CompiledDeclaredPasses, compiledPass.m_DeclaredPasses, i);
		AppendSampledTextures(graph, compiledPass, p);

		for (const render::FrameGraphAttachment& c : render::GetRows(graph.m_PassColorAttachments, p.m_ColorAttachments))
		{
			const render::FrameGraphAttachmentPlan plan =
			{
				.m_Texture = c.m_Texture,
				.m_LoadOp = DeriveLoadOp(c.m_Desc),
				.m_StoreOp = render::StoreOp::DONT_CARE,
				.m_ClearValue = c.m_Desc.m_ClearValue,
				.m_ResolveTarget = c.m_Desc.m_ResolveTarget,
				.m_ResolveMode = c.m_Desc.m_ResolveMode,
			};

			AppendCompiledRow(graph.m_CompiledColorAttachments, compiledPass.m_ColorAttachments, plan);
		}

		if (IsValid(p.m_DepthAttachment.m_Texture))
		{
			compiledPass.m_HasDepth = true;
			compiledPass.m_DepthAttachment =
			{
				.m_Texture = p.m_DepthAttachment.m_Texture,
				.m_LoadOp = DeriveLoadOp(p.m_DepthAttachment.m_Desc),
				.m_StoreOp = render::StoreOp::DONT_CARE,
				.m_ClearValue = p.m_DepthAttachment.m_Desc.m_ClearValue,
				.m_ResolveTarget = p.m_DepthAttachment.m_Desc.m_ResolveTarget,
				.m_ResolveMode = p.m_DepthAttachment.m_Desc.m_ResolveMode,
			};
		}

		const render::FrameGraphTexture sizeSource = compiledPass.m_ColorAttachments.m_Count != 0
			? graph.m_CompiledColorAttachments[compiledPass.m_ColorAttachments.m_First].m_Texture
			: compiledPass.m_DepthAttachment.m_Texture;

		if (IsValid(sizeSource))
		{
			compiledPass.m_Width = graph.m_Textures[sizeSource.m_Index].m_Desc.m_Width;
			compiledPass.m_Height = graph.m_Textures[sizeSource.m_Index].m_Desc.m_Height;
		}

		p.m_CompiledPass = static_cast<i32>(graph.m_CompiledPasses.size());
		graph.m_CompiledPasses.push_back(std::move(compiledPass));
		++graph.m_Stats.m_RenderPassCount;
	}

	// Whether render pass `p` joins the newest compiled pass (false while there is none, or when it is not a render pass).
	bool CanMergeIntoNewestPass(const render::FrameGraph& graph, const render::FrameGraphPassRecord& p)
	{
		if (graph.m_CompiledPasses.empty())
		{
			return false;
		}

		const render::FrameGraphCompiledPass& newest = graph.m_CompiledPasses.back();

		if (newest.m_Type != render::FrameGraphPassType::RENDER)
		{
			return false;
		}

		return CanMergeIntoPass(graph, newest, p);
	}

	// 3. render pass groups: adjacent passes with the same attachments become one render pass when the later one keeps what the
	//    earlier drew (loads, no clear) and samples none of the attachments (a sample needs the result resolved first).
	void BuildCompiledPasses(render::CompileState& s)
	{
		render::FrameGraph& graph = s.m_Graph;

		for (u32 i = 0; i < s.m_PassCount; ++i)
		{
			render::FrameGraphPassRecord& p = graph.m_Passes[i];

			if (p.m_IsCulled)
			{
				continue;
			}

			if (p.m_Type == render::FrameGraphPassType::COPY)
			{
				AppendCopyPass(graph, p, i);

				continue;
			}

			if (p.m_Type == render::FrameGraphPassType::COMPUTE ||
				p.m_Type == render::FrameGraphPassType::TRANSFER)
			{
				AppendComputeOrTransferPass(graph, p, i);

				continue;
			}

			const bool canMerge = CanMergeIntoNewestPass(graph, p);

			if (canMerge)
			{
				MergeIntoLastPass(s, p, i);
			}
			else
			{
				AppendRenderPass(graph, p, i);
			}
		}
	}

	// Moves a resource's first and last compiled pass out to cover compiled pass `compiledPass`.
	void WidenLifetime(i32& first, i32& last, i32 compiledPass)
	{
		first = first < 0 ? compiledPass : std::min(first, compiledPass);
		last = std::max(last, compiledPass);
	}

	// Moves the first and last compiled pass of each texture of `list` out to cover compiled pass `compiledPass`.
	void WidenTextureLifetimes(render::FrameGraph& graph, const core::Array<render::FrameGraphTexture>& list, i32 compiledPass)
	{
		for (const render::FrameGraphTexture t : list)
		{
			render::FrameGraphTextureRecord& texture = graph.m_Textures[t.m_Index];
			WidenLifetime(texture.m_FirstCompiledPass, texture.m_LastCompiledPass, compiledPass);
		}
	}

	// 4a. texture lifetimes in groups: from the first group that touches a texture to the last. The passes are walked in the
	//     order of their groups, so the last read noted per texture is its newest (step 5 asks for it).
	void ComputeTextureLifetimes(render::CompileState& s)
	{
		render::FrameGraph& graph = s.m_Graph;

		for (u32 i = 0; i < s.m_PassCount; ++i)
		{
			const render::FrameGraphPassRecord& p = graph.m_Passes[i];

			if (p.m_IsCulled)
			{
				continue;
			}

			CollectReads(s, p);
			CollectWrites(s, p);

			for (const render::FrameGraphTexture r : s.m_Reads)
			{
				s.m_LastReadingCompiledPass[r.m_Index] = p.m_CompiledPass;
			}

			for (const core::Array<render::FrameGraphTexture>* list : { &s.m_Reads, &s.m_Writes })
			{
				WidenTextureLifetimes(graph, *list, p.m_CompiledPass);
			}
		}
	}

	// 4b. readback sources and outputs live to the end of the frame.
	void ExtendLifetimesToFrameEnd(render::CompileState& s)
	{
		render::FrameGraph& graph = s.m_Graph;
		// A readback source lives to the end of the frame: the copy to the CPU is recorded in EndFrame, after every pass, so a
		// later pass that took over its pool slot (or its aliased memory) would overwrite the pixels before they are copied.
		const i32 lastCompiledPass = static_cast<i32>(graph.m_CompiledPasses.size()) - 1;

		for (u32 i = 0; i < s.m_PassCount; ++i)
		{
			const render::FrameGraphPassRecord& p = graph.m_Passes[i];

			const bool hasReadbackSource = IsValid(p.m_ReadbackSource);

			if (!p.m_IsCulled && p.m_Type == render::FrameGraphPassType::COPY && hasReadbackSource)
			{
				graph.m_Textures[p.m_ReadbackSource.m_Index].m_LastCompiledPass = lastCompiledPass;
			}
		}

		// So does a texture marked as an output: its contents are wanted after the last pass.
		for (render::FrameGraphTextureRecord& texture : graph.m_Textures)
		{
			if (texture.m_IsOutput && texture.m_FirstCompiledPass >= 0)
			{
				texture.m_LastCompiledPass = lastCompiledPass;
			}
		}
	}

	// Moves the first and last compiled pass of each buffer of `list` out to cover compiled pass `compiledPass`.
	void WidenBufferLifetimes(render::FrameGraph& graph, std::span<const render::FrameGraphBuffer> list, i32 compiledPass)
	{
		for (const render::FrameGraphBuffer b : list)
		{
			render::FrameGraphBufferRecord& buffer = graph.m_Buffers[b.m_Index];
			WidenLifetime(buffer.m_FirstCompiledPass, buffer.m_LastCompiledPass, compiledPass);
		}
	}

	// 4c. buffer lifetimes in groups, like the textures'.
	void ComputeBufferLifetimes(render::CompileState& s)
	{
		render::FrameGraph& graph = s.m_Graph;

		for (u32 i = 0; i < s.m_PassCount; ++i)
		{
			const render::FrameGraphPassRecord& p = graph.m_Passes[i];

			if (p.m_IsCulled)
			{
				continue;
			}

			const std::span<const render::FrameGraphBuffer> readBuffers =
				render::GetRows(graph.m_PassReadBuffers, p.m_ReadBuffers);

			const std::span<const render::FrameGraphBuffer> writeBuffers =
				render::GetRows(graph.m_PassWriteBuffers, p.m_WriteBuffers);

			s.m_OperationCount += readBuffers.size() + writeBuffers.size();

			for (const std::span<const render::FrameGraphBuffer> list : { readBuffers, writeBuffers })
			{
				WidenBufferLifetimes(graph, list, p.m_CompiledPass);
			}
		}
	}

	// Sets the store op of one attachment of compiled pass `g` and counts its bytes.
	void DeriveStoreOp(render::CompileState& s, render::FrameGraphAttachmentPlan& attachment, u32 g)
	{
		render::FrameGraph& graph = s.m_Graph;
		const render::FrameGraphTextureRecord& texture = graph.m_Textures[attachment.m_Texture.m_Index];
		const bool usedLater = texture.m_IsOutput ||
			texture.m_IsImported ||
			s.m_LastReadingCompiledPass[attachment.m_Texture.m_Index] > static_cast<i32>(g);

		attachment.m_StoreOp = usedLater ? render::StoreOp::STORE : render::StoreOp::DONT_CARE;
		const u64 bytes = TextureBytes(texture.m_Desc);
		graph.m_Stats.m_AttachmentBytes += (attachment.m_LoadOp == render::LoadOp::LOAD ? bytes : 0) + (usedLater ? bytes : 0);

		// a resolve writes its single-sample picture to memory
		if (IsValid(attachment.m_ResolveTarget))
		{
			graph.m_Stats.m_AttachmentBytes += TextureBytes(graph.m_Textures[attachment.m_ResolveTarget.m_Index].m_Desc);
		}
	}

	// 5. attachment ops: loads came from the declarations; a store is needed when the result is used afterwards or leaves the
	//    graph (an output, or any imported texture: it lives outside), otherwise it stays in tile memory
	void DeriveAttachmentOps(render::CompileState& s)
	{
		render::FrameGraph& graph = s.m_Graph;

		for (u32 g = 0; g < graph.m_CompiledPasses.size(); ++g)
		{
			render::FrameGraphCompiledPass& compiledPass = graph.m_CompiledPasses[g];

			if (compiledPass.m_Type != render::FrameGraphPassType::RENDER)
			{
				continue;
			}

			for (render::FrameGraphAttachmentPlan& c :
				 render::GetRows(graph.m_CompiledColorAttachments, compiledPass.m_ColorAttachments))
			{
				DeriveStoreOp(s, c, g);
			}

			if (compiledPass.m_HasDepth)
			{
				DeriveStoreOp(s, compiledPass.m_DepthAttachment, g);
			}
		}
	}

	// Collects the transient textures (not imported, used by a surviving pass) into s.m_Transients, sorted by first use.
	void CollectSortedTransients(render::CompileState& s)
	{
		render::FrameGraph& graph = s.m_Graph;

		for (u32 t = 0; t < s.m_TextureCount; ++t)
		{
			if (!graph.m_Textures[t].m_IsImported &&
				graph.m_Textures[t].m_FirstCompiledPass >= 0)
			{
				core::PushReserved(s.m_Transients, t);
			}
		}

		// Ties break on the texture index (the order they were pushed in), which is what a stable sort gives; std::sort needs no
		// buffer, while std::stable_sort takes one from operator new and not from `frame`.
		std::sort
		(
			s.m_Transients.begin(),
			s.m_Transients.end(),
			[&](u32 a, u32 b)
			{
				const i32 firstA = graph.m_Textures[a].m_FirstCompiledPass;
				const i32 firstB = graph.m_Textures[b].m_FirstCompiledPass;

				return firstA != firstB ? firstA < firstB : a < b;
			}
		);
	}

	// Gives transient texture `t` a pool slot: a free one of an equal description, or a new one.
	void AssignTransientSlot(render::CompileState& s, FreeSlotLists& freeSlots, u32 t)
	{
		render::FrameGraph& graph = s.m_Graph;
		render::FrameGraphPool& pool = s.m_Pool;
		render::FrameGraphTextureRecord& texture = graph.m_Textures[t];
		graph.m_Stats.m_TransientBytes += TextureBytes(texture.m_Desc);
		++graph.m_Stats.m_TransientTextureCount;
		ReleaseFinishedSlots(freeSlots, texture.m_FirstCompiledPass, s.m_OperationCount);
		// every transient has one
		const u32 group = FindFreeSlotGroup(freeSlots, texture.m_Desc);

		i32 chosen = TakeFreeSlot(freeSlots, group, s.m_OperationCount);

		if (chosen < 0)
		{
			pool.m_Slots.emplace_back();
			chosen = static_cast<i32>(pool.m_Slots.size() - 1);
		}

		CORE_ASSERT_MESSAGE(static_cast<size_t>(chosen) < pool.m_Slots.size(), "a chosen pool slot must exist");

		render::FrameGraphPoolSlot& slot = pool.m_Slots[static_cast<size_t>(chosen)];
		slot.m_Desc = texture.m_Desc;
		// the slot outlives the frame; the name lives in the graph's storage
		slot.m_Desc.m_DebugName = "";
		slot.m_IsAlive = true;
		slot.m_BusyUntilCompiledPass = texture.m_LastCompiledPass;
		++slot.m_UseCountThisFrame;
		texture.m_PoolSlot = chosen;
		const bool isQueued = MarkSlotBusy
		(
			freeSlots,
			{
				.m_BusyUntilCompiledPass = texture.m_LastCompiledPass,
				.m_Slot = static_cast<u32>(chosen),
				.m_Group = group,
			}
		);

		CORE_ASSERT(isQueued); // a row per transient is reserved
		MARK_UNUSED(isQueued); // read only by the assert, which a Release build compiles out
	}

	// 6. pool slots for transients: sorted by first use, a slot is reusable once its previous user's last group has passed
	//    and the description (format, size) is equal
	bool AssignPoolSlots(render::CompileState& s)
	{
		render::FrameGraph& graph = s.m_Graph;
		render::FrameGraphPool& pool = s.m_Pool;

		for (render::FrameGraphPoolSlot& slot : pool.m_Slots)
		{
			slot.m_BusyUntilCompiledPass = -1;
			slot.m_UseCountThisFrame = 0;
		}

		CollectSortedTransients(s);
		FreeSlotLists freeSlots(s.m_Frame);

		if (!BuildFreeSlotLists(graph, pool, core::AsSpan(s.m_Transients), freeSlots, s.m_OperationCount))
		{
			FailCompile(graph, "out of frame memory while assigning pool slots");

			return false;
		}

		for (const u32 t : s.m_Transients)
		{
			AssignTransientSlot(s, freeSlots, t);
		}

		for (render::FrameGraphPoolSlot& slot : pool.m_Slots)
		{
			if (!slot.m_IsAlive)
			{
				continue;
			}

			slot.m_IdleFrames = slot.m_UseCountThisFrame > 0 ? 0 : slot.m_IdleFrames + 1;

			if (slot.m_UseCountThisFrame > 0)
			{
				++graph.m_Stats.m_UsedPoolSlotCount;
				graph.m_Stats.m_PoolBytesUsed += TextureBytes(slot.m_Desc);
			}
		}

		return true;
	}
} // namespace

namespace render
{

	bool CompileFrameGraph(render::FrameGraph& graph, render::FrameGraphPool& pool, core::Allocator frame)
	{
		PROFILE_ZONE("render::CompileFrameGraph");
		ResetCompileState(graph);
		CompileState state(graph, pool, frame);

		const bool hasCompileScratch = ReserveCompileScratch(state);

		if (!hasCompileScratch)
		{
			return false;
		}

		const bool hasValidHandles = CheckHandles(state);

		if (!hasValidHandles)
		{
			return false;
		}

		CullPasses(state);

		if (!ValidatePassOrder(state))
		{
			return false;
		}

		BuildCompiledPasses(state);
		ComputeTextureLifetimes(state);
		ExtendLifetimesToFrameEnd(state);
		ComputeBufferLifetimes(state);
		DeriveAttachmentOps(state);

		const bool areSlotsAssigned = AssignPoolSlots(state);

		if (!areSlotsAssigned)
		{
			return false;
		}

		const bool areBarriersPlanned = PlanBarriers(state);

		if (!areBarriersPlanned)
		{
			return false;
		}

		// 8. planned transitions: walk the compiled passes in order with the state every resource is in, and before each pass
		//    record a transition for each resource whose next use needs one (PlanTransitions); then return the imported resources
		//    to their outside state.
		if (!PlanTransitions(graph, frame))
		{
			FailCompile(graph, "out of frame memory while planning transitions");

			return false;
		}

		graph.m_IsCompiled = true;

		return true;
	}

	void TrimPool(render::FrameGraphPool& pool, std::vector<u32>& released)
	{
		released.clear();

		for (u32 s = 0; s < pool.m_Slots.size(); ++s)
		{
			render::FrameGraphPoolSlot& slot = pool.m_Slots[s];

			if (slot.m_IsAlive && slot.m_IdleFrames > FRAME_GRAPH_POOL_IDLE_FRAMES)
			{
				slot.m_IsAlive = false;
				slot.m_Desc = {};
				released.push_back(s);
			}
		}
	}
} // namespace render
