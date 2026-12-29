// Source/Editor/GraphDocument.h
// GraphDocument: the IDocument backed by engine::graph.
//
// Who stores what:
//   - Topology (nodes, sockets, links, type rules, cycle check) and its undo/redo live in graph::Graph.
//   - What the graph does not store yet lives in a UI sidecar indexed by handle slot.
//   - That is position, flags, titles, socket defaults and frames.
//
// Undo:
//   - One undo tree holds both, so one undo step can hold a graph edit and the layout that goes with it.
//   - The graph records its rows into the graph's history (domain graph::GRAPH_CHANGES).
//   - The document records its sidecar edits into the same tree (domain GRAPH_DOCUMENT_CHANGES).
//
// Sidecar rows:
//   - They are recorded as targeted byte ranges by slot (no copy of the sidecar per step).
//
// Slot reuse:
//   - A slot is not reused while the history can bring its row back.
//   - Removed graph rows stay retired until the history forgets them.
//   - So the first write of a new node's row needs no record.
//   - Undoing the add hides the node, and its row is still there for the redo.

#pragma once

#include <string>
#include <vector>

#include "Editor/Document.h"
#include "Editor/DocumentTables.h"
#include "Editor/MockDocument.h"
#include "Editor/NodeFieldEdit.h"
#include "Editor/NodeSettings.h"
#include "Graph/Graph.h"
#include "Undo/UndoHistory.h"

namespace editor
{
	class GraphDocument : public IDocument
	{
	public:
		// `types` (default: the mock catalogue) must outlive the document; `rules` are the socket type rules of the graph
		// (default: every pair editor::AreMockSocketTypesCompatible allows, type id = ui::SocketType). `allocator` holds the
		// graph's slot pools and the sidecar and view rows, and must outlive the document; the graph columns, the undo
		// history and the frame titles stay on the global heap.
		explicit GraphDocument
		(
			const char* name,
			const std::vector<NodeType>* nodeTypes = nullptr,
			const graph::TypeRules* rules = nullptr,
			core::Allocator allocator = core::HeapAllocator()
		);

		// Builds the graph from the rows of a mock scene (same indices), then forgets the history.
		GraphDocument(const char* name, const MockGraphRows& source, core::Allocator allocator = core::HeapAllocator());

		~GraphDocument() override;

		GraphDocument(const GraphDocument&) = delete;

		GraphDocument& operator=(const GraphDocument&) = delete;

		ui::GraphView View() const override;

		const char* Name() const override
		{
			return m_Tables.m_Name;
		}

		u32 NodeTypeIndex(u32 node) const override;

		const std::vector<NodeType>& NodeTypes() const override
		{
			return *m_Tables.m_Types;
		}

		u32 AddNode(u32 nodeType, ui::Vec2 pos) override;

		u32 AddLinkedNode(u32 nodeType, ui::Vec2 pos, u32 fromSocket) override;

		u32 AddReroute(ui::Vec2 pos, ui::SocketType type) override;

		InsertionResult InsertNodes(const NodeInsertion& insertion, const char* undoLabel) override;

		void MoveSelection(std::span<const u32> nodes, std::span<const u32> frames, ui::Vec2 delta) override;

		bool InsertNodeInLink(const ui::LinkInsert& insert, ui::Vec2 delta) override;

		bool Connect(u32 outputSocket, u32 inputSocket) override;

		void DisconnectLinks(std::span<const u32> links) override;

		bool MoveLink(u32 link, u32 outputSocket, u32 inputSocket) override;

		void RemoveSelection(const ui::SelectionBitset& nodes, const ui::SelectionBitset& frames, const char* undoLabel)
			override;

		void DeleteAndReconnect(const ui::SelectionBitset& nodes) override;

		void ToggleFlag(const ui::SelectionBitset& nodes, u32 flag) override;

		void SetActiveNode(u32 node) override;

		void SetNodeWidth(u32 node, f32 width) override;

		void EditNodeFields(u32 node, const ui::SelectionBitset& selection, std::span<const ui::FieldEdit> edits) override;

