// Source/Editor/GraphDocument.cpp
// GraphDocument: engine::graph topology plus a UI sidecar, one undo tree for both.
#include "Editor/GraphDocument.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "Editor/MockNodeTypes.h"
#include "Editor/NodeSettingsInspector.h"
#include "Ui/Canvas.h"
#include "Undo/UndoRows.h"

namespace
{
	using namespace editor;

// Coalesce keys of drags (equal keys on consecutive edits merge into one undo step); the low bits are the slot.
	constexpr u64 COALESCE_NODE_WIDTH = 1ull << 40;
	constexpr u64 COALESCE_SOCKET_VALUE = 2ull << 40;
	constexpr u64 COALESCE_SOCKET_COLOR = 3ull << 40;
	constexpr f32 FRAME_PADDING = 28.0f;

	graph::TypeRules MakeTypeRules()
	{
		const u32 count = static_cast<u32>(ui::SocketType::COUNT);
		graph::TypeRules rules = graph::MakeTypeRules(count, true);
		for (u32 from = 0; from < count; ++from)
		{
			for (u32 to = 0; to < count; ++to)
			{
				if (from != to &&
					AreMockSocketTypesCompatible(static_cast<ui::SocketType>(from), static_cast<ui::SocketType>(to)))
				{
					graph::AllowTypeConversion
					(
						rules,
						static_cast<graph::SocketTypeId>(from),
						static_cast<graph::SocketTypeId>(to)
					);
				}
			}
		}
		return rules;
	}

	graph::Graph MakeGraph(const graph::TypeRules* rules)
	{
		graph::GraphDesc desc;
		desc.m_TypeRules = rules ? *rules : MakeTypeRules();
		return graph::CreateGraph(desc);
	}

	graph::SocketTypeId TypeOf(const ui::SocketRow& row)
	{
		return static_cast<graph::SocketTypeId>(row.m_Type);
	}
}  // namespace

namespace editor
{
	GraphDocument::GraphDocument(const char* name, const std::vector<NodeType>* kinds, const graph::TypeRules* rules)
		: m_Name(name)
		, m_Types(kinds ? kinds : &MockNodeTypes())
		, m_Graph(MakeGraph(rules))
	{}

	void GraphDocument::DecorateViewNode(u32, graph::NodeHandle, ui::NodeRow&) const {}

	GraphDocument::~GraphDocument()
	{
		graph::DestroyGraph(m_Graph);
	}

	void GraphDocument::GrowSidecar(u32 nodeSlots, u32 socketSlots)
	{
		if (m_Sidecar.m_Nodes.size() < nodeSlots)
		{
			m_Sidecar.m_Nodes.resize(nodeSlots);
			m_Sidecar.m_NodeTypes.resize(nodeSlots, ui::INVALID_INDEX);
		}
		if (m_Sidecar.m_Sockets.size() < socketSlots)
		{
			m_Sidecar.m_Sockets.resize(socketSlots);
		}
	}

	// Creates the graph node and its sidecar rows. Outputs first, then inputs (the canvas order).
	u32 GraphDocument::CreateNode(
		const ui::NodeRow& row,
		u32 kind,
		const std::vector<ui::SocketRow>& outputs,
		const std::vector<ui::SocketRow>& inputs,
		const std::vector<graph::SocketTypeId>* outputTypes,
		const std::vector<graph::SocketTypeId>* inputTypes
	)
	{
		std::vector<graph::SocketTypeId> resolvedOutputTypes;
		std::vector<graph::SocketTypeId> resolvedInputTypes;
		for (const ui::SocketRow& s : outputs)
		{
			resolvedOutputTypes.push_back(TypeOf(s));
		}
		for (const ui::SocketRow& s : inputs)
		{
			resolvedInputTypes.push_back(TypeOf(s));
		}
		if (outputTypes)
		{
			resolvedOutputTypes = *outputTypes;
		}
		if (inputTypes)
		{
			resolvedInputTypes = *inputTypes;
		}
		graph::NodeDesc desc;
		desc.m_Type = kind;
		desc.m_InputTypes = resolvedInputTypes;
		desc.m_OutputTypes = resolvedOutputTypes;
		graph::NodeHandle node;
		if (graph::AddNode(m_Graph, desc, &node) != graph::Error::NONE)
		{
			return ui::INVALID_INDEX;
		}
		u32 socketSlotCount = 0;
		for (u32 slot = 0; slot < outputs.size(); ++slot)
		{
			socketSlotCount =
				std::max(socketSlotCount, graph::FindSocket(m_Graph, node, graph::Direction::OUTPUT, slot).m_Index + 1);
		}
		for (u32 slot = 0; slot < inputs.size(); ++slot)
		{
			socketSlotCount =
				std::max(socketSlotCount, graph::FindSocket(m_Graph, node, graph::Direction::INPUT, slot).m_Index + 1);
		}
		GrowSidecar(node.m_Index + 1, socketSlotCount);
		m_Sidecar.m_Nodes[node.m_Index] = row;
		// A slot comes back once the history forgets its node, so the key counts up instead of naming the slot.
		m_Sidecar.m_Nodes[node.m_Index].m_Key = ++m_LastNodeKey;
		m_Sidecar.m_Nodes[node.m_Index].m_OutputCount = static_cast<u16>(outputs.size());
		m_Sidecar.m_Nodes[node.m_Index].m_InputCount = static_cast<u16>(inputs.size());
		m_Sidecar.m_NodeTypes[node.m_Index] = kind;
		for (u32 slot = 0; slot < outputs.size(); ++slot)
		{
			m_Sidecar.m_Sockets[graph::FindSocket(m_Graph, node, graph::Direction::OUTPUT, slot).m_Index] =
				outputs[slot];
		}
		for (u32 slot = 0; slot < inputs.size(); ++slot)
		{
			m_Sidecar.m_Sockets[graph::FindSocket(m_Graph, node, graph::Direction::INPUT, slot).m_Index] = inputs[slot];
		}
		return node.m_Index;
	}

