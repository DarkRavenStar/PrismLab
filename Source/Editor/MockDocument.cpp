// Source/Editor/MockDocument.cpp
// MockDocument: edits on plain arrays; each edit records the changed rows of each table into the undo tree.

#include "Editor/MockDocument.h"

#include <algorithm>
#include <cmath>
#include <span>
#include <string>

#include "Editor/DocumentEditConstants.h"
#include "UI/Canvas.h"
#include "Undo/UndoRows.h"

namespace
{
	const char* const MOCK_DOCUMENT_OP_NAMES[] =
	{
		"NODES",
		"NODE_TYPES",
		"SOCKETS",
		"LINKS",
		"FRAMES",
		"FRAME_TITLES",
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

	// The links of a view as node adjacency, for cycle checks: the node that owns each socket, the nodes each node feeds and the
	// output feeding each input. Built in O(N + L) once; a batch of checks (a paste) shares one and keeps it current with
	// ReplaceLink, instead of building it again for every link.
	class LinkCycleIndex
	{
	public:
		explicit LinkCycleIndex(const ui::GraphView& view)
			: m_SocketNodes(view.m_Sockets.size(), ui::INVALID_INDEX)
			, m_InputSources(view.m_Sockets.size(), ui::INVALID_INDEX)
			, m_Downstream(view.m_Nodes.size())
		{
			for (u32 node = 0; node < view.m_Nodes.size(); ++node)
			{
				const ui::NodeRow& row = view.m_Nodes[node];
				const u32 socketCount = static_cast<u32>(row.m_OutputCount) + row.m_InputCount;

				// a row that names sockets past the end (a damaged document) owns only the ones that exist
				const u32 socketEnd = std::min(row.m_FirstSocket + socketCount, static_cast<u32>(m_SocketNodes.size()));

				for (u32 socket = row.m_FirstSocket; socket < socketEnd; ++socket)
				{
					m_SocketNodes[socket] = node;
				}
			}

			for (const ui::LinkRow& link : view.m_Links)
			{
				const u32 socketCount = static_cast<u32>(m_SocketNodes.size());
				const bool areSocketsInRange = link.m_FromSocket < socketCount && link.m_ToSocket < socketCount;

				if (!areSocketsInRange)
				{
					continue;
				}

				const u32 fromNode = m_SocketNodes[link.m_FromSocket];
				const u32 toNode = m_SocketNodes[link.m_ToSocket];
				const bool areNodesKnown = fromNode != ui::INVALID_INDEX && toNode != ui::INVALID_INDEX;

				if (!areNodesKnown)
				{
					continue;
				}

				m_Downstream[fromNode].push_back(toNode);
				m_InputSources[link.m_ToSocket] = link.m_FromSocket;
			}
		}

		// Marks the nodes that `node` feeds as reached and queues those that were not reached before.
		void QueueUnreachedDownstream(u32 node)
		{
			for (const u32 next : m_Downstream[node])
			{
				if (m_IsReached[next] != m_VisitStamp)
				{
					m_IsReached[next] = m_VisitStamp;
					m_PendingNodes.push_back(next);
				}
			}
		}

		// True when a link from `outputSocket` to `inputSocket` closes a cycle: the node of the input is the node of the output,
		// or leads to it already. A socket that is out of range or that no node row owns (a damaged document) cannot take part in
		// a link, so it counts as closing a cycle: the link is refused instead of indexing the adjacency with a missing node.
		bool ClosesCycle(u32 outputSocket, u32 inputSocket)
		{
			const u32 socketCount = static_cast<u32>(m_SocketNodes.size());
			const bool areSocketsInRange = outputSocket < socketCount && inputSocket < socketCount;

			if (!areSocketsInRange)
			{
				return true;
			}

			const u32 target = m_SocketNodes[outputSocket];
			const u32 start = m_SocketNodes[inputSocket];
			const bool areNodesKnown = target != ui::INVALID_INDEX && start != ui::INVALID_INDEX;

			if (!areNodesKnown)
			{
				return true;
			}

			// a node that feeds nothing (a freshly pasted node, usually) reaches only itself: no traversal
			if (m_Downstream[start].empty())
			{
				return start == target;
			}

			// a new stamp empties the reached set in O(1); the array is cleared only when the counter wraps
			if (++m_VisitStamp == 0)
			{
				m_IsReached.assign(m_Downstream.size(), 0);
				m_VisitStamp = 1;
			}

			m_IsReached.resize(m_Downstream.size(), 0);
			m_PendingNodes.assign(1, start);
			m_IsReached[start] = m_VisitStamp;

			while (!m_PendingNodes.empty())
			{
				const u32 node = m_PendingNodes.back();
				m_PendingNodes.pop_back();

				if (node == target)
				{
					return true;
				}

				QueueUnreachedDownstream(node);
			}

			return false;
		}

		// True when a link already feeds `inputSocket`.
		bool HasLinkInto(u32 inputSocket) const
		{
			return m_InputSources[inputSocket] != ui::INVALID_INDEX;
		}

		// Records a link from `outputSocket` to `inputSocket` in place of the one that fed the input. Only for a pair ClosesCycle
		// answered false for, which also means both sockets are in range and owned by a node.
		void ReplaceLink(u32 outputSocket, u32 inputSocket)
		{
			const u32 oldSource = m_InputSources[inputSocket];

			if (oldSource != ui::INVALID_INDEX)
			{
				std::vector<u32>& oldTargets = m_Downstream[m_SocketNodes[oldSource]];
				const auto oldTarget = std::ranges::find(oldTargets, m_SocketNodes[inputSocket]);

				// absent only when the index was built from a document that did not agree with itself
				if (oldTarget != oldTargets.end())
				{
					oldTargets.erase(oldTarget);
				}
			}

			m_Downstream[m_SocketNodes[outputSocket]].push_back(m_SocketNodes[inputSocket]);
			m_InputSources[inputSocket] = outputSocket;
		}

	private:
		std::vector<u32> m_SocketNodes;
		std::vector<u32> m_InputSources; // per socket: the output feeding it, or ui::INVALID_INDEX
		std::vector<std::vector<u32>> m_Downstream;
		// scratch of ClosesCycle, kept so a batch of checks reuses it
		// per node: the m_VisitStamp of the last search that reached it
		std::vector<u32> m_IsReached;
		u32 m_VisitStamp = 0;
		std::vector<u32> m_PendingNodes;
	};

	// The link rule of the document, as engine::graph applies it: the types fit and the link closes no cycle.
	bool CanAddLink(const ui::GraphView& view, u32 outputSocket, u32 inputSocket)
	{
		const bool canConnect = ui::CanConnectSockets(view, outputSocket, inputSocket);

		if (!canConnect)
		{
			return false;
		}

		const bool closesCycle = LinkCycleIndex(view).ClosesCycle(outputSocket, inputSocket);

		return !closesCycle;
	}

	template <typename T>
	void RecordTable(
		undo::UndoHistory& history,
		editor::MockDocumentOp op,
		const char* name,
		const std::vector<T>& before,
		const std::vector<T>& after
	)
	{
		undo::RecordRowsDiff
		(
			history,
			&editor::MOCK_DOCUMENT_CHANGES,
			static_cast<u16>(op),
			name,
			std::span<const T>(before),
			std::span<const T>(after)
		);
	}
} // namespace

namespace editor
{
	ui::GraphView MockDocument::View() const
	{
		return
		{ .m_Nodes = std::span<const ui::NodeRow>(m_Rows.m_Nodes),
				 .m_Sockets = std::span<const ui::SocketRow>(m_Rows.m_Sockets),
				 .m_Links = std::span<const ui::LinkRow>(m_Rows.m_Links),
				 .m_Frames = std::span<const ui::FrameRow>(m_Rows.m_Frames),
				 .m_TypeCompatibility = MockSocketCompatibilityTable(),
				 .m_TypeCount = MOCK_SOCKET_TYPE_COUNT,
				 .m_Revision = m_Revision };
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
			case MockDocumentOp::NODES: return undo::ApplyRowsChange(rows.m_Nodes, history, change, direction);
			case MockDocumentOp::NODE_TYPES: return undo::ApplyRowsChange(rows.m_NodeTypes, history, change, direction);
			case MockDocumentOp::SOCKETS: return undo::ApplyRowsChange(rows.m_Sockets, history, change, direction);
			case MockDocumentOp::LINKS: return undo::ApplyRowsChange(rows.m_Links, history, change, direction);
			case MockDocumentOp::FRAMES:
				// titles are rebound after the walk
				return undo::ApplyRowsChange(rows.m_Frames, history, change, direction);
			case MockDocumentOp::FRAME_TITLES:
				SplitTitles(undo::BytesToWrite(history, change, direction), rows.m_FrameTitles);
				return undo::UndoError::NONE;
			case MockDocumentOp::COUNT: break;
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
		undo::PruneHistory(history, bindings); // past DEFAULT_STEP_LIMIT the oldest states go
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

	void MockDocument::EndCoalescing()
	{
		const undo::DomainBinding bindings[] = { Binding() };
		undo::DropUnchangedStep(m_History, bindings); // no revision bump: the data stays as it is
		undo::EndCoalescing(m_History);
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

	u32 MockDocument::AddNode(u32 nodeTypeIndex, ui::Vec2 pos)
	{
		if (nodeTypeIndex >= MockNodeTypes().size())
		{
			// an unknown type name gives an invalid type index (FindNodeType): refuse it, as GraphDocument does
			return ui::INVALID_INDEX;
		}

		const EditScope edit(*this, "Add node");

		return AppendNode(nodeTypeIndex, pos);
	}

	u32 MockDocument::AddLinkedNode(u32 nodeTypeIndex, ui::Vec2 pos, u32 fromSocket)
	{
		if (nodeTypeIndex >= MockNodeTypes().size())
		{
			return ui::INVALID_INDEX;
		}

		const EditScope edit(*this, "Add node");
		const u32 node = AppendNode(nodeTypeIndex, pos);
		ui::LinkRow link;

		if (FindLinkToNode(View(), node, fromSocket, link))
		{
			ReplaceInputLink(link.m_FromSocket, link.m_ToSocket);
		}

		return node;
	}

	u32 MockDocument::AppendNode(u32 nodeTypeIndex, ui::Vec2 pos)
	{
		return AppendRows(BuildNodeRows(MockNodeTypes()[nodeTypeIndex], pos), nodeTypeIndex);
	}

	u32 MockDocument::AppendRows(const NodeRows& rows, u32 typeIndex)
	{
		ui::NodeRow node = rows.m_Node;
		node.m_FirstSocket = static_cast<u32>(m_Rows.m_Sockets.size());
		node.m_Key = ++m_LastNodeKey;
		m_Rows.m_Sockets.insert(m_Rows.m_Sockets.end(), rows.m_Outputs.begin(), rows.m_Outputs.end());

		m_Rows.m_Sockets.insert(m_Rows.m_Sockets.end(), rows.m_Inputs.begin(), rows.m_Inputs.end());
		m_Rows.m_Nodes.push_back(node);
		m_Rows.m_NodeTypes.push_back(typeIndex);

		return static_cast<u32>(m_Rows.m_Nodes.size() - 1);
	}

	u32 MockDocument::AddReroute(ui::Vec2 pos, ui::SocketType type)
	{
		const EditScope edit(*this, "Add reroute");

		return AppendRows(BuildRerouteRows(pos, type), ui::INVALID_INDEX);
	}

	InsertionResult MockDocument::InsertNodes(const NodeInsertion& insertion, const char* undoLabel)
	{
		InsertionResult result;

		if (insertion.m_Nodes.empty())
		{
			return result;
		}

		const bool canInsert = CanInsertNodes(*this, insertion);

		if (!canInsert)
		{
			return result;
		}

		const std::vector<NodeRows> rows = BuildInsertedRows(MockNodeTypes(), insertion);
		const EditScope edit(*this, undoLabel);

		for (u32 node = 0; node < insertion.m_Nodes.size(); ++node)
		{
			const InsertedNode& inserted = insertion.m_Nodes[node];
			result.m_Nodes.push_back(AppendRows(rows[node], inserted.m_IsReroute ? ui::INVALID_INDEX : inserted.m_NodeTypeIndex)
			);
		}

		// one adjacency for the whole paste, kept current as links are added: O(N + L), not O(N + L) per pasted link
		LinkCycleIndex cycleIndex(View());

		// Adds one pasted link when its sockets exist, its types fit and it closes no cycle.
		const auto tryAddLink = [&](const InsertedLink& link)
		{
			const std::size_t insertedNodeCount = result.m_Nodes.size();

			if (link.m_FromNode >= insertedNodeCount || link.m_ToNode >= insertedNodeCount)
			{
				return false;
			}

			const ui::NodeRow& from = m_Rows.m_Nodes[result.m_Nodes[link.m_FromNode]];
			const ui::NodeRow& to = m_Rows.m_Nodes[result.m_Nodes[link.m_ToNode]];
			const u32 output = from.m_FirstSocket + link.m_FromOutput;
			const u32 input = to.m_FirstSocket + to.m_OutputCount + link.m_ToInput;

			if (link.m_FromOutput >= from.m_OutputCount || link.m_ToInput >= to.m_InputCount)
			{
				return false;
			}

			const bool canConnect = ui::CanConnectSockets(View(), output, input);

			if (!canConnect)
			{
				return false;
			}

			const bool closesCycle = cycleIndex.ClosesCycle(output, input);

			if (closesCycle)
			{
				return false;
			}

			// an input nothing feeds yet (the usual case in a paste) has no old link to search for and erase
			if (cycleIndex.HasLinkInto(input))
			{
				ReplaceInputLink(output, input);
			}
			else
			{
				m_Rows.m_Links.push_back({ .m_FromSocket = output, .m_ToSocket = input });
			}

			cycleIndex.ReplaceLink(output, input);

			return true;
		};

		for (const InsertedLink& link : insertion.m_Links)
		{
			result.m_RefusedLinkCount += tryAddLink(link) ? 0 : 1;
		}

		return result;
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
		const bool hasNodes = !nodes.empty();
		const bool hasFrames = !frames.empty();

		if (!hasNodes && !hasFrames)
		{
			return;
		}

		const EditScope edit(*this, "Move");

		for (u32 node : nodes)
		{
			if (node < m_Rows.m_Nodes.size())
			{
				m_Rows.m_Nodes[node].m_Position = m_Rows.m_Nodes[node].m_Position + delta;
			}
		}

		for (u32 f : frames)
		{
			if (f < m_Rows.m_Frames.size())
			{
				m_Rows.m_Frames[f].m_Position = m_Rows.m_Frames[f].m_Position + delta;
			}
		}
	}

	bool MockDocument::InsertNodeInLink(const ui::LinkInsert& insert, ui::Vec2 delta)
	{
		const std::size_t linkCount = m_Rows.m_Links.size();
		const std::size_t nodeCount = m_Rows.m_Nodes.size();

		if (insert.m_Link >= linkCount || insert.m_Node >= nodeCount)
		{
			return false;
		}

		const ui::LinkRow replaced = m_Rows.m_Links[insert.m_Link];
		// Both new links are judged on the links as they will be, before anything changes.
		std::vector<ui::LinkRow> links = m_Rows.m_Links;
		links.erase(links.begin() + insert.m_Link);
		ui::GraphView view = View();
		view.m_Links = links;

		if (!CanAddLink(view, replaced.m_FromSocket, insert.m_InputSocket))
		{
			return false; // nothing changed: the node stays and no undo step is pushed
		}

		std::erase_if
		(
			links,
			[&](const ui::LinkRow& link)
			{
				return link.m_ToSocket == insert.m_InputSocket;
			}
		);

		links.push_back({ .m_FromSocket = replaced.m_FromSocket,
			.m_ToSocket = insert.m_InputSocket });

		view.m_Links = links;

		if (!CanAddLink(view, insert.m_OutputSocket, replaced.m_ToSocket))
		{
			return false;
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
		const std::size_t socketCount = m_Rows.m_Sockets.size();

		if (outputSocket >= socketCount || inputSocket >= socketCount)
		{
			return false;
		}

		if (!CanAddLink(View(), outputSocket, inputSocket))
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

		m_Rows.m_Links.push_back({ .m_FromSocket = outputSocket, .m_ToSocket = inputSocket });
	}

	bool MockDocument::MoveLink(u32 link, u32 outputSocket, u32 inputSocket)
	{
		const std::size_t linkCount = m_Rows.m_Links.size();
		const std::size_t socketCount = m_Rows.m_Sockets.size();

		if (link >= linkCount || outputSocket >= socketCount || inputSocket >= socketCount)
		{
			return false; // nothing changed: the old link stays and no undo step is pushed
		}

		// The moved link no longer counts for the cycle rule.
		std::vector<ui::LinkRow> otherLinks = m_Rows.m_Links;
		otherLinks.erase(otherLinks.begin() + link);
		ui::GraphView view = View();
		view.m_Links = otherLinks;

		if (!CanAddLink(view, outputSocket, inputSocket))
		{
			return false;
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

		m_Rows.m_Links.push_back({ .m_FromSocket = outputSocket, .m_ToSocket = inputSocket });

		return true;
	}

	void MockDocument::DisconnectLinks(std::span<const u32> links)
	{
		std::vector<u8> isRemoved(m_Rows.m_Links.size(), 0);
		bool hasRemovedLink = false;

		for (u32 link : links)
		{
			if (link >= isRemoved.size())
			{
				continue;
			}

			isRemoved[link] = 1;
			hasRemovedLink = true;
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

	void MockDocument::RemoveSelection(
		const ui::SelectionBitset& nodes,
		const ui::SelectionBitset& frames,
		const char* undoLabel
	)
	{
		const bool hasSelectedNode = nodes.Any();

		const bool hasSelectedFrame = frames.Any();

		if (!hasSelectedNode && !hasSelectedFrame)
		{
			return;
		}

		const EditScope edit(*this, undoLabel);
		RemoveRows(nodes, frames);
	}

	void MockDocument::DeleteAndReconnect(const ui::SelectionBitset& nodes)
	{
		const bool hasSelectedNode = nodes.Any();

		if (!hasSelectedNode)
		{
			return;
		}

		const std::vector<ui::LinkRow> reconnections = PlanReconnections(View(), nodes);
		const EditScope edit(*this, DELETE_AND_RECONNECT_STEP_LABEL);

		// A new link takes the place of the one from a removed node while the plan's indices still hold.
		for (const ui::LinkRow& link : reconnections)
		{
			ReplaceInputLink(link.m_FromSocket, link.m_ToSocket);
		}

		RemoveRows(nodes, {});
	}

	void MockDocument::RemoveRows(const ui::SelectionBitset& nodes, const ui::SelectionBitset& frames)
	{
		MockGraphRows remaining;
		std::vector<u32> socketMap(m_Rows.m_Sockets.size(), ui::INVALID_INDEX);
		const u32 nodeSelectionSize = nodes.Size();

		for (u32 i = 0; i < m_Rows.m_Nodes.size(); ++i)
		{
			if (i < nodeSelectionSize && nodes[i])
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
				remaining.m_Links.push_back({ .m_FromSocket = from, .m_ToSocket = to });
			}
		}

		const u32 frameSelectionSize = frames.Size();

		for (u32 f = 0; f < m_Rows.m_Frames.size(); ++f)
		{
			if (f < frameSelectionSize && frames[f])
			{
				continue;
			}

			remaining.m_Frames.push_back(m_Rows.m_Frames[f]);
			remaining.m_FrameTitles.push_back(m_Rows.m_FrameTitles[f]);
		}

		m_Rows = std::move(remaining);
		RebindFrameTitles();
	}

	void MockDocument::ToggleFlag(const ui::SelectionBitset& nodes, u32 flag)
	{
		const EditScope edit(*this, flag == ui::NODE_BYPASSED ? "Bypass" : "Toggle");

		for (u32 i = 0; i < m_Rows.m_Nodes.size() && i < nodes.Size(); ++i)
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
		const std::size_t nodeCount = m_Rows.m_Nodes.size();

		if (node >= nodeCount || m_Rows.m_Nodes[node].m_Width == width)
		{
			return;
		}

		// one undo step per drag of the width
		const EditScope edit(*this, "Resize", COALESCE_NODE_WIDTH | node);

		m_Rows.m_Nodes[node].m_Width = width;
	}

	void MockDocument::EditNodeFields(u32 node, const ui::SelectionBitset& selection, std::span<const ui::FieldEdit> edits)
	{
		if (node >= m_Rows.m_Nodes.size())
		{
			return;
		}

		std::vector<u32> liveNodes(m_Rows.m_Nodes.size());
		std::vector<u32> selectedNodes;
		const u32 selectionSize = selection.Size();

		for (u32 i = 0; i < liveNodes.size(); ++i)
		{
			liveNodes[i] = i;

			if (i < selectionSize && selection[i])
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

	void MockDocument::SetSocketComponent(u32 socket, u32 component, f32 value)
	{
		const std::size_t socketCount = m_Rows.m_Sockets.size();

		if (socket >= socketCount)
		{
			return;
		}

		const u32 componentCount = ui::ComponentCountOf(m_Rows.m_Sockets[socket]);
		const bool isValueFinite = std::isfinite(value);

		if (component >= componentCount || !isValueFinite)
		{
			return;
		}

		if (ui::SocketComponent(m_Rows.m_Sockets[socket], component) != value)
		{
			// one undo step per drag of a field
			const EditScope edit(*this, "Edit value", COALESCE_SOCKET_VALUE | (socket * ui::MAX_VECTOR_COMPONENTS + component));

			ui::SetRowComponent(m_Rows.m_Sockets[socket], component, value);
		}
	}

	void MockDocument::SetSocketColor(u32 socket, const ui::ColorRGBA& color)
	{
		// A NaN channel compares unequal to itself: it would record a step per call. Same rule as the graph document.
		const bool isRedFinite = std::isfinite(color.r);
		const bool isGreenFinite = std::isfinite(color.g);
		const bool isBlueFinite = std::isfinite(color.b);
		const bool isAlphaFinite = std::isfinite(color.a);
		const bool isFinite = isRedFinite && isGreenFinite && isBlueFinite && isAlphaFinite;

		if (!isFinite)
		{
			return;
		}

		const std::size_t socketCount = m_Rows.m_Sockets.size();

		if (socket < socketCount && m_Rows.m_Sockets[socket].m_Color != color)
		{
			// one undo step per drag
			const EditScope edit(*this, "Edit colour", COALESCE_SOCKET_COLOR | socket);

			m_Rows.m_Sockets[socket].m_Color = color;
		}
	}

	void MockDocument::ResetSocketsToDefault(std::span<const u32> sockets)
	{
		const ui::GraphView view = View();
		// The defaults are read before the edit begins: it changes the rows the view shows.
		std::vector<SocketDefault> defaults;
		FindResettableSockets(*this, view, sockets, defaults);

		if (defaults.empty())
		{
			return;
		}

		const EditScope edit(*this, "Reset to default");

		for (const SocketDefault& entry : defaults)
		{
			ApplyDefaultValue(*entry.m_Declaration, m_Rows.m_Sockets[entry.m_Socket]);
		}
	}

	void MockDocument::ResetSocketComponent(u32 socket, u32 component)
	{
		const ui::GraphView view = View();

		if (!CanResetSocketComponent(*this, view, socket, component))
		{
			return;
		}

		// The default is read before the edit begins: it changes the rows the view shows.
		const SocketDeclaration& declaration = *FindInputDefault(*this, view, socket);
		const EditScope edit(*this, "Reset to default");
		ApplyDefaultComponent(declaration, component, m_Rows.m_Sockets[socket]);
	}

	void MockDocument::WrapInFrame(const ui::SelectionBitset& nodes, const char* title)
	{
		const ui::GraphView view = View();
		const std::vector<u8> isSocketLinked = ui::FindLinkedSockets(view);
		bool hasBounds = false;
		ui::Rect bounds{};

		for (u32 i = 0; i < m_Rows.m_Nodes.size() && i < nodes.Size(); ++i)
		{
			if (!nodes[i])
			{
				continue;
			}

			const ui::NodeRow& node = m_Rows.m_Nodes[i];
			const f32 w = node.m_Width > 0.0f ? node.m_Width : ui::NODE_WIDTH;
			const f32 h = ui::NodeCardHeight(view, node, isSocketLinked);
			const ui::Rect nodeRect = ui::MakeRect(node.m_Position, { .x = w, .y = h });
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
		AddFrame(title, bounds.min, ui::RectSize(bounds), NextFrameNestingDepth(m_Rows.m_Frames.size()));
	}
} // namespace editor
