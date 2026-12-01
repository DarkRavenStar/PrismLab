// Source/Editor/MockDocument.cpp
// MockDocument: edits on plain arrays; each edit records the changed rows of each table into the undo tree.
#include "Editor/MockDocument.h"

#include <algorithm>
#include <span>
#include <string>

#include "Ui/Canvas.h"
#include "Undo/UndoRows.h"

namespace
{
	using namespace editor;

	const char* const MOCK_DOCUMENT_OP_NAMES[] =
	{
		"NODES", "NODE_TYPES", "SOCKETS", "LINKS", "FRAMES", "FRAME_TITLES",
	};

// Every title followed by a zero byte.
	std::vector<u8> JoinTitles(const std::vector<std::string>& titles)
	{
		std::vector<u8> bytes;
		for (const std::string& title : titles)
		{
			bytes.insert(bytes.end(), title.begin(), title.end());
			bytes.push_back(0);
		}
		return bytes;
	}

	void SplitTitles(std::span<const u8> bytes, std::vector<std::string>& titles)
	{
		titles.clear();
		std::size_t begin = 0;
		for (std::size_t i = 0; i < bytes.size(); ++i)
		{
			if (bytes[i] == 0)
			{
				titles.emplace_back(reinterpret_cast<const char*>(bytes.data() + begin), i - begin);
				begin = i + 1;
			}
		}
	}

	template <typename T>
	void RecordTable(
		undo::UndoHistory& history,
		MockDocumentOp op,
		const char* name,
		const std::vector<T>& before,
		const std::vector<T>& after
	)
	{
		undo::RecordRowsDiff
		(
			history,
			&MOCK_DOCUMENT_CHANGES,
			static_cast<u16>(op),
			name,
			std::span<const T>(before),
			std::span<const T>(after)
		);
	}
	constexpr f32 FRAME_PADDING = 28.0f;
// Coalesce keys of drags (equal keys on consecutive edits merge into one undo step); the low bits are the row.
	constexpr u64 COALESCE_NODE_WIDTH = 1ull << 40;
	constexpr u64 COALESCE_SOCKET_VALUE = 2ull << 40;
	constexpr u64 COALESCE_SOCKET_COLOR = 3ull << 40;
}  // namespace

namespace editor
{
	ui::GraphView MockDocument::View() const
	{
		return
		{ std::span<const ui::NodeRow>(m_Rows.m_Nodes),
				 std::span<const ui::SocketRow>(m_Rows.m_Sockets),
				 std::span<const ui::LinkRow>(m_Rows.m_Links),
				 std::span<const ui::FrameRow>(m_Rows.m_Frames),
				 MockSocketCompatibilityTable(),
				 MOCK_SOCKET_TYPE_COUNT,
			 m_Revision };
	}

	void MockDocument::RebindFrameTitles()
	{
		for (std::size_t i = 0; i < m_Rows.m_Frames.size() && i < m_Rows.m_FrameTitles.size(); ++i)
		{
			m_Rows.m_Frames[i].m_Title = m_Rows.m_FrameTitles[i].c_str();
		}
	}

	const undo::ChangeDomain MOCK_DOCUMENT_CHANGES =
	{
		.m_Name = "mock document",
		.m_OpNames = MOCK_DOCUMENT_OP_NAMES,
		.m_OpCount = static_cast<u32>(MockDocumentOp::COUNT),
		.m_Apply = &MockDocument::ApplyMockChange,
	};

