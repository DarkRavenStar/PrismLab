// Source/Editor/NavigationSelection.cpp
// Compares copied graph rows around history navigation and selects changed or surviving rows.
#include "Editor/NavigationSelection.h"

#include <algorithm>
#include <unordered_map>
#include <utility>

namespace
{
	constexpr u32 IGNORED_NODE_FLAGS = ui::NODE_ERROR | ui::NODE_PREVIEW_SPHERE;

	bool IsSameFrame(const editor::NavigationFrameSnapshot& before, const ui::FrameRow& after)
	{
		return before.m_Title == (after.m_Title ? after.m_Title : "") &&
			before.m_Position == after.m_Position && before.m_Size == after.m_Size &&
			before.m_NestingDepth == after.m_NestingDepth;
	}

	// How the sockets of one view are joined, found once for all its nodes. Both lists are indexed by socket.
	struct SocketConnections
	{
		std::vector<u32>
			m_SourceSockets; // the output of the first link into the socket, or ui::INVALID_INDEX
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
			const std::size_t end = std::min
			(
				static_cast<std::size_t>(node.m_FirstSocket) + node.m_OutputCount,
				socketCount
			);

			for (std::size_t socket = node.m_FirstSocket; socket < end; ++socket)
			{
				connections.m_OwnerNodes[socket] = nodeIndex;
			}
		}

		return connections;
	}

	editor::NavigationNodeSnapshot BuildNavigationNodeSnapshot(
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
		const u32 socketCount = node.m_OutputCount + node.m_InputCount;
		for (u32 position = 0; position < socketCount; ++position)
		{
			const u32 socketIndex = node.m_FirstSocket + position;
			if (socketIndex >= view.m_Sockets.size())
			{
				break;
			}

			const ui::SocketRow& socket = view.m_Sockets[socketIndex];
			editor::NavigationSocketSnapshot savedSocket;
			savedSocket.m_Value = socket.m_Value;
			savedSocket.m_Color = socket.m_Color;
			savedSocket.m_Vector = socket.m_Vector;
			const u32 sourceSocket = position >= node.m_OutputCount
				? connections.m_SourceSockets[socketIndex]
				: ui::INVALID_INDEX;
			if (sourceSocket != ui::INVALID_INDEX)
			{
				savedSocket.m_IsLinked = true;
				const u32 sourceNode = sourceSocket < connections.m_OwnerNodes.size()
					? connections.m_OwnerNodes[sourceSocket]
					: ui::INVALID_INDEX;
				if (sourceNode != ui::INVALID_INDEX)
				{
					const ui::NodeRow& source = view.m_Nodes[sourceNode];
					savedSocket.m_SourceNodeKey = source.m_Key;
					savedSocket.m_SourceOutputPosition = sourceSocket - source.m_FirstSocket;
				}
			}

			snapshot.m_Sockets.push_back(savedSocket);
		}

		return snapshot;
	}

	// Where each key stands in the node list of `snapshot`.
	std::unordered_map<u32, u32> IndexNodesByKey(const editor::NavigationSnapshot& snapshot)
	{
		std::unordered_map<u32, u32> indices;
		indices.reserve(snapshot.m_Nodes.size());
		for (u32 nodeIndex = 0; nodeIndex < snapshot.m_Nodes.size(); ++nodeIndex)
		{
			indices.try_emplace(snapshot.m_Nodes[nodeIndex].m_Key, nodeIndex);
		}

		return indices;
	}

	// The node of `before` that row `nodeIndex` of a later view stands for: the one with its key. A node without a key is
	// matched by its place in the list. nullptr = the node is new.
	const editor::NavigationNodeSnapshot* FindNodeBefore(
		const editor::NavigationSnapshot& before,
		const std::unordered_map<u32, u32>& indicesByKey,
		u32 key,
		u32 nodeIndex
	)
	{
		if (key == 0)
		{
			const bool isInPlace =
				nodeIndex < before.m_Nodes.size() && before.m_Nodes[nodeIndex].m_Key == 0;

			return isInPlace ? &before.m_Nodes[nodeIndex] : nullptr;
		}

		const auto found = indicesByKey.find(key);

		return found == indicesByKey.end() ? nullptr : &before.m_Nodes[found->second];
	}

	bool IsSameNode(
		const editor::NavigationNodeSnapshot& before,
		const editor::NavigationNodeSnapshot& current
	)
	{
		if (before.m_Key != current.m_Key || before.m_Position != current.m_Position ||
			before.m_Width != current.m_Width || before.m_Flags != current.m_Flags ||
			before.m_OutputCount != current.m_OutputCount ||
			before.m_InputCount != current.m_InputCount ||
			before.m_Sockets.size() != current.m_Sockets.size())
		{
			return false;
		}

		for (u32 socketPosition = 0; socketPosition < before.m_Sockets.size(); ++socketPosition)
		{
			const editor::NavigationSocketSnapshot& oldSocket = before.m_Sockets[socketPosition];
			const editor::NavigationSocketSnapshot& newSocket = current.m_Sockets[socketPosition];
			if (oldSocket.m_Value != newSocket.m_Value || oldSocket.m_Color != newSocket.m_Color ||
				oldSocket.m_Vector != newSocket.m_Vector ||
				oldSocket.m_IsLinked != newSocket.m_IsLinked ||
				oldSocket.m_SourceNodeKey != newSocket.m_SourceNodeKey ||
				oldSocket.m_SourceOutputPosition != newSocket.m_SourceOutputPosition)
			{
				return false;
			}
		}

		return true;
	}
} // namespace

