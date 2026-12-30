// Source/Editor/GraphDocument.cpp
// GraphDocument: engine::graph topology plus a UI sidecar, one undo tree for both.

#include "Editor/GraphDocument.h"

#include "Editor/MockNodeTypes.h"

namespace
{
	// Allows the conversions from socket type `from` to every other type it is compatible with.
	void AllowConversionsFrom(graph::TypeRules& rules, u32 from, u32 count)
	{
		for (u32 to = 0; to < count; ++to)
		{
			if (from == to)
			{
				continue;
			}

			const bool isCompatible =
				editor::AreMockSocketTypesCompatible(static_cast<ui::SocketType>(from), static_cast<ui::SocketType>(to));

			if (!isCompatible)
			{
				continue;
			}

			graph::AllowTypeConversion(rules, static_cast<graph::SocketTypeID>(from), static_cast<graph::SocketTypeID>(to));
		}
	}

	graph::TypeRules MakeTypeRules()
	{
		const u32 count = static_cast<u32>(ui::SocketType::COUNT);
		graph::TypeRules rules = graph::MakeTypeRules(count, true);

		for (u32 from = 0; from < count; ++from)
		{
			AllowConversionsFrom(rules, from, count);
		}

		return rules;
	}

	graph::Graph MakeGraph(const graph::TypeRules* rules, core::Allocator allocator)
	{
		graph::GraphDesc desc;
		desc.m_Allocator = allocator;
		desc.m_TypeRules = rules ? *rules : MakeTypeRules();

		return graph::CreateGraph(desc);
	}
}  // namespace

namespace editor
{
	GraphDocument::GraphDocument
	(
		const char* name,
		const std::vector<NodeType>* nodeTypes,
		const graph::TypeRules* rules,
		core::Allocator allocator
	)
		: m_Tables(name, nodeTypes ? nodeTypes : &MockNodeTypes(), MakeGraph(rules, allocator), allocator)
	{
		m_Tables.m_ViewDecorator = { .m_Decorate = &DecorateThroughDocument, .m_Context = this };
	}

	void GraphDocument::DecorateViewNode(u32, graph::NodeHandle, ui::NodeRow&) const {}

	GraphDocument::~GraphDocument() = default;

	GraphDocument::GraphDocument(const char* name, const MockGraphRows& source, core::Allocator allocator)
		: GraphDocument(name, nullptr, nullptr, allocator)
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

			const u32 slot = CreateNode(m_Tables, row, source.m_NodeTypes[i], outputs, inputs);
			graph::NodeHandle handle;
			handle.m_Index = slot;
			handle.m_Generation = core::GetSlotGeneration(m_Tables.m_Graph.m_Nodes.m_Pool.m_Slots, slot);

			for (u32 s = 0; s < row.m_OutputCount; ++s)
			{
				socketHandles[row.m_FirstSocket + s] = graph::FindSocket(m_Tables.m_Graph, handle, graph::Direction::OUTPUT, s);
			}