	undo::UndoError MockDocument::ApplyMockChange(
		void* context,
		const undo::UndoHistory& history,
		const undo::UndoChange& change,
		undo::ApplyDirection direction
	)
	{
		MockGraphRows& rows = static_cast<MockDocument*>(context)->m_Rows;
		switch (static_cast<MockDocumentOp>(change.m_Op))
		{
		case MockDocumentOp::NODES:
			return undo::ApplyRowsChange(rows.m_Nodes, history, change, direction);
		case MockDocumentOp::NODE_TYPES:
			return undo::ApplyRowsChange(rows.m_NodeTypes, history, change, direction);
		case MockDocumentOp::SOCKETS:
			return undo::ApplyRowsChange(rows.m_Sockets, history, change, direction);
		case MockDocumentOp::LINKS:
			return undo::ApplyRowsChange(rows.m_Links, history, change, direction);
		case MockDocumentOp::FRAMES:
			return undo::ApplyRowsChange
			(
				rows.m_Frames,
				history,
				change,
				direction
			);  // titles are rebound after the walk
		case MockDocumentOp::FRAME_TITLES:
			SplitTitles(undo::BytesToWrite(history, change, direction), rows.m_FrameTitles);
			return undo::UndoError::NONE;
		case MockDocumentOp::COUNT:
			break;
		}
		return undo::UndoError::APPLY_FAILED;
	}

	MockDocument::EditScope::EditScope(MockDocument& document, const char* label, u64 coalesceKey)
		: m_Document(document)
	{
		m_Document.m_Before = m_Document.m_Rows;
		undo::BeginStep(m_Document.m_History, label, coalesceKey);
	}

	MockDocument::EditScope::~EditScope()
	{
		const MockGraphRows& before = m_Document.m_Before;
		const MockGraphRows& after = m_Document.m_Rows;
		undo::UndoHistory& history = m_Document.m_History;
		RecordTable(history, MockDocumentOp::NODES, "nodes", before.m_Nodes, after.m_Nodes);
		RecordTable(history, MockDocumentOp::NODE_TYPES, "node types", before.m_NodeTypes, after.m_NodeTypes);
		RecordTable(history, MockDocumentOp::SOCKETS, "sockets", before.m_Sockets, after.m_Sockets);
		RecordTable(history, MockDocumentOp::LINKS, "links", before.m_Links, after.m_Links);
		RecordTable(history, MockDocumentOp::FRAMES, "frames", before.m_Frames, after.m_Frames);
		if (before.m_FrameTitles != after.m_FrameTitles)
		{
			undo::ChangeDesc desc;
			desc.m_Domain = &MOCK_DOCUMENT_CHANGES;
			desc.m_Op = static_cast<u16>(MockDocumentOp::FRAME_TITLES);
			desc.m_Path = "frame titles";
			undo::RecordChange(history, desc, JoinTitles(before.m_FrameTitles), JoinTitles(after.m_FrameTitles));
		}
		undo::EndStep(history);
		const undo::DomainBinding bindings[] = { m_Document.Binding() };
		undo::PruneHistory(history, bindings);  // past DEFAULT_STEP_LIMIT the oldest states go
		++m_Document.m_Revision;
	}

	void MockDocument::ResetHistory()
	{
		for (ui::NodeRow& row : m_Rows.m_Nodes)
		{
			if (row.m_Key == 0)
			{
				row.m_Key = ++m_LastNodeKey;
			}
			else
			{
				m_LastNodeKey = std::max(m_LastNodeKey, row.m_Key);
			}
		}
		const undo::DomainBinding bindings[] = { Binding() };
		undo::ClearHistory(m_History, bindings);
		undo::MarkSaved(m_History);
		RebindFrameTitles();
		++m_Revision;
	}

	bool MockDocument::FinishNavigation(undo::UndoError error)
	{
		RebindFrameTitles();
		++m_Revision;
		return error == undo::UndoError::NONE;
	}

	bool MockDocument::JumpToStep(u32 step)
	{
		const undo::DomainBinding bindings[] = { Binding() };
		return FinishNavigation(undo::JumpToStep(m_History, bindings, step));
	}

	bool MockDocument::Undo()
	{
		if (!undo::CanUndo(m_History))
		{
			return false;
		}
		const undo::DomainBinding bindings[] = { Binding() };
		return FinishNavigation(undo::Undo(m_History, bindings));
	}

	bool MockDocument::Redo()
	{
		if (!undo::CanRedo(m_History))
		{
			return false;
		}
		const undo::DomainBinding bindings[] = { Binding() };
		return FinishNavigation(undo::Redo(m_History, bindings));
	}

