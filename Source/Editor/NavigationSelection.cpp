// Source/Editor/NavigationSelection.cpp
// Compares copied graph rows around history navigation and selects changed or surviving rows.

#include "Editor/NavigationSelection.h"

#include <algorithm>
#include <bit>
#include <string_view>
#include <utility>

#include "Core/Hash.h"

namespace
{
	constexpr u32 IGNORED_NODE_FLAGS = ui::NODE_ERROR | ui::NODE_PREVIEW_SPHERE;

	bool IsSameFrame(const editor::NavigationFrameSnapshot& before, const ui::FrameRow& after)
	{
		return before.m_Title == (after.m_Title ? after.m_Title : "") &&
			before.m_Position == after.m_Position &&
			before.m_Size == after.m_Size &&
			before.m_NestingDepth == after.m_NestingDepth;
	}

	// How the sockets of one view are joined, found once for all its nodes. Both lists are indexed by socket.
	struct SocketConnections
	{
		// the output of the first link into the socket, or ui::INVALID_INDEX
		std::vector<u32> m_SourceSockets;
		std::vector<u32> m_OwnerNodes; // the node the socket is an output of, or ui::INVALID_INDEX
	};

	SocketConnections FindSocketConnections(const ui::GraphView& view)
	{
		const std::size_t socketCount = view.m_Sockets.size();
		SocketConnections connections;
		connections.m_SourceSockets.assign(socketCount, ui::INVALID_INDEX);
		connections.m_OwnerNodes.assign(socketCount, ui::INVALID_INDEX);

		for (const ui::LinkRow& link : view.m_Links)
		{
			if (link.m_ToSocket < socketCount &&
				connections.m_SourceSockets[link.m_ToSocket] == ui::INVALID_INDEX)
			{
				connections.m_SourceSockets[link.m_ToSocket] = link.m_FromSocket;
			}
		}

		for (u32 nodeIndex = 0; nodeIndex < view.m_Nodes.size(); ++nodeIndex)
		{
			const ui::NodeRow& node = view.m_Nodes[nodeIndex];
			const std::size_t end = std::min(static_cast<std::size_t>(node.m_FirstSocket) + node.m_OutputCount, socketCount);

			for (std::size_t socket = node.m_FirstSocket; socket < end; ++socket)
			{
				connections.m_OwnerNodes[socket] = nodeIndex;
			}
		}

		return connections;
	}

	// The saved state of socket `position` of a node, read straight from the view.
	editor::NavigationSocketSnapshot SnapshotSocket
	(
		const ui::GraphView& view,
		const SocketConnections& connections,
		const ui::NodeRow& node,
		u32 position
	)
	{
		const u32 socketIndex = node.m_FirstSocket + position;
		const ui::SocketRow& socket = view.m_Sockets[socketIndex];
		editor::NavigationSocketSnapshot saved;
		saved.m_Value = socket.m_Value;
		saved.m_Color = socket.m_Color;
		saved.m_Vector = socket.m_Vector;
		const u32 sourceSocket = position >= node.m_OutputCount
			? connections.m_SourceSockets[socketIndex]
			: ui::INVALID_INDEX;

		if (sourceSocket == ui::INVALID_INDEX)
		{
			return saved;
		}

		saved.m_IsLinked = true;
		const u32 sourceNode =
			sourceSocket < connections.m_OwnerNodes.size()
				? connections.m_OwnerNodes[sourceSocket]
				: ui::INVALID_INDEX;

		if (sourceNode != ui::INVALID_INDEX)
		{
			const ui::NodeRow& source = view.m_Nodes[sourceNode];
			saved.m_SourceNodeKey = source.m_Key;
			saved.m_SourceOutputPosition = sourceSocket - source.m_FirstSocket;
		}

		return saved;
	}

	// How many sockets of `node` lie inside the view (a node row may claim more than the view holds).
	u32 CountNodeSockets(const ui::GraphView& view, const ui::NodeRow& node)
	{
		const u32 claimed = static_cast<u32>(node.m_OutputCount) + node.m_InputCount;
		const u32 available =
			node.m_FirstSocket < view.m_Sockets.size()
				? static_cast<u32>(view.m_Sockets.size()) - node.m_FirstSocket
				: 0;

		return std::min(claimed, available);
	}

	bool IsSameSocket(const editor::NavigationSocketSnapshot& before, const editor::NavigationSocketSnapshot& current)
	{
		return before.m_Value == current.m_Value &&
			before.m_Color == current.m_Color &&
			before.m_Vector == current.m_Vector &&
			before.m_IsLinked == current.m_IsLinked &&
			before.m_SourceNodeKey == current.m_SourceNodeKey &&
			before.m_SourceOutputPosition == current.m_SourceOutputPosition;
	}

