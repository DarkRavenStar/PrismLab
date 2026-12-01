// Source/Editor/GraphDocument.h
// GraphDocument: the IDocument backed by engine::graph. Topology (nodes, sockets, links, type rules, cycle check) and its
// undo/redo live in graph::Graph; what the graph does not store yet (position, flags, titles, socket defaults, frames)
// lives in a UI sidecar indexed by handle slot. One undo tree holds both: the graph records its rows into
// m_Graph.m_History (domain graph::GRAPH_CHANGES) and the document records its sidecar edits into the same tree (domain
// GRAPH_DOCUMENT_CHANGES), so one undo step can hold a graph edit and the layout that goes with it.
// Sidecar rows are recorded as targeted byte ranges by slot (no copy of the sidecar per step). A slot is not reused while
// the history can bring its row back (removed graph rows stay retired until the history forgets them), so the first write
// of a new node's row needs no record: undoing the add hides the node, and its row is still there for the redo.
#pragma once

#include <string>
#include <vector>

#include "Editor/Document.h"
#include "Editor/MockDocument.h"
#include "Editor/NodeFieldEdit.h"
#include "Editor/NodeSettings.h"
#include "Graph/Graph.h"
#include "Undo/UndoHistory.h"

namespace editor
{
	// The document's undo operations (UndoChange::m_Op of GRAPH_DOCUMENT_CHANGES):
	//   NODE_ROW       byte range of m_Sidecar.m_Nodes[slot] (position, flags, width)
	//   SOCKET_ROW     byte range of m_Sidecar.m_Sockets[slot] (value, vector, colour)
	//   NODE_SETTINGS  one field of the reflected NodeSettings of node `slot`, offset from the start of NodeSettings
	//   FRAMES         the whole frame table, titles as text (frames hold a title pointer, so they cannot be byte patches)
	enum class GraphDocumentOp : u16
	{
		NODE_ROW,
		SOCKET_ROW,
		NODE_SETTINGS,
		FRAMES,
		COUNT,
	};

	extern const undo::ChangeDomain GRAPH_DOCUMENT_CHANGES;

	class GraphDocument : public IDocument
	{
	public:
		// `kinds` (default: the mock catalogue) must outlive the document; `rules` are the socket type rules of the graph
		// (default: every pair editor::AreMockSocketTypesCompatible allows, type id = ui::SocketType).
		explicit GraphDocument(
			const char* name,
			const std::vector<NodeType>* kinds = nullptr,
			const graph::TypeRules* rules = nullptr
		);
		// Builds the graph from the rows of a mock scene (same indices), then forgets the history.
		GraphDocument(const char* name, const MockGraphRows& source);
		~GraphDocument() override;
		GraphDocument(const GraphDocument&) = delete;
		GraphDocument& operator=(const GraphDocument&) = delete;

		ui::GraphView View() const override;
		const char* Name() const override
		{
			return m_Name;
		}
		u32 NodeTypeIndex(u32 node) const override;
		const std::vector<NodeType>& NodeTypes() const override
		{
			return *m_Types;
		}

		u32 AddNode(u32 kind, ui::Vec2 pos) override;
		u32 AddLinkedNode(u32 kind, ui::Vec2 pos, u32 fromSocket) override;
		u32 AddReroute(ui::Vec2 pos, ui::SocketType type) override;
		InsertionResult InsertNodes(const NodeInsertion& insertion, const char* undoLabel) override;
		void MoveSelection(std::span<const u32> nodes, std::span<const u32> frames, ui::Vec2 delta) override;
		bool InsertNodeInLink(const ui::LinkInsert& insert, ui::Vec2 delta) override;
		bool Connect(u32 outputSocket, u32 inputSocket) override;
		void DisconnectLinks(std::span<const u32> links) override;
		bool MoveLink(u32 link, u32 outputSocket, u32 inputSocket) override;
		void RemoveSelection(std::span<const u8> nodes, std::span<const u8> frames, const char* undoLabel) override;
		void DeleteAndReconnect(std::span<const u8> nodes) override;
		void ToggleFlag(std::span<const u8> nodes, u32 flag) override;
		void SetActiveNode(u32 node) override;
		void SetNodeWidth(u32 node, f32 width) override;
		void EditNodeFields(u32 node, std::span<const u8> selection, std::span<const ui::FieldEdit> edits) override;
		void SetSocketComponent(u32 socket, u32 component, f32 value) override;
		void SetSocketColor(u32 socket, const ui::ColorRgba& color) override;
		void ResetSocketsToDefault(std::span<const u32> sockets) override;
		void ResetSocketComponent(u32 socket, u32 component) override;
		void WrapInFrame(std::span<const u8> nodes, const char* title) override;

