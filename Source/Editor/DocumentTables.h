// Source/Editor/DocumentTables.h
// DocumentTables: the data of a graph document as public tables, with no virtual functions.
//
// Ownership:
//   - The document class owns one and forwards to the free functions that edit it.
//   - The tables sit in the document by value and never move.
//     The undo history is bound to their addresses on every navigation call.
//     Those are &m_Graph, and the tables for the document's own domain.
//   - So a DocumentTables is neither copied nor moved after construction.

#pragma once

#include <string>
#include <utility>
#include <vector>

#include "Core/StdAllocator.h"
#include "Editor/Document.h"
#include "Editor/NodeFieldEdit.h"
#include "Editor/NodeSettings.h"
#include "Graph/Graph.h"
#include "Undo/UndoHistory.h"

namespace editor
{
	// The UI rows the graph does not store yet, indexed by handle slot. The row tables take the document's allocator; the
	// frame titles are std strings on the global heap.
	struct DocumentSidecar
	{
		explicit DocumentSidecar(core::Allocator allocator)
			: m_Nodes(core::StdAllocator<ui::NodeRow>(allocator))
			, m_NodeTypes(core::StdAllocator<u32>(allocator))
			, m_Sockets(core::StdAllocator<ui::SocketRow>(allocator))
			, m_Frames(core::StdAllocator<ui::FrameRow>(allocator))
		{
		}

		core::StdVector<ui::NodeRow> m_Nodes; // by node slot
		core::StdVector<u32> m_NodeTypes; // by node slot: catalogue index or ui::INVALID_INDEX
		core::StdVector<ui::SocketRow> m_Sockets; // by socket slot
		core::StdVector<ui::FrameRow> m_Frames;
		std::vector<std::string> m_FrameTitles;
	};

	// The canvas view, rebuilt from the graph and the sidecar when DocumentTables::m_Revision moved.
	struct DocumentViewCache
	{
		explicit DocumentViewCache(core::Allocator allocator)
			: m_Nodes(core::StdAllocator<ui::NodeRow>(allocator))
			, m_Sockets(core::StdAllocator<ui::SocketRow>(allocator))
			, m_TypeCompatibility(core::StdAllocator<u8>(allocator))
			, m_Links(core::StdAllocator<ui::LinkRow>(allocator))
			, m_SocketHandles(core::StdAllocator<graph::SocketHandle>(allocator))
			, m_LinkHandles(core::StdAllocator<graph::LinkHandle>(allocator))
			, m_NodeTypes(core::StdAllocator<u32>(allocator))
			, m_SocketToView(core::StdAllocator<u32>(allocator))
			, m_OutputScratch(core::StdAllocator<graph::SocketHandle>(allocator))
			, m_InputScratch(core::StdAllocator<graph::SocketHandle>(allocator))
		{
		}

		// 0 = nothing valid: the next EnsureView rebuilds
		u32 m_BuiltRevision = 0;
		// Value edits (BumpValueRevision) since the view was built, as view socket indices. While m_IsPatchable, EnsureView
		// refreshes just these rows (O(dirty log N)) instead of rebuilding the whole view (O(N + S + L)); any other change
		// (BumpRevision) clears the flag and the next EnsureView rebuilds.
		std::vector<u32> m_DirtySockets;
		bool m_IsPatchable = false;
		// how often EnsureView rebuilt and patched (tests and the performance panel)
		u32 m_RebuildCount = 0;
		u32 m_PatchCount = 0;
		core::StdVector<ui::NodeRow> m_Nodes;
		core::StdVector<ui::SocketRow> m_Sockets;
		// [from * type count + to], from m_Graph.m_TypeRules
		core::StdVector<u8> m_TypeCompatibility;
		core::StdVector<ui::LinkRow> m_Links;
		std::vector<graph::NodeHandle> m_NodeHandles; // std::vector: graph::ListNodes fills it
		core::StdVector<graph::SocketHandle> m_SocketHandles;
		core::StdVector<graph::LinkHandle> m_LinkHandles;
		core::StdVector<u32> m_NodeTypes;
		// Scratch of the full rebuild (EnsureView), kept so a rebuild takes nothing from the heap once the capacities have
		// settled: a material document rebuilds the view after every recompile, that is on every frame of a value drag.
		core::StdVector<u32> m_SocketToView;
		core::StdVector<graph::SocketHandle> m_OutputScratch;
		core::StdVector<graph::SocketHandle> m_InputScratch;
		std::vector<graph::LinkHandle> m_LinkScratch; // std::vector: graph::ListLinks fills it, like m_NodeHandles
	};

	// Lets the owner of the tables adjust the row the canvas sees (thumbnail, error flag) without touching the stored
	// sidecar. A function pointer and its context, not a virtual call: the tables stay plain data.
	struct ViewDecorator
	{
		void (*m_Decorate)(const void* context, u32 viewIndex, graph::NodeHandle node, ui::NodeRow& row) = nullptr;
		const void* m_Context = nullptr;
	};