	GraphDocument::GraphDocument(const char* name, const MockGraphRows& source)
		: GraphDocument(name)
	{
		std::vector<graph::SocketHandle> socketHandles(source.m_Sockets.size());
		for (u32 i = 0; i < source.m_Nodes.size(); ++i)
		{
			const ui::NodeRow& row = source.m_Nodes[i];
			std::vector<ui::SocketRow> outputs
			(
				source.m_Sockets.begin() + row.m_FirstSocket,
				source.m_Sockets.begin() + row.m_FirstSocket + row.m_OutputCount
			);
			std::vector<ui::SocketRow> inputs
			(
				source.m_Sockets.begin() + row.m_FirstSocket + row.m_OutputCount,
				source.m_Sockets.begin() + row.m_FirstSocket + row.m_OutputCount + row.m_InputCount
			);
			const u32 slot = CreateNode(row, source.m_NodeTypes[i], outputs, inputs);
			graph::NodeHandle handle;
			handle.m_Index = slot;
			handle.m_Generation = core::GetSlotGeneration(m_Graph.m_Nodes.m_Pool.m_Slots, slot);
			for (u32 s = 0; s < row.m_OutputCount; ++s)
			{
				socketHandles[row.m_FirstSocket + s] = graph::FindSocket(m_Graph, handle, graph::Direction::OUTPUT, s);
			}
			for (u32 s = 0; s < row.m_InputCount; ++s)
			{
				socketHandles[row.m_FirstSocket + row.m_OutputCount + s] =
					graph::FindSocket(m_Graph, handle, graph::Direction::INPUT, s);
			}
		}
		for (const ui::LinkRow& link : source.m_Links)
		{
			graph::AddLinkUnchecked(m_Graph, socketHandles[link.m_FromSocket], socketHandles[link.m_ToSocket], nullptr);
		}
		m_Sidecar.m_Frames = source.m_Frames;
		m_Sidecar.m_FrameTitles = source.m_FrameTitles;
		RebindFrameTitles();
		ResetGraphHistory();
	}

	void GraphDocument::RebindFrameTitles()
	{
		for (std::size_t i = 0; i < m_Sidecar.m_Frames.size() && i < m_Sidecar.m_FrameTitles.size(); ++i)
		{
			m_Sidecar.m_Frames[i].m_Title = m_Sidecar.m_FrameTitles[i].c_str();
		}
	}

	// The sidecar row of `socket` with the graph's own type id, so the canvas judges links with the table the graph uses.
	ui::SocketRow GraphDocument::ViewSocketRow(graph::SocketHandle socket) const
	{
		ui::SocketRow row = m_Sidecar.m_Sockets[socket.m_Index];
		graph::SocketRecord record;
		if (graph::GetSocket(m_Graph, socket, &record) == graph::Error::NONE)
		{
			row.m_TypeId = record.m_Type;
		}
		return row;
	}

	void GraphDocument::EnsureView() const
	{
		if (m_BuiltRevision == m_Revision)
		{
			return;
		}
		m_BuiltRevision = m_Revision;
		m_ViewNodes.clear();
		m_ViewSockets.clear();
		m_ViewLinks.clear();
		m_NodeHandles.clear();
		m_SocketHandles.clear();
		m_LinkHandles.clear();
		m_ViewNodeTypes.clear();
		const u32 typeCount = m_Graph.m_TypeRules.m_TypeCount;
		m_ViewTypeCompatibility.assign(static_cast<size_t>(typeCount) * typeCount, 0);
		for (u32 from = 0; from < typeCount; ++from)
		{
			for (u32 to = 0; to < typeCount; ++to)
			{
				const bool isAllowed = graph::CanConnectTypes
				(
					m_Graph.m_TypeRules,
					static_cast<graph::SocketTypeId>(from),
					static_cast<graph::SocketTypeId>(to)
				);
				m_ViewTypeCompatibility[static_cast<size_t>(from) * typeCount + to] = isAllowed ? 1 : 0;
			}
		}
		graph::ListNodes(m_Graph, m_NodeHandles);
		std::vector<u32> socketToView(m_Graph.m_Sockets.m_Pool.m_Slots.m_Capacity, ui::INVALID_INDEX);
		for (graph::NodeHandle handle : m_NodeHandles)
		{
			ui::NodeRow row = m_Sidecar.m_Nodes[handle.m_Index];
			row.m_FirstSocket = static_cast<u32>(m_ViewSockets.size());
			for (u32 s = 0; s < row.m_OutputCount; ++s)
			{
				const graph::SocketHandle socket = graph::FindSocket(m_Graph, handle, graph::Direction::OUTPUT, s);
				socketToView[socket.m_Index] = static_cast<u32>(m_ViewSockets.size());
				m_ViewSockets.push_back(ViewSocketRow(socket));
				m_SocketHandles.push_back(socket);
			}
			for (u32 s = 0; s < row.m_InputCount; ++s)
			{
				const graph::SocketHandle socket = graph::FindSocket(m_Graph, handle, graph::Direction::INPUT, s);
				socketToView[socket.m_Index] = static_cast<u32>(m_ViewSockets.size());
				m_ViewSockets.push_back(ViewSocketRow(socket));
				m_SocketHandles.push_back(socket);
			}
			DecorateViewNode(static_cast<u32>(m_ViewNodes.size()), handle, row);
			m_ViewNodes.push_back(row);
			m_ViewNodeTypes.push_back(m_Sidecar.m_NodeTypes[handle.m_Index]);
		}
		std::vector<graph::LinkHandle> links;
		graph::ListLinks(m_Graph, links);
		for (graph::LinkHandle handle : links)
		{
			graph::LinkRecord record;
			if (graph::GetLink(m_Graph, handle, &record) == graph::Error::NONE)
			{
				m_ViewLinks.push_back({ socketToView[record.m_FromSocket.m_Index],
										socketToView[record.m_ToSocket.m_Index] });
				m_LinkHandles.push_back(handle);
			}
		}
	}