	editor::NavigationNodeSnapshot BuildNavigationNodeSnapshot
	(
		const ui::GraphView& view,
		const SocketConnections& connections,
		u32 nodeIndex
	)
	{
		const ui::NodeRow& node = view.m_Nodes[nodeIndex];
		editor::NavigationNodeSnapshot snapshot;
		snapshot.m_Key = node.m_Key;
		snapshot.m_Position = node.m_Position;
		snapshot.m_Width = node.m_Width;
		snapshot.m_Flags = node.m_Flags & ~IGNORED_NODE_FLAGS;
		snapshot.m_OutputCount = node.m_OutputCount;
		snapshot.m_InputCount = node.m_InputCount;
		const u32 socketCount = CountNodeSockets(view, node);
		snapshot.m_Sockets.reserve(socketCount);

		for (u32 position = 0; position < socketCount; ++position)
		{
			snapshot.m_Sockets.push_back(SnapshotSocket(view, connections, node, position));
		}

		return snapshot;
	}

	// Whether row `nodeIndex` of `view` equals the saved node `before`; compares in place, so it allocates nothing.
	bool IsSameNode
	(
		const editor::NavigationNodeSnapshot& before,
		const ui::GraphView& view,
		const SocketConnections& connections,
		u32 nodeIndex
	)
	{
		const ui::NodeRow& node = view.m_Nodes[nodeIndex];
		const u32 socketCount = CountNodeSockets(view, node);

		const u32 currentFlags = node.m_Flags & ~IGNORED_NODE_FLAGS;
		const std::size_t savedSocketCount = before.m_Sockets.size();
		const bool isSameKey = before.m_Key == node.m_Key;
		const bool isSamePlace = before.m_Position == node.m_Position && before.m_Width == node.m_Width;
		const bool isSameFlags = before.m_Flags == currentFlags;
		const bool isSameCounts = before.m_OutputCount == node.m_OutputCount && before.m_InputCount == node.m_InputCount;
		const bool isSameSocketCount = savedSocketCount == socketCount;

		if (!isSameKey || !isSamePlace || !isSameFlags || !isSameCounts || !isSameSocketCount)
		{
			return false;
		}

		for (u32 position = 0; position < socketCount; ++position)
		{
			if (!IsSameSocket(before.m_Sockets[position], SnapshotSocket(view, connections, node, position)))
			{
				return false;
			}
		}

		return true;
	}

	// Node keys of a snapshot as (key, index) pairs sorted by key, then index: a flat table found by binary search.
	struct NodeKeyIndex
	{
		struct Entry
		{
			u32 m_Key = 0;
			u32 m_Index = 0;
		};

		std::vector<Entry> m_Entries;

		explicit NodeKeyIndex(const editor::NavigationSnapshot& snapshot)
		{
			m_Entries.reserve(snapshot.m_Nodes.size());

			for (u32 nodeIndex = 0; nodeIndex < snapshot.m_Nodes.size(); ++nodeIndex)
			{
				m_Entries.push_back({ .m_Key = snapshot.m_Nodes[nodeIndex].m_Key, .m_Index = nodeIndex });
			}

			std::sort
			(
				m_Entries.begin(),
				m_Entries.end(),
				[](const Entry& left, const Entry& right)
				{
					return left.m_Key != right.m_Key
						? left.m_Key < right.m_Key
						: left.m_Index < right.m_Index;
				}
			);
		}

		// The first node with `key`, or ui::INVALID_INDEX.
		u32 Find(u32 key) const
		{
			const auto found = std::lower_bound
			(
				m_Entries.begin(),
				m_Entries.end(),
				key,
				[](const Entry& entry, u32 wanted) { return entry.m_Key < wanted; }
			);

			if (found == m_Entries.end())
			{
				return ui::INVALID_INDEX;
			}

			const bool isKeyFound = found->m_Key == key;

			return isKeyFound ? found->m_Index : ui::INVALID_INDEX;
		}
	};

	// The node of `before` that row `nodeIndex` of a later view stands for: the one with its key. A node without a key is
	// matched by its place in the list. nullptr = the node is new.
	const editor::NavigationNodeSnapshot* FindNodeBefore
	(
		const editor::NavigationSnapshot& before,
		const NodeKeyIndex& keyIndex,
		u32 key,
		u32 nodeIndex
	)
	{
		if (key == 0)
		{
			const std::size_t beforeNodeCount = before.m_Nodes.size();

			if (nodeIndex >= beforeNodeCount)
			{
				return nullptr;
			}

			const bool isInPlace = before.m_Nodes[nodeIndex].m_Key == 0;

			return isInPlace ? &before.m_Nodes[nodeIndex] : nullptr;
		}

		const u32 found = keyIndex.Find(key);

		return found == ui::INVALID_INDEX ? nullptr : &before.m_Nodes[found];
	}

