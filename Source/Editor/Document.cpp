// Source/Editor/Document.cpp
// Questions about a document that need only the IDocument interface, shared by every implementation and the workspace.

#include "Editor/Document.h"

#include <algorithm>
#include <functional>
#include <iterator>

#include "Editor/DocumentEditConstants.h"
#include "Editor/MockNodeTypes.h"
#include "Editor/NodeSettingsInspector.h"
#include "UI/Canvas.h"

namespace
{
	// What the type of view node `node` declares for its input number `input`, or nullptr: a socket without a value or a
	// node without a known type.
	const editor::SocketDeclaration* FindDeclaredDefault
	(
		const editor::IDocument& document,
		const ui::GraphView& view,
		u32 node,
		u32 input
	)
	{
		const ui::NodeRow& row = view.m_Nodes[node];
		const u32 socket = row.m_FirstSocket + row.m_OutputCount + input;
		const u32 typeIndex = document.NodeTypeIndex(node);

		const std::size_t nodeTypeCount = document.NodeTypes().size();
		const std::size_t socketCount = view.m_Sockets.size();

		if (typeIndex >= nodeTypeCount || socket >= socketCount)
		{
			return nullptr;
		}

		const editor::NodeType& nodeType = document.NodeTypes()[typeIndex];

		if (input >= nodeType.m_Inputs.size())
		{
			return nullptr;
		}

		const editor::SocketDeclaration& declaration = nodeType.m_Inputs[input];
		const bool hasDefault =
			declaration.m_HasValue && view.m_Sockets[socket].m_HasValue && declaration.m_Type == view.m_Sockets[socket].m_Type;

		return hasDefault ? &declaration : nullptr;
	}

	bool VectorDiffersFromDefault(const ui::SocketRow& row, const editor::SocketDeclaration& declaration)
	{
		const u32 componentCount = ui::ComponentCountOf(row);

		for (u32 component = 0; component < componentCount; ++component)
		{
			if (row.m_Vector[component] != declaration.m_Vector[component])
			{
				return true;
			}
		}

		return false;
	}

	bool DiffersFromDefault(const ui::SocketRow& row, const editor::SocketDeclaration& declaration)
	{
		if (row.m_Type == ui::SocketType::COLOR)
		{
			return row.m_Color != declaration.m_Color;
		}

		if (row.m_Type == ui::SocketType::VECTOR)
		{
			return VectorDiffersFromDefault(row, declaration);
		}

		return row.m_Value != declaration.m_Value;
	}

	std::vector<ui::SocketRow> BuildSocketRows(const std::vector<editor::SocketDeclaration>& declarations)
	{
		std::vector<ui::SocketRow> rows;

		for (const editor::SocketDeclaration& declaration : declarations)
		{
			rows.push_back(editor::MakeSocketRow(declaration));
		}

		return rows;
	}

	// How the sockets of one view are joined. Both lists are indexed by socket.
	struct UpstreamLinks
	{
		std::vector<u32> m_SocketNodes; // the node of the socket, or ui::INVALID_INDEX
		// the output of the first link into the socket, or ui::INVALID_INDEX
		std::vector<u32> m_SourceSockets;
	};

	UpstreamLinks FindUpstreamLinks(const ui::GraphView& view)
	{
		const std::size_t socketCount = view.m_Sockets.size();
		UpstreamLinks upstream;
		upstream.m_SocketNodes.assign(socketCount, ui::INVALID_INDEX);
		upstream.m_SourceSockets.assign(socketCount, ui::INVALID_INDEX);

		for (u32 node = 0; node < view.m_Nodes.size(); ++node)
		{
			const ui::NodeRow& row = view.m_Nodes[node];
			const u32 end = row.m_FirstSocket + row.m_OutputCount + row.m_InputCount;

			for (u32 socket = row.m_FirstSocket; socket < end && socket < socketCount; ++socket)
			{
				upstream.m_SocketNodes[socket] = node;
			}
		}

		for (const ui::LinkRow& link : view.m_Links)
		{
			if (link.m_FromSocket < socketCount &&
				link.m_ToSocket < socketCount &&
				upstream.m_SourceSockets[link.m_ToSocket] == ui::INVALID_INDEX)
			{
				upstream.m_SourceSockets[link.m_ToSocket] = link.m_FromSocket;
			}
		}

		return upstream;
	}

