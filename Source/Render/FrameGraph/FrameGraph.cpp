// Source/Render/FrameGraph/FrameGraph.cpp
// Frame graph: declaration, compile (cull, validate, merge, ops, lifetimes, pool slots) and the debug view.

#include "FrameGraph.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <functional>
#include <span>
#include <utility>

#include "../RenderSystems.h"

#include "Core/Array.h"
#include "Core/Assert.h"
#include "Core/Hash.h"
#include "Jobs/JobSystem.h"
#include "Profile/Profile.h"

namespace
{

	// The lowest aligned offset where `bytes` fit between the [first, second) `ranges` (sorted here by start): one sweep
	// over the ranges instead of testing every range end against every range. Equal to trying 0 and every range end in order.
	u64 FirstFitOffset(std::vector<std::pair<u64, u64>>& ranges, u64 bytes, u64 alignment)
	{
		std::sort(ranges.begin(), ranges.end());
		u64 offset = 0;

		for (const std::pair<u64, u64>& range : ranges)
		{
			if (range.second <= offset)
			{
				continue; // ends before the candidate offset
			}

			if (offset + bytes <= range.first)
			{
				break; // the gap before this range holds it; later ranges start even later
			}

			offset = (range.second + alignment - 1) / alignment * alignment;
		}

		return offset;
	}

	// The steps of HashFrameGraphPlan: each folds a run of values into `hash`.
	u64 HashNumbers(std::span<const u64> values, u64 hash)
	{
		return core::HashBytes64(values.data(), values.size_bytes(), hash);
	}

	u64 HashName(const char* name, u64 hash)
	{
		// the terminator keeps two names apart
		return core::HashBytes64(name, std::strlen(name) + 1, hash);
	}

	// Rows that are one index each (texture and buffer handles, pass indices), with their count.
	template <typename Row>
	u64 HashIndexRows(std::span<const Row> rows, u64 hash)
	{
		static_assert(sizeof(Row) == sizeof(u32), "a row with more members needs a hash of its own");
		const u64 count[] = { rows.size() };

		return core::HashBytes64(rows.data(), rows.size_bytes(), HashNumbers(count, hash));
	}
} // namespace

// ------------------------------------------------------------------------------------------------ the usage table
// One row per FrameGraphUsage, in enum order: the stages that touch the resource, how, and the texture layout it must be in.
// This is the only place a use turns into synchronization; the planned transitions (compile step 8) and every backend read it.
// Usage to layout and access is kept as one table, not a switch, so every row can be read and tested at once.
namespace
{
	struct UsageRow
	{
		render::FrameGraphUsage m_Usage;
		const char* m_Name;
		render::ResourceState m_State;
	};

	constexpr render::PipelineStageFlags DEPTH_TEST_STAGES =
		render::PipelineStageFlags::EARLY_FRAGMENT_TESTS | render::PipelineStageFlags::LATE_FRAGMENT_TESTS;
	constexpr render::PipelineStageFlags DRAW_SHADER_STAGES =
		render::PipelineStageFlags::VERTEX_SHADER | render::PipelineStageFlags::FRAGMENT_SHADER;

	constexpr UsageRow USAGE_TABLE[] =
	{
		{
			.m_Usage = render::FrameGraphUsage::COLOR_ATTACHMENT_WRITE,
			.m_Name = "colour attachment write",
			.m_State =
			{
				.m_Stages = render::PipelineStageFlags::COLOR_ATTACHMENT_OUTPUT,
				.m_Access = render::AccessFlags::COLOR_ATTACHMENT_WRITE,
				.m_Layout = render::TextureLayout::COLOR_ATTACHMENT,
			},
		},
		{
			.m_Usage = render::FrameGraphUsage::COLOR_ATTACHMENT_READ_WRITE,
			.m_Name = "colour attachment read-write",
			.m_State =
			{
				.m_Stages = render::PipelineStageFlags::COLOR_ATTACHMENT_OUTPUT,
				.m_Access = render::AccessFlags::COLOR_ATTACHMENT_READ | render::AccessFlags::COLOR_ATTACHMENT_WRITE,
				.m_Layout = render::TextureLayout::COLOR_ATTACHMENT,
			},
		},
		{
			.m_Usage = render::FrameGraphUsage::DEPTH_ATTACHMENT,
			.m_Name = "depth attachment",
			.m_State =
			{
				.m_Stages = DEPTH_TEST_STAGES,
				.m_Access = render::AccessFlags::DEPTH_ATTACHMENT_READ | render::AccessFlags::DEPTH_ATTACHMENT_WRITE,
				.m_Layout = render::TextureLayout::DEPTH_ATTACHMENT,
			},
		},
		{
			// Vulkan runs every multisample resolve, colour or depth, in the colour attachment output stage with colour
			// attachment access (renderpass chapter, "multisample resolve operations"): the late depth test stage and depth write are
			// added so the barrier covers either reading.
			.m_Usage = render::FrameGraphUsage::DEPTH_RESOLVE_WRITE,
			.m_Name = "depth resolve write",
			.m_State =
			{
				.m_Stages = render::PipelineStageFlags::COLOR_ATTACHMENT_OUTPUT | render::PipelineStageFlags::LATE_FRAGMENT_TESTS,
				.m_Access = render::AccessFlags::COLOR_ATTACHMENT_WRITE | render::AccessFlags::DEPTH_ATTACHMENT_WRITE,
				.m_Layout = render::TextureLayout::DEPTH_ATTACHMENT,
			},
		},
		{
			.m_Usage = render::FrameGraphUsage::SAMPLED_IN_RENDER,
			.m_Name = "sampled in render",
			.m_State =
			{
				.m_Stages = DRAW_SHADER_STAGES,
				.m_Access = render::AccessFlags::SHADER_SAMPLED_READ,
				.m_Layout = render::TextureLayout::SHADER_READ,
			},
		},
		{
			.m_Usage = render::FrameGraphUsage::SAMPLED_IN_COMPUTE,
			.m_Name = "sampled in compute",
			.m_State =
			{
				.m_Stages = render::PipelineStageFlags::COMPUTE_SHADER,
				.m_Access = render::AccessFlags::SHADER_SAMPLED_READ,
				.m_Layout = render::TextureLayout::SHADER_READ,
			},
		},
		{
			.m_Usage = render::FrameGraphUsage::STORAGE_READ,
			.m_Name = "storage read",
			.m_State =
			{
				.m_Stages = render::PipelineStageFlags::COMPUTE_SHADER,
				.m_Access = render::AccessFlags::SHADER_STORAGE_READ,
				.m_Layout = render::TextureLayout::STORAGE,
			},
		},
		{
			.m_Usage = render::FrameGraphUsage::STORAGE_WRITE,
			.m_Name = "storage write",
			.m_State =
			{
				.m_Stages = render::PipelineStageFlags::COMPUTE_SHADER,
				.m_Access = render::AccessFlags::SHADER_STORAGE_WRITE,
				.m_Layout = render::TextureLayout::STORAGE,
			},
		},
		{
			.m_Usage = render::FrameGraphUsage::READBACK,
			.m_Name = "readback",
			.m_State =
			{
				.m_Stages = render::PipelineStageFlags::COPY,
				.m_Access = render::AccessFlags::TRANSFER_READ,
				.m_Layout = render::TextureLayout::TRANSFER_SOURCE,
			},
		},
		{
			.m_Usage = render::FrameGraphUsage::TEXTURE_WRITE_IN_TRANSFER,
			.m_Name = "texture write in transfer",
			.m_State =
			{
				.m_Stages = render::PipelineStageFlags::COPY,
				.m_Access = render::AccessFlags::TRANSFER_WRITE,
				.m_Layout = render::TextureLayout::EXTERNAL,
			},
		},
		{
			.m_Usage = render::FrameGraphUsage::BUFFER_READ_IN_RENDER,
			.m_Name = "buffer read in render",
			.m_State =
			{
				.m_Stages = render::PipelineStageFlags::DRAW_INDIRECT | render::PipelineStageFlags::VERTEX_INPUT | DRAW_SHADER_STAGES,
				.m_Access = render::AccessFlags::INDIRECT_COMMAND_READ | render::AccessFlags::INDEX_READ | render::AccessFlags::VERTEX_ATTRIBUTE_READ |
				            render::AccessFlags::UNIFORM_READ | render::AccessFlags::SHADER_STORAGE_READ,
				.m_Layout = render::TextureLayout::UNDEFINED,
			},
		},
		{
			.m_Usage = render::FrameGraphUsage::BUFFER_WRITE_IN_RENDER,
			.m_Name = "buffer write in render",
			.m_State =
			{
				.m_Stages = DRAW_SHADER_STAGES,
				.m_Access = render::AccessFlags::SHADER_STORAGE_READ | render::AccessFlags::SHADER_STORAGE_WRITE,
				.m_Layout = render::TextureLayout::UNDEFINED,
			},
		},
		{
			.m_Usage = render::FrameGraphUsage::BUFFER_READ_IN_COMPUTE,
			.m_Name = "buffer read in compute",
			.m_State =
			{
				.m_Stages = render::PipelineStageFlags::DRAW_INDIRECT | render::PipelineStageFlags::COMPUTE_SHADER,
				.m_Access = render::AccessFlags::INDIRECT_COMMAND_READ | render::AccessFlags::UNIFORM_READ | render::AccessFlags::SHADER_STORAGE_READ,
				.m_Layout = render::TextureLayout::UNDEFINED,
			},
		},
		{
			.m_Usage = render::FrameGraphUsage::BUFFER_WRITE_IN_COMPUTE,
			.m_Name = "buffer write in compute",
			.m_State =
			{
				.m_Stages = render::PipelineStageFlags::COMPUTE_SHADER,
				.m_Access = render::AccessFlags::SHADER_STORAGE_READ | render::AccessFlags::SHADER_STORAGE_WRITE,
				.m_Layout = render::TextureLayout::UNDEFINED,
			},
		},
		{
			.m_Usage = render::FrameGraphUsage::BUFFER_READ_IN_TRANSFER,
			.m_Name = "buffer read in transfer",
			.m_State =
			{
				.m_Stages = render::PipelineStageFlags::COPY,
				.m_Access = render::AccessFlags::TRANSFER_READ,
				.m_Layout = render::TextureLayout::UNDEFINED,
			},
		},
		{
			.m_Usage = render::FrameGraphUsage::BUFFER_WRITE_IN_TRANSFER,
			.m_Name = "buffer write in transfer",
			.m_State =
			{
				.m_Stages = render::PipelineStageFlags::COPY,
				.m_Access = render::AccessFlags::TRANSFER_WRITE,
				.m_Layout = render::TextureLayout::UNDEFINED,
			},
		},
	};
	static_assert(
		sizeof USAGE_TABLE / sizeof USAGE_TABLE[0] == render::FRAME_GRAPH_USAGE_COUNT,
		"one usage table row per FrameGraphUsage"
	);

	constexpr bool IsUsageTableInEnumOrder()
	{
		for (u32 i = 0; i < render::FRAME_GRAPH_USAGE_COUNT; ++i)
		{
			if (static_cast<u32>(USAGE_TABLE[i].m_Usage) != i)
			{
				return false;
			}
		}

		return true;
	}

	static_assert(IsUsageTableInEnumOrder(), "usage table rows are in FrameGraphUsage order");
} // namespace

namespace
{
	// Appends the debug name of every other texture that shares the pool slot of texture `index`.
	void AppendSlotSharers(const render::FrameGraph& graph, size_t index, std::vector<std::string>& sharers)
	{
		const i32 poolSlot = graph.m_Textures[index].m_PoolSlot;

		for (size_t j = 0; j < graph.m_Textures.size(); ++j)
		{
			if (j != index && graph.m_Textures[j].m_PoolSlot == poolSlot)
			{
				sharers.push_back(graph.m_Textures[j].m_Desc.m_DebugName);
			}
		}
	}
} // namespace

namespace render
{
	// Appends the offset range of each placed slot alive at the same time as `slot` to `conflicts`.
	static void GatherTimeConflicts(
		const FrameGraphAliasingPlan& plan,
		const std::vector<u64>& slotBytes,
		const std::vector<i32>& first,
		const std::vector<i32>& last,
		const std::vector<u32>& placed,
		u32 slot,
		std::vector<std::pair<u64, u64>>& conflicts
	)
	{
		for (const u32 other : placed)
		{
			const bool overlapsInTime = first[slot] <= last[other] && first[other] <= last[slot];

			if (!overlapsInTime)
			{
				continue;
			}

			const u64 end = plan.m_Offsets[other] + slotBytes[other];
			conflicts.push_back({ plan.m_Offsets[other], end });
		}
	}