	u32 MockDocument::AddNode(u32 kindIndex, ui::Vec2 pos)
	{
		if (kindIndex >= MockNodeTypes().size())
		{
			return ui::
				INVALID_INDEX; // an unknown kind name gives an invalid kind index (FindNodeType): refuse it, as GraphDocument does
		}
		const EditScope edit(*this, "Add node");
		return AppendNode(kindIndex, pos);
	}

	u32 MockDocument::AddLinkedNode(u32 kindIndex, ui::Vec2 pos, u32 fromSocket)
	{
		if (kindIndex >= MockNodeTypes().size())
		{
			return ui::INVALID_INDEX;
		}

		const EditScope edit(*this, "Add node");
		const u32 node = AppendNode(kindIndex, pos);
		ui::LinkRow link;
		if (FindLinkToNode(View(), node, fromSocket, link))
		{
			ReplaceInputLink(link.m_FromSocket, link.m_ToSocket);
		}
		return node;
	}

	u32 MockDocument::AppendNode(u32 kindIndex, ui::Vec2 pos)
	{
		const NodeType& kind = MockNodeTypes()[kindIndex];
		ui::NodeRow node;
		node.m_Title = kind.m_Name;
		node.m_Category = kind.m_Category;
		node.m_Flags = kind.m_Flags;
		node.m_Position = pos;
		node.m_FirstSocket = static_cast<u32>(m_Rows.m_Sockets.size());
		node.m_OutputCount = static_cast<u16>(kind.m_Outputs.size());
		node.m_InputCount = static_cast<u16>(kind.m_Inputs.size());
		node.m_PreviewColor = kind.m_PreviewColor;
		node.m_Badge = kind.m_Badge;
		node.m_Key = ++m_LastNodeKey;
		for (const std::vector<SocketDeclaration>* side : { &kind.m_Outputs, &kind.m_Inputs })
		{
			for (const SocketDeclaration& declaration : *side)
			{
				m_Rows.m_Sockets.push_back({ declaration.m_Name,
											 declaration.m_Type,
											 declaration.m_Shape,
											 declaration.m_HasValue,
											 declaration.m_Value,
											 declaration.m_Color });
			}
		}
		m_Rows.m_Nodes.push_back(node);
		m_Rows.m_NodeTypes.push_back(kindIndex);
		return static_cast<u32>(m_Rows.m_Nodes.size() - 1);
	}

	u32 MockDocument::AddReroute(ui::Vec2 pos, ui::SocketType type)
	{
		const EditScope edit(*this, "Add reroute");
		ui::NodeRow node;
		node.m_Title = "Reroute";
		node.m_Category = ui::NodeCategory::LAYOUT;
		node.m_Flags = ui::NODE_REROUTE;
		node.m_Key = ++m_LastNodeKey;
		node.m_Position = pos;
		node.m_FirstSocket = static_cast<u32>(m_Rows.m_Sockets.size());
		node.m_OutputCount = 1;
		node.m_InputCount = 1;
		m_Rows.m_Sockets.push_back({ "", type, ui::SocketShape::CIRCLE, false, 0.0f, {} });
		m_Rows.m_Sockets.push_back({ "", type, ui::SocketShape::CIRCLE, false, 0.0f, {} });
		m_Rows.m_Nodes.push_back(node);
		m_Rows.m_NodeTypes.push_back(ui::INVALID_INDEX);
		return static_cast<u32>(m_Rows.m_Nodes.size() - 1);
	}

	u32 MockDocument::AddFrame(const char* title, ui::Vec2 pos, ui::Vec2 size, u8 level)
	{
		m_Rows.m_FrameTitles.emplace_back(title);
		ui::FrameRow frame;
		frame.m_Position = pos;
		frame.m_Size = size;
		frame.m_NestingDepth = level;
		m_Rows.m_Frames.push_back(frame);
		RebindFrameTitles();
		return static_cast<u32>(m_Rows.m_Frames.size() - 1);
	}