	bool IsMarked(const ui::SelectionBitset& nodes, u32 node)
	{
		const u32 nodeCount = nodes.Size();

		if (node >= nodeCount)
		{
			return false;
		}

		return nodes[node] != 0;
	}

	// Puts the inputs of `node` on the stack of inputs to look at, the first one on top.
	void PushInputs(const ui::NodeRow& node, std::vector<u32>& pendingInputs)
	{
		for (u32 input = node.m_InputCount; input > 0; --input)
		{
			pendingInputs.push_back(node.m_FirstSocket + node.m_OutputCount + input - 1);
		}
	}

	// The output of an unmarked node that may feed `destinationInput` in place of marked node `removedNode`: the search
	// goes depth first upstream, inputs in socket order. ui::INVALID_INDEX when no output fits.
	u32 FindReconnectionSource
	(
		const ui::GraphView& view,
		const UpstreamLinks& upstream,
		const ui::SelectionBitset& removedNodes,
		u32 removedNode,
		u32 destinationInput
	)
	{
		// A node is searched once: found again over another path, it has nothing new to offer.
		std::vector<u8> isSearched(view.m_Nodes.size(), 0);
		std::vector<u32> pendingInputs;
		isSearched[removedNode] = 1;
		PushInputs(view.m_Nodes[removedNode], pendingInputs);

		while (!pendingInputs.empty())
		{
			const u32 input = pendingInputs.back();
			pendingInputs.pop_back();
			const u32 source = input < upstream.m_SourceSockets.size()
				? upstream.m_SourceSockets[input]
				: ui::INVALID_INDEX;
			const u32 sourceNode = source != ui::INVALID_INDEX ? upstream.m_SocketNodes[source] : ui::INVALID_INDEX;

			if (sourceNode == ui::INVALID_INDEX)
			{
				continue;
			}

			const bool isSourceMarked = IsMarked(removedNodes, sourceNode);

			if (isSourceMarked && isSearched[sourceNode] != 0)
			{
				continue;
			}

			if (isSourceMarked)
			{
				isSearched[sourceNode] = 1;
				PushInputs(view.m_Nodes[sourceNode], pendingInputs);

				continue;
			}

			const bool canConnect = ui::CanConnectSockets(view, source, destinationInput);

			if (canConnect)
			{
				return source;
			}
		}

		return ui::INVALID_INDEX;
	}

	// True when `frame` holds nodes and `nodes` names every one of them: a new frame round `nodes` takes the whole frame.
	bool AreAllItsNodesNamed
	(
		const ui::GraphView& view,
		const std::vector<u8>& isSocketLinked,
		const ui::SelectionBitset& nodes,
		const ui::Rect& frame
	)
	{
		bool hasHeld = false;

		for (u32 i = 0; i < view.m_Nodes.size(); ++i)
		{
			const ui::NodeRow& node = view.m_Nodes[i];
			const f32 height = ui::NodeCardHeight(view, node, isSocketLinked);
			const ui::Vec2 cardSize = { .x = ui::NodeCardWidth(node), .y = height };
			const ui::Rect card = ui::MakeRect(node.m_Position, cardSize);

			if (!ui::DoesFrameHold(frame, card))
			{
				continue;
			}

			const bool isOutOfRange = i >= nodes.Size();

			if (isOutOfRange || !nodes[i])
			{
				return false;
			}

			hasHeld = true;
		}

		return hasHeld;
	}