	ui::GraphView GraphDocument::View() const
	{
		EnsureView();
		return
		{ std::span<const ui::NodeRow>(m_ViewNodes),    std::span<const ui::SocketRow>(m_ViewSockets),
				 std::span<const ui::LinkRow>(m_ViewLinks),    std::span<const ui::FrameRow>(m_Sidecar.m_Frames),
				 std::span<const u8>(m_ViewTypeCompatibility), m_Graph.m_TypeRules.m_TypeCount, m_Revision };
	}

	u32 GraphDocument::NodeTypeIndex(u32 node) const
	{
		EnsureView();
		return node < m_ViewNodeTypes.size() ? m_ViewNodeTypes[node] : ui::INVALID_INDEX;
	}

	graph::NodeHandle GraphDocument::NodeAt(u32 viewIndex) const
	{
		EnsureView();
		return viewIndex < m_NodeHandles.size() ? m_NodeHandles[viewIndex] : graph::NodeHandle{};
	}

	// ---- Undo: the document's own domain ------------------------------------------------------------------------------

	namespace
	{
		const char* const GRAPH_DOCUMENT_OP_NAMES[] = { "NODE_ROW", "SOCKET_ROW", "NODE_SETTINGS", "FRAMES" };

		// FRAMES payload: u32 count, then per frame the FrameRow (title pointer cleared), then per frame u32 length + the title.
		std::vector<u8> EncodeFrames(const std::vector<ui::FrameRow>& frames, const std::vector<std::string>& titles)
		{
			std::vector<u8> bytes;
			auto append = [&bytes](const void* data, std::size_t size)
			{
				const u8* const begin = static_cast<const u8*>(data);
				bytes.insert(bytes.end(), begin, begin + size);
			};
			const u32 count = static_cast<u32>(frames.size());
			append(&count, sizeof(count));
			for (ui::FrameRow frame : frames)
			{
				frame.m_Title = nullptr; // points into the document's strings: never stored
				append(&frame, sizeof(frame));
			}
			for (u32 i = 0; i < count; ++i)
			{
				const std::string& title = i < titles.size() ? titles[i] : std::string();
				const u32 length = static_cast<u32>(title.size());
				append(&length, sizeof(length));
				append(title.data(), length);
			}
			return bytes;
		}

		bool DecodeFrames(
			std::span<const u8> bytes,
			std::vector<ui::FrameRow>& frames,
			std::vector<std::string>& titles
		)
		{
			std::size_t at = 0;
			auto read = [&](void* data, std::size_t size)
			{
				if (size > bytes.size() - at)
				{
					return false;
				}
				std::memcpy(data, bytes.data() + at, size);
				at += size;
				return true;
			};
			u32 count = 0;
			if (!read(&count, sizeof(count)))
			{
				return false;
			}

			// Every frame takes a row and a title length at least, so a larger count cannot be true.
			if (count > (bytes.size() - at) / (sizeof(ui::FrameRow) + sizeof(u32)))
			{
				return false;
			}
			std::vector<ui::FrameRow> decodedFrames(count);
			std::vector<std::string> decodedTitles(count);
			for (ui::FrameRow& frame : decodedFrames)
			{
				if (!read(&frame, sizeof(frame)))
				{
					return false;
				}
			}

			for (std::string& title : decodedTitles)
			{
				u32 length = 0;
				if (!read(&length, sizeof(length)) || length > bytes.size() - at)
				{
					return false;
				}
				title.assign(reinterpret_cast<const char*>(bytes.data() + at), length);
				at += length;
			}
			frames = std::move(decodedFrames);
			titles = std::move(decodedTitles);
			return true;
		}
	} // namespace

	const undo::ChangeDomain GRAPH_DOCUMENT_CHANGES =
	{
		.m_Name = "graph document",
		.m_OpNames = GRAPH_DOCUMENT_OP_NAMES,
		.m_OpCount = static_cast<u32>(GraphDocumentOp::COUNT),
		.m_Apply = &GraphDocument::ApplyDocumentChange,
	};

	undo::UndoError GraphDocument::ApplyDocumentChange(
		void* context,
		const undo::UndoHistory& history,
		const undo::UndoChange& change,
		undo::ApplyDirection direction
	)
	{
		GraphDocument& document = *static_cast<GraphDocument*>(context);
		Sidecar& sidecar = document.m_Sidecar;
		switch (static_cast<GraphDocumentOp>(change.m_Op))
		{
		case GraphDocumentOp::NODE_ROW:
			return change.m_TargetIndex < sidecar.m_Nodes.size()
				? undo::ApplyRowChange(sidecar.m_Nodes[change.m_TargetIndex], history, change, direction)
				: undo::UndoError::APPLY_FAILED;
		case GraphDocumentOp::SOCKET_ROW:
			return change.m_TargetIndex < sidecar.m_Sockets.size()
				? undo::ApplyRowChange(sidecar.m_Sockets[change.m_TargetIndex], history, change, direction)
				: undo::UndoError::APPLY_FAILED;
		case GraphDocumentOp::NODE_SETTINGS:
		{
			// The settings are a reflected view of the node row: read it, patch the field, write it back.
			if (change.m_TargetIndex >= sidecar.m_Nodes.size())
			{
				return undo::UndoError::APPLY_FAILED;
			}
			ui::NodeRow& row = sidecar.m_Nodes[change.m_TargetIndex];
			NodeSettings settings = ReadStoredNodeSettings(row);
			const undo::PatchTarget target =
			{
				.m_Object = &settings,
				.m_Size = sizeof(NodeSettings),
			};
			const undo::UndoError error = undo::ApplyFieldChange(target, history, change, direction);
			if (error == undo::UndoError::NONE)
			{
				WriteNodeSettings(row, settings);
			}
			return error;
		}
		case GraphDocumentOp::FRAMES:
			return DecodeFrames(undo::BytesToWrite(history, change, direction), sidecar.m_Frames, sidecar.m_FrameTitles)
				? undo::UndoError::NONE
				: undo::UndoError::APPLY_FAILED;
		case GraphDocumentOp::COUNT:
			break;
		}
		return undo::UndoError::APPLY_FAILED;
	}