	void PlanAliasing(
		const render::FrameGraph& graph,
		const std::vector<u64>& slotBytes,
		const std::vector<u64>& slotAlignments,
		FrameGraphAliasingPlan& plan,
		FrameGraphAliasingScratch& scratch
	)
	{
		const size_t slotCount = slotBytes.size();
		plan.m_Offsets.assign(slotCount, 0);
		plan.m_IsPlaced.assign(slotCount, 0);
		plan.m_TotalBytes = 0;
		plan.m_UnaliasedBytes = 0;
		// Lifetime of a slot: the union of the compiled-pass ranges of the textures assigned to it this frame.
		std::vector<i32>& first = scratch.m_FirstCompiledPass;
		std::vector<i32>& last = scratch.m_LastCompiledPass;
		first.assign(slotCount, -1);
		last.assign(slotCount, -1);

		for (const render::FrameGraphTextureRecord& record : graph.m_Textures)
		{
			if (record.m_PoolSlot < 0 || static_cast<size_t>(record.m_PoolSlot) >= slotCount || record.m_FirstCompiledPass < 0)
			{
				continue;
			}

			const size_t slot = static_cast<size_t>(record.m_PoolSlot);
			first[slot] = first[slot] < 0 ? record.m_FirstCompiledPass
				: std::min(first[slot], record.m_FirstCompiledPass);

			last[slot] = std::max(last[slot], record.m_LastCompiledPass);
		}

		std::vector<u32>& order = scratch.m_Order;
		order.clear();

		for (u32 slot = 0; slot < slotCount; ++slot)
		{
			if (first[slot] >= 0 && slotBytes[slot] > 0)
			{
				order.push_back(slot);
			}
		}

		std::sort
		(
			order.begin(),
			order.end(),
			[&](u32 a, u32 b)
			{
				return slotBytes[a] != slotBytes[b] ? slotBytes[a] > slotBytes[b] : a < b;
			}
		);

		std::vector<u32>& placed = scratch.m_Placed;
		std::vector<std::pair<u64, u64>>& conflicts = scratch.m_Conflicts;
		placed.clear();

		for (const u32 slot : order)
		{
			const u64 alignment = std::max<u64>(1, slot < slotAlignments.size() ? slotAlignments[slot] : 1);

			// Only a placed slot alive at the same time can block an offset: gather those once, then one sweep over that short
			// list finds the offset instead of testing candidate offsets against every placed slot.
			conflicts.clear();

			GatherTimeConflicts(plan, slotBytes, first, last, placed, slot, conflicts);

			plan.m_Offsets[slot] = FirstFitOffset(conflicts, slotBytes[slot], alignment);

			plan.m_IsPlaced[slot] = 1;
			plan.m_TotalBytes = std::max(plan.m_TotalBytes, plan.m_Offsets[slot] + slotBytes[slot]);
			plan.m_UnaliasedBytes += slotBytes[slot];
			placed.push_back(slot);
		}
	}

	static void UpdateTrackedState(render::ResourceState& state, const render::ResourceState& after, bool isBuffer)
	{
		if (render::HasWriteAccess(after.m_Access))
		{
			state = after;

			return;
		}

		state.m_Stages = state.m_Stages | after.m_Stages;
		state.m_Access = state.m_Access | after.m_Access;

		if (!isBuffer)
		{
			state.m_Layout = after.m_Layout;
		}
	}

	static bool AccumulateAliasedPriorState(
		const FrameGraphAliasingPlan& plan,
		const std::vector<u64>& slotBytes,
		const std::vector<u32>& placedByOffset,
		const std::vector<u64>& maxEndPrefix,
		const std::vector<i32>& lastPass,
		const std::vector<render::ResourceState>& slotState,
		const std::vector<u8>& slotHasState,
		u32 slot,
		i32 compiledPass,
		render::ResourceState& aliasBefore
	)
	{
		const u64 begin = plan.m_Offsets[slot];
		const u64 end = begin + slotBytes[slot];
		bool hasOverlap = false;

		// Skip every placed slot whose prefix max end is at or before `begin`: none of them can overlap [begin, end),
		// and `placedByOffset` is sorted by offset so the loop stops at the first slot starting at or past `end`.
		const auto firstIt = std::upper_bound(maxEndPrefix.begin(), maxEndPrefix.end(), begin);
		const size_t firstIndex = static_cast<size_t>(firstIt - maxEndPrefix.begin());

		for (size_t i = firstIndex; i < placedByOffset.size(); ++i)
		{
			const u32 other = placedByOffset[i];

			if (plan.m_Offsets[other] >= end)
			{
				break;
			}

			if (slotHasState[other] == 0)
			{
				continue;
			}

			const bool isSameSlotReuse = other == slot;
			const bool isCrossSlotAlias = !isSameSlotReuse && lastPass[other] < compiledPass && plan.m_IsPlaced[other] != 0 &&
				plan.m_Offsets[other] < end && begin < plan.m_Offsets[other] + slotBytes[other];

			if (isSameSlotReuse || isCrossSlotAlias)
			{
				aliasBefore.m_Stages = aliasBefore.m_Stages | slotState[other].m_Stages;
				aliasBefore.m_Access = aliasBefore.m_Access | slotState[other].m_Access;
				hasOverlap = true;
			}
		}

		return hasOverlap;
	}

	static void GatherPassAliasHandoff(
		const render::FrameGraph& graph,
		const FrameGraphAliasingPlan& plan,
		const std::vector<u64>& slotBytes,
		const std::vector<u32>& placedByOffset,
		const std::vector<u64>& maxEndPrefix,
		const std::vector<i32>& lastPass,
		const std::vector<render::ResourceState>& slotState,
		const std::vector<u8>& slotHasState,
		u32 compiledPass,
		render::ResourceState& aliasBefore,
		render::ResourceState& aliasAfter
	)
	{
		const render::FrameGraphCompiledPass& group = graph.m_CompiledPasses[compiledPass];
		const u32 endRow =
			std::min<u32>(group.m_FirstTransition + group.m_TransitionCount, static_cast<u32>(graph.m_Transitions.size()));

		for (u32 row = group.m_FirstTransition; row < endRow; ++row)
		{
			const FrameGraphTransition& tr = graph.m_Transitions[row];

			const bool isKnownTexture = tr.m_Resource < graph.m_Textures.size();

			if (tr.m_IsBuffer || !isKnownTexture)
			{
				continue;
			}

			const render::FrameGraphTextureRecord& tex = graph.m_Textures[tr.m_Resource];
			const size_t slotCount = slotBytes.size();
			const bool hasPoolSlot = tex.m_PoolSlot >= 0 && static_cast<size_t>(tex.m_PoolSlot) < slotCount;
			const bool isFirstUse = tex.m_FirstCompiledPass == static_cast<i32>(compiledPass);

			if (!hasPoolSlot || !isFirstUse)
			{
				continue;
			}

			const u32 slot = static_cast<u32>(tex.m_PoolSlot);

			if (plan.m_IsPlaced[slot] == 0)
			{
				continue;
			}

			const bool hasOverlap = AccumulateAliasedPriorState
			(
				plan,
				slotBytes,
				placedByOffset,
				maxEndPrefix,
				lastPass,
				slotState,
				slotHasState,
				slot,
				static_cast<i32>(compiledPass),
				aliasBefore
			);

			if (hasOverlap)
			{
				aliasAfter.m_Stages = aliasAfter.m_Stages | tr.m_After.m_Stages;
				aliasAfter.m_Access = aliasAfter.m_Access | tr.m_After.m_Access;
			}
		}
	}

	// The placed slots by ascending offset (ties by slot), plus the prefix maximum of each slot's end offset so the overlap
	// scan of a first use can skip earlier slots that end at or before its start.
	static void SortPlacedByOffset(
		const FrameGraphAliasingPlan& plan,
		const std::vector<u64>& slotBytes,
		size_t slotCount,
		std::vector<u32>& out,
		std::vector<u64>& maxEndPrefix
	)
	{
		out.clear();

		for (u32 slot = 0; slot < slotCount; ++slot)
		{
			if (plan.m_IsPlaced[slot] != 0)
			{
				out.push_back(slot);
			}
		}

		std::sort
		(
			out.begin(),
			out.end(),
			[&plan](u32 a, u32 b)
			{
				return plan.m_Offsets[a] != plan.m_Offsets[b] ? plan.m_Offsets[a] < plan.m_Offsets[b] : a < b;
			}
		);

		maxEndPrefix.resize(out.size());
		u64 runningMaxEnd = 0;

		for (size_t i = 0; i < out.size(); ++i)
		{
			const u32 slot = out[i];
			runningMaxEnd = std::max(runningMaxEnd, plan.m_Offsets[slot] + slotBytes[slot]);
			maxEndPrefix[i] = runningMaxEnd;
		}
	}

	// Folds the transitions of compiled pass `compiledPass` into the tracked state of the placed pool slots they touch.
	static void TrackPlacedSlotStates(
		const render::FrameGraph& graph,
		const FrameGraphAliasingPlan& plan,
		u32 compiledPass,
		std::vector<render::ResourceState>& slotState,
		std::vector<u8>& slotHasState
	)
	{
		const size_t slotCount = slotState.size();
		const render::FrameGraphCompiledPass& group = graph.m_CompiledPasses[compiledPass];
		const u32 endRow =
			std::min<u32>(group.m_FirstTransition + group.m_TransitionCount, static_cast<u32>(graph.m_Transitions.size()));

		for (u32 row = group.m_FirstTransition; row < endRow; ++row)
		{
			const FrameGraphTransition& tr = graph.m_Transitions[row];
			const bool isKnownTexture = tr.m_Resource < graph.m_Textures.size();

			if (tr.m_IsBuffer || !isKnownTexture)
			{
				continue;
			}

			const i32 slot = graph.m_Textures[tr.m_Resource].m_PoolSlot;
			const bool hasPoolSlot = slot >= 0 && static_cast<size_t>(slot) < slotCount;

			if (!hasPoolSlot)
			{
				continue;
			}

			if (plan.m_IsPlaced[slot] == 0)
			{
				continue;
			}

			slotHasState[static_cast<size_t>(slot)] = 1;
			UpdateTrackedState(slotState[static_cast<size_t>(slot)], tr.m_After, false);
		}
	}

	void PlanAliasingBarriers(
		const render::FrameGraph& graph,
		const FrameGraphAliasingPlan& plan,
		const std::vector<u64>& slotBytes,
		FrameGraphAliasingScratch& scratch,
		std::vector<FrameGraphAliasBarrier>& out
	)
	{
		out.clear();

		const size_t slotCount = slotBytes.size();
		const size_t placedCount = plan.m_IsPlaced.size();
		const size_t offsetCount = plan.m_Offsets.size();
		const bool hasNoPasses = graph.m_CompiledPasses.empty();
		const bool hasNoSlots = slotBytes.empty();
		const bool isPlanShort = placedCount < slotCount || offsetCount < slotCount;

		if (plan.m_TotalBytes == 0 || hasNoPasses || hasNoSlots || isPlanShort)
		{
			return;
		}

		std::vector<i32>& lastPass = scratch.m_LastCompiledPass;
		lastPass.assign(slotCount, -1);

		for (const render::FrameGraphTextureRecord& record : graph.m_Textures)
		{
			if (record.m_PoolSlot >= 0 && static_cast<size_t>(record.m_PoolSlot) < slotCount && record.m_FirstCompiledPass >= 0)
			{
				const size_t slot = static_cast<size_t>(record.m_PoolSlot);
				lastPass[slot] = std::max(lastPass[slot], record.m_LastCompiledPass);
			}
		}

		std::vector<render::ResourceState>& slotState = scratch.m_SlotStates;
		std::vector<u8>& slotHasState = scratch.m_SlotHasState;
		slotState.assign(slotCount, render::ResourceState{});
		slotHasState.assign(slotCount, 0);

		std::vector<u32>& placedByOffset = scratch.m_Order;
		std::vector<u64>& maxEndPrefix = scratch.m_PlacedMaxEnd;
		SortPlacedByOffset(plan, slotBytes, slotCount, placedByOffset, maxEndPrefix);

		for (u32 p = 0; p < graph.m_CompiledPasses.size(); ++p)
		{
			render::ResourceState aliasBefore;
			render::ResourceState aliasAfter;
			GatherPassAliasHandoff
			(
				graph,
				plan,
				slotBytes,
				placedByOffset,
				maxEndPrefix,
				lastPass,
				slotState,
				slotHasState,
				p,
				aliasBefore,
				aliasAfter
			);

			if (aliasBefore.m_Stages != render::PipelineStageFlags::NONE &&
				aliasAfter.m_Stages != render::PipelineStageFlags::NONE)
			{
				out.push_back(
				{
					.m_CompiledPass = p,
					.m_Before = aliasBefore,
					.m_After = aliasAfter,
				});
			}

			TrackPlacedSlotStates(graph, plan, p, slotState, slotHasState);
		}
	}

	// Folds the transitions of compiled pass `compiledPass` into the tracked states of the resources they touch.
	static void TrackPrefixGroupStates(
		const render::FrameGraph& graph,
		u32 compiledPass,
		std::span<ResourceState> textureStates,
		std::span<u8> textureTouched,
		std::span<ResourceState> bufferStates,
		std::span<u8> bufferTouched
	)
	{
		const render::FrameGraphCompiledPass& group = graph.m_CompiledPasses[compiledPass];
		const u32 endRow =
			std::min<u32>(group.m_FirstTransition + group.m_TransitionCount, static_cast<u32>(graph.m_Transitions.size()));

		for (u32 row = group.m_FirstTransition; row < endRow; ++row)
		{
			const FrameGraphTransition& tr = graph.m_Transitions[row];
			const bool isKnownBuffer = tr.m_Resource < graph.m_Buffers.size();
			const bool isKnownTexture = tr.m_Resource < graph.m_Textures.size();

			if (tr.m_IsBuffer && isKnownBuffer)
			{
				bufferTouched[tr.m_Resource] = 1;
				UpdateTrackedState(bufferStates[tr.m_Resource], tr.m_After, true);
			}
			else if (!tr.m_IsBuffer && isKnownTexture)
			{
				textureTouched[tr.m_Resource] = 1;
				UpdateTrackedState(textureStates[tr.m_Resource], tr.m_After, false);
			}
		}
	}