	// Grows `bounds` round `frame` when the new frame takes it (held, or all its nodes named) and leaves no room for both
	// headers; true when it grew.
	bool GrowAroundTakenFrame(const ui::FrameRow& frame, bool isNamed, ui::Rect& bounds)
	{
		const ui::Rect inner = ui::MakeRect(frame.m_Position, frame.m_Size);
		ui::Rect around = ui::ExpandRect(inner, editor::FRAME_PADDING);
		around.min.y -= ui::FRAME_HEADER_HEIGHT;
		const bool isTaken = isNamed || ui::DoesFrameHold(bounds, inner);
		const bool isClear = ui::ContainsRect(bounds, around);

		if (!isTaken || isClear)
		{
			return false;
		}

		bounds = ui::RectUnion(bounds, around);

		return true;
	}
} // namespace

namespace editor
{
	NodeRows BuildNodeRows(const NodeType& nodeType, ui::Vec2 position)
	{
		NodeRows rows;
		rows.m_Node.m_Title = nodeType.m_Name;
		rows.m_Node.m_Category = nodeType.m_Category;
		rows.m_Node.m_Flags = nodeType.m_Flags;
		rows.m_Node.m_Position = position;
		rows.m_Node.m_PreviewColor = nodeType.m_PreviewColor;
		rows.m_Node.m_Badge = nodeType.m_Badge;
		rows.m_Node.m_OutputCount = static_cast<u16>(nodeType.m_Outputs.size());
		rows.m_Node.m_InputCount = static_cast<u16>(nodeType.m_Inputs.size());
		rows.m_Outputs = BuildSocketRows(nodeType.m_Outputs);
		rows.m_Inputs = BuildSocketRows(nodeType.m_Inputs);

		return rows;
	}

	NodeRows BuildRerouteRows(ui::Vec2 position, ui::SocketType type)
	{
		const ui::SocketRow socket
		{
			.m_Name = "",
			.m_Type = type,
			.m_Shape = ui::SocketShape::CIRCLE,
			.m_HasValue = false,
			.m_Value = 0.0f,
			.m_Color = {},
		};

		NodeRows rows;
		rows.m_Node.m_Title = "Reroute";
		rows.m_Node.m_Category = ui::NodeCategory::LAYOUT;
		rows.m_Node.m_Flags = ui::NODE_REROUTE;
		rows.m_Node.m_Position = position;
		rows.m_Node.m_OutputCount = 1;
		rows.m_Node.m_InputCount = 1;
		rows.m_Outputs = { socket };
		rows.m_Inputs = { socket };

		return rows;
	}

	// The value of a new node's input as SetSocketValue stores a typed one: -0 becomes 0, which reads the same but is another
	// text in the file, and the saved undo history belongs to one text.
	void WriteInsertedValue(ui::SocketRow& input, const InsertedValue& value)
	{
		input.m_Value = value.m_Value + 0.0f;
		input.m_Color =
		{
			.r = value.m_Color.r + 0.0f,
			.g = value.m_Color.g + 0.0f,
			.b = value.m_Color.b + 0.0f,
			.a = value.m_Color.a + 0.0f,
		};

		for (u32 component = 0; component < ui::MAX_VECTOR_COMPONENTS; ++component)
		{
			input.m_Vector[component] = value.m_Vector[component] + 0.0f;
		}
	}

	std::vector<NodeRows> BuildInsertedRows(const std::vector<NodeType>& nodeTypes, const NodeInsertion& insertion)
	{
		std::vector<NodeRows> rows;

		for (const InsertedNode& inserted : insertion.m_Nodes)
		{
			rows.push_back
			(
				inserted.m_IsReroute
					? BuildRerouteRows(inserted.m_Position, inserted.m_RerouteType)
					: BuildNodeRows(nodeTypes[inserted.m_NodeTypeIndex], inserted.m_Position)
			);

			WriteNodeSettings(rows.back().m_Node, inserted.m_Settings);
		}

		for (const InsertedValue& value : insertion.m_Values)
		{
			const std::size_t insertedCount = rows.size();

			if (value.m_Node >= insertedCount)
			{
				continue;
			}

			const std::size_t inputCount = rows[value.m_Node].m_Inputs.size();

			if (value.m_Input >= inputCount)
			{
				continue;
			}

			WriteInsertedValue(rows[value.m_Node].m_Inputs[value.m_Input], value);
		}

		return rows;
	}