	void GraphDocument::ResetGraphHistory()
	{
		graph::ClearHistory(m_Graph);
		undo::MarkSaved(m_Graph.m_History);
		BumpRevision();
	}

	bool GraphDocument::FinishNavigation(undo::UndoError error)
	{
		RebindFrameTitles();
		BumpRevision();
		return error == undo::UndoError::NONE;
	}

	void GraphDocument::RecordNodeRow(u32 slot, const ui::NodeRow& before)
	{
		char path[undo::PATH_CAPACITY];
		std::snprintf(path, sizeof(path), "node %u", slot);
		undo::RecordRowDiff
		(
			m_Graph.m_History,
			&GRAPH_DOCUMENT_CHANGES,
			static_cast<u16>(GraphDocumentOp::NODE_ROW),
			slot,
			path,
			before,
			m_Sidecar.m_Nodes[slot]
		);
	}

	void GraphDocument::RecordSocketRow(u32 slot, const ui::SocketRow& before)
	{
		char path[undo::PATH_CAPACITY];
		std::snprintf(path, sizeof(path), "socket %u", slot);
		undo::RecordRowDiff
		(
			m_Graph.m_History,
			&GRAPH_DOCUMENT_CHANGES,
			static_cast<u16>(GraphDocumentOp::SOCKET_ROW),
			slot,
			path,
			before,
			m_Sidecar.m_Sockets[slot]
		);
	}

	void GraphDocument::RecordFrames(
		const std::vector<ui::FrameRow>& beforeFrames,
		const std::vector<std::string>& beforeTitles
	)
	{
		const std::vector<u8> before = EncodeFrames(beforeFrames, beforeTitles);
		const std::vector<u8> after = EncodeFrames(m_Sidecar.m_Frames, m_Sidecar.m_FrameTitles);
		if (before == after)
		{
			return;
		}
		undo::ChangeDesc desc;
		desc.m_Domain = &GRAPH_DOCUMENT_CHANGES;
		desc.m_Op = static_cast<u16>(GraphDocumentOp::FRAMES);
		desc.m_Path = "frames";
		undo::RecordChange(m_Graph.m_History, desc, before, after);
	}

	// ---- Edits -----------------------------------------------------------------------------------------------------------
	// Each edit is one undo step: BeginStep, the graph edits (they join the open step), the sidecar records, EndStep.

	u32 GraphDocument::AddNode(u32 kindIndex, ui::Vec2 pos)
	{
		if (kindIndex >= m_Types->size())
		{
			return ui::
				INVALID_INDEX; // an unknown kind name gives an invalid kind index: refuse it, do not read past the table
		}
		const NodeRows rows = BuildNodeRows((*m_Types)[kindIndex], pos);
		undo::BeginStep(m_Graph.m_History, "Add node");
		const u32 slot = CreateNodeFromRows(rows, kindIndex);
		EndEditStep();
		BumpRevision();
		return FindViewNode(slot);
	}

	u32 GraphDocument::CreateNodeFromRows(const NodeRows& rows, u32 typeIndex)
	{
		if (typeIndex >= m_Types->size())
		{
			return CreateNode(rows.m_Node, ui::INVALID_INDEX, rows.m_Outputs, rows.m_Inputs);
		}

		auto toTypes = [](const std::vector<SocketDeclaration>& declarations)
		{
			std::vector<graph::SocketTypeId> ids;
			for (const SocketDeclaration& declaration : declarations)
			{
				ids.push_back
				(
					declaration.m_TypeId != 0xff ? declaration.m_TypeId
												 : static_cast<graph::SocketTypeId>(declaration.m_Type)
				);
			}
			return ids;
		};
		const NodeType& nodeType = (*m_Types)[typeIndex];
		const std::vector<graph::SocketTypeId> outputTypes = toTypes(nodeType.m_Outputs);
		const std::vector<graph::SocketTypeId> inputTypes = toTypes(nodeType.m_Inputs);
		return CreateNode(rows.m_Node, typeIndex, rows.m_Outputs, rows.m_Inputs, &outputTypes, &inputTypes);
	}

	u32 GraphDocument::FindViewNode(u32 slot) const
	{
		EnsureView();
		for (u32 i = 0; i < m_NodeHandles.size(); ++i)
		{
			if (m_NodeHandles[i].m_Index == slot)
			{
				return i;
			}
		}
		return ui::INVALID_INDEX;
	}