	void MockDocument::MoveSelection(std::span<const u32> nodes, std::span<const u32> frames, ui::Vec2 delta)
	{
		if (nodes.empty() && frames.empty())
		{
			return;
		}
		const EditScope edit(*this, "Move");
		for (u32 node : nodes)
		{
			m_Rows.m_Nodes[node].m_Position = m_Rows.m_Nodes[node].m_Position + delta;
		}
		for (u32 f : frames)
		{
			m_Rows.m_Frames[f].m_Position = m_Rows.m_Frames[f].m_Position + delta;
		}
	}

	bool MockDocument::InsertNodeInLink(const ui::LinkInsert& insert, ui::Vec2 delta)
	{
		if (insert.m_Link >= m_Rows.m_Links.size() || insert.m_Node >= m_Rows.m_Nodes.size())
		{
			return false;
		}

		const ui::LinkRow replaced = m_Rows.m_Links[insert.m_Link];
		const ui::GraphView view = View();
		if (!ui::CanConnectSockets(view, replaced.m_FromSocket, insert.m_InputSocket) ||
			!ui::CanConnectSockets(view, insert.m_OutputSocket, replaced.m_ToSocket))
		{
			return false; // nothing changed: the node stays and no undo step is pushed
		}

		const EditScope edit(*this, "Insert node");
		m_Rows.m_Nodes[insert.m_Node].m_Position = m_Rows.m_Nodes[insert.m_Node].m_Position + delta;
		m_Rows.m_Links.erase(m_Rows.m_Links.begin() + insert.m_Link);
		ReplaceInputLink(replaced.m_FromSocket, insert.m_InputSocket);
		ReplaceInputLink(insert.m_OutputSocket, replaced.m_ToSocket);
		return true;
	}

	bool MockDocument::Connect(u32 outputSocket, u32 inputSocket)
	{
		if (outputSocket >= m_Rows.m_Sockets.size() || inputSocket >= m_Rows.m_Sockets.size())
		{
			return false;
		}
		if (!ui::CanConnectSockets(View(), outputSocket, inputSocket))
		{
			return false;
		}
		const EditScope edit(*this, "Connect");
		ReplaceInputLink(outputSocket, inputSocket);
		return true;
	}

	void MockDocument::ReplaceInputLink(u32 outputSocket, u32 inputSocket)
	{
		std::erase_if
		(
			m_Rows.m_Links,
			[&](const ui::LinkRow& l)
			{
				return l.m_ToSocket == inputSocket;
			}
		);
		m_Rows.m_Links.push_back({ outputSocket, inputSocket });
	}

	bool MockDocument::MoveLink(u32 link, u32 outputSocket, u32 inputSocket)
	{
		if (link >= m_Rows.m_Links.size() || outputSocket >= m_Rows.m_Sockets.size() ||
			inputSocket >= m_Rows.m_Sockets.size() || !ui::CanConnectSockets(View(), outputSocket, inputSocket))
		{
			return false; // nothing changed: the old link stays and no undo step is pushed
		}
		const EditScope edit(*this, "Move link");
		m_Rows.m_Links.erase(m_Rows.m_Links.begin() + link);
		std::erase_if
		(
			m_Rows.m_Links,
			[&](const ui::LinkRow& other)
			{
				return other.m_ToSocket == inputSocket;
			}
		);
		m_Rows.m_Links.push_back({ outputSocket, inputSocket });
		return true;
	}

	void MockDocument::DisconnectLinks(std::span<const u32> links)
	{
		std::vector<u8> isRemoved(m_Rows.m_Links.size(), 0);
		bool hasRemovedLink = false;
		for (u32 link : links)
		{
			if (link < isRemoved.size())
			{
				isRemoved[link] = 1;
				hasRemovedLink = true;
			}
		}

		if (!hasRemovedLink)
		{
			return;
		}

		const EditScope edit(*this, "Disconnect");
		std::vector<ui::LinkRow> keptLinks;
		for (u32 link = 0; link < m_Rows.m_Links.size(); ++link)
		{
			if (!isRemoved[link])
			{
				keptLinks.push_back(m_Rows.m_Links[link]);
			}
		}

		m_Rows.m_Links = std::move(keptLinks);
	}