	u64 HashFrame(std::string_view title, const ui::Vec2& position, const ui::Vec2& size, u8 nestingDepth)
	{
		// `+ 0.0f` folds -0 into +0, which compare equal and so must hash equal.
		const f32 parts[] = { position.x + 0.0f, position.y + 0.0f, size.x + 0.0f, size.y + 0.0f };
		u64 hash = core::Fnv1a64(title);

		for (const f32 part : parts)
		{
			hash = core::Fnv1a64Number(std::bit_cast<u32>(part), hash);
		}

		return core::Fnv1a64Number(nestingDepth, hash);
	}

	u64 HashFrame(const editor::NavigationFrameSnapshot& frame)
	{
		return HashFrame(frame.m_Title, frame.m_Position, frame.m_Size, frame.m_NestingDepth);
	}

	u64 HashFrame(const ui::FrameRow& frame)
	{
		return HashFrame(frame.m_Title ? frame.m_Title : "", frame.m_Position, frame.m_Size, frame.m_NestingDepth);
	}

	// A frame's hash and its index, for bucketing the frames of a snapshot by hash.
	struct FramesEntry
	{
		u64 m_Hash = 0;
		u32 m_Index = 0;
	};

	// The first still free entry at or after `position` (path-compressed), or beforeEntries.size() when none is left.
	u32 FindFreeEntry(std::vector<u32>& nextFree, u32 position)
	{
		u32 root = position;

		while (nextFree[root] != root)
		{
			root = nextFree[root];
		}

		while (nextFree[position] != root)
		{
			const u32 following = nextFree[position];
			nextFree[position] = root;
			position = following;
		}

		return root;
	}

	// Takes the first free entry from `firstPosition` on that has `hash` and holds a frame identical to `frame`; returns the
	// index of that frame of `before`, or ui::INVALID_INDEX when there is none (a hash collision is not the same frame).
	u32 TakeIdenticalFrame
	(
		const editor::NavigationSnapshot& before,
		const std::vector<FramesEntry>& beforeEntries,
		std::vector<u32>& nextFree,
		u32 firstPosition,
		u64 hash,
		const ui::FrameRow& frame
	)
	{
		const std::size_t entryCount = beforeEntries.size();
		u32 position = FindFreeEntry(nextFree, firstPosition);

		for (;;)
		{
			if (position >= entryCount)
			{
				return ui::INVALID_INDEX;
			}

			if (beforeEntries[position].m_Hash != hash)
			{
				return ui::INVALID_INDEX;
			}

			const u32 beforeIndex = beforeEntries[position].m_Index;
			const bool isSameFrame = IsSameFrame(before.m_Frames[beforeIndex], frame);

			if (isSameFrame)
			{
				nextFree[position] = position + 1; // taken

				return beforeIndex;
			}

			position = FindFreeEntry(nextFree, position + 1); // a hash collision, not the same frame
		}
	}

	// Pairs every frame of `after` with the first still unpaired identical frame of `before` (ui::INVALID_INDEX = none).
	// Frames are bucketed by hash, so the pairing is linear instead of every frame against every other.
	std::vector<u32> MatchFrames(const editor::NavigationSnapshot& before, const ui::GraphView& after)
	{
		std::vector<FramesEntry> beforeEntries;
		beforeEntries.reserve(before.m_Frames.size());

		for (u32 index = 0; index < before.m_Frames.size(); ++index)
		{
			beforeEntries.push_back({ .m_Hash = HashFrame(before.m_Frames[index]), .m_Index = index });
		}

		std::sort
		(
			beforeEntries.begin(),
			beforeEntries.end(),
			[](const FramesEntry& left, const FramesEntry& right)
			{
				return left.m_Hash != right.m_Hash
					? left.m_Hash < right.m_Hash
					: left.m_Index < right.m_Index;
			}
		);

		std::vector<u32> matches(after.m_Frames.size(), ui::INVALID_INDEX);

		// nextFree[i]: the first entry at or after position i that is not taken yet (path-compressed), so N identical frames
		// cost O(N) visits in total instead of re-walking the taken ones of their hash group each time.
		std::vector<u32> nextFree(beforeEntries.size() + 1);

		for (u32 position = 0; position < nextFree.size(); ++position)
		{
			nextFree[position] = position;
		}

		for (u32 frameIndex = 0; frameIndex < after.m_Frames.size(); ++frameIndex)
		{
			const u64 hash = HashFrame(after.m_Frames[frameIndex]);
			const auto lowerBound = std::lower_bound
			(
				beforeEntries.begin(),
				beforeEntries.end(),
				hash,
				[](const FramesEntry& entry, u64 wanted) { return entry.m_Hash < wanted; }
			);

			const u32 firstPosition = static_cast<u32>(lowerBound - beforeEntries.begin());
			const ui::FrameRow& frame = after.m_Frames[frameIndex];
			matches[frameIndex] = TakeIdenticalFrame(before, beforeEntries, nextFree, firstPosition, hash, frame);
		}

		return matches;
	}
} // namespace