	InsertionResult GraphDocument::InsertNodes(const NodeInsertion& insertion, const char* undoLabel)
	{
		InsertionResult result;
		if (insertion.m_Nodes.empty() || !CanInsertNodes(*this, insertion))
		{
			return result;
		}

		const std::vector<NodeRows> rows = BuildInsertedRows(*m_Types, insertion);
		undo::BeginStep(m_Graph.m_History, undoLabel);
		std::vector<u32> slots;
		for (u32 node = 0; node < insertion.m_Nodes.size(); ++node)
		{
			const InsertedNode& inserted = insertion.m_Nodes[node];
			const u32 slot = CreateNodeFromRows
			(
				rows[node],
				inserted.m_IsReroute ? ui::INVALID_INDEX : inserted.m_NodeTypeIndex
			);
			if (slot == ui::INVALID_INDEX)
			{
				CancelEditStep(); // the graph is full: no part of the insertion stays
				BumpRevision();
				return result;
			}
			slots.push_back(slot);
		}

		BumpRevision(); // the links below name the sockets of the new nodes through the view
		for (u32 slot : slots)
		{
			result.m_Nodes.push_back(FindViewNode(slot));
		}

		for (const InsertedLink& link : insertion.m_Links)
		{
			bool isAdded = false;
			if (link.m_FromNode < result.m_Nodes.size() && link.m_ToNode < result.m_Nodes.size())
			{
				const ui::NodeRow& from = m_ViewNodes[result.m_Nodes[link.m_FromNode]];
				const ui::NodeRow& to = m_ViewNodes[result.m_Nodes[link.m_ToNode]];
				if (link.m_FromOutput < from.m_OutputCount && link.m_ToInput < to.m_InputCount)
				{
					const graph::SocketHandle output = m_SocketHandles[from.m_FirstSocket + link.m_FromOutput];
					const graph::SocketHandle input =
						m_SocketHandles[to.m_FirstSocket + to.m_OutputCount + link.m_ToInput];
					isAdded = graph::AddLink(m_Graph, output, input, nullptr) == graph::Error::NONE;
				}
			}

			if (!isAdded)
			{
				++result.m_RefusedLinkCount;
			}
		}

		EndEditStep();
		BumpRevision();
		return result;
	}

	u32 GraphDocument::AddLinkedNode(u32 kindIndex, ui::Vec2 pos, u32 fromSocket)
	{
		EnsureView();
		if (kindIndex >= m_Types->size() || fromSocket >= m_SocketHandles.size())
		{
			return AddNode(kindIndex, pos);
		}

		// Adding the node rebuilds the view: the dragged socket is found again by its handle.
		const graph::SocketHandle dragged = m_SocketHandles[fromSocket];
		undo::BeginStep(m_Graph.m_History, "Add node"); // the steps of AddNode and Connect join this one
		const u32 node = AddNode(kindIndex, pos);
		const ui::GraphView view = View();
		u32 draggedSocket = ui::INVALID_INDEX;

		for (u32 socket = 0; socket < m_SocketHandles.size(); ++socket)
		{
			if (m_SocketHandles[socket] == dragged)
			{
				draggedSocket = socket;
			}
		}

		ui::LinkRow link;
		const bool isRefused =
			FindLinkToNode(view, node, draggedSocket, link) && !Connect(link.m_FromSocket, link.m_ToSocket);
		if (isRefused && !undo::IsStepOpen(m_Graph.m_History))
		{
			// A refused link cancels the whole open step, the node with it: add the node alone.
			return AddNode(kindIndex, pos);
		}

		// A step that could not be cancelled is still open and holds the node: it is closed like any other.
		EndEditStep();
		return node;
	}

	u32 GraphDocument::AddReroute(ui::Vec2 pos, ui::SocketType type)
	{
		undo::BeginStep(m_Graph.m_History, "Add reroute");
		const u32 slot = CreateNodeFromRows(BuildRerouteRows(pos, type), ui::INVALID_INDEX);
		EndEditStep();
		BumpRevision();
		return FindViewNode(slot);
	}

	void GraphDocument::MoveSelection(std::span<const u32> nodes, std::span<const u32> frames, ui::Vec2 delta)
	{
		if (nodes.empty() && frames.empty())
		{
			return;
		}
		undo::BeginStep(m_Graph.m_History, "Move");
		for (u32 node : nodes)
		{
			const graph::NodeHandle handle = NodeAt(node);
			if (handle.m_Generation != 0)
			{
				const ui::NodeRow before = m_Sidecar.m_Nodes[handle.m_Index];
				m_Sidecar.m_Nodes[handle.m_Index].m_Position = before.m_Position + delta;
				RecordNodeRow(handle.m_Index, before);
			}
		}
		if (!frames.empty())
		{
			const std::vector<ui::FrameRow> beforeFrames = m_Sidecar.m_Frames;
			const std::vector<std::string> beforeTitles = m_Sidecar.m_FrameTitles;
			for (u32 f : frames)
			{
				m_Sidecar.m_Frames[f].m_Position = m_Sidecar.m_Frames[f].m_Position + delta;
			}
			RecordFrames(beforeFrames, beforeTitles);
		}
		EndEditStep();
		BumpRevision();
	}

	bool GraphDocument::InsertNodeInLink(const ui::LinkInsert& insert, ui::Vec2 delta)
	{
		EnsureView();
		const graph::NodeHandle node = NodeAt(insert.m_Node);
		if (node.m_Generation == 0 || insert.m_Link >= m_ViewLinks.size() ||
			insert.m_InputSocket >= m_SocketHandles.size() || insert.m_OutputSocket >= m_SocketHandles.size())
		{
			return false;
		}

		const ui::LinkRow replaced = m_ViewLinks[insert.m_Link];
		const graph::SocketHandle from = m_SocketHandles[replaced.m_FromSocket];
		const graph::SocketHandle to = m_SocketHandles[replaced.m_ToSocket];
		const graph::SocketHandle input = m_SocketHandles[insert.m_InputSocket];
		const graph::SocketHandle output = m_SocketHandles[insert.m_OutputSocket];

		undo::BeginStep(m_Graph.m_History, "Insert node");
		const ui::NodeRow before = m_Sidecar.m_Nodes[node.m_Index];
		m_Sidecar.m_Nodes[node.m_Index].m_Position = before.m_Position + delta;
		RecordNodeRow(node.m_Index, before);
		graph::RemoveLink(m_Graph, m_LinkHandles[insert.m_Link]);
		graph::Error error = graph::AddLink(m_Graph, from, input, nullptr);
		if (error == graph::Error::NONE)
		{
			error = graph::AddLink(m_Graph, output, to, nullptr);
		}

		if (error != graph::Error::NONE)
		{
			CancelEditStep(); // the node and the link are back where they were
			BumpRevision();
			return false;
		}

		EndEditStep();
		BumpRevision();
		return true;
	}