	void PlanPrefixExitTransitions(
		const render::FrameGraph& graph,
		u32 recordedTransitionGroupCount,
		FrameGraphAliasingScratch& scratch,
		std::vector<FrameGraphTransition>& out
	)
	{
		out.clear();

		const u32 groupCount = std::min<u32>(recordedTransitionGroupCount, static_cast<u32>(graph.m_CompiledPasses.size()));

		const size_t textureCount = graph.m_Textures.size();
		const size_t resourceCount = textureCount + graph.m_Buffers.size();
		scratch.m_SlotStates.assign(resourceCount, render::FRAME_GRAPH_IMPORTED_ENTRY_STATE);
		scratch.m_SlotHasState.assign(resourceCount, 0);
		const std::span<ResourceState> states(scratch.m_SlotStates);
		const std::span<u8> touched(scratch.m_SlotHasState);
		const auto textureStates = states.first(textureCount);
		const auto textureTouched = touched.first(textureCount);
		const auto bufferStates = states.subspan(textureCount);
		const auto bufferTouched = touched.subspan(textureCount);

		for (ResourceState& state : bufferStates)
		{
			state.m_Layout = render::TextureLayout::UNDEFINED;
		}

		for (u32 g = 0; g < groupCount; ++g)
		{
			TrackPrefixGroupStates(graph, g, textureStates, textureTouched, bufferStates, bufferTouched);
		}

		for (u32 t = 0; t < graph.m_Textures.size(); ++t)
		{
			const render::ResourceState& current = textureStates[t];

			const bool hasWriteAccess = render::HasWriteAccess(current.m_Access);
			const bool isChangedFromExternal = current.m_Layout != render::TextureLayout::EXTERNAL || hasWriteAccess;

			if (graph.m_Textures[t].m_IsImported && textureTouched[t] != 0 && isChangedFromExternal)
			{
				out.push_back(
				{
					.m_IsBuffer = false,
					.m_Resource = t,
					.m_Before = current,
					.m_After = render::FRAME_GRAPH_IMPORTED_EXIT_STATE,
				});
			}
		}

		render::ResourceState bufferExit = render::FRAME_GRAPH_IMPORTED_EXIT_STATE;
		bufferExit.m_Layout = render::TextureLayout::UNDEFINED;

		for (u32 b = 0; b < graph.m_Buffers.size(); ++b)
		{
			const bool hasWriteAccess = render::HasWriteAccess(bufferStates[b].m_Access);

			if (bufferTouched[b] != 0 && hasWriteAccess)
			{
				out.push_back(
				{
					.m_IsBuffer = true,
					.m_Resource = b,
					.m_Before = bufferStates[b],
					.m_After = bufferExit,
				});
			}
		}
	}

	const char* LoadOpName(render::LoadOp op)
	{
		switch (op)
		{
			case render::LoadOp::LOAD: return "LOAD";
			case render::LoadOp::CLEAR: return "CLEAR";
			case render::LoadOp::DONT_CARE: return "DONT_CARE";
		}

		return "?";
	}

	const char* StoreOpName(render::StoreOp op)
	{
		return op == render::StoreOp::STORE ? "STORE" : "DONT_CARE";
	}

	const char* PassTypeName(render::FrameGraphPassType type)
	{
		switch (type)
		{
			case render::FrameGraphPassType::RENDER: return "render pass";
			case render::FrameGraphPassType::COPY: return "copy";
			case render::FrameGraphPassType::COMPUTE: return "compute";
			case render::FrameGraphPassType::TRANSFER: return "transfer";
		}

		return "?";
	}

	const char* HazardName(render::FrameGraphHazard hazard)
	{
		switch (hazard)
		{
			case render::FrameGraphHazard::READ_AFTER_WRITE: return "RAW";
			case render::FrameGraphHazard::WRITE_AFTER_READ: return "WAR";
			case render::FrameGraphHazard::WRITE_AFTER_WRITE: return "WAW";
		}

		return "?";
	}

	render::ResourceState GetUsageState(render::FrameGraphUsage usage)
	{
		const u32 index = static_cast<u32>(usage);

		return index < render::FRAME_GRAPH_USAGE_COUNT ? USAGE_TABLE[index].m_State : render::ResourceState{};
	}

	const char* UsageName(render::FrameGraphUsage usage)
	{
		const u32 index = static_cast<u32>(usage);

		return index < render::FRAME_GRAPH_USAGE_COUNT ? USAGE_TABLE[index].m_Name : "?";
	}

	const char* TextureLayoutName(render::TextureLayout layout)
	{
		switch (layout)
		{
			case render::TextureLayout::UNDEFINED: return "undefined";
			case render::TextureLayout::EXTERNAL: return "external";
			case render::TextureLayout::COLOR_ATTACHMENT: return "colour attachment";
			case render::TextureLayout::DEPTH_ATTACHMENT: return "depth attachment";
			case render::TextureLayout::SHADER_READ: return "shader read";
			case render::TextureLayout::STORAGE: return "storage";
			case render::TextureLayout::TRANSFER_SOURCE: return "transfer source";
			case render::TextureLayout::TRANSFER_DESTINATION: return "transfer destination";
		}

		return "?";
	}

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