	bool CanInsertNodes(const IDocument& document, const NodeInsertion& insertion)
	{
		for (const InsertedNode& node : insertion.m_Nodes)
		{
			const bool isKnown =
				node.m_IsReroute
					? document.CanAddReroute()
					: node.m_NodeTypeIndex < document.NodeTypes().size();

			if (!isKnown)
			{
				return false;
			}
		}

		return true;
	}

	const SocketDeclaration* FindInputDefault(const IDocument& document, const ui::GraphView& view, u32 socket)
	{
		// The socket blocks of the nodes ascend (GraphView::m_Nodes): the owner is the last node that starts at or before the socket.
		const auto owner = std::ranges::upper_bound
		(
			view.m_Nodes,
			socket,
			std::less<>{},
			[](const ui::NodeRow& row) { return row.m_FirstSocket; }
		);

		if (owner == view.m_Nodes.begin())
		{
			return nullptr;
		}

		const u32 node = static_cast<u32>(std::distance(view.m_Nodes.begin(), owner) - 1);
		const ui::NodeRow& row = view.m_Nodes[node];
		const u32 firstInput = row.m_FirstSocket + row.m_OutputCount;

		if (socket >= firstInput && socket < firstInput + row.m_InputCount)
		{
			return FindDeclaredDefault(document, view, node, socket - firstInput);
		}

		return nullptr;
	}

	void FindResettableSockets
	(
		const IDocument& document,
		const ui::GraphView& view,
		std::span<const u32> sockets,
		std::vector<SocketDefault>& resettable
	)
	{
		resettable.clear();

		// declared defaults first: O(log N) per socket
		for (const u32 socket : sockets)
		{
			const SocketDeclaration* declaration = FindInputDefault(document, view, socket);

			if (declaration == nullptr)
			{
				continue;
			}

			const bool isDifferent = DiffersFromDefault(view.m_Sockets[socket], *declaration);

			if (isDifferent)
			{
				resettable.push_back({ .m_Socket = socket, .m_Declaration = declaration });
			}
		}

		if (resettable.empty())
		{
			return;
		}

		// then one pass over the links, looking each target up among the candidates: O(L log K) instead of O(K L)
		std::vector<u32> sortedSockets;
		sortedSockets.reserve(resettable.size());

		for (const SocketDefault& candidate : resettable)
		{
			sortedSockets.push_back(candidate.m_Socket);
		}

		std::ranges::sort(sortedSockets);
		std::vector<u32> linkedSockets;

		for (const ui::LinkRow& link : view.m_Links)
		{
			if (std::ranges::binary_search(sortedSockets, link.m_ToSocket))
			{
				linkedSockets.push_back(link.m_ToSocket);
			}
		}

		if (linkedSockets.empty())
		{
			return;
		}

		std::ranges::sort(linkedSockets);
		std::erase_if
		(
			resettable,
			[&linkedSockets](const SocketDefault& candidate)
			{
				return std::ranges::binary_search(linkedSockets, candidate.m_Socket);
			}
		);
	}

	bool CanResetSocket(const IDocument& document, const ui::GraphView& view, u32 socket)
	{
		const SocketDeclaration* declaration = FindInputDefault(document, view, socket);

		if (declaration == nullptr)
		{
			return false;
		}

		for (const ui::LinkRow& link : view.m_Links)
		{
			if (link.m_ToSocket == socket)
			{
				return false;
			}
		}

		return DiffersFromDefault(view.m_Sockets[socket], *declaration);
	}