	struct DocumentTables
	{
		// `allocator` holds the sidecar and view rows and must outlive the tables; the graph keeps the one it was created
		// with (graph::GraphDesc::m_Allocator). The tables own the graph and destroy it.
		DocumentTables
		(
			const char* name,
			const std::vector<NodeType>* types,
			graph::Graph&& graphValue,
			core::Allocator allocator = core::HeapAllocator()
		)
			: m_Name(name)
			, m_Types(types)
			, m_Graph(std::move(graphValue))
			, m_Sidecar(allocator)
			, m_View(allocator)
		{
		}

		~DocumentTables()
		{
			graph::DestroyGraph(m_Graph);
		}

		DocumentTables(const DocumentTables&) = delete;

		DocumentTables& operator=(const DocumentTables&) = delete;

		const char* m_Name;
		const std::vector<NodeType>* m_Types; // outlives the document
		graph::Graph m_Graph; // topology, type rules and the undo history of the document
		DocumentSidecar m_Sidecar;
		u32 m_Revision = 1; // increases with every change
		u32 m_LastNodeKey = 0; // ui::NodeRow::m_Key of the newest node
		mutable DocumentViewCache m_View; // a cache: rebuilt by a const call
		ViewDecorator m_ViewDecorator;
	};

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

	// GRAPH_DOCUMENT_CHANGES's m_Apply: writes one side of a document change into the sidecar. `context` is the
	// DocumentTables the change is bound to.
	undo::UndoError ApplyDocumentChange
	(
		void* context,
		const undo::UndoHistory& history,
		const undo::UndoChange& change,
		undo::ApplyDirection direction
	);

	// Both domains of the tree, bound to the tables, for every navigation call. The bindings point into the tables, so they
	// are valid only while the tables stay where they are.
	struct DocumentBindings
	{
		undo::DomainBinding m_Items[2];

		operator std::span<const undo::DomainBinding>() const
		{
			return m_Items;
		}
	};

	DocumentBindings MakeBindings(DocumentTables& tables);

	// ---- Reading -----------------------------------------------------------------------------------------------------------
	// Rebuilds the view cache when the revision moved. The rows of MakeGraphView stay valid until the next mutating call.
	void EnsureView(const DocumentTables& tables);

	ui::GraphView MakeGraphView(const DocumentTables& tables);

	// `node` is a view index; ui::INVALID_INDEX is returned when it is out of range.
	u32 NodeTypeIndex(const DocumentTables& tables, u32 node);

	// The graph node of view index `viewIndex`; a handle with generation 0 when there is none.
	[[nodiscard]] graph::NodeHandle NodeAt(const DocumentTables& tables, u32 viewIndex);

	// The view index of the node in graph slot `slot`; ui::INVALID_INDEX when there is none.
	u32 FindViewNode(const DocumentTables& tables, u32 slot);

	// The sidecar row of `socket` with the graph's own type id, so the canvas judges links with the table the graph uses.
	ui::SocketRow ViewSocketRow(const DocumentTables& tables, graph::SocketHandle socket);

	// Settings of the node at view index `node` as stored (not the decorated row the canvas draws), for saving a document.
	NodeSettings StoredNodeSettings(const DocumentTables& tables, u32 node);

	// By node slot (the handle index of the graph node), which does not move when the view list has nodes the description
	// skips (a reroute has no catalogue type). A default width stays 0 here, for the file.
	NodeSettings StoredNodeSettingsOfSlot(const DocumentTables& tables, u32 slot);

	// ---- Building and loading (no undo entries; follow with ResetDocumentHistory) ----------------------------------------------
	void BumpRevision(DocumentTables& tables);

	// Most socket rows a run of value edits patches before the view is rebuilt instead.
	inline constexpr u32 MAX_PATCHED_SOCKETS = 64;

	// A change to the stored values of the inputs `viewSockets` and nothing else (no row added, removed, moved or relinked): it
	// moves the revision like BumpRevision but lets EnsureView patch just those socket rows and their card rows. The indices
	// are those of the view that is current at the call.
	void BumpValueRevision(DocumentTables& tables, std::span<const u32> viewSockets);

	void GrowSidecar(DocumentTables& tables, u32 nodeSlots, u32 socketSlots);

	void RebindFrameTitles(DocumentTables& tables);

	// Creates the graph node and its sidecar rows. Outputs first, then inputs (the canvas order). Returns the node slot, or
	// ui::INVALID_INDEX when the graph is full.
	u32 CreateNode
	(
		DocumentTables& tables,
		const ui::NodeRow& row,
		u32 nodeType,
		const std::vector<ui::SocketRow>& outputs,
		const std::vector<ui::SocketRow>& inputs,
		const std::vector<graph::SocketTypeID>* outputTypes = nullptr,
		const std::vector<graph::SocketTypeID>* inputTypes = nullptr
	);