			for (u32 s = 0; s < row.m_InputCount; ++s)
			{
				socketHandles[row.m_FirstSocket + row.m_OutputCount + s] =
					graph::FindSocket(m_Tables.m_Graph, handle, graph::Direction::INPUT, s);
			}
		}

		for (const ui::LinkRow& link : source.m_Links)
		{
			const graph::Error error = graph::AddLinkUnchecked
			(
				m_Tables.m_Graph,
				socketHandles[link.m_FromSocket],
				socketHandles[link.m_ToSocket],
				nullptr
			);

			m_LoadIssueCount += error == graph::Error::NONE ? 0u : 1u;
		}

		// the loader path checks nothing: a doubled input or a type that does not fit shows up here, not later in an undo
		m_LoadIssueCount += graph::Validate(m_Tables.m_Graph, nullptr, 0);

		m_Tables.m_Sidecar.m_Frames.assign(source.m_Frames.begin(), source.m_Frames.end());
		m_Tables.m_Sidecar.m_FrameTitles = source.m_FrameTitles;
		RebindFrameTitles(m_Tables);
		ResetDocumentHistory(m_Tables);
	}

	void GraphDocument::DecorateThroughDocument(const void* context, u32 viewIndex, graph::NodeHandle node, ui::NodeRow& row)
	{
		static_cast<const GraphDocument*>(context)->DecorateViewNode(viewIndex, node, row);
	}

	ui::GraphView GraphDocument::View() const
	{
		return MakeGraphView(m_Tables);
	}

	u32 GraphDocument::NodeTypeIndex(u32 node) const
	{
		return editor::NodeTypeIndex(m_Tables, node);
	}

	u32 GraphDocument::AddNode(u32 nodeType, ui::Vec2 pos)
	{
		return editor::AddNode(m_Tables, nodeType, pos);
	}

	u32 GraphDocument::AddLinkedNode(u32 nodeType, ui::Vec2 pos, u32 fromSocket)
	{
		return editor::AddLinkedNode(m_Tables, nodeType, pos, fromSocket);
	}

	u32 GraphDocument::AddReroute(ui::Vec2 pos, ui::SocketType type)
	{
		return editor::AddReroute(m_Tables, pos, type);
	}

	InsertionResult GraphDocument::InsertNodes(const NodeInsertion& insertion, const char* undoLabel)
	{
		// CanInsertNodes asks the document, because CanAddReroute may be overridden.
		const bool canInsert = CanInsertNodes(*this, insertion);

		if (!canInsert)
		{
			return InsertionResult{};
		}

		const InsertionResult result = editor::InsertNodes(m_Tables, insertion, undoLabel);

		return result;
	}

	void GraphDocument::MoveSelection(std::span<const u32> nodes, std::span<const u32> frames, ui::Vec2 delta)
	{
		editor::MoveSelection(m_Tables, nodes, frames, delta);
	}

	bool GraphDocument::InsertNodeInLink(const ui::LinkInsert& insert, ui::Vec2 delta)
	{
		return editor::InsertNodeInLink(m_Tables, insert, delta);
	}

	bool GraphDocument::Connect(u32 outputSocket, u32 inputSocket)
	{
		return editor::Connect(m_Tables, outputSocket, inputSocket);
	}

	void GraphDocument::DisconnectLinks(std::span<const u32> links)
	{
		editor::DisconnectLinks(m_Tables, links);
	}

	bool GraphDocument::MoveLink(u32 link, u32 outputSocket, u32 inputSocket)
	{
		return editor::MoveLink(m_Tables, link, outputSocket, inputSocket);
	}

	void GraphDocument::RemoveSelection
	(
		const ui::SelectionBitset& nodes,
		const ui::SelectionBitset& frames,
		const char* undoLabel
	)
	{
		editor::RemoveSelection(m_Tables, nodes, frames, undoLabel);
	}

	void GraphDocument::DeleteAndReconnect(const ui::SelectionBitset& nodes)
	{
		editor::DeleteAndReconnect(m_Tables, nodes);
	}

	void GraphDocument::ToggleFlag(const ui::SelectionBitset& nodes, u32 flag)
	{
		editor::ToggleFlag(m_Tables, nodes, flag);
	}

	void GraphDocument::SetActiveNode(u32 node)
	{
		editor::SetActiveNode(m_Tables, node);
	}

	void GraphDocument::SetNodeWidth(u32 node, f32 width)
	{
		editor::SetNodeWidth(m_Tables, node, width);
	}

	void GraphDocument::EditNodeFields(u32 node, const ui::SelectionBitset& selection, std::span<const ui::FieldEdit> edits)
	{
		editor::EditNodeFields(m_Tables, node, selection, edits);
	}

	void GraphDocument::SetSocketComponent(u32 socket, u32 component, f32 value)
	{
		editor::SetSocketComponent(m_Tables, socket, component, value);
	}

	void GraphDocument::SetSocketColor(u32 socket, const ui::ColorRGBA& color)
	{
		editor::SetSocketColor(m_Tables, socket, color);
	}

	void GraphDocument::WrapInFrame(const ui::SelectionBitset& nodes, const char* title)
	{
		editor::WrapInFrame(m_Tables, nodes, title);
	}

	void GraphDocument::ResetSocketsToDefault(std::span<const u32> sockets)
	{
		// CanResetSocket and FindInputDefault ask the document, so the declarations are found here and passed to the edit.
		// The view stays valid below: it is rebuilt only after BumpRevision.
		const ui::GraphView view = View();

		std::vector<SocketDefault> defaults;
		FindResettableSockets(*this, view, sockets, defaults);
		std::vector<SocketReset> resets;
		resets.reserve(defaults.size());

		for (const SocketDefault& entry : defaults)
		{
			resets.push_back({ .m_Socket = entry.m_Socket, .m_Declaration = entry.m_Declaration });
		}

		editor::ResetSocketsToDefault(m_Tables, resets);
	}

	void GraphDocument::ResetSocketComponent(u32 socket, u32 component)
	{
		const ui::GraphView view = View();

		if (CanResetSocketComponent(*this, view, socket, component))
		{
			editor::ResetSocketComponent
			(
				m_Tables,
				{ .m_Socket = socket, .m_Declaration = FindInputDefault(*this, view, socket) },
				component
			);
		}
	}

	bool GraphDocument::Undo()
	{
		return editor::Undo(m_Tables);
	}

	bool GraphDocument::Redo()
	{
		return editor::Redo(m_Tables);
	}

	bool GraphDocument::JumpToStep(u32 step)
	{
		return editor::JumpToStep(m_Tables, step);
	}

	void GraphDocument::EndCoalescing()
	{
		editor::EndCoalescing(m_Tables);
	}

	NodeSettings GraphDocument::StoredNodeSettings(u32 node) const
	{
		return editor::StoredNodeSettings(m_Tables, node);
	}

	NodeSettings GraphDocument::StoredNodeSettingsOfSlot(u32 slot) const
	{
		return editor::StoredNodeSettingsOfSlot(m_Tables, slot);
	}

	void GraphDocument::AddStoredFrame(const ui::FrameRow& frame, const std::string& title)
	{
		editor::AddStoredFrame(m_Tables, frame, title);
	}

	void GraphDocument::SetStoredNodeSettings(u32 node, const NodeSettings& settings)
	{
		editor::SetStoredNodeSettings(m_Tables, node, settings);
	}
} // namespace editor