	bool CanResetSocketComponent(const IDocument& document, const ui::GraphView& view, u32 socket, u32 component)
	{
		if (!CanResetSocket(document, view, socket))
		{
			return false;
		}

		const ui::SocketRow& row = view.m_Sockets[socket];

		if (row.m_Type != ui::SocketType::VECTOR)
		{
			return component == 0;
		}

		const SocketDeclaration& declaration = *FindInputDefault(document, view, socket);

		const u32 componentCount = ui::ComponentCountOf(row);

		if (component >= componentCount)
		{
			return false;
		}

		return row.m_Vector[component] != declaration.m_Vector[component];
	}

	void ApplyDefaultValue(const SocketDeclaration& declaration, ui::SocketRow& row)
	{
		if (row.m_Type == ui::SocketType::COLOR)
		{
			row.m_Color = declaration.m_Color;
		}
		else if (row.m_Type == ui::SocketType::VECTOR)
		{
			row.m_Vector = declaration.m_Vector;
		}
		else
		{
			row.m_Value = declaration.m_Value;
		}
	}

	void ApplyDefaultComponent(const SocketDeclaration& declaration, u32 component, ui::SocketRow& row)
	{
		if (row.m_Type != ui::SocketType::VECTOR)
		{
			ApplyDefaultValue(declaration, row);
		}
		else if (component < ui::ComponentCountOf(row))
		{
			row.m_Vector[component] = declaration.m_Vector[component];
		}
	}

	void FindLinkedInputs(const ui::GraphView& view, u32 node, std::vector<u8>& linkedInputs)
	{
		const ui::NodeRow& row = view.m_Nodes[node];
		const u32 firstInput = row.m_FirstSocket + row.m_OutputCount;
		linkedInputs.assign(row.m_InputCount, 0);

		for (const ui::LinkRow& link : view.m_Links)
		{
			if (link.m_ToSocket >= firstInput && link.m_ToSocket - firstInput < row.m_InputCount)
			{
				linkedInputs[link.m_ToSocket - firstInput] = 1;
			}
		}
	}

	std::vector<u8> FindLinkedInputs(const ui::GraphView& view, u32 node)
	{
		std::vector<u8> linkedInputs;
		FindLinkedInputs(view, node, linkedInputs);

		return linkedInputs;
	}

	void FindResettableInputs
	(
		const IDocument& document,
		const ui::GraphView& view,
		u32 node,
		std::span<const u8> linkedInputs,
		std::vector<u32>& sockets
	)
	{
		const ui::NodeRow& row = view.m_Nodes[node];
		sockets.clear();

		for (u32 input = 0; input < row.m_InputCount && input < linkedInputs.size(); ++input)
		{
			const SocketDeclaration* declaration =
				linkedInputs[input] != 0
					? nullptr
					: FindDeclaredDefault(document, view, node, input);

			const u32 socket = row.m_FirstSocket + row.m_OutputCount + input;

			if (declaration == nullptr)
			{
				continue;
			}

			const bool isDifferent = DiffersFromDefault(view.m_Sockets[socket], *declaration);

			if (isDifferent)
			{
				sockets.push_back(socket);
			}
		}
	}

	std::vector<u32> FindResettableInputs
	(
		const IDocument& document,
		const ui::GraphView& view,
		u32 node,
		std::span<const u8> linkedInputs
	)
	{
		std::vector<u32> sockets;
		FindResettableInputs(document, view, node, linkedInputs, sockets);

		return sockets;
	}