	// CreateNode for rows built from node type `typeIndex`, with its socket type ids; any other index is a reroute.
	u32 CreateNodeFromRows(DocumentTables& tables, const NodeRows& rows, u32 typeIndex);

	// Forgets the undo tree: the current state becomes the saved root.
	void ResetDocumentHistory(DocumentTables& tables);

	void SetStoredNodeSettings(DocumentTables& tables, u32 node, const NodeSettings& settings);

	// `title` is copied and replaces frame.m_Title.
	void AddStoredFrame(DocumentTables& tables, const ui::FrameRow& frame, const std::string& title);

	// ---- Undo records ------------------------------------------------------------------------------------------------------
	// Closes an edit's undo step, then drops the oldest states past the history's step limit.
	void EndEditStep(DocumentTables& tables);

	// A refused edit leaves no step: the open step is reverted and dropped.
	void CancelEditStep(DocumentTables& tables);

	// After a navigation: frame titles point at the restored strings and the revision moves.
	bool FinishNavigation(DocumentTables& tables, undo::UndoError error);

	// Record the sidecar row of `slot` against its copy taken before the edit (only the changed bytes).
	void RecordNodeRow(DocumentTables& tables, u32 slot, const ui::NodeRow& before);

	void RecordSocketRow(DocumentTables& tables, u32 slot, const ui::SocketRow& before);

	// Record the frame table against its copy taken before the edit.
	void RecordFrames
	(
		DocumentTables& tables,
		std::span<const ui::FrameRow> beforeFrames,
		const std::vector<std::string>& beforeTitles
	);

	// ---- Edits: the behaviour of the IDocument functions of the same names -------------------------------------------------------
	u32 AddNode(DocumentTables& tables, u32 nodeType, ui::Vec2 pos);

	u32 AddLinkedNode(DocumentTables& tables, u32 nodeType, ui::Vec2 pos, u32 fromSocket);

	u32 AddReroute(DocumentTables& tables, ui::Vec2 pos, ui::SocketType type);

	// `insertion` has passed CanInsertNodes for the document that owns the tables; with no node nothing changes.
	InsertionResult InsertNodes(DocumentTables& tables, const NodeInsertion& insertion, const char* undoLabel);

	void MoveSelection(DocumentTables& tables, std::span<const u32> nodes, std::span<const u32> frames, ui::Vec2 delta);

	bool InsertNodeInLink(DocumentTables& tables, const ui::LinkInsert& insert, ui::Vec2 delta);

	bool Connect(DocumentTables& tables, u32 outputSocket, u32 inputSocket);

	// Connect and MoveLink: one command group that removes `movedLink` (when valid) and the link already feeding the input,
	// adds the new one, and cancels the whole group when the graph refuses it.
	bool ConnectReplacing(DocumentTables& tables, u32 outputSocket, u32 inputSocket, u32 movedLink, const char* label);

	void DisconnectLinks(DocumentTables& tables, std::span<const u32> links);

	bool MoveLink(DocumentTables& tables, u32 link, u32 outputSocket, u32 inputSocket);

	void RemoveSelection
	(
		DocumentTables& tables,
		const ui::SelectionBitset& nodes,
		const ui::SelectionBitset& frames,
		const char* undoLabel
	);

	void DeleteAndReconnect(DocumentTables& tables, const ui::SelectionBitset& nodes);

	void ToggleFlag(DocumentTables& tables, const ui::SelectionBitset& nodes, u32 flag);

	void SetActiveNode(DocumentTables& tables, u32 node);

	void SetNodeWidth(DocumentTables& tables, u32 node, f32 width);

	void EditNodeFields
	(
		DocumentTables& tables,
		u32 node,
		const ui::SelectionBitset& selection,
		std::span<const ui::FieldEdit> edits
	);

	void SetSocketComponent(DocumentTables& tables, u32 socket, u32 component, f32 value);

	void SetSocketColor(DocumentTables& tables, u32 socket, const ui::ColorRGBA& color);

	void WrapInFrame(DocumentTables& tables, const ui::SelectionBitset& nodes, const char* title);

	// An input (view socket index) and the declared default it goes back to: FindInputDefault of the owning document,
	// after CanResetSocket accepted it.
	struct SocketReset
	{
		u32 m_Socket;
		const SocketDeclaration* m_Declaration;
	};

	void ResetSocketsToDefault(DocumentTables& tables, std::span<const SocketReset> resets);

	void ResetSocketComponent(DocumentTables& tables, const SocketReset& reset, u32 component);

	// ---- History ------------------------------------------------------------------------------------------------------------
	bool Undo(DocumentTables& tables);

	bool Redo(DocumentTables& tables);

	bool JumpToStep(DocumentTables& tables, u32 step);

	// A drag ended: a step that changed nothing is dropped, and the next edit of the same field is a new step.
	void EndCoalescing(DocumentTables& tables);
} // namespace editor