	render::FrameGraphTexture AddTexture(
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
	void AppendPassRow(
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

	bool SameTexture(render::FrameGraphTexture a, render::FrameGraphTexture b)
	{
		return a.m_Index == b.m_Index;
	}
} // namespace

namespace render
{

	render::FrameGraphTexture ImportTexture(
		render::FrameGraph& graph,
		const render::FrameGraphTextureDesc& desc,
		bool hasContent,
		u64 userData
	)
	{
		return AddTexture(graph, desc, true, hasContent, userData);
	}

	render::FrameGraphBuffer ImportBuffer(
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
	static u32 RunGroupPrepares(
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

	render::FrameGraphTexture CreateTransientTexture(
		render::FrameGraphPassBuilder& builder,
		const render::FrameGraphTextureDesc& desc
	)
	{
		const render::FrameGraphTexture texture = AddTexture(*builder.m_Graph, desc, false, false, 0);
		AppendPassRow(builder, builder.m_Graph->m_PassCreatedTextures, BuilderPass(builder).m_CreatedTextures, texture);

		return texture;
	}

	void WriteColorAttachment(
		render::FrameGraphPassBuilder& builder,
		render::FrameGraphTexture texture,
		const render::FrameGraphAttachmentDesc& desc
	)
	{
		const render::FrameGraphAttachment attachment = { .m_Texture = texture, .m_Desc = desc };
		AppendPassRow(builder, builder.m_Graph->m_PassColorAttachments, BuilderPass(builder).m_ColorAttachments, attachment);
	}

	void WriteDepthAttachment(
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

		builder.m_Graph->m_Passes[builder.m_PassIndex].m_DepthAttachment = { .m_Texture = texture,
			.m_Desc = desc };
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
} // namespace render

namespace
{
	// One texture into a list of the two collectors below. CompileFrameGraph reserves its lists for the largest
	// pass, so nothing allocates there; BuildDebugView's list grows, and out of memory only leaves a texture out
	// of the debug view, which is why the result is ignored.
	void AddCollectedTexture(core::Array<render::FrameGraphTexture>& list, render::FrameGraphTexture texture)
	{
		MARK_UNUSED(core::Push(list, texture));
	}

	// Textures a pass reads (their contents matter to it).
	void CollectReadTextures(
		const render::FrameGraph& graph,
		const render::FrameGraphPassRecord& pass,
		core::Array<render::FrameGraphTexture>& out
	)
	{
		core::Clear(out);

		for (const render::FrameGraphTexture t : render::GetRows(graph.m_PassSampledTextures, pass.m_SampledTextures))
		{
			AddCollectedTexture(out, t);
		}

		for (const render::FrameGraphTexture t : render::GetRows(graph.m_PassStorageReadTextures, pass.m_StorageReadTextures))
		{
			AddCollectedTexture(out, t);
		}

		for (const render::FrameGraphAttachment& c : render::GetRows(graph.m_PassColorAttachments, pass.m_ColorAttachments))
		{
			if (c.m_Desc.m_KeepsContents)
			{
				AddCollectedTexture(out, c.m_Texture);
			}
		}

		const render::FrameGraphAttachment& depthAttachment = pass.m_DepthAttachment;
		const bool hasDepthTexture = IsValid(depthAttachment.m_Texture);

		if (hasDepthTexture && depthAttachment.m_Desc.m_KeepsContents)
		{
			AddCollectedTexture(out, depthAttachment.m_Texture);
		}

		if (IsValid(pass.m_ReadbackSource))
		{
			AddCollectedTexture(out, pass.m_ReadbackSource);
		}
	}

	// Textures a pass writes.
	void CollectWrittenTextures(
		const render::FrameGraph& graph,
		const render::FrameGraphPassRecord& pass,
		core::Array<render::FrameGraphTexture>& out
	)
	{
		core::Clear(out);

		for (const render::FrameGraphAttachment& c : render::GetRows(graph.m_PassColorAttachments, pass.m_ColorAttachments))
		{
			AddCollectedTexture(out, c.m_Texture);

			// the resolve at the end of the pass writes its target
			if (IsValid(c.m_Desc.m_ResolveTarget))
			{
				AddCollectedTexture(out, c.m_Desc.m_ResolveTarget);
			}
		}

		const render::FrameGraphAttachment& depthAttachment = pass.m_DepthAttachment;

		if (IsValid(depthAttachment.m_Texture))
		{
			AddCollectedTexture(out, depthAttachment.m_Texture);

			// a depth resolve writes its target too
			const render::FrameGraphTexture depthResolve = depthAttachment.m_Desc.m_ResolveTarget;

			if (IsValid(depthResolve))
			{
				AddCollectedTexture(out, depthResolve);
			}
		}

		for (const render::FrameGraphTexture t : render::GetRows(graph.m_PassStorageWriteTextures, pass.m_StorageWriteTextures))
		{
			AddCollectedTexture(out, t);
		}
	}

	// Per resource while validation walks the surviving passes in order: the first and the newest pass that writes it,
	// -1 = none so far. A pass notes its writes before its reads are checked, so "an earlier pass wrote it" is a first
	// writer in front of the pass and "this pass writes it" is the newest writer being the pass itself.
	struct ResourceWriters
	{
		i32 m_FirstWriter = -1;
		i32 m_LastWriter = -1;
	};

	void NoteWriter(ResourceWriters& writers, i32 pass)
	{
		if (writers.m_FirstWriter < 0)
		{
			writers.m_FirstWriter = pass;
		}

		writers.m_LastWriter = pass;
	}

	bool HasEarlierWriter(const ResourceWriters& writers, i32 pass)
	{
		return writers.m_FirstWriter >= 0 && writers.m_FirstWriter < pass;
	}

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

	// Error path only. `pass` and `texture` already live in the graph's storage (or are literals); the message is formatted and
	// copied there, so the row stays plain data.
	void AddDiagnostic(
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
		graph.m_Diagnostics.push_back(
		{
			.m_Code = code,
			.m_PassName = pass,
			.m_TextureName = texture,
			.m_Message = CopyName(graph, message),
		});
	}

	// Size, format, sample count and storage usage: what a pool slot's texture is made for (a multisampled texture never shares a
	// slot with a single-sample one of the same size; a compute-writable one never shares with a plain one).
	bool HaveSameSizeAndFormat(const render::FrameGraphTextureDesc& a, const render::FrameGraphTextureDesc& b)
	{
		return a.m_Width == b.m_Width && a.m_Height == b.m_Height && a.m_Format == b.m_Format &&
			a.m_SampleCount == b.m_SampleCount && a.m_IsComputeWritable == b.m_IsComputeWritable;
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
	// Compile gives each transient, in the order of first use, the lowest-numbered free slot of its size and format, else
	// the lowest-numbered released slot, else a new one. First uses only move forward, so a slot that is free stays free
	// until it is taken: the free slots are kept in one min-heap per size and format and the taken ones in a heap ordered
	// by the compiled pass they are busy until, and no transient has to look through the whole pool.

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
	bool BuildFreeSlotLists(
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

	// ------------------------------------------------------------------------------------------------ planned transitions
	// What one compiled pass needs of one resource: the combined state of all its uses there, and whether the old contents can be
	// thrown away (an attachment the pass clears or overwrites).
	struct ResourceNeed
	{
		bool m_IsBuffer = false;
		u32 m_Resource = 0;
		render::ResourceState m_State;
		bool m_IsDiscard = false;
	};

	// Where a resource stands while the passes are walked in order.
	//   m_Current: the union of every use since the last write, the write included, and the layout it is in now; it is the "before"
	//              of the next transition (a later write waits for all of those reads, a later read for that write);
	//   m_SyncedRead*: the read stages and accesses a transition has already made the last write visible to; a read inside them
	//              needs no new transition.
	struct ResourceTrack
	{
		render::ResourceState m_Current;
		render::PipelineStageFlags m_SyncedReadStages = render::PipelineStageFlags::NONE;
		render::AccessFlags m_SyncedReadAccess = render::AccessFlags::NONE;
	};

	bool Covers(render::PipelineStageFlags have, render::PipelineStageFlags want)
	{
		return (static_cast<u32>(want) & ~static_cast<u32>(have)) == 0;
	}

	bool Covers(render::AccessFlags have, render::AccessFlags want)
	{
		return (static_cast<u32>(want) & ~static_cast<u32>(have)) == 0;
	}

	render::FrameGraphUsage SampledUsage(render::FrameGraphPassType type)
	{
		return type == render::FrameGraphPassType::RENDER ? render::FrameGraphUsage::SAMPLED_IN_RENDER
														  : render::FrameGraphUsage::SAMPLED_IN_COMPUTE;
	}

	render::FrameGraphUsage BufferReadUsage(render::FrameGraphPassType type)
	{
		switch (type)
		{
			case render::FrameGraphPassType::RENDER: return render::FrameGraphUsage::BUFFER_READ_IN_RENDER;
			case render::FrameGraphPassType::COMPUTE: return render::FrameGraphUsage::BUFFER_READ_IN_COMPUTE;
			case render::FrameGraphPassType::COPY:
			case render::FrameGraphPassType::TRANSFER: return render::FrameGraphUsage::BUFFER_READ_IN_TRANSFER;
		}

		return render::FrameGraphUsage::BUFFER_READ_IN_COMPUTE;
	}

	render::FrameGraphUsage BufferWriteUsage(render::FrameGraphPassType type)
	{
		switch (type)
		{
			case render::FrameGraphPassType::RENDER: return render::FrameGraphUsage::BUFFER_WRITE_IN_RENDER;
			case render::FrameGraphPassType::COMPUTE: return render::FrameGraphUsage::BUFFER_WRITE_IN_COMPUTE;
			case render::FrameGraphPassType::COPY:
			case render::FrameGraphPassType::TRANSFER: return render::FrameGraphUsage::BUFFER_WRITE_IN_TRANSFER;
		}

		return render::FrameGraphUsage::BUFFER_WRITE_IN_COMPUTE;
	}

	// Adds one use to the needs of the compiled pass. Two uses of one resource combine: the stages and accesses add up; two
	// different layouts can only be a sample and a storage use of one texture in a compute pass, which share the storage layout.
	bool AddNeed(core::Array<ResourceNeed>& needs, bool isBuffer, u32 resource, render::FrameGraphUsage usage, bool isDiscard)
	{
		const render::ResourceState state = render::GetUsageState(usage);

		for (ResourceNeed& need : needs)
		{
			const bool isSameResource = need.m_IsBuffer == isBuffer && need.m_Resource == resource;

			if (!isSameResource)
			{
				continue;
			}

			need.m_State.m_Stages = need.m_State.m_Stages | state.m_Stages;
			need.m_State.m_Access = need.m_State.m_Access | state.m_Access;

			if (need.m_State.m_Layout != state.m_Layout)
			{
				need.m_State.m_Layout = render::TextureLayout::STORAGE;
			}

			need.m_IsDiscard &= isDiscard;

			return true;
		}

		return core::Push
		(
			needs,
			{
				.m_IsBuffer = isBuffer,
				.m_Resource = resource,
				.m_State = state,
				.m_IsDiscard = isDiscard,
			}
		);
	}

	// Whether the compiled pass starts `texture` without loading it (a clear or a don't-care load).
	static bool IsDiscardedAttachment(
		const render::FrameGraph& graph,
		const render::FrameGraphCompiledPass& compiledPass,
		render::FrameGraphTexture texture
	)
	{
		for (const render::FrameGraphAttachmentPlan& attachment :
			 render::GetRows(graph.m_CompiledColorAttachments, compiledPass.m_ColorAttachments))
		{
			if (SameTexture(attachment.m_Texture, texture))
			{
				return attachment.m_LoadOp != render::LoadOp::LOAD;
			}
		}

		const bool isDepthTexture = SameTexture(compiledPass.m_DepthAttachment.m_Texture, texture);

		if (compiledPass.m_HasDepth && isDepthTexture)
		{
			return compiledPass.m_DepthAttachment.m_LoadOp != render::LoadOp::LOAD;
		}

		return false;
	}

	// The uses of the colour and depth attachments of one declared pass, with the resolve targets they write.
	// False when `needs` is out of memory.
	static bool CollectAttachmentNeeds(
		const render::FrameGraph& graph,
		const render::FrameGraphCompiledPass& compiledPass,
		const render::FrameGraphPassRecord& pass,
		core::Array<ResourceNeed>& needs
	)
	{
		bool isOk = true;

		for (const render::FrameGraphAttachment& color : render::GetRows(graph.m_PassColorAttachments, pass.m_ColorAttachments))
		{
			const render::FrameGraphUsage usage = color.m_Desc.m_KeepsContents
				? render::FrameGraphUsage::COLOR_ATTACHMENT_READ_WRITE
				: render::FrameGraphUsage::COLOR_ATTACHMENT_WRITE;
			isOk &= AddNeed
			(
				needs,
				false,
				color.m_Texture.m_Index,
				usage,
				IsDiscardedAttachment(graph, compiledPass, color.m_Texture)
			);

			// The resolve writes every pixel of its target as a colour attachment write: the old contents go.
			if (IsValid(color.m_Desc.m_ResolveTarget))
			{
				const u32 target = color.m_Desc.m_ResolveTarget.m_Index;
				isOk &= AddNeed(needs, false, target, render::FrameGraphUsage::COLOR_ATTACHMENT_WRITE, true);
			}
		}

		const render::FrameGraphAttachment& depthAttachment = pass.m_DepthAttachment;

		if (!IsValid(depthAttachment.m_Texture))
		{
			return isOk;
		}

		isOk &= AddNeed
		(
			needs,
			false,
			depthAttachment.m_Texture.m_Index,
			render::FrameGraphUsage::DEPTH_ATTACHMENT,
			IsDiscardedAttachment(graph, compiledPass, depthAttachment.m_Texture)
		);

		// The depth resolve writes every pixel of its target: the old contents go.
		const render::FrameGraphTexture depthResolve = depthAttachment.m_Desc.m_ResolveTarget;

		if (IsValid(depthResolve))
		{
			isOk &= AddNeed(needs, false, depthResolve.m_Index, render::FrameGraphUsage::DEPTH_RESOLVE_WRITE, true);
		}

		return isOk;
	}

	// Every use of a resource by the declared passes of one compiled pass, combined per resource. False when `needs` is out of memory.
	bool CollectNeeds(
		const render::FrameGraph& graph,
		const render::FrameGraphCompiledPass& compiledPass,
		core::Array<ResourceNeed>& needs
	)
	{
		core::Clear(needs);
		bool isOk = true;

		for (const u32 passIndex : render::GetRows(graph.m_CompiledDeclaredPasses, compiledPass.m_DeclaredPasses))
		{
			const render::FrameGraphPassRecord& pass = graph.m_Passes[passIndex];

			isOk &= CollectAttachmentNeeds(graph, compiledPass, pass, needs);

			for (const render::FrameGraphTexture texture : render::GetRows(graph.m_PassSampledTextures, pass.m_SampledTextures))
			{
				isOk &= AddNeed(needs, false, texture.m_Index, SampledUsage(pass.m_Type), false);
			}

			for (const render::FrameGraphTexture texture :
				 render::GetRows(graph.m_PassStorageReadTextures, pass.m_StorageReadTextures))
			{
				isOk &= AddNeed(needs, false, texture.m_Index, render::FrameGraphUsage::STORAGE_READ, false);
			}

			for (const render::FrameGraphTexture texture :
				 render::GetRows(graph.m_PassStorageWriteTextures, pass.m_StorageWriteTextures))
			{
				const render::FrameGraphUsage usage = pass.m_Type == render::FrameGraphPassType::TRANSFER
					? render::FrameGraphUsage::TEXTURE_WRITE_IN_TRANSFER
					: render::FrameGraphUsage::STORAGE_WRITE;
				isOk &= AddNeed(needs, false, texture.m_Index, usage, false);
			}

			if (IsValid(pass.m_ReadbackSource))
			{
				isOk &= AddNeed(needs, false, pass.m_ReadbackSource.m_Index, render::FrameGraphUsage::READBACK, false);
			}

			for (const render::FrameGraphBuffer buffer : render::GetRows(graph.m_PassReadBuffers, pass.m_ReadBuffers))
			{
				isOk &= AddNeed(needs, true, buffer.m_Index, BufferReadUsage(pass.m_Type), false);
			}

			for (const render::FrameGraphBuffer buffer : render::GetRows(graph.m_PassWriteBuffers, pass.m_WriteBuffers))
			{
				isOk &= AddNeed(needs, true, buffer.m_Index, BufferWriteUsage(pass.m_Type), false);
			}
		}

		return isOk;
	}

	// Moves one resource to what a pass needs, recording a transition when one is owed:
	//   * the pass writes (it must wait for every earlier read and write: write after read, write after write);
	//   * the layout changes, or the pass throws the contents away;
	//   * the pass reads at a stage or with an access that no transition since the last write has covered (read after write).
	// A read already covered (a second sample at the same stage) records nothing.
	void MoveTo(render::FrameGraph& graph, ResourceTrack& track, const ResourceNeed& need)
	{
		const render::ResourceState& next = need.m_State;
		const bool isWrite = render::HasWriteAccess(next.m_Access);
		const bool isLayoutChange = !need.m_IsBuffer && (next.m_Layout != track.m_Current.m_Layout || need.m_IsDiscard);

		const bool areStagesCovered = Covers(track.m_SyncedReadStages, next.m_Stages);
		const bool isAccessCovered = Covers(track.m_SyncedReadAccess, next.m_Access);
		const bool isCoveredRead = areStagesCovered && isAccessCovered;

		if (isWrite || isLayoutChange || !isCoveredRead)
		{
			render::ResourceState before = track.m_Current;

			if (need.m_IsDiscard)
			{
				before.m_Layout = render::TextureLayout::UNDEFINED;
			}

			graph.m_Transitions.push_back(
			{
				.m_IsBuffer = need.m_IsBuffer,
				.m_Resource = need.m_Resource,
				.m_Before = before,
				.m_After = next,
			});
		}

		if (isWrite)
		{
			track.m_Current = next;
			track.m_SyncedReadStages = render::PipelineStageFlags::NONE;
			track.m_SyncedReadAccess = render::AccessFlags::NONE;

			return;
		}

		// A layout change writes the texture: only the stages of its own transition have seen it.
		if (isLayoutChange)
		{
			track.m_SyncedReadStages = render::PipelineStageFlags::NONE;
			track.m_SyncedReadAccess = render::AccessFlags::NONE;
		}

		track.m_Current.m_Stages = track.m_Current.m_Stages | next.m_Stages;
		track.m_Current.m_Access = track.m_Current.m_Access | next.m_Access;
		track.m_Current.m_Layout = next.m_Layout;
		track.m_SyncedReadStages = track.m_SyncedReadStages | next.m_Stages;
		track.m_SyncedReadAccess = track.m_SyncedReadAccess | next.m_Access;
	}

	bool ReserveTransitionScratch(
		core::Array<ResourceTrack>& textureTracks,
		core::Array<ResourceTrack>& bufferTracks,
		core::Array<ResourceNeed>& needs,
		size_t textureCount,
		size_t bufferCount
	)
	{
		const bool hasTextureTracks = core::SetCount(textureTracks, textureCount);

		if (!hasTextureTracks)
		{
			return false;
		}

		const bool hasBufferTracks = core::SetCount(bufferTracks, bufferCount);

		if (!hasBufferTracks)
		{
			return false;
		}

		const bool hasNeeds = core::Reserve(needs, textureCount + bufferCount);

		return hasNeeds;
	}

	// False when `frame` is out of memory.
	bool PlanTransitions(render::FrameGraph& graph, core::Allocator frame)
	{
		graph.m_Transitions.clear();
		core::Array<ResourceTrack> textureTracks(frame);
		core::Array<ResourceTrack> bufferTracks(frame);
		core::Array<ResourceNeed> needs(frame);

		// A compiled pass needs each resource once (uses of one resource combine), so the resource count bounds `needs`.
		const bool isReserved =
			ReserveTransitionScratch(textureTracks, bufferTracks, needs, graph.m_Textures.size(), graph.m_Buffers.size());

		if (!isReserved)
		{
			return false;
		}

		for (size_t t = 0; t < graph.m_Textures.size(); ++t)
		{
			textureTracks[t].m_Current = graph.m_Textures[t].m_IsImported
				? render::FRAME_GRAPH_IMPORTED_ENTRY_STATE
																		  : render::FRAME_GRAPH_TRANSIENT_ENTRY_STATE;
		}

		for (ResourceTrack& track : bufferTracks)
		{
			track.m_Current = render::FRAME_GRAPH_IMPORTED_ENTRY_STATE;
			track.m_Current.m_Layout = render::TextureLayout::UNDEFINED;
		}

		for (render::FrameGraphCompiledPass& compiledPass : graph.m_CompiledPasses)
		{
			compiledPass.m_FirstTransition = static_cast<u32>(graph.m_Transitions.size());

			if (!CollectNeeds(graph, compiledPass, needs))
			{
				return false;
			}

			for (const ResourceNeed& need : needs)
			{
				MoveTo(graph, need.m_IsBuffer ? bufferTracks[need.m_Resource]
					: textureTracks[need.m_Resource], need);
			}

			compiledPass.m_TransitionCount = static_cast<u32>(graph.m_Transitions.size()) - compiledPass.m_FirstTransition;
		}

		// Imported resources leave the frame in their outside state, so code after the graph (and the next frame) finds them where
		// it expects: a texture back in its outside layout, a written buffer visible to anything recorded afterwards.
		graph.m_FirstExitTransition = static_cast<u32>(graph.m_Transitions.size());

		for (u32 t = 0; t < graph.m_Textures.size(); ++t)
		{
			const render::FrameGraphTextureRecord& texture = graph.m_Textures[t];
			const render::ResourceState& current = textureTracks[t].m_Current;

			const bool hasWriteAccess = render::HasWriteAccess(current.m_Access);
			const bool isChangedFromExternal = current.m_Layout != render::TextureLayout::EXTERNAL || hasWriteAccess;

			if (texture.m_IsImported && texture.m_FirstCompiledPass >= 0 && isChangedFromExternal)
			{
				graph.m_Transitions.push_back(
				{
					.m_IsBuffer = false,
					.m_Resource = t,
					.m_Before = current,
					.m_After = render::FRAME_GRAPH_IMPORTED_EXIT_STATE,
				});
			}
		}

		for (u32 b = 0; b < graph.m_Buffers.size(); ++b)
		{
			const render::ResourceState& current = bufferTracks[b].m_Current;

			const bool hasWriteAccess = render::HasWriteAccess(current.m_Access);

			if (graph.m_Buffers[b].m_FirstCompiledPass >= 0 && hasWriteAccess)
			{
				render::ResourceState bufferExit = render::FRAME_GRAPH_IMPORTED_EXIT_STATE;
				bufferExit.m_Layout = render::TextureLayout::UNDEFINED;
				graph.m_Transitions.push_back(
				{
					.m_IsBuffer = true,
					.m_Resource = b,
					.m_Before = current,
					.m_After = bufferExit,
				});
			}
		}

		graph.m_Stats.m_TransitionCount = static_cast<u32>(graph.m_Transitions.size());

		return true;
	}

	// The graph and the temporaries of one compile, all on `frame` (the per-frame arena in AllocatorMode::PASSED). Every
	// list is reserved once (ReserveCompileScratch), so nothing grows inside the phases below.
	struct CompileState
	{
		CompileState(render::FrameGraph& graph, render::FrameGraphPool& pool, core::Allocator frame)
			: m_Graph(graph)
			, m_Pool(pool)
			, m_Frame(frame)
			, m_PassCount(static_cast<u32>(graph.m_Passes.size()))
			, m_TextureCount(static_cast<u32>(graph.m_Textures.size()))
			, m_OperationCount(graph.m_Stats.m_CompileOperationCount)
			, m_Reads(frame)
			, m_Writes(frame)
			, m_IsTextureWanted(frame)
			, m_TextureWriters(frame)
			, m_BufferWriters(frame)
			, m_LastReadingCompiledPass(frame)
			, m_Transients(frame)
		{
		}

		render::FrameGraph& m_Graph;
		render::FrameGraphPool& m_Pool;
		core::Allocator m_Frame;
		u32 m_PassCount;
		u32 m_TextureCount;
		// Every look compile takes at a pass's resource rows is counted (the pass itself once, plus each row), so that a
		// search through all passes or all slots shows up in FrameGraphStats::m_CompileOperationCount.
		u64& m_OperationCount;
		core::Array<render::FrameGraphTexture> m_Reads;
		core::Array<render::FrameGraphTexture> m_Writes;
		core::Array<u8> m_IsTextureWanted; // culling: a needed pass reads the texture
		core::Array<ResourceWriters> m_TextureWriters;
		core::Array<ResourceWriters> m_BufferWriters;
		// per texture, -1 = no surviving pass reads it
		core::Array<i32> m_LastReadingCompiledPass;
		core::Array<u32> m_Transients;
	};

	// Every compile failure ends the same way: one diagnostic, and the error count.
	void FailCompile(render::FrameGraph& graph, const char* message)
	{
		AddDiagnostic(graph, render::FrameGraphDiagnostic::Code::OUT_OF_MEMORY, "", "", "%s", message);
		graph.m_Stats.m_ErrorCount = static_cast<u32>(graph.m_Diagnostics.size());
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

	bool ReserveCompileScratchBuffers(CompileState& s, u64 largestPassTextureCount)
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
	bool ReserveCompileScratch(CompileState& s)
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

	// The textures a pass reads, into s.m_Reads (counted as compile operations).
	void CollectReads(CompileState& s, const render::FrameGraphPassRecord& pass)
	{
		CollectReadTextures(s.m_Graph, pass, s.m_Reads);
		s.m_OperationCount += 1 + s.m_Reads.m_Count;
	}

	// The textures a pass writes, into s.m_Writes (counted as compile operations).
	void CollectWrites(CompileState& s, const render::FrameGraphPassRecord& pass)
	{
		CollectWrittenTextures(s.m_Graph, pass, s.m_Writes);
		s.m_OperationCount += 1 + s.m_Writes.m_Count;
	}

	// The sample count of a texture of the graph (the caller has checked the handle).
	u32 SampleCountOf(const render::FrameGraph& graph, render::FrameGraphTexture texture)
	{
		return graph.m_Textures[texture.m_Index].m_Desc.m_SampleCount;
	}

	// A resolve from `source` into `target`: multisampled into single-sample of the same format and size.
	bool IsResolvePossible(const render::FrameGraph& graph, render::FrameGraphTexture source, render::FrameGraphTexture target)
	{
		const render::FrameGraphTextureDesc& from = graph.m_Textures[source.m_Index].m_Desc;
		const render::FrameGraphTextureDesc& to = graph.m_Textures[target.m_Index].m_Desc;

		return from.m_SampleCount > render::SINGLE_SAMPLE && to.m_SampleCount == render::SINGLE_SAMPLE &&
			from.m_Format == to.m_Format && from.m_Width == to.m_Width && from.m_Height == to.m_Height;
	}

	// Whether every texture of `list` has one sample.
	bool AreSingleSample(const render::FrameGraph& graph, std::span<const render::FrameGraphTexture> list)
	{
		for (const render::FrameGraphTexture t : list)
		{
			if (SampleCountOf(graph, t) != render::SINGLE_SAMPLE)
			{
				return false;
			}
		}

		return true;
	}

	// Step 0 for one pass whose handles are valid, the sample count rules: the attachments of a pass have one sample count,
	// a resolve goes from multisampled into single-sample of the same format and size, and a multisampled texture is never
	// sampled, read or written as storage, or read back (no backend can). False (with a diagnostic) when one is broken.
	bool CheckPassSampleCounts(render::FrameGraph& graph, const render::FrameGraphPassRecord& p)
	{
		const render::FrameGraphAttachment& depthAttachment = p.m_DepthAttachment;
		const bool hasDepth = IsValid(depthAttachment.m_Texture);
		u32 passSamples = hasDepth ? SampleCountOf(graph, depthAttachment.m_Texture) : 0u;
		bool isValid = true;

		for (const render::FrameGraphAttachment& c : render::GetRows(graph.m_PassColorAttachments, p.m_ColorAttachments))
		{
			const u32 samples = SampleCountOf(graph, c.m_Texture);
			isValid &= passSamples == 0 || samples == passSamples;
			passSamples = samples;
			const bool hasResolve = IsValid(c.m_Desc.m_ResolveTarget);
			isValid &= !hasResolve || IsResolvePossible(graph, c.m_Texture, c.m_Desc.m_ResolveTarget);
			isValid &= !hasResolve || c.m_Desc.m_ResolveMode == render::ResolveMode::AVERAGE;
		}

		// A depth resolve keeps the farthest sample (MAX): an average of depths is no surface at all.
		const render::FrameGraphTexture depthResolveTarget = depthAttachment.m_Desc.m_ResolveTarget;
		const bool hasDepthResolveTarget = IsValid(depthResolveTarget);
		const bool hasDepthResolve = hasDepth && hasDepthResolveTarget;
		isValid &= !hasDepthResolve || IsResolvePossible(graph, depthAttachment.m_Texture, depthResolveTarget);

		isValid &= !hasDepthResolve || depthAttachment.m_Desc.m_ResolveMode == render::ResolveMode::MAX;

		isValid &= AreSingleSample(graph, render::GetRows(graph.m_PassSampledTextures, p.m_SampledTextures));
		isValid &= AreSingleSample(graph, render::GetRows(graph.m_PassStorageReadTextures, p.m_StorageReadTextures));
		isValid &= AreSingleSample(graph, render::GetRows(graph.m_PassStorageWriteTextures, p.m_StorageWriteTextures));
		const bool hasReadback = IsValid(p.m_ReadbackSource);
		isValid &= !hasReadback || SampleCountOf(graph, p.m_ReadbackSource) == render::SINGLE_SAMPLE;

		if (!isValid)
		{
			constexpr const char* MESSAGE = "sample counts: mixed attachments, a bad resolve, or a multisampled texture read";
			AddDiagnostic(graph, render::FrameGraphDiagnostic::Code::SAMPLE_COUNT_MISMATCH, p.m_Name, "?", "%s", MESSAGE);
		}

		return isValid;
	}

	// Step 0 for one texture list of a pass: a diagnostic for each handle outside the graph; false when there was any.
	bool CheckTextureList(
		render::FrameGraph& graph,
		const render::FrameGraphPassRecord& p,
		const core::Array<render::FrameGraphTexture>& list,
		u32 textureCount
	)
	{
		bool areHandlesValid = true;

		for (const render::FrameGraphTexture t : list)
		{
			if (t.m_Index < textureCount)
			{
				continue;
			}

			AddDiagnostic
			(
				graph,
				render::FrameGraphDiagnostic::Code::INVALID_TEXTURE_HANDLE,
				p.m_Name,
				"?",
				"pass uses a texture handle that is not in this frame's graph"
			);

			areHandlesValid = false;
		}

		return areHandlesValid;
	}

	// Step 0 for one pass: late declarations, texture handles out of range, a copy without a source. False when any is found.
	bool CheckPassTextureHandles(CompileState& s, const render::FrameGraphPassRecord& p)
	{
		render::FrameGraph& graph = s.m_Graph;
		bool areHandlesValid = true;

		if (p.m_HasLateDeclaration)
		{
			AddDiagnostic
			(
				graph,
				render::FrameGraphDiagnostic::Code::DECLARATION_OUTSIDE_SETUP,
				p.m_Name,
				"?",
				"pass declared a resource after a later pass had begun: declare inside the pass's setup"
			);

			areHandlesValid = false;
		}

		CollectReads(s, p);
		CollectWrites(s, p);

		for (const core::Array<render::FrameGraphTexture>* list : { &s.m_Reads, &s.m_Writes })
		{
			areHandlesValid &= CheckTextureList(graph, p, *list, s.m_TextureCount);
		}

		// A default handle is not in the collected reads, and the copy's size comes from its source: check it here.
		const bool hasReadbackSource = IsValid(p.m_ReadbackSource);

		if (p.m_Type == render::FrameGraphPassType::COPY && !hasReadbackSource)
		{
			AddDiagnostic
			(
				graph,
				render::FrameGraphDiagnostic::Code::INVALID_TEXTURE_HANDLE,
				p.m_Name,
				"?",
				"copy pass has no texture to read back"
			);

			areHandlesValid = false;
		}

		// only with every handle in range: the sample counts are read from the texture rows
		if (areHandlesValid)
		{
			areHandlesValid = CheckPassSampleCounts(graph, p);
		}

		return areHandlesValid;
	}

	// Step 0 for one buffer list of a pass: a diagnostic for each handle outside the graph; false when there was any.
	bool CheckBufferList(
		render::FrameGraph& graph,
		const render::FrameGraphPassRecord& p,
		std::span<const render::FrameGraphBuffer> list,
		u32 bufferCount
	)
	{
		bool areHandlesValid = true;

		for (const render::FrameGraphBuffer b : list)
		{
			if (b.m_Index < bufferCount)
			{
				continue;
			}

			AddDiagnostic
			(
				graph,
				render::FrameGraphDiagnostic::Code::INVALID_BUFFER_HANDLE,
				p.m_Name,
				"?",
				"pass uses a buffer handle that is not in this frame's graph"
			);

			areHandlesValid = false;
		}

		return areHandlesValid;
	}

	// Step 0 for the buffers: every handle of every pass must be in the graph.
	bool CheckBufferHandles(CompileState& s)
	{
		render::FrameGraph& graph = s.m_Graph;
		bool areHandlesValid = true;
		const u32 bufferCount = static_cast<u32>(graph.m_Buffers.size());

		for (const render::FrameGraphPassRecord& p : graph.m_Passes)
		{
			const std::span<const render::FrameGraphBuffer> readBuffers =
				render::GetRows(graph.m_PassReadBuffers, p.m_ReadBuffers);

			const std::span<const render::FrameGraphBuffer> writeBuffers =
				render::GetRows(graph.m_PassWriteBuffers, p.m_WriteBuffers);

			s.m_OperationCount += readBuffers.size() + writeBuffers.size();

			for (const std::span<const render::FrameGraphBuffer> list : { readBuffers, writeBuffers })
			{
				areHandlesValid &= CheckBufferList(graph, p, list, bufferCount);
			}
		}

		return areHandlesValid;
	}

	// 0. declarations and handles; false (error count set) when any handle is bad.
	bool CheckHandles(CompileState& s)
	{
		render::FrameGraph& graph = s.m_Graph;
		bool areHandlesValid = true;

		for (const render::FrameGraphPassRecord& p : graph.m_Passes)
		{
			areHandlesValid &= CheckPassTextureHandles(s, p);
		}

		areHandlesValid &= CheckBufferHandles(s);

		if (!areHandlesValid)
		{
			graph.m_Stats.m_ErrorCount = static_cast<u32>(graph.m_Diagnostics.size());

			return false;
		}

		return true;
	}

	// 1. culling: passes that write an output or have a side effect are needed, and so is every earlier writer of what a
	//    needed pass reads (declaration order is the timeline: only writers declared before the reader count). One walk
	//    from the last pass to the first does it: when a pass is looked at, every pass that could read its work has been
	//    decided, and isTextureWanted marks what the needed ones among them read. Every earlier writer counts, not only
	//    the last one, so a mark stays. Buffers need no mark: they are imported, what a pass writes there outlives the
	//    frame, so every pass that writes one is needed anyway.
	void CullPasses(CompileState& s)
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

	// Step 2 for a pass: notes what it writes, so its reads can be checked against earlier writers.
	void NotePassWriters(CompileState& s, const render::FrameGraphPassRecord& p, i32 pass)
	{
		render::FrameGraph& graph = s.m_Graph;
		CollectReads(s, p);
		CollectWrites(s, p);

		for (const render::FrameGraphTexture w : s.m_Writes)
		{
			NoteWriter(s.m_TextureWriters[w.m_Index], pass);
		}

		for (const render::FrameGraphBuffer w : render::GetRows(graph.m_PassWriteBuffers, p.m_WriteBuffers))
		{
			NoteWriter(s.m_BufferWriters[w.m_Index], pass);
		}

		s.m_OperationCount += static_cast<u64>(p.m_ReadBuffers.m_Count) + p.m_WriteBuffers.m_Count;
	}

	// Step 2 for the texture reads of a pass: read-before-write, and sampling what the pass itself writes.
	void CheckTextureReads(CompileState& s, const render::FrameGraphPassRecord& p, i32 pass)
	{
		render::FrameGraph& graph = s.m_Graph;

		for (const render::FrameGraphTexture r : s.m_Reads)
		{
			const render::FrameGraphTextureRecord& texture = graph.m_Textures[r.m_Index];
			const bool hasEarlierWriter = HasEarlierWriter(s.m_TextureWriters[r.m_Index], pass);
			const bool written = (texture.m_IsImported && texture.m_HasContent) || hasEarlierWriter;

			if (!written)
			{
				AddDiagnostic
				(
					graph,
					render::FrameGraphDiagnostic::Code::READ_BEFORE_WRITE,
					p.m_Name,
					texture.m_Desc.m_DebugName,
					"'%s' reads '%s' before any pass writes it",
					p.m_Name,
					texture.m_Desc.m_DebugName
				);
			}
		}

		for (const render::FrameGraphTexture t : render::GetRows(graph.m_PassSampledTextures, p.m_SampledTextures))
		{
			if (s.m_TextureWriters[t.m_Index].m_LastWriter == pass)
			{
				AddDiagnostic
				(
					graph,
					render::FrameGraphDiagnostic::Code::FEEDBACK_LOOP,
					p.m_Name,
					graph.m_Textures[t.m_Index].m_Desc.m_DebugName,
					"'%s' samples '%s' while writing it",
					p.m_Name,
					graph.m_Textures[t.m_Index].m_Desc.m_DebugName
				);
			}
		}
	}

	// Step 2 for the buffer reads of a pass: read-before-write, and a render pass that reads what it writes.
	void CheckBufferReads(CompileState& s, const render::FrameGraphPassRecord& p, i32 pass)
	{
		render::FrameGraph& graph = s.m_Graph;

		for (const render::FrameGraphBuffer r : render::GetRows(graph.m_PassReadBuffers, p.m_ReadBuffers))
		{
			const render::FrameGraphBufferRecord& buffer = graph.m_Buffers[r.m_Index];
			const bool hasEarlierWriter = HasEarlierWriter(s.m_BufferWriters[r.m_Index], pass);
			const bool written = buffer.m_HasContent || hasEarlierWriter;

			if (!written)
			{
				AddDiagnostic
				(
					graph,
					render::FrameGraphDiagnostic::Code::READ_BEFORE_WRITE,
					p.m_Name,
					buffer.m_Desc.m_DebugName,
					"'%s' reads buffer '%s' before any pass writes it",
					p.m_Name,
					buffer.m_Desc.m_DebugName
				);
			}

			if (s.m_BufferWriters[r.m_Index].m_LastWriter == pass &&
				p.m_Type == render::FrameGraphPassType::RENDER)
			{
				AddDiagnostic
				(
					graph,
					render::FrameGraphDiagnostic::Code::FEEDBACK_LOOP,
					p.m_Name,
					buffer.m_Desc.m_DebugName,
					"render pass '%s' reads and writes buffer '%s'",
					p.m_Name,
					buffer.m_Desc.m_DebugName
				);
			}
		}
	}

	// 2. validation: read-before-write and feedback loops; false (error count set) when any diagnostic was raised.
	bool ValidatePassOrder(CompileState& s)
	{
		render::FrameGraph& graph = s.m_Graph;

		for (u32 i = 0; i < s.m_PassCount; ++i)
		{
			const render::FrameGraphPassRecord& p = graph.m_Passes[i];

			if (p.m_IsCulled)
			{
				continue;
			}

			const i32 pass = static_cast<i32>(i);
			NotePassWriters(s, p, pass);
			CheckTextureReads(s, p, pass);
			CheckBufferReads(s, p, pass);
		}

		if (!graph.m_Diagnostics.empty())
		{
			graph.m_Stats.m_ErrorCount = static_cast<u32>(graph.m_Diagnostics.size());

			return false;
		}

		return true;
	}

	// Appends the sampled textures of a declared pass to a compiled pass.
	void AppendSampledTextures(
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
	bool HasBufferHazardWithPass(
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
	bool HasBufferHazardWithGroup(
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
	bool CanMergeIntoPass(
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
	void MergeIntoLastPass(CompileState& s, render::FrameGraphPassRecord& p, u32 i)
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
	void BuildCompiledPasses(CompileState& s)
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
	void ComputeTextureLifetimes(CompileState& s)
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
	void ExtendLifetimesToFrameEnd(CompileState& s)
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
	void ComputeBufferLifetimes(CompileState& s)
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
	void DeriveStoreOp(CompileState& s, render::FrameGraphAttachmentPlan& attachment, u32 g)
	{
		render::FrameGraph& graph = s.m_Graph;
		const render::FrameGraphTextureRecord& texture = graph.m_Textures[attachment.m_Texture.m_Index];
		const bool usedLater = texture.m_IsOutput || texture.m_IsImported ||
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
	void DeriveAttachmentOps(CompileState& s)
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
	void CollectSortedTransients(CompileState& s)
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
	void AssignTransientSlot(CompileState& s, FreeSlotLists& freeSlots, u32 t)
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
	bool AssignPoolSlots(CompileState& s)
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

	constexpr u32 NO_READER = 0xFFFFFFFFu;

	// One read of a resource since its last write (a link of the list in BarrierPlanner::m_ReaderNodes).
	struct ReaderNode
	{
		u32 m_CompiledPass = 0;
		u32 m_Next = NO_READER;
	};

	// Per resource while barriers are planned: its last writer and the readers since.
	struct PlannerResourceState
	{
		i32 m_LastWriter = -1;
		u32 m_FirstReader = NO_READER;
		u32 m_LastReader = NO_READER;
	};

	// The temporaries of barrier planning. The readers since a write are a singly linked list over `m_ReaderNodes` (in the
	// frame arena), in the order they read.
	struct BarrierPlanner
	{
		explicit BarrierPlanner(core::Allocator frame)
			: m_TextureStates(frame)
			, m_BufferStates(frame)
			, m_ReaderNodes(frame)
		{
		}

		core::Array<PlannerResourceState> m_TextureStates;
		core::Array<PlannerResourceState> m_BufferStates;
		core::Array<ReaderNode> m_ReaderNodes;
		bool m_IsMemoryAvailable = true;
	};

	// Records a barrier from compiled pass `from` to `to` when they differ (passes merged into one render pass share memory).
	void AddHazardBarrier(
		render::FrameGraph& graph,
		bool isBuffer,
		u32 resource,
		i32 from,
		i32 to,
		render::FrameGraphHazard hazard
	)
	{
		if (from >= 0 && from != to)
		{
			graph.m_Barriers.push_back({ .m_IsBuffer = isBuffer,
										 .m_Resource = resource,
										 .m_FromCompiledPass = static_cast<u32>(from),
										 .m_ToCompiledPass = static_cast<u32>(to),
										 .m_Hazard = hazard });
		}
	}

	// A read: a barrier after the last write, and the reader joins the list of readers since.
	void NoteResourceRead(
		render::FrameGraph& graph,
		BarrierPlanner& planner,
		PlannerResourceState& state,
		bool isBuffer,
		u32 resource,
		i32 compiledPass
	)
	{
		AddHazardBarrier
		(
			graph,
			isBuffer,
			resource,
			state.m_LastWriter,
			compiledPass,
			render::FrameGraphHazard::READ_AFTER_WRITE
		);

		if (!core::Push(planner.m_ReaderNodes, { .m_CompiledPass = static_cast<u32>(compiledPass), .m_Next = NO_READER }))
		{
			planner.m_IsMemoryAvailable = false;

			return;
		}

		const u32 node = static_cast<u32>(planner.m_ReaderNodes.m_Count - 1);

		if (state.m_FirstReader == NO_READER)
		{
			state.m_FirstReader = node;
		}
		else
		{
			planner.m_ReaderNodes[state.m_LastReader].m_Next = node;
		}

		state.m_LastReader = node;
	}

	// A write: a barrier after every reader since the last write (or after that write when nobody read), then it is the last write.
	void NoteResourceWrite(
		render::FrameGraph& graph,
		BarrierPlanner& planner,
		PlannerResourceState& state,
		bool isBuffer,
		u32 resource,
		i32 compiledPass
	)
	{
		for (u32 node = state.m_FirstReader; node != NO_READER; node = planner.m_ReaderNodes[node].m_Next)
		{
			AddHazardBarrier
			(
				graph,
				isBuffer,
				resource,
				static_cast<i32>(planner.m_ReaderNodes[node].m_CompiledPass),
				compiledPass,
				render::FrameGraphHazard::WRITE_AFTER_READ
			);
		}

		if (state.m_FirstReader == NO_READER)
		{
			AddHazardBarrier
			(
				graph,
				isBuffer,
				resource,
				state.m_LastWriter,
				compiledPass,
				render::FrameGraphHazard::WRITE_AFTER_WRITE
			);
		}

		state.m_LastWriter = compiledPass;
		state.m_FirstReader = NO_READER;
		state.m_LastReader = NO_READER;
	}

	// Notes one access of a resource in compiled pass `compiledPass`.
	void NoteAccess(
		render::FrameGraph& graph,
		BarrierPlanner& planner,
		bool isBuffer,
		u32 resource,
		i32 compiledPass,
		bool isWrite
	)
	{
		core::Array<PlannerResourceState>& states = isBuffer ? planner.m_BufferStates : planner.m_TextureStates;
		CORE_ASSERT_MESSAGE(resource < states.m_Count, "a noted resource must have a state row");

		PlannerResourceState& state = states[resource];

		if (isWrite)
		{
			NoteResourceWrite(graph, planner, state, isBuffer, resource, compiledPass);
		}
		else
		{
			NoteResourceRead(graph, planner, state, isBuffer, resource, compiledPass);
		}
	}

	// The reader nodes the surviving passes can add: one per read row.
	size_t CountMaxReaders(const CompileState& s)
	{
		size_t maxReaderCount = 0;

		for (u32 i = 0; i < s.m_PassCount; ++i)
		{
			const render::FrameGraphPassRecord& p = s.m_Graph.m_Passes[i];

			if (p.m_IsCulled)
			{
				continue;
			}

			maxReaderCount += p.m_SampledTextures.m_Count + p.m_StorageReadTextures.m_Count + p.m_ColorAttachments.m_Count +
				(IsValid(p.m_DepthAttachment.m_Texture) ? 1u : 0u) + p.m_ReadBuffers.m_Count;
		}

		return maxReaderCount;
	}

	// Notes every read and then every write of one surviving pass.
	void NotePassAccesses(CompileState& s, BarrierPlanner& planner, const render::FrameGraphPassRecord& p)
	{
		render::FrameGraph& graph = s.m_Graph;
		CollectReads(s, p);
		s.m_OperationCount += static_cast<u64>(p.m_ReadBuffers.m_Count) + p.m_WriteBuffers.m_Count;

		for (const render::FrameGraphTexture t : s.m_Reads)
		{
			NoteAccess(graph, planner, false, t.m_Index, p.m_CompiledPass, false);
		}

		for (const render::FrameGraphBuffer b : render::GetRows(graph.m_PassReadBuffers, p.m_ReadBuffers))
		{
			NoteAccess(graph, planner, true, b.m_Index, p.m_CompiledPass, false);
		}

		CollectWrites(s, p);

		for (const render::FrameGraphTexture t : s.m_Writes)
		{
			NoteAccess(graph, planner, false, t.m_Index, p.m_CompiledPass, true);
		}

		for (const render::FrameGraphBuffer b : render::GetRows(graph.m_PassWriteBuffers, p.m_WriteBuffers))
		{
			NoteAccess(graph, planner, true, b.m_Index, p.m_CompiledPass, true);
		}
	}

	bool ReserveBarrierPlannerScratch(BarrierPlanner& planner, size_t textureCount, size_t bufferCount, size_t maxReaderCount)
	{
		const bool hasTextureStates = core::SetCount(planner.m_TextureStates, textureCount, PlannerResourceState{});

		if (!hasTextureStates)
		{
			return false;
		}

		const bool hasBufferStates = core::SetCount(planner.m_BufferStates, bufferCount, PlannerResourceState{});

		if (!hasBufferStates)
		{
			return false;
		}

		const bool hasReaderNodes = core::Reserve(planner.m_ReaderNodes, maxReaderCount);

		return hasReaderNodes;
	}

	// 7. barriers: walk the passes in order, remember per resource its last writer and the readers since, and record what the
	//    order owes (only between different compiled passes: passes merged into one render pass share their memory)
	bool PlanBarriers(CompileState& s)
	{
		render::FrameGraph& graph = s.m_Graph;
		const size_t maxReaderCount = CountMaxReaders(s);
		BarrierPlanner planner(s.m_Frame);
		const bool isPlannerReserved =
			ReserveBarrierPlannerScratch(planner, s.m_TextureCount, graph.m_Buffers.size(), maxReaderCount);

		if (!isPlannerReserved)
		{
			FailCompile(graph, "out of frame memory while compiling");

			return false;
		}

		for (u32 i = 0; i < s.m_PassCount; ++i)
		{
			const render::FrameGraphPassRecord& p = graph.m_Passes[i];

			if (p.m_IsCulled)
			{
				continue;
			}

			NotePassAccesses(s, planner, p);
		}

		if (!planner.m_IsMemoryAvailable)
		{
			FailCompile(graph, "out of frame memory while planning barriers");

			return false;
		}

		graph.m_Stats.m_BarrierCount = static_cast<u32>(graph.m_Barriers.size());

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

	// ------------------------------------------------------------------------------------------------ looking at it
	// The steps of HashFrameGraphPlan, in the order it folds them.
	static u64 HashPlanCounts(const render::FrameGraph& graph)
	{
		const FrameGraphStats& stats = graph.m_Stats;
		const u64 planValues[] =
		{
			graph.m_Passes.size(),
			graph.m_Textures.size(),
			graph.m_Buffers.size(),
			graph.m_Barriers.size(),
			graph.m_CompiledPasses.size(),
			graph.m_Diagnostics.size(),
			stats.m_DeclaredPassCount,
			stats.m_CulledPassCount,
			stats.m_RenderPassCount,
			stats.m_CopyPassCount,
			stats.m_ComputePassCount,
			stats.m_TransferPassCount,
			stats.m_BufferCount,
			stats.m_BarrierCount,
			stats.m_TransitionCount,
			stats.m_MergedPassCount,
			stats.m_AttachmentBytes,
			stats.m_TransientTextureCount,
			stats.m_TransientBytes,
			stats.m_UsedPoolSlotCount,
			stats.m_PoolBytesUsed,
			stats.m_ErrorCount,
		};

		return HashNumbers(planValues, 0);
	}

	static u64 HashDiagnostics(const render::FrameGraph& graph, u64 hash)
	{
		for (const render::FrameGraphDiagnostic& diagnostic : graph.m_Diagnostics)
		{
			const u64 code[] = { static_cast<u64>(diagnostic.m_Code) };
			hash = HashNumbers(code, hash);
			hash = HashName(diagnostic.m_PassName, hash);
			hash = HashName(diagnostic.m_TextureName, hash);
			hash = HashName(diagnostic.m_Message, hash);
		}

		return hash;
	}

	static u64 HashPassRecord(const render::FrameGraph& graph, const render::FrameGraphPassRecord& pass, u64 hash)
	{
		hash = HashName(pass.m_Name, hash);
		const u64 passValues[] =
		{
			static_cast<u64>(pass.m_Type),
			pass.m_IsCulled,
			static_cast<u64>(pass.m_CompiledPass),
			pass.m_ColorAttachments.m_Count,
			pass.m_DepthAttachment.m_Texture.m_Index,
			pass.m_DepthAttachment.m_Desc.m_KeepsContents,
			pass.m_DepthAttachment.m_Desc.m_ResolveTarget.m_Index,
			static_cast<u64>(pass.m_DepthAttachment.m_Desc.m_ResolveMode),
			pass.m_ReadbackSource.m_Index,
		};

		hash = HashNumbers(passValues, hash);

		for (const render::FrameGraphAttachment& attachment :
			 render::GetRows(graph.m_PassColorAttachments, pass.m_ColorAttachments))
		{
			// A kept attachment is listed among the reads of the pass.
			const u64 attachmentValues[] =
			{
				attachment.m_Texture.m_Index,
				attachment.m_Desc.m_KeepsContents,
				attachment.m_Desc.m_ResolveTarget.m_Index,
				static_cast<u64>(attachment.m_Desc.m_ResolveMode),
			};

			hash = HashNumbers(attachmentValues, hash);
		}

		hash = HashIndexRows(render::GetRows(graph.m_PassSampledTextures, pass.m_SampledTextures), hash);

		hash = HashIndexRows(render::GetRows(graph.m_PassStorageReadTextures, pass.m_StorageReadTextures), hash);

		hash = HashIndexRows(render::GetRows(graph.m_PassStorageWriteTextures, pass.m_StorageWriteTextures), hash);

		hash = HashIndexRows(render::GetRows(graph.m_PassReadBuffers, pass.m_ReadBuffers), hash);

		return HashIndexRows(render::GetRows(graph.m_PassWriteBuffers, pass.m_WriteBuffers), hash);
	}

	static u64 HashTextureRecords(const render::FrameGraph& graph, u64 hash)
	{
		for (const render::FrameGraphTextureRecord& texture : graph.m_Textures)
		{
			hash = HashName(texture.m_Desc.m_DebugName, hash);
			const u64 textureValues[] =
			{
				texture.m_Desc.m_Width,
				texture.m_Desc.m_Height,
				static_cast<u64>(texture.m_Desc.m_Format),
				texture.m_Desc.m_SampleCount,
				texture.m_Desc.m_IsComputeWritable,
				texture.m_IsImported,
				texture.m_IsOutput,
				static_cast<u64>(texture.m_FirstCompiledPass),
				static_cast<u64>(texture.m_LastCompiledPass),
				static_cast<u64>(texture.m_PoolSlot),
			};

			hash = HashNumbers(textureValues, hash);
		}

		return hash;
	}

	static u64 HashBufferRecords(const render::FrameGraph& graph, u64 hash)
	{
		for (const render::FrameGraphBufferRecord& buffer : graph.m_Buffers)
		{
			hash = HashName(buffer.m_Desc.m_DebugName, hash);
			const u64 bufferValues[] =
			{
				buffer.m_Desc.m_Size,
				buffer.m_HasContent,
				static_cast<u64>(buffer.m_FirstCompiledPass),
				static_cast<u64>(buffer.m_LastCompiledPass),
			};

			hash = HashNumbers(bufferValues, hash);
		}

		return hash;
	}

	static u64 HashBarriers(const render::FrameGraph& graph, u64 hash)
	{
		for (const FrameGraphBarrier& barrier : graph.m_Barriers)
		{
			const u64 barrierValues[] =
			{
				barrier.m_IsBuffer,
				barrier.m_Resource,
				barrier.m_FromCompiledPass,
				barrier.m_ToCompiledPass,
				static_cast<u64>(barrier.m_Hazard),
			};

			hash = HashNumbers(barrierValues, hash);
		}

		return hash;
	}

	static u64 HashAttachmentPlan(const render::FrameGraphAttachmentPlan& attachment, u64 hash)
	{
		const u64 attachmentValues[] =
		{
			attachment.m_Texture.m_Index,
			static_cast<u64>(attachment.m_LoadOp),
			static_cast<u64>(attachment.m_StoreOp),
			attachment.m_ResolveTarget.m_Index,
			static_cast<u64>(attachment.m_ResolveMode),
		};

		return HashNumbers(attachmentValues, hash);
	}

	static u64 HashCompiledPass(const render::FrameGraph& graph, const render::FrameGraphCompiledPass& compiledPass, u64 hash)
	{
		const u64 compiledValues[] =
		{
			static_cast<u64>(compiledPass.m_Type),
			compiledPass.m_ColorAttachments.m_Count,
			compiledPass.m_HasDepth,
		};

		hash = HashNumbers(compiledValues, hash);
		hash = HashIndexRows(render::GetRows(graph.m_CompiledDeclaredPasses, compiledPass.m_DeclaredPasses), hash);

		for (const render::FrameGraphAttachmentPlan& attachment :
			 render::GetRows(graph.m_CompiledColorAttachments, compiledPass.m_ColorAttachments))
		{
			hash = HashAttachmentPlan(attachment, hash);
		}

		if (compiledPass.m_HasDepth)
		{
			hash = HashAttachmentPlan(compiledPass.m_DepthAttachment, hash);
		}

		return hash;
	}

	u64 HashFrameGraphPlan(const render::FrameGraph& graph)
	{
		u64 hash = HashPlanCounts(graph);
		hash = HashDiagnostics(graph, hash);

		for (const render::FrameGraphPassRecord& pass : graph.m_Passes)
		{
			hash = HashPassRecord(graph, pass, hash);
		}

		hash = HashTextureRecords(graph, hash);
		hash = HashBufferRecords(graph, hash);
		hash = HashBarriers(graph, hash);

		for (const render::FrameGraphCompiledPass& compiledPass : graph.m_CompiledPasses)
		{
			hash = HashCompiledPass(graph, compiledPass, hash);
		}

		return hash;
	}

	// The steps of BuildDebugView.
	static void AppendDebugDiagnostics(const render::FrameGraph& graph, FrameGraphDebugView& view)
	{
		view.m_Diagnostics.reserve(graph.m_Diagnostics.size());

		for (const render::FrameGraphDiagnostic& d : graph.m_Diagnostics)
		{
			view.m_Diagnostics.push_back(
			{
				.m_Code = d.m_Code,
				.m_PassName = d.m_PassName,
				.m_TextureName = d.m_TextureName,
				.m_Message = d.m_Message,
			});
		}
	}

	// The debug names of the textures in `list`, appended to `names`.
	static void AppendTextureNames(
		const render::FrameGraph& graph,
		const core::Array<render::FrameGraphTexture>& list,
		std::vector<std::string>& names
	)
	{
		for (const render::FrameGraphTexture textureRecord : list)
		{
			if (textureRecord.m_Index < graph.m_Textures.size())
			{
				names.push_back(graph.m_Textures[textureRecord.m_Index].m_Desc.m_DebugName);
			}
		}
	}

	// The debug names of the buffers in `rows`, appended to `names`.
	static void AppendBufferNames(
		const render::FrameGraph& graph,
		std::span<const render::FrameGraphBuffer> rows,
		std::vector<std::string>& names
	)
	{
		for (const render::FrameGraphBuffer bufferRecord : rows)
		{
			if (bufferRecord.m_Index < graph.m_Buffers.size())
			{
				names.push_back(graph.m_Buffers[bufferRecord.m_Index].m_Desc.m_DebugName);
			}
		}
	}

	static FrameGraphDebugPass BuildDebugPass(
		const render::FrameGraph& graph,
		const render::FrameGraphPassRecord& passRecord,
		core::Array<render::FrameGraphTexture>& list
	)
	{
		FrameGraphDebugPass debugPass;
		debugPass.m_Name = passRecord.m_Name;
		debugPass.m_Type = passRecord.m_Type;
		debugPass.m_IsCulled = passRecord.m_IsCulled;
		debugPass.m_CompiledPass = passRecord.m_CompiledPass;

		const size_t compiledPassCount = graph.m_CompiledPasses.size();
		const bool hasCompiledPass =
			passRecord.m_CompiledPass >= 0 && static_cast<size_t>(passRecord.m_CompiledPass) < compiledPassCount;

		if (hasCompiledPass)
		{
			const size_t compiledPassIndex = static_cast<size_t>(passRecord.m_CompiledPass);
			const render::FrameGraphCompiledPass& compiledPass = graph.m_CompiledPasses[compiledPassIndex];
			const u32 firstDeclaredPass = graph.m_CompiledDeclaredPasses[compiledPass.m_DeclaredPasses.m_First];
			debugPass.m_IsMergedIntoEarlier = firstDeclaredPass != static_cast<u32>(&passRecord - graph.m_Passes.data());
		}

		CollectWrittenTextures(graph, passRecord, list);
		AppendTextureNames(graph, list, debugPass.m_Writes);
		AppendBufferNames(graph, render::GetRows(graph.m_PassWriteBuffers, passRecord.m_WriteBuffers), debugPass.m_Writes);

		CollectReadTextures(graph, passRecord, list);
		AppendTextureNames(graph, list, debugPass.m_Reads);
		AppendBufferNames(graph, render::GetRows(graph.m_PassReadBuffers, passRecord.m_ReadBuffers), debugPass.m_Reads);

		return debugPass;
	}

	static void AppendDebugTextures(const render::FrameGraph& graph, FrameGraphDebugView& view)
	{
		for (size_t i = 0; i < graph.m_Textures.size(); ++i)
		{
			const render::FrameGraphTextureRecord& textureRecord = graph.m_Textures[i];
			FrameGraphDebugTexture r;
			r.m_Name = textureRecord.m_Desc.m_DebugName;
			r.m_Width = textureRecord.m_Desc.m_Width;
			r.m_Height = textureRecord.m_Desc.m_Height;
			r.m_Format = textureRecord.m_Desc.m_Format;
			r.m_SampleCount = textureRecord.m_Desc.m_SampleCount;
			r.m_Bytes = TextureBytes(textureRecord.m_Desc);
			r.m_IsImported = textureRecord.m_IsImported;
			r.m_IsOutput = textureRecord.m_IsOutput;
			r.m_FirstCompiledPass = textureRecord.m_FirstCompiledPass;
			r.m_LastCompiledPass = textureRecord.m_LastCompiledPass;
			r.m_PoolSlot = textureRecord.m_PoolSlot;

			if (textureRecord.m_PoolSlot >= 0)
			{
				AppendSlotSharers(graph, i, r.m_SharesSlotWith);
			}

			view.m_Textures.push_back(std::move(r));
		}
	}

	static void AppendDebugBuffersAndBarriers(const render::FrameGraph& graph, FrameGraphDebugView& view)
	{
		for (const render::FrameGraphBufferRecord& bufferRecord : graph.m_Buffers)
		{
			view.m_Buffers.push_back(
			{
				.m_Name = bufferRecord.m_Desc.m_DebugName,
				.m_Size = bufferRecord.m_Desc.m_Size,
				.m_HasContent = bufferRecord.m_HasContent,
				.m_FirstCompiledPass = bufferRecord.m_FirstCompiledPass,
				.m_LastCompiledPass = bufferRecord.m_LastCompiledPass,
			});
		}

		for (const FrameGraphBarrier& barrier : graph.m_Barriers)
		{
			const std::string& name = barrier.m_IsBuffer
				? graph.m_Buffers[barrier.m_Resource].m_Desc.m_DebugName
														 : graph.m_Textures[barrier.m_Resource].m_Desc.m_DebugName;
			view.m_Barriers.push_back(
			{
				.m_ResourceName = name,
				.m_IsBuffer = barrier.m_IsBuffer,
				.m_FromCompiledPass = barrier.m_FromCompiledPass,
				.m_ToCompiledPass = barrier.m_ToCompiledPass,
				.m_Hazard = barrier.m_Hazard,
			});
		}
	}

	static void AddDebugAttachment(
		const render::FrameGraph& graph,
		const render::FrameGraphAttachmentPlan& a,
		FrameGraphDebugCompiledPass& debugCompiledPass
	)
	{
		const render::FrameGraphTextureRecord& textureRecord = graph.m_Textures[a.m_Texture.m_Index];
		const u64 bytes = TextureBytes(textureRecord.m_Desc);
		debugCompiledPass.m_Attachments.push_back(
		{
			.m_TextureName = textureRecord.m_Desc.m_DebugName,
			.m_LoadOp = a.m_LoadOp,
			.m_StoreOp = a.m_StoreOp,
			.m_Bytes = (a.m_LoadOp == render::LoadOp::LOAD ? bytes : 0) +
			(a.m_StoreOp == render::StoreOp::STORE ? bytes : 0),
		});
	}

	static FrameGraphDebugCompiledPass BuildDebugCompiledPass(
		const render::FrameGraph& graph,
		const render::FrameGraphCompiledPass& compiledPass
	)
	{
		FrameGraphDebugCompiledPass debugCompiledPass;
		debugCompiledPass.m_Type = compiledPass.m_Type;

		for (const u32 passRecord : render::GetRows(graph.m_CompiledDeclaredPasses, compiledPass.m_DeclaredPasses))
		{
			debugCompiledPass.m_PassNames.push_back(graph.m_Passes[passRecord].m_Name);
		}

		for (const render::FrameGraphAttachmentPlan& c :
			 render::GetRows(graph.m_CompiledColorAttachments, compiledPass.m_ColorAttachments))
		{
			AddDebugAttachment(graph, c, debugCompiledPass);
		}

		if (compiledPass.m_HasDepth)
		{
			AddDebugAttachment(graph, compiledPass.m_DepthAttachment, debugCompiledPass);
		}

		return debugCompiledPass;
	}

	FrameGraphDebugView BuildDebugView(const render::FrameGraph& graph)
	{
		FrameGraphDebugView view;
		view.m_Stats = graph.m_Stats;
		AppendDebugDiagnostics(graph, view);
		core::Array<render::FrameGraphTexture> list(core::HeapAllocator());

		for (const render::FrameGraphPassRecord& passRecord : graph.m_Passes)
		{
			view.m_Passes.push_back(BuildDebugPass(graph, passRecord, list));
		}

		AppendDebugTextures(graph, view);
		AppendDebugBuffersAndBarriers(graph, view);

		for (const render::FrameGraphCompiledPass& compiledPass : graph.m_CompiledPasses)
		{
			view.m_CompiledPasses.push_back(BuildDebugCompiledPass(graph, compiledPass));
		}

		return view;
	}

	// The steps of DescribeFrameGraph: each appends its lines to `out`.
	static void DescribePasses(const FrameGraphDebugView& view, std::string& out)
	{
		char line[320];

		for (const FrameGraphDebugPass& p : view.m_Passes)
		{
			std::snprintf
			(
				line,
				sizeof line,
				"pass %-14s %s%s",
				p.m_Name.c_str(),
				p.m_IsCulled ? "CULLED" : "run   ",
				p.m_IsMergedIntoEarlier ? " (merged)" : ""
			);

			out += line;

			if (!p.m_IsCulled && p.m_CompiledPass >= 0)
			{
				std::snprintf
				(
					line,
					sizeof line,
					" %s %d",
					PassTypeName(view.m_CompiledPasses[static_cast<size_t>(p.m_CompiledPass)].m_Type),
					p.m_CompiledPass
				);

				out += line;
			}

			out += "  writes:";

			for (const std::string& w : p.m_Writes)
			{
				out += " " + w;
			}

			out += "  reads:";

			for (const std::string& r : p.m_Reads)
			{
				out += " " + r;
			}

			out += "\n";
		}
	}

	static void DescribeCompiledPasses(const FrameGraphDebugView& view, std::string& out)
	{
		char line[320];

		for (size_t g = 0; g < view.m_CompiledPasses.size(); ++g)
		{
			const FrameGraphDebugCompiledPass& group = view.m_CompiledPasses[g];
			std::snprintf(line, sizeof line, "%s %zu:", PassTypeName(group.m_Type), g);
			out += line;

			for (const FrameGraphDebugCompiledPass::Attachment& a : group.m_Attachments)
			{
				std::snprintf
				(
					line,
					sizeof line,
					" [%s load %s store %s %llu B]",
					a.m_TextureName.c_str(),
					LoadOpName(a.m_LoadOp),
					StoreOpName(a.m_StoreOp),
					static_cast<unsigned long long>(a.m_Bytes)
				);

				out += line;
			}

			out += "\n";
		}
	}

	static void DescribeResources(const FrameGraphDebugView& view, std::string& out)
	{
		char line[320];

		for (const FrameGraphDebugTexture& r : view.m_Textures)
		{
			std::snprintf
			(
				line,
				sizeof line,
				"texture %-12s %ux%u %-7s %s groups [%d..%d] slot %d",
				r.m_Name.c_str(),
				r.m_Width,
				r.m_Height,
				TextureFormatName(r.m_Format),
				r.m_IsImported ? "imported " : "transient",
				r.m_FirstCompiledPass,
				r.m_LastCompiledPass,
				r.m_PoolSlot
			);

			out += line;

			if (r.m_SampleCount > render::SINGLE_SAMPLE)
			{
				out += " samples " + std::to_string(r.m_SampleCount);
			}

			for (const std::string& other : r.m_SharesSlotWith)
			{
				out += " shares with " + other;
			}

			out += "\n";
		}

		for (const FrameGraphDebugBuffer& b : view.m_Buffers)
		{
			std::snprintf
			(
				line,
				sizeof line,
				"buffer  %-12s %llu B  groups [%d..%d]%s\n",
				b.m_Name.c_str(),
				static_cast<unsigned long long>(b.m_Size),
				b.m_FirstCompiledPass,
				b.m_LastCompiledPass,
				b.m_HasContent ? "  has content" : ""
			);

			out += line;
		}

		for (const FrameGraphDebugBarrier& b : view.m_Barriers)
		{
			std::snprintf
			(
				line,
				sizeof line,
				"barrier %s %s: group %u -> %u (%s)\n",
				b.m_IsBuffer ? "buffer " : "texture",
				b.m_ResourceName.c_str(),
				b.m_FromCompiledPass,
				b.m_ToCompiledPass,
				HazardName(b.m_Hazard)
			);

			out += line;
		}
	}

	// The compiled pass whose transition rows hold `row`, or -1 for an exit transition.
	static i32 FindTransitionGroup(const render::FrameGraph& graph, u32 row)
	{
		for (u32 g = 0; g < graph.m_CompiledPasses.size(); ++g)
		{
			const render::FrameGraphCompiledPass& compiledPass = graph.m_CompiledPasses[g];

			if (row >= compiledPass.m_FirstTransition && row < compiledPass.m_FirstTransition + compiledPass.m_TransitionCount)
			{
				return static_cast<i32>(g);
			}
		}

		return -1;
	}

	static void DescribeTransitions(const render::FrameGraph& graph, std::string& out)
	{
		char line[320];

		for (u32 row = 0; row < graph.m_Transitions.size(); ++row)
		{
			const FrameGraphTransition& transition = graph.m_Transitions[row];
			const i32 group = FindTransitionGroup(graph, row); // -1 = an exit transition

			const std::string& name = transition.m_IsBuffer ? graph.m_Buffers[transition.m_Resource].m_Desc.m_DebugName
															: graph.m_Textures[transition.m_Resource].m_Desc.m_DebugName;
			char where[32] = "exit";

			if (group >= 0)
			{
				std::snprintf(where, sizeof where, "group %d", group);
			}

			std::snprintf
			(
				line,
				sizeof line,
				"transition %s %s %s: %s (stages 0x%x, access 0x%x) -> %s (stages 0x%x, access 0x%x)\n",
				where,
				transition.m_IsBuffer ? "buffer " : "texture",
				name.c_str(),
				TextureLayoutName(transition.m_Before.m_Layout),
				static_cast<u32>(transition.m_Before.m_Stages),
				static_cast<u32>(transition.m_Before.m_Access),
				TextureLayoutName(transition.m_After.m_Layout),
				static_cast<u32>(transition.m_After.m_Stages),
				static_cast<u32>(transition.m_After.m_Access)
			);

			out += line;
		}
	}

	static void DescribeStats(const FrameGraphStats& stats, std::string& out)
	{
		char line[320];
		std::snprintf
		(
			line,
			sizeof line,
			"%u passes (%u culled, %u merged) -> %u render passes + %u copies + %u compute + %u transfer, %u barriers, "
			"%u transitions, "
			"attachment traffic %llu B, transient %llu B -> pool %llu B in %u slots, %u errors\n",
			stats.m_DeclaredPassCount,
			stats.m_CulledPassCount,
			stats.m_MergedPassCount,
			stats.m_RenderPassCount,
			stats.m_CopyPassCount,
			stats.m_ComputePassCount,
			stats.m_TransferPassCount,
			stats.m_BarrierCount,
			stats.m_TransitionCount,
			static_cast<unsigned long long>(stats.m_AttachmentBytes),
			static_cast<unsigned long long>(stats.m_TransientBytes),
			static_cast<unsigned long long>(stats.m_PoolBytesUsed),
			stats.m_UsedPoolSlotCount,
			stats.m_ErrorCount
		);

		out += line;
	}

	std::string DescribeFrameGraph(const render::FrameGraph& graph)
	{
		const FrameGraphDebugView view = BuildDebugView(graph);
		std::string out;
		DescribePasses(view, out);
		DescribeCompiledPasses(view, out);
		DescribeResources(view, out);
		DescribeTransitions(graph, out);
		DescribeStats(view.m_Stats, out);

		for (const FrameGraphDebugDiagnostic& d : view.m_Diagnostics)
		{
			out += "ERROR: " + d.m_Message + "\n";
		}

		return out;
	}
} // namespace render