namespace editor
{
	void CaptureNavigationSnapshot(
		NavigationSnapshot& snapshot,
		const ui::GraphView& view,
		const ui::CanvasState& canvas
	)
	{
		snapshot = {};
		snapshot.m_Nodes.reserve(view.m_Nodes.size());
		const SocketConnections connections = FindSocketConnections(view);
		for (u32 nodeIndex = 0; nodeIndex < view.m_Nodes.size(); ++nodeIndex)
		{
			NavigationNodeSnapshot saved =
				BuildNavigationNodeSnapshot(view, connections, nodeIndex);

			saved.m_IsSelected = nodeIndex < canvas.m_IsNodeSelected.size() &&
				canvas.m_IsNodeSelected[nodeIndex] != 0;
			snapshot.m_Nodes.push_back(std::move(saved));
		}

		snapshot.m_Frames.reserve(view.m_Frames.size());
		for (u32 frameIndex = 0; frameIndex < view.m_Frames.size(); ++frameIndex)
		{
			const ui::FrameRow& frame = view.m_Frames[frameIndex];
			snapshot.m_Frames.push_back({
				.m_Title = frame.m_Title ? frame.m_Title : "",
				.m_Position = frame.m_Position,
				.m_Size = frame.m_Size,
				.m_NestingDepth = frame.m_NestingDepth,
				.m_IsSelected = frameIndex < canvas.m_IsFrameSelected.size() &&
					canvas.m_IsFrameSelected[frameIndex] != 0,
			});
		}
	}

	void SelectNavigationChanges(
		const NavigationSnapshot& before,
		const ui::GraphView& after,
		ui::CanvasState& canvas
	)
	{
		canvas.m_IsNodeSelected.assign(after.m_Nodes.size(), 0);
		canvas.m_IsFrameSelected.assign(after.m_Frames.size(), 0);
		std::vector<u8> matchedBeforeFrames(before.m_Frames.size(), 0);
		bool hasChangedRows = false;
		const SocketConnections connections = FindSocketConnections(after);
		const std::unordered_map<u32, u32> indicesByKey = IndexNodesByKey(before);
		for (u32 nodeIndex = 0; nodeIndex < after.m_Nodes.size(); ++nodeIndex)
		{
			const NavigationNodeSnapshot* const oldNode =
				FindNodeBefore(before, indicesByKey, after.m_Nodes[nodeIndex].m_Key, nodeIndex);

			const bool isChanged = !oldNode ||
				!IsSameNode(*oldNode, BuildNavigationNodeSnapshot(after, connections, nodeIndex));

			canvas.m_IsNodeSelected[nodeIndex] = isChanged ? 1 : 0;
			hasChangedRows = hasChangedRows || isChanged;
		}

		for (u32 frameIndex = 0; frameIndex < after.m_Frames.size(); ++frameIndex)
		{
			bool hasMatch = false;
			for (u32 beforeIndex = 0; beforeIndex < before.m_Frames.size(); ++beforeIndex)
			{
				if (!matchedBeforeFrames[beforeIndex] &&
					IsSameFrame(before.m_Frames[beforeIndex], after.m_Frames[frameIndex]))
				{
					matchedBeforeFrames[beforeIndex] = 1;
					hasMatch = true;
					break;
				}
			}

			canvas.m_IsFrameSelected[frameIndex] = hasMatch ? 0 : 1;
			hasChangedRows = hasChangedRows || !hasMatch;
		}

		if (hasChangedRows)
		{
			return;
		}

		for (u32 nodeIndex = 0; nodeIndex < after.m_Nodes.size(); ++nodeIndex)
		{
			const NavigationNodeSnapshot* const saved =
				FindNodeBefore(before, indicesByKey, after.m_Nodes[nodeIndex].m_Key, nodeIndex);

			if (saved)
			{
				canvas.m_IsNodeSelected[nodeIndex] = saved->m_IsSelected ? 1 : 0;
			}
		}

		std::fill(matchedBeforeFrames.begin(), matchedBeforeFrames.end(), 0);
		for (u32 frameIndex = 0; frameIndex < after.m_Frames.size(); ++frameIndex)
		{
			for (u32 beforeIndex = 0; beforeIndex < before.m_Frames.size(); ++beforeIndex)
			{
				if (!matchedBeforeFrames[beforeIndex] &&
					IsSameFrame(before.m_Frames[beforeIndex], after.m_Frames[frameIndex]))
				{
					matchedBeforeFrames[beforeIndex] = 1;
					canvas.m_IsFrameSelected[frameIndex] =
						before.m_Frames[beforeIndex].m_IsSelected ? 1 : 0;
					break;
				}
			}
		}
	}
} // namespace editor