	void MockDocument::DeleteSelection(std::span<const u8> nodes, std::span<const u8> frames)
	{
		const bool hasSelectedNode = std::any_of
		(
			nodes.begin(),
			nodes.end(),
			[](u8 v)
			{
				return v != 0;
			}
		);
		const bool hasSelectedFrame = std::any_of
		(
			frames.begin(),
			frames.end(),
			[](u8 v)
			{
				return v != 0;
			}
		);
		if (!hasSelectedNode && !hasSelectedFrame)
		{
			return;
		}
		const EditScope edit(*this, "Delete");
		MockGraphRows remaining;
		std::vector<u32> socketMap(m_Rows.m_Sockets.size(), ui::INVALID_INDEX);
		for (u32 i = 0; i < m_Rows.m_Nodes.size(); ++i)
		{
			if (i < nodes.size() && nodes[i])
			{
				continue;
			}
			ui::NodeRow node = m_Rows.m_Nodes[i];
			const u32 socketCount = static_cast<u32>(node.m_OutputCount) + node.m_InputCount;
			const u32 firstSocket = static_cast<u32>(remaining.m_Sockets.size());
			for (u32 s = 0; s < socketCount; ++s)
			{
				socketMap[node.m_FirstSocket + s] = firstSocket + s;
				remaining.m_Sockets.push_back(m_Rows.m_Sockets[node.m_FirstSocket + s]);
			}
			node.m_FirstSocket = firstSocket;
			remaining.m_Nodes.push_back(node);
			remaining.m_NodeTypes.push_back(m_Rows.m_NodeTypes[i]);
		}
		for (const ui::LinkRow& link : m_Rows.m_Links)
		{
			const u32 from = socketMap[link.m_FromSocket];
			const u32 to = socketMap[link.m_ToSocket];
			if (from != ui::INVALID_INDEX && to != ui::INVALID_INDEX)
			{
				remaining.m_Links.push_back({ from, to });
			}
		}
		for (u32 f = 0; f < m_Rows.m_Frames.size(); ++f)
		{
			if (f < frames.size() && frames[f])
			{
				continue;
			}
			remaining.m_Frames.push_back(m_Rows.m_Frames[f]);
			remaining.m_FrameTitles.push_back(m_Rows.m_FrameTitles[f]);
		}
		m_Rows = std::move(remaining);
		RebindFrameTitles();
	}

	void MockDocument::ToggleFlag(std::span<const u8> nodes, u32 flag)
	{
		const EditScope edit(*this, flag == ui::NODE_BYPASSED ? "Bypass" : "Toggle");
		for (u32 i = 0; i < m_Rows.m_Nodes.size() && i < nodes.size(); ++i)
		{
			if (nodes[i])
			{
				m_Rows.m_Nodes[i].m_Flags ^= flag;
			}
		}
	}

	void MockDocument::SetActiveNode(u32 node)
	{
		const EditScope edit(*this, "Set active");
		for (ui::NodeRow& row : m_Rows.m_Nodes)
		{
			row.m_Flags &= ~ui::NODE_ACTIVE;
		}
		if (node < m_Rows.m_Nodes.size())
		{
			m_Rows.m_Nodes[node].m_Flags |= ui::NODE_ACTIVE;
		}
	}

	void MockDocument::SetNodeWidth(u32 node, f32 width)
	{
		if (node >= m_Rows.m_Nodes.size() || m_Rows.m_Nodes[node].m_Width == width)
		{
			return;
		}
		const EditScope edit(*this, "Resize", COALESCE_NODE_WIDTH | node); // one undo step per drag of the width
		m_Rows.m_Nodes[node].m_Width = width;
	}

