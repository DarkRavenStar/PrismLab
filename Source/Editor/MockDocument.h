// Source/Editor/MockDocument.h
// MockDocument: plain arrays behind IDocument, with an undo tree (Source/Undo) that records what each edit changed in the
// row tables (undo::RecordRowsDiff against a copy taken before the edit). Used by the demo scenes (DemoScenes.cpp) and as
// the comparison backend of the document tests.

#pragma once

#include <string>
#include <vector>

#include "Editor/Document.h"
#include "Editor/MockNodeTypes.h"
#include "Editor/NodeFieldEdit.h"
#include "UI/Canvas.h"
#include "Undo/UndoHistory.h"

namespace editor
{
	// Frame titles need stable storage because FrameRow holds a const char*.
	struct MockGraphRows
	{
		std::vector<ui::NodeRow> m_Nodes;
		std::vector<u32> m_NodeTypes;
		std::vector<ui::SocketRow> m_Sockets;
		std::vector<ui::LinkRow> m_Links;
		std::vector<ui::FrameRow> m_Frames;
		std::vector<std::string> m_FrameTitles;
	};

	// The mock's undo operations (UndoChange::m_Op of MOCK_DOCUMENT_CHANGES): one per row table of MockGraphRows.
	// FRAME_TITLES holds the titles as text, every title followed by a zero byte (strings are not plain rows).
	enum class MockDocumentOp : u16
	{
		NODES,
		NODE_TYPES,
		SOCKETS,
		LINKS,
		FRAMES,
		FRAME_TITLES,
		COUNT,
	};

	extern const undo::ChangeDomain MOCK_DOCUMENT_CHANGES;

	class MockDocument final : public IDocument
	{
	public:
		// The name is borrowed and must outlive the document.
		explicit MockDocument(const char* name)
			: m_Name(name) {}

		ui::GraphView View() const override;

		const char* Name() const override
		{
			return m_Name;
		}

		// An unknown `node` gives ui::INVALID_INDEX, as DocumentTables does.
		u32 NodeTypeIndex(u32 node) const override
		{
			return node < m_Rows.m_NodeTypes.size() ? m_Rows.m_NodeTypes[node] : ui::INVALID_INDEX;
		}

		const std::vector<NodeType>& NodeTypes() const override
		{
			return MockNodeTypes();
		}

		u32 AddNode(u32 nodeType, ui::Vec2 position) override;

		u32 AddLinkedNode(u32 nodeType, ui::Vec2 position, u32 fromSocket) override;

		u32 AddReroute(ui::Vec2 position, ui::SocketType type) override;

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
			return undo::CanUndo(m_History);
		}

		bool CanRedo() const override
		{
			return undo::CanRedo(m_History);
		}

		const char* UndoLabel() const override
		{
			return undo::UndoLabel(m_History);
		}

		const char* RedoLabel() const override
		{
			return undo::RedoLabel(m_History);
		}

		bool Undo() override;

		bool Redo() override;

		const undo::UndoHistory* History() const override
		{
			return &m_History;
		}

		bool JumpToStep(u32 step) override;

		void EndCoalescing() override; // a drag that ended where it began leaves no step

		bool IsModified() const override
		{
			return undo::IsModified(m_History);
		}

		void MarkSaved() override
		{
			undo::MarkSaved(m_History);
		}

		// MOCK_DOCUMENT_CHANGES's m_Apply: writes one side of a change into the row tables of the bound document.
		static undo::UndoError ApplyMockChange
		(
			void* context,
			const undo::UndoHistory& history,
			const undo::UndoChange& change,
			undo::ApplyDirection direction
		);

		u32 Revision() const override
		{
			return m_Revision;
		}

		// Scene building (no undo entry, no revision bump semantics beyond the bump).
		u32 AddFrame(const char* title, ui::Vec2 position, ui::Vec2 size, u8 level);

		void ResetHistory(); // forget undo history after building a scene

		MockGraphRows& Rows()
		{
			return m_Rows;
		}

	private:
		// One edit as one undo step: the constructor copies the rows and opens the step, the destructor records what changed
		// in each table and closes it. `const EditScope edit(*this, "Move");` at the top of an edit function.
		struct EditScope
		{
			MockDocument& m_Document;
			EditScope(MockDocument& document, const char* label, u64 coalesceKey = undo::NO_COALESCE_KEY);

			~EditScope();

			EditScope(const EditScope&) = delete;

			EditScope& operator=(const EditScope&) = delete;
		};

		// The row changes of an edit, called inside its EditScope. `nodeTypeIndex` is a valid index of MockNodeTypes().
		u32 AppendNode(u32 nodeTypeIndex, ui::Vec2 position);

		// Appends the sockets and the node of `rows`; `typeIndex` is ui::INVALID_INDEX for a reroute. Returns the node.
		u32 AppendRows(const NodeRows& rows, u32 typeIndex);

		void ReplaceInputLink(u32 outputSocket, u32 inputSocket);

		// Drops the marked nodes with their sockets and links, and the marked frames.
		void RemoveRows(const ui::SelectionBitset& nodes, const ui::SelectionBitset& frames);

		void RebindFrameTitles(); // FrameRow titles point into m_FrameTitles; fix them after copies

		bool FinishNavigation(undo::UndoError error);

		undo::DomainBinding Binding()
		{
			return { &MOCK_DOCUMENT_CHANGES, this };
		}

		const char* m_Name;
		MockGraphRows m_Rows;
		MockGraphRows m_Before; // the rows when the open edit began (scratch of EditScope)
		undo::UndoHistory m_History = undo::CreateHistory(undo::DEFAULT_STEP_LIMIT);
		u32 m_Revision = 0;
		u32 m_LastNodeKey = 0;
	};
} // namespace editor