	bool GraphDocument::Connect(u32 outputSocket, u32 inputSocket)
	{
		return ConnectReplacing(outputSocket, inputSocket, ui::INVALID_INDEX, "Connect");
	}

	bool GraphDocument::MoveLink(u32 link, u32 outputSocket, u32 inputSocket)
	{
		EnsureView();
		if (link >= m_LinkHandles.size())
		{
			return false;
		}
		return ConnectReplacing(outputSocket, inputSocket, link, "Move link");
	}

	bool GraphDocument::ConnectReplacing(u32 outputSocket, u32 inputSocket, u32 movedLink, const char* label)
	{
		EnsureView();
		if (outputSocket >= m_SocketHandles.size() || inputSocket >= m_SocketHandles.size())
		{
			return false;
		}
		const graph::SocketHandle from = m_SocketHandles[outputSocket];
		const graph::SocketHandle to = m_SocketHandles[inputSocket];
		u32 replacedLink = ui::INVALID_INDEX;
		for (u32 l = 0; l < m_ViewLinks.size(); ++l)
		{
			if (m_ViewLinks[l].m_ToSocket == inputSocket && l != movedLink)
			{
				replacedLink = l;
			}
		}
		undo::BeginStep(m_Graph.m_History, label);
		if (movedLink != ui::INVALID_INDEX)
		{
			graph::RemoveLink(m_Graph, m_LinkHandles[movedLink]);
		}
		if (replacedLink != ui::INVALID_INDEX)
		{
			graph::RemoveLink(m_Graph, m_LinkHandles[replacedLink]);
		}
		const graph::Error error = graph::AddLink(m_Graph, from, to, nullptr);
		if (error != graph::Error::NONE)
		{
			CancelEditStep(); // the moved and the replaced link are back
			BumpRevision();
			return false;
		}
		EndEditStep();
		BumpRevision();
		return true;
	}

	void GraphDocument::DisconnectLinks(std::span<const u32> links)
	{
		EnsureView();
		std::vector<graph::LinkHandle> removedLinks;
		for (u32 link : links)
		{
			if (link < m_LinkHandles.size())
			{
				removedLinks.push_back(m_LinkHandles[link]);
			}
		}

		if (removedLinks.empty())
		{
			return;
		}

		undo::BeginStep(m_Graph.m_History, "Disconnect");
		for (graph::LinkHandle handle : removedLinks)
		{
			graph::RemoveLink(m_Graph, handle); // a handle named twice is stale the second time: nothing happens
		}

		EndEditStep();
		BumpRevision();
	}

	void GraphDocument::RemoveSelection(std::span<const u8> nodes, std::span<const u8> frames, const char* undoLabel)
	{
		EnsureView();
		std::vector<graph::NodeHandle> removedNodes;
		for (u32 i = 0; i < m_NodeHandles.size() && i < nodes.size(); ++i)
		{
			if (nodes[i])
			{
				removedNodes.push_back(m_NodeHandles[i]);
			}
		}
		const bool hasSelectedFrame = std::any_of
		(
			frames.begin(),
			frames.end(),
			[](u8 v)
			{
				return v != 0;
			}
		);
		if (removedNodes.empty() && !hasSelectedFrame)
		{
			return;
		}
		undo::BeginStep(m_Graph.m_History, undoLabel);
		for (graph::NodeHandle handle : removedNodes)
		{
			graph::RemoveNode(m_Graph, handle);
		}
		if (hasSelectedFrame)
		{
			const std::vector<ui::FrameRow> beforeFrames = m_Sidecar.m_Frames;
			const std::vector<std::string> beforeTitles = m_Sidecar.m_FrameTitles;
			std::vector<ui::FrameRow> keptFrames;
			std::vector<std::string> keptFrameTitles;
			for (u32 f = 0; f < m_Sidecar.m_Frames.size(); ++f)
			{
				if (f < frames.size() && frames[f])
				{
					continue;
				}
				keptFrames.push_back(m_Sidecar.m_Frames[f]);
				keptFrameTitles.push_back(m_Sidecar.m_FrameTitles[f]);
			}
			m_Sidecar.m_Frames = std::move(keptFrames);
			m_Sidecar.m_FrameTitles = std::move(keptFrameTitles);
			RebindFrameTitles();
			RecordFrames(beforeFrames, beforeTitles);
		}
		EndEditStep();
		BumpRevision();
	}

	void GraphDocument::DeleteAndReconnect(std::span<const u8> nodes)
	{
		EnsureView();
		const std::vector<ui::LinkRow> reconnections = PlanReconnections(View(), nodes);
		std::vector<graph::NodeHandle> removedNodes;
		for (u32 node = 0; node < m_NodeHandles.size() && node < nodes.size(); ++node)
		{
			if (nodes[node])
			{
				removedNodes.push_back(m_NodeHandles[node]);
			}
		}

		if (removedNodes.empty())
		{
			return;
		}

		undo::BeginStep(m_Graph.m_History, DELETE_AND_RECONNECT_STEP_LABEL);
		// Removing the nodes takes their links along, which frees the inputs that the new links go into.
		for (graph::NodeHandle handle : removedNodes)
		{
			graph::RemoveNode(m_Graph, handle);
		}

		// The view is rebuilt only after BumpRevision, so its socket indices still name the sockets of the plan.
		for (const ui::LinkRow& link : reconnections)
		{
			graph::AddLink(m_Graph, m_SocketHandles[link.m_FromSocket], m_SocketHandles[link.m_ToSocket], nullptr);
		}

		EndEditStep();
		BumpRevision();
	}