namespace editor
{
	void CaptureNavigationSnapshot(NavigationSnapshot& snapshot, const ui::GraphView& view, const ui::CanvasState& canvas)
	{
		snapshot = {};
		snapshot.m_Nodes.reserve(view.m_Nodes.size());
		const SocketConnections connections = FindSocketConnections(view);

		for (u32 nodeIndex = 0; nodeIndex < view.m_Nodes.size(); ++nodeIndex)
		{
			NavigationNodeSnapshot saved = BuildNavigationNodeSnapshot(view, connections, nodeIndex);

			saved.m_IsSelected = canvas.m_IsNodeSelected.Test(nodeIndex);
			snapshot.m_Nodes.push_back(std::move(saved));
		}

		snapshot.m_Frames.reserve(view.m_Frames.size());

		for (u32 frameIndex = 0; frameIndex < view.m_Frames.size(); ++frameIndex)
		{
			const ui::FrameRow& frame = view.m_Frames[frameIndex];
			snapshot.m_Frames.push_back
			(
				{
					.m_Title = frame.m_Title ? frame.m_Title : "",
					.m_Position = frame.m_Position,
					.m_Size = frame.m_Size,
					.m_NestingDepth = frame.m_NestingDepth,
					.m_IsSelected = canvas.m_IsFrameSelected.Test(frameIndex),
				}
			);
		}
	}

	void SelectNavigationChanges(const NavigationSnapshot& before, const ui::GraphView& after, ui::CanvasState& canvas)
	{
		canvas.m_IsNodeSelected.Assign(static_cast<u32>(after.m_Nodes.size()), false);
		canvas.m_IsFrameSelected.Assign(static_cast<u32>(after.m_Frames.size()), false);
		bool hasChangedRows = false;
		const SocketConnections connections = FindSocketConnections(after);
		const NodeKeyIndex keyIndex(before);

		for (u32 nodeIndex = 0; nodeIndex < after.m_Nodes.size(); ++nodeIndex)
		{
			const NavigationNodeSnapshot* const oldNode =
				FindNodeBefore(before, keyIndex, after.m_Nodes[nodeIndex].m_Key, nodeIndex);

			bool isChanged = oldNode == nullptr;

			if (!isChanged)
			{
				isChanged = !IsSameNode(*oldNode, after, connections, nodeIndex);
			}

			canvas.m_IsNodeSelected.Set(nodeIndex, isChanged);
			hasChangedRows = hasChangedRows || isChanged;
		}

		const std::vector<u32> frameMatches = MatchFrames(before, after);

		for (u32 frameIndex = 0; frameIndex < after.m_Frames.size(); ++frameIndex)
		{
			const bool hasMatch = frameMatches[frameIndex] != ui::INVALID_INDEX;
			canvas.m_IsFrameSelected.Set(frameIndex, !hasMatch);
			hasChangedRows = hasChangedRows || !hasMatch;
		}

		if (hasChangedRows)
		{
			return;
		}

		// Nothing changed: restore the selection the graph had when it was saved.
		for (u32 nodeIndex = 0; nodeIndex < after.m_Nodes.size(); ++nodeIndex)
		{
			const NavigationNodeSnapshot* const saved =
				FindNodeBefore(before, keyIndex, after.m_Nodes[nodeIndex].m_Key, nodeIndex);

			if (saved)
			{
				canvas.m_IsNodeSelected.Set(nodeIndex, saved->m_IsSelected);
			}
		}

		for (u32 frameIndex = 0; frameIndex < after.m_Frames.size(); ++frameIndex)
		{
			canvas.m_IsFrameSelected.Set(frameIndex, before.m_Frames[frameMatches[frameIndex]].m_IsSelected);
		}
	}
} // namespace editor