	void MockDocument::EditNodeFields(u32 node, std::span<const u8> selection, std::span<const ui::FieldEdit> edits)
	{
		if (node >= m_Rows.m_Nodes.size())
		{
			return;
		}
		std::vector<u32> liveNodes(m_Rows.m_Nodes.size());
		std::vector<u32> selectedNodes;
		for (u32 i = 0; i < liveNodes.size(); ++i)
		{
			liveNodes[i] = i;
			if (i < selection.size() && selection[i])
			{
				selectedNodes.push_back(i);
			}
		}
		const NodeFieldChanges changes = PlanNodeFieldChanges(m_Rows.m_Nodes, liveNodes, node, selectedNodes, edits);
		if (!changes.m_Changes.empty())
		{
			const EditScope edit(*this, changes.m_Label.c_str(), changes.m_CoalesceKey);
			ApplyNodeFieldChanges(m_Rows.m_Nodes, changes, true);
		}
	}

	void MockDocument::SetSocketValue(u32 socket, f32 value)
	{
		if (socket < m_Rows.m_Sockets.size() && m_Rows.m_Sockets[socket].m_Value != value)
		{
			const EditScope edit
			(
				*this,
				"Edit value",
				COALESCE_SOCKET_VALUE | socket
			); // one undo step per drag of a value
			m_Rows.m_Sockets[socket].m_Value = value;
		}
	}

	void MockDocument::SetSocketColor(u32 socket, const ui::ColorRgba& color)
	{
		if (socket < m_Rows.m_Sockets.size() && m_Rows.m_Sockets[socket].m_Color != color)
		{
			const EditScope edit(*this, "Edit colour", COALESCE_SOCKET_COLOR | socket); // one undo step per drag
			m_Rows.m_Sockets[socket].m_Color = color;
		}
	}

	void MockDocument::ResetSocketsToDefault(std::span<const u32> sockets)
	{
		const ui::GraphView view = View();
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
		// The defaults are read before the edit begins: it changes the rows the view shows.
		std::vector<const SocketDeclaration*> declarations;
		for (u32 socket : changedSockets)
		{
			declarations.push_back(FindInputDefault(*this, view, socket));
		}
		const EditScope edit(*this, "Reset to default");
		for (std::size_t i = 0; i < changedSockets.size(); ++i)
		{
			ui::SocketRow& row = m_Rows.m_Sockets[changedSockets[i]];
			if (row.m_Type == ui::SocketType::COLOR)
			{
				row.m_Color = declarations[i]->m_Color;
			}
			else
			{
				row.m_Value = declarations[i]->m_Value;
			}

			if (row.m_Type == ui::SocketType::VECTOR)
			{
				row.m_Color = declarations[i]->m_Color;
			}
		}
	}

	void MockDocument::WrapInFrame(std::span<const u8> nodes, const char* title)
	{
		bool hasBounds = false;
		ui::Rect bounds{};
		for (u32 i = 0; i < m_Rows.m_Nodes.size() && i < nodes.size(); ++i)
		{
			if (!nodes[i])
			{
				continue;
			}
			const ui::NodeRow& node = m_Rows.m_Nodes[i];
			const f32 w = node.m_Width > 0.0f ? node.m_Width : ui::NODE_WIDTH;
			const f32 rowCount = static_cast<f32>(node.m_OutputCount + node.m_InputCount);
			const f32 h = ui::NODE_HEADER_HEIGHT + ui::NODE_PADDING * 1.5f + rowCount * ui::NODE_ROW_HEIGHT +
				((node.m_Flags & ui::NODE_SHOW_PREVIEW) ? ui::NODE_PREVIEW_HEIGHT + ui::NODE_PADDING * 0.5f : 0.0f);
			const ui::Rect nodeRect = ui::MakeRect(node.m_Position, { w, h });
			bounds = hasBounds ? ui::RectUnion(bounds, nodeRect) : nodeRect;
			hasBounds = true;
		}
		if (!hasBounds)
		{
			return;
		}
		const EditScope edit(*this, "Frame");
		bounds = ui::ExpandRect(bounds, FRAME_PADDING);
		bounds.min.y -= ui::FRAME_HEADER_HEIGHT;
		AddFrame(title, bounds.min, ui::RectSize(bounds), static_cast<u8>(m_Rows.m_Frames.size() % 3));
	}
} // namespace editor