	void GraphDocument::ToggleFlag(std::span<const u8> nodes, u32 flag)
	{
		EnsureView();
		undo::BeginStep(m_Graph.m_History, flag == ui::NODE_BYPASSED ? "Bypass" : "Toggle");
		for (u32 i = 0; i < m_NodeHandles.size() && i < nodes.size(); ++i)
		{
			if (nodes[i])
			{
				const u32 slot = m_NodeHandles[i].m_Index;
				const ui::NodeRow before = m_Sidecar.m_Nodes[slot];
				m_Sidecar.m_Nodes[slot].m_Flags ^= flag;
				RecordNodeRow(slot, before);
			}
		}
		EndEditStep();
		BumpRevision();
	}

	void GraphDocument::SetActiveNode(u32 node)
	{
		EnsureView();
		const graph::NodeHandle target = NodeAt(node);
		undo::BeginStep(m_Graph.m_History, "Set active");
		for (graph::NodeHandle handle : m_NodeHandles)
		{
			const ui::NodeRow before = m_Sidecar.m_Nodes[handle.m_Index];
			if (handle == target)
			{
				m_Sidecar.m_Nodes[handle.m_Index].m_Flags |= ui::NODE_ACTIVE;
			}
			else
			{
				m_Sidecar.m_Nodes[handle.m_Index].m_Flags &= ~ui::NODE_ACTIVE;
			}
			RecordNodeRow(handle.m_Index, before);
		}
		EndEditStep();
		BumpRevision();
	}

	void GraphDocument::SetNodeWidth(u32 node, f32 width)
	{
		const graph::NodeHandle handle = NodeAt(node);
		if (handle.m_Generation == 0 || m_Sidecar.m_Nodes[handle.m_Index].m_Width == width)
		{
			return;
		}
		const u64 dragKey = COALESCE_NODE_WIDTH | handle.m_Index; // one undo step per drag of the width
		undo::BeginStep(m_Graph.m_History, "Resize", dragKey);
		const ui::NodeRow before = m_Sidecar.m_Nodes[handle.m_Index];
		m_Sidecar.m_Nodes[handle.m_Index].m_Width = width;
		RecordNodeRow(handle.m_Index, before);
		EndEditStep();
		BumpRevision();
	}

	void GraphDocument::EditNodeFields(u32 node, std::span<const u8> selection, std::span<const ui::FieldEdit> edits)
	{
		EnsureView();
		if (NodeAt(node).m_Generation == 0 || edits.empty())
		{
			return;
		}
		// The plan works on view indices over the sidecar rows by slot, so translate through the handles.
		std::vector<u32> liveSlots;
		std::vector<u32> selectedSlots;
		for (u32 i = 0; i < m_NodeHandles.size(); ++i)
		{
			liveSlots.push_back(m_NodeHandles[i].m_Index);
			if (i < selection.size() && selection[i])
			{
				selectedSlots.push_back(m_NodeHandles[i].m_Index);
			}
		}
		const NodeFieldChanges changes =
			PlanNodeFieldChanges(m_Sidecar.m_Nodes, liveSlots, NodeAt(node).m_Index, selectedSlots, edits);
		if (changes.m_Changes.empty())
		{
			return;
		}
		ApplyNodeFieldChanges(m_Sidecar.m_Nodes, changes, true);
		// One change per field of each node it reached; one drag of a field (same coalesce key) stays one undo step.
		undo::BeginStep(m_Graph.m_History, changes.m_Label.c_str(), changes.m_CoalesceKey);
		for (const NodeFieldChange& change : changes.m_Changes)
		{
			char path[undo::PATH_CAPACITY];
			std::snprintf(path, sizeof(path), "node %u settings +%u", change.m_Node, change.m_Offset);
			undo::ChangeDesc desc;
			desc.m_Domain = &GRAPH_DOCUMENT_CHANGES;
			desc.m_Op = static_cast<u16>(GraphDocumentOp::NODE_SETTINGS);
			desc.m_TargetIndex = change.m_Node;
			desc.m_Offset = change.m_Offset;
			desc.m_Path = path;
			const u8* const bytes = changes.m_Bytes.data() + change.m_ByteBegin;
			undo::RecordChange
			(
				m_Graph.m_History,
				desc,
				{ bytes, change.m_Size },
				{ bytes + change.m_Size, change.m_Size }
			);
		}
		EndEditStep();
		BumpRevision();
	}

	void GraphDocument::SetSocketComponent(u32 socket, u32 component, f32 value)
	{
		EnsureView();
		if (socket >= m_SocketHandles.size())
		{
			return;
		}
		const u32 slot = m_SocketHandles[socket].m_Index;
		const ui::SocketRow before = m_Sidecar.m_Sockets[slot];
		if (component >= ui::ComponentCountOf(before) || !std::isfinite(value) ||
			ui::SocketComponent(before, component) == value)
		{
			return;
		}
		undo::BeginStep
		(
			m_Graph.m_History,
			"Edit value",
			COALESCE_SOCKET_VALUE | (slot * ui::MAX_VECTOR_COMPONENTS + component)
		); // one undo step per drag of a field
		ui::SetRowComponent(m_Sidecar.m_Sockets[slot], component, value);
		RecordSocketRow(slot, before);
		EndEditStep();
		BumpRevision();
	}

	void GraphDocument::SetSocketColor(u32 socket, const ui::ColorRgba& color)
	{
		EnsureView();
		if (socket >= m_SocketHandles.size() || m_Sidecar.m_Sockets[m_SocketHandles[socket].m_Index].m_Color == color)
		{
			return;
		}
		const u32 slot = m_SocketHandles[socket].m_Index;
		// One undo step per drag in the colour picker.
		undo::BeginStep(m_Graph.m_History, "Edit colour", COALESCE_SOCKET_COLOR | slot);
		const ui::SocketRow before = m_Sidecar.m_Sockets[slot];
		m_Sidecar.m_Sockets[slot].m_Color = color;
		RecordSocketRow(slot, before);
		EndEditStep();
		BumpRevision();
	}