		void SetSocketComponent(u32 socket, u32 component, f32 value) override;

		void SetSocketColor(u32 socket, const ui::ColorRGBA& color) override;

		void ResetSocketsToDefault(std::span<const u32> sockets) override;

		void ResetSocketComponent(u32 socket, u32 component) override;

		void WrapInFrame(const ui::SelectionBitset& nodes, const char* title) override;

		bool CanUndo() const override
		{
			return undo::CanUndo(m_Tables.m_Graph.m_History);
		}

		bool CanRedo() const override
		{
			return undo::CanRedo(m_Tables.m_Graph.m_History);
		}

		const char* UndoLabel() const override
		{
			return undo::UndoLabel(m_Tables.m_Graph.m_History);
		}

		const char* RedoLabel() const override
		{
			return undo::RedoLabel(m_Tables.m_Graph.m_History);
		}

		bool Undo() override;

		bool Redo() override;

		const undo::UndoHistory* History() const override
		{
			return &m_Tables.m_Graph.m_History;
		}

		bool JumpToStep(u32 step) override;

		void EndCoalescing() override; // a drag that ended where it began leaves no step

		bool IsModified() const override
		{
			return undo::IsModified(m_Tables.m_Graph.m_History);
		}

		void MarkSaved() override
		{
			undo::MarkSaved(m_Tables.m_Graph.m_History);
		}

		// For a document built from something else than its file, such as an autosave: no state of the undo tree is the
		// saved one, so IsModified() is true until the next MarkSaved.
		void MarkUnsaved()
		{
			m_Tables.m_Graph.m_History.m_Saved = undo::NO_STEP;
		}

		u32 Revision() const override
		{
			return m_Tables.m_Revision;
		}

		// Settings of the node at view index `node` as stored (not the decorated row the canvas draws), for saving a document.
		NodeSettings StoredNodeSettings(u32 node) const;

		// By node slot (the handle index of the graph node), which does not move when the view list has nodes the
		// description skips (a reroute has no catalogue type). A default width stays 0 here, for the file.
		NodeSettings StoredNodeSettingsOfSlot(u32 slot) const;

		// Writes the settings of a node without an undo entry (loading a document; follow with ResetHistory).
		void SetStoredNodeSettings(u32 node, const NodeSettings& settings);

		// Appends a frame without an undo entry (loading a document; follow with ResetHistory). `title` is copied and
		// replaces frame.m_Title.
		void AddStoredFrame(const ui::FrameRow& frame, const std::string& title);

		// Problems found when the document was built: links that could not be added (from mock rows, or by a material
		// scene's ConnectByName) plus the issues that graph::Validate reports for mock rows. 0 for a sound scene; a demo
		// scene with a bad link is a mistake of its builder.
		u32 LoadIssueCount() const
		{
			return m_LoadIssueCount;
		}

		// The document's data tables (read only), for tests and tools. The address never changes during the document's life.
		const DocumentTables& Tables() const
		{
			return m_Tables;
		}

		// The undo tree, writable: for restoring a saved one (LoadUndoFile) right after the document is built from its file.
		undo::UndoHistory& RestorableHistory()
		{
			return m_Tables.m_Graph.m_History;
		}

		// The engine graph (read only), for tests and tools.
		const graph::Graph& Graph() const
		{
			return m_Tables.m_Graph;
		}

	protected:
		// Subclass hook: adjust the row the canvas sees (thumbnail, error flag) without touching the stored sidecar.
		virtual void DecorateViewNode(u32 viewIndex, graph::NodeHandle node, ui::NodeRow& row) const;

		// The tables: never copied or moved (GraphDocument is neither), so the addresses the undo bindings hold stay valid.
		DocumentTables m_Tables;
		u32 m_LoadIssueCount = 0;

	private:
		static void DecorateThroughDocument(const void* context, u32 viewIndex, graph::NodeHandle node, ui::NodeRow& row);
	};
} // namespace editor