		bool CanUndo() const override
		{
			return undo::CanUndo(m_Graph.m_History);
		}
		bool CanRedo() const override
		{
			return undo::CanRedo(m_Graph.m_History);
		}
		const char* UndoLabel() const override
		{
			return undo::UndoLabel(m_Graph.m_History);
		}
		const char* RedoLabel() const override
		{
			return undo::RedoLabel(m_Graph.m_History);
		}
		bool Undo() override;
		bool Redo() override;
		const undo::UndoHistory* History() const override
		{
			return &m_Graph.m_History;
		}
		bool JumpToStep(u32 step) override;
		void EndCoalescing() override; // a drag that ended where it began leaves no step

		bool IsModified() const override
		{
			return undo::IsModified(m_Graph.m_History);
		}
		void MarkSaved() override
		{
			undo::MarkSaved(m_Graph.m_History);
		}
		// For a document built from something else than its file, such as an autosave: no state of the undo tree is the
		// saved one, so IsModified() is true until the next MarkSaved.
		void MarkUnsaved()
		{
			m_Graph.m_History.m_Saved = undo::NO_STEP;
		}
		u32 Revision() const override
		{
			return m_Revision;
		}

		// Settings of the node at view index `node` as stored (not the decorated row the canvas draws), for saving a document.
		NodeSettings StoredNodeSettings(u32 node) const;
		// By node slot (the handle index of the graph node), which does not move when the view list has nodes the
		// description skips (a reroute has no catalogue kind). A default width stays 0 here, for the file.
		NodeSettings StoredNodeSettingsOfSlot(u32 slot) const;
		// Writes the settings of a node without an undo entry (loading a document; follow with ResetHistory).
		void SetStoredNodeSettings(u32 node, const NodeSettings& settings);
		// Appends a frame without an undo entry (loading a document; follow with ResetHistory). `title` is copied and
		// replaces frame.m_Title.
		void AddStoredFrame(const ui::FrameRow& frame, const std::string& title);

		// GRAPH_DOCUMENT_CHANGES's m_Apply: writes one side of a document change into the sidecar of the bound document.
		static undo::UndoError ApplyDocumentChange(
			void* context,
			const undo::UndoHistory& history,
			const undo::UndoChange& change,
			undo::ApplyDirection direction
		);

		// The engine graph (read only), for tests and tools.
		const graph::Graph& Graph() const
		{
			return m_Graph;
		}

	protected:
		struct Sidecar
		{
			std::vector<ui::NodeRow> m_Nodes; // by node slot
			std::vector<u32> m_NodeTypes; // by node slot: catalogue index or ui::NONE
			std::vector<ui::SocketRow> m_Sockets; // by socket slot
			std::vector<ui::FrameRow> m_Frames;
			std::vector<std::string> m_FrameTitles;
		};