	bool FindLinkToNode(const ui::GraphView& view, u32 node, u32 fromSocket, ui::LinkRow& link)
	{
		if (node >= view.m_Nodes.size())
		{
			return false;
		}

		// Which side did the dragged link start on?
		bool isDraggedFound = false;
		bool isFromOutput = false;

		for (u32 other = 0; other < view.m_Nodes.size(); ++other)
		{
			const ui::NodeRow& row = view.m_Nodes[other];
			const u32 socketCount = static_cast<u32>(row.m_OutputCount) + row.m_InputCount;

			if (other != node && fromSocket >= row.m_FirstSocket && fromSocket - row.m_FirstSocket < socketCount)
			{
				isDraggedFound = true;
				isFromOutput = fromSocket - row.m_FirstSocket < row.m_OutputCount;
			}
		}

		if (!isDraggedFound)
		{
			return false;
		}

		const ui::NodeRow& added = view.m_Nodes[node];
		const u32 begin = isFromOutput ? added.m_OutputCount : 0u;
		const u32 end = isFromOutput
			? static_cast<u32>(added.m_OutputCount) + added.m_InputCount
			: added.m_OutputCount;

		for (u32 offset = begin; offset < end; ++offset)
		{
			const u32 candidate = added.m_FirstSocket + offset;
			const u32 output = isFromOutput ? fromSocket : candidate;
			const u32 input = isFromOutput ? candidate : fromSocket;

			if (ui::CanConnectSockets(view, output, input))
			{
				link = { .m_FromSocket = output, .m_ToSocket = input };

				return true;
			}
		}

		return false;
	}

	std::vector<ui::LinkRow> PlanReconnections(const ui::GraphView& view, const ui::SelectionBitset& removedNodes)
	{
		const UpstreamLinks upstream = FindUpstreamLinks(view);
		std::vector<ui::LinkRow> reconnections;
		const std::size_t socketCount = view.m_Sockets.size();

		for (const ui::LinkRow& link : view.m_Links)
		{
			if (link.m_FromSocket >= socketCount ||
				link.m_ToSocket >= socketCount)
			{
				continue;
			}

			const u32 fromNode = upstream.m_SocketNodes[link.m_FromSocket];
			const u32 toNode = upstream.m_SocketNodes[link.m_ToSocket];

			if (toNode == ui::INVALID_INDEX)
			{
				continue;
			}

			const bool isFromRemoved = IsMarked(removedNodes, fromNode);

			if (!isFromRemoved)
			{
				continue;
			}

			const bool isToRemoved = IsMarked(removedNodes, toNode);

			if (isToRemoved)
			{
				continue;
			}

			const u32 source = FindReconnectionSource(view, upstream, removedNodes, fromNode, link.m_ToSocket);

			if (source != ui::INVALID_INDEX)
			{
				reconnections.push_back({ .m_FromSocket = source, .m_ToSocket = link.m_ToSocket });
			}
		}

		return reconnections;
	}

	bool ComputeWrapFrameBounds(const ui::GraphView& view, const ui::SelectionBitset& nodes, ui::Rect& bounds)
	{
		const std::vector<u8> isSocketLinked = ui::FindLinkedSockets(view);
		const u32 nodeCount = std::min(static_cast<u32>(view.m_Nodes.size()), nodes.Size());
		bool hasBounds = false;

		for (u32 i = 0; i < nodeCount; ++i)
		{
			if (!nodes[i])
			{
				continue;
			}

			const ui::NodeRow& node = view.m_Nodes[i];
			const f32 width = ui::NodeCardWidth(node);
			const f32 height = ui::NodeCardHeight(view, node, isSocketLinked);
			const ui::Rect nodeRect = ui::MakeRect(node.m_Position, { .x = width, .y = height });
			bounds = hasBounds ? ui::RectUnion(bounds, nodeRect) : nodeRect;
			hasBounds = true;
		}

		if (!hasBounds)
		{
			return false;
		}

		bounds = ui::ExpandRect(bounds, FRAME_PADDING);
		bounds.min.y -= ui::FRAME_HEADER_HEIGHT;

		// The new frame goes round the frames it takes along, so their headers stay free. Each one grows it at most once.
		for (bool hasGrown = true; hasGrown;)
		{
			hasGrown = false;

			for (const ui::FrameRow& frame : view.m_Frames)
			{
				const ui::Rect inner = ui::MakeRect(frame.m_Position, frame.m_Size);
				const bool isNamed = AreAllItsNodesNamed(view, isSocketLinked, nodes, inner);
				hasGrown |= GrowAroundTakenFrame(frame, isNamed, bounds);
			}
		}

		return true;
	}
} // namespace editor
