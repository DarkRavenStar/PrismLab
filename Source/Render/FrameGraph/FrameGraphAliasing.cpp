// Source/Render/FrameGraph/FrameGraphAliasing.cpp
// Frame graph: the shared memory of transient textures (placed pool slots) and the barriers and exit transitions it needs.

#include <algorithm>
#include <span>
#include <utility>

#include "FrameGraph.h"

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
} // namespace

namespace render
{
	// Appends the offset range of each placed slot alive at the same time as `slot` to `conflicts`.
	static void GatherTimeConflicts
	(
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

	void PlanAliasing
	(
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
			first[slot] = first[slot] < 0
				? record.m_FirstCompiledPass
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

	static bool AccumulateAliasedPriorState
	(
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
			const bool isCrossSlotAlias = !isSameSlotReuse &&
				lastPass[other] < compiledPass &&
				plan.m_IsPlaced[other] != 0 &&
				plan.m_Offsets[other] < end &&
				begin < plan.m_Offsets[other] + slotBytes[other];

			if (isSameSlotReuse || isCrossSlotAlias)
			{
				aliasBefore.m_Stages = aliasBefore.m_Stages | slotState[other].m_Stages;
				aliasBefore.m_Access = aliasBefore.m_Access | slotState[other].m_Access;
				hasOverlap = true;
			}
		}

		return hasOverlap;
	}

	static void GatherPassAliasHandoff
	(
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
	static void SortPlacedByOffset
	(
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
	static void TrackPlacedSlotStates
	(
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

	void PlanAliasingBarriers
	(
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
				out.push_back
				(
					{
						.m_CompiledPass = p,
						.m_Before = aliasBefore,
						.m_After = aliasAfter,
					}
				);
			}

			TrackPlacedSlotStates(graph, plan, p, slotState, slotHasState);
		}
	}

	// Folds the transitions of compiled pass `compiledPass` into the tracked states of the resources they touch.
	static void TrackPrefixGroupStates
	(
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

	void PlanPrefixExitTransitions
	(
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
				out.push_back
				(
					{
						.m_IsBuffer = false,
						.m_Resource = t,
						.m_Before = current,
						.m_After = render::FRAME_GRAPH_IMPORTED_EXIT_STATE,
					}
				);
			}
		}

		render::ResourceState bufferExit = render::FRAME_GRAPH_IMPORTED_EXIT_STATE;
		bufferExit.m_Layout = render::TextureLayout::UNDEFINED;

		for (u32 b = 0; b < graph.m_Buffers.size(); ++b)
		{
			const bool hasWriteAccess = render::HasWriteAccess(bufferStates[b].m_Access);

			if (bufferTouched[b] != 0 && hasWriteAccess)
			{
				out.push_back
				(
					{
						.m_IsBuffer = true,
						.m_Resource = b,
						.m_Before = bufferStates[b],
						.m_After = bufferExit,
					}
				);
			}
		}
	}
} // namespace render