		// Both domains of the tree, bound to this document, for every navigation call.
		struct Bindings
		{
			undo::DomainBinding m_Items[2];
			operator std::span<const undo::DomainBinding>() const
			{
				return m_Items;
			}
		};
		Bindings MakeBindings()
		{
			return { { { &graph::GRAPH_CHANGES, &m_Graph }, { &GRAPH_DOCUMENT_CHANGES, this } } };
		}
		// Forgets the undo tree (after building or loading a document): the current state becomes the saved root.
		void ResetGraphHistory();
		// Closes an edit's undo step, then drops the oldest states past the history's step limit.
		void EndEditStep()
		{
			undo::EndStep(m_Graph.m_History);
			undo::PruneHistory(m_Graph.m_History, MakeBindings());
		}
		// A refused edit leaves no step: the open step is reverted and dropped.
		void CancelEditStep()
		{
			if (undo::CancelStep(m_Graph.m_History, MakeBindings()) != undo::UndoError::NONE)
			{
				// A step that cannot be reverted stays open: closed here, it is an ordinary step and undo keeps working.
				EndEditStep();
			}
		}
		// After a navigation: frame titles point at the restored strings, the view is rebuilt.
		bool FinishNavigation(undo::UndoError error);
		// Record the sidecar row of `slot` against its copy taken before the edit (only the changed bytes).
		void RecordNodeRow(u32 slot, const ui::NodeRow& before);
		void RecordSocketRow(u32 slot, const ui::SocketRow& before);
		// Record the frame table against its copy taken before the edit.
		void RecordFrames(const std::vector<ui::FrameRow>& beforeFrames, const std::vector<std::string>& beforeTitles);

		void EnsureView() const;
		void RebindFrameTitles();
		void BumpRevision()
		{
			++m_Revision;
		}
		void GrowSidecar(u32 nodeSlots, u32 socketSlots);
		u32 CreateNode(
			const ui::NodeRow& row,
			u32 kind,
			const std::vector<ui::SocketRow>& outputs,
			const std::vector<ui::SocketRow>& inputs,
			const std::vector<graph::SocketTypeId>* outputTypes = nullptr,
			const std::vector<graph::SocketTypeId>* inputTypes = nullptr
		);
		// CreateNode for rows built from node type `typeIndex`, with its socket type ids; any other index is a reroute.
		u32 CreateNodeFromRows(const NodeRows& rows, u32 typeIndex);
		// The view index of the node in graph slot `slot`; ui::INVALID_INDEX when there is none.
		u32 FindViewNode(u32 slot) const;
		// Subclass hook: adjust the row the canvas sees (thumbnail, error flag) without touching the stored sidecar.
		virtual void DecorateViewNode(u32 viewIndex, graph::NodeHandle node, ui::NodeRow& row) const;
		graph::NodeHandle NodeAt(u32 viewIndex) const;
		ui::SocketRow ViewSocketRow(graph::SocketHandle socket) const;
		// Connect and MoveLink: one command group that removes `movedLink` (when valid) and the link already feeding the input,
		// adds the new one, and cancels the whole group when the graph refuses it.
		bool ConnectReplacing(u32 outputSocket, u32 inputSocket, u32 movedLink, const char* label);

		const char* m_Name;
		const std::vector<NodeType>* m_Types;
		graph::Graph m_Graph;
		Sidecar m_Sidecar;
		u32 m_Revision = 1;
		u32 m_LastNodeKey = 0; // ui::NodeRow::m_Key of the newest node

		// View cache, rebuilt when m_Revision changed.
		mutable u32 m_BuiltRevision = 0;
		mutable std::vector<ui::NodeRow> m_ViewNodes;
		mutable std::vector<ui::SocketRow> m_ViewSockets;
		mutable std::vector<u8> m_ViewTypeCompatibility; // [from * type count + to], from m_Graph.m_TypeRules
		mutable std::vector<ui::LinkRow> m_ViewLinks;
		mutable std::vector<graph::NodeHandle> m_NodeHandles;
		mutable std::vector<graph::SocketHandle> m_SocketHandles;
		mutable std::vector<graph::LinkHandle> m_LinkHandles;
		mutable std::vector<u32> m_ViewNodeTypes;
	};
} // namespace editor