	void GraphDocument::WrapInFrame(std::span<const u8> nodes, const char* title)
	{
		const ui::GraphView view = View();
		const std::vector<u8> isSocketLinked = ui::FindLinkedSockets(view);
		bool have = false;
		ui::Rect box{};
		for (u32 i = 0; i < m_ViewNodes.size() && i < nodes.size(); ++i)
		{
			if (!nodes[i])
			{
				continue;
			}
			const ui::NodeRow& node = m_ViewNodes[i];
			const f32 w = node.m_Width > 0.0f ? node.m_Width : ui::NODE_WIDTH;
			const f32 h = ui::NodeCardHeight(view, node, isSocketLinked);
			const ui::Rect r = ui::MakeRect(node.m_Position, { w, h });
			box = have ? ui::RectUnion(box, r) : r;
			have = true;
		}
		if (!have)
		{
			return;
		}
		const std::vector<ui::FrameRow> beforeFrames = m_Sidecar.m_Frames;
		const std::vector<std::string> beforeTitles = m_Sidecar.m_FrameTitles;
		box = ui::ExpandRect(box, FRAME_PADDING);
		box.min.y -= ui::FRAME_HEADER_HEIGHT;
		m_Sidecar.m_FrameTitles.emplace_back(title);
		ui::FrameRow frame;
		frame.m_Position = box.min;
		frame.m_Size = ui::RectSize(box);
		frame.m_NestingDepth = static_cast<u8>(m_Sidecar.m_Frames.size() % 3);
		m_Sidecar.m_Frames.push_back(frame);
		RebindFrameTitles();
		undo::BeginStep(m_Graph.m_History, "Frame");
		RecordFrames(beforeFrames, beforeTitles);
		EndEditStep();
		BumpRevision();
	}

	void GraphDocument::ResetSocketsToDefault(std::span<const u32> sockets)
	{
		const ui::GraphView view = View(); // stays valid below: the view is rebuilt only after BumpRevision
		std::vector<u32> changedSockets;
		for (u32 socket : sockets)
		{
			if (CanResetSocket(*this, view, socket))
			{
				changedSockets.push_back(socket);
			}
		}
		if (changedSockets.empty())
		{
			return;
		}
		undo::BeginStep(m_Graph.m_History, "Reset to default");
		for (u32 socket : changedSockets)
		{
			const SocketDeclaration& declaration = *FindInputDefault(*this, view, socket);
			const u32 slot = m_SocketHandles[socket].m_Index;
			const ui::SocketRow before = m_Sidecar.m_Sockets[slot];
			ApplyDefaultValue(declaration, m_Sidecar.m_Sockets[slot]);
			RecordSocketRow(slot, before);
		}
		EndEditStep();
		BumpRevision();
	}

	void GraphDocument::ResetSocketComponent(u32 socket, u32 component)
	{
		const ui::GraphView view = View();
		if (!CanResetSocketComponent(*this, view, socket, component))
		{
			return;
		}
		const SocketDeclaration& declaration = *FindInputDefault(*this, view, socket);
		const u32 slot = m_SocketHandles[socket].m_Index;
		const ui::SocketRow before = m_Sidecar.m_Sockets[slot];
		undo::BeginStep(m_Graph.m_History, "Reset to default");
		ApplyDefaultComponent(declaration, component, m_Sidecar.m_Sockets[slot]);
		RecordSocketRow(slot, before);
		EndEditStep();
		BumpRevision();
	}

	// ---- Navigation ------------------------------------------------------------------------------------------------------

	bool GraphDocument::Undo()
	{
		if (!undo::CanUndo(m_Graph.m_History))
		{
			return false;
		}
		return FinishNavigation(undo::Undo(m_Graph.m_History, MakeBindings()));
	}

	bool GraphDocument::Redo()
	{
		if (!undo::CanRedo(m_Graph.m_History))
		{
			return false;
		}
		return FinishNavigation(undo::Redo(m_Graph.m_History, MakeBindings()));
	}

	bool GraphDocument::JumpToStep(u32 step)
	{
		return FinishNavigation(undo::JumpToStep(m_Graph.m_History, MakeBindings(), step));
	}

	void GraphDocument::EndCoalescing()
	{
		// No revision bump: dropping the step leaves the data as it is.
		undo::DropUnchangedStep(m_Graph.m_History, MakeBindings());
		undo::EndCoalescing(m_Graph.m_History);
	}

	NodeSettings GraphDocument::StoredNodeSettings(u32 node) const
	{
		const graph::NodeHandle handle = NodeAt(node);
		return handle.m_Generation == 0 ? NodeSettings{} : ReadNodeSettings(m_Sidecar.m_Nodes[handle.m_Index]);
	}

	NodeSettings GraphDocument::StoredNodeSettingsOfSlot(u32 slot) const
	{
		return slot < m_Sidecar.m_Nodes.size() ? ReadStoredNodeSettings(m_Sidecar.m_Nodes[slot]) : NodeSettings{};
	}

	void GraphDocument::AddStoredFrame(const ui::FrameRow& frame, const std::string& title)
	{
		m_Sidecar.m_FrameTitles.push_back(title);
		m_Sidecar.m_Frames.push_back(frame);
		RebindFrameTitles();
		BumpRevision();
	}

	void GraphDocument::SetStoredNodeSettings(u32 node, const NodeSettings& settings)
	{
		const graph::NodeHandle handle = NodeAt(node);
		if (handle.m_Generation != 0)
		{
			WriteNodeSettings(m_Sidecar.m_Nodes[handle.m_Index], settings);
			BumpRevision();
		}
	}
} // namespace editor
