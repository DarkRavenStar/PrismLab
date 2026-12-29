// Source/Editor/NodeClipboard.h
// Copy, cut, paste and duplicate of nodes.
//
// Clipboard text:
//   - It is the document format (DocumentFile.h) without frames.
//   - It holds the copied nodes with their settings and input values, and the links among them.
//   - A link to a node outside the copy is not in it.
//   - So neither paste nor duplicate adds, moves or removes a link of an existing node.
//
// m_Type:
//   - It is "<document type> nodes" (ClipboardType).
//   - So a saved document is not taken for a clipboard text.
//   - The nodes of one type of document do not go into another.
//
// Values:
//   - A DocumentValue of this text holds the stored numbers of the input's row (ui::SocketRow).
//   - A colour is r, g, b, a.
//   - A vector has its components in [0] onwards, as many as its node type declares (m_ComponentCount), as in a saved document.
//   - Any other input has its number in [0].
//
// Other values:
//   - The remaining numbers are 0.
//   - A reroute is a node of type "Reroute" with one value, its socket type in [0].
//
// USAGE:
//   const editor::DocumentFile copy = editor::CopyNodes(source, canvas.m_IsNodeSelected);
//   std::vector<std::string> skippedTypes;
//   editor::NodeInsertion insertion =
//       editor::PlanNodeInsertion(copy, target.NodeTypes(), target.CanAddReroute(), skippedTypes);
//
//   editor::MoveInsertion(insertion, editor::ChoosePasteDelta(insertion, nullptr, target.View().m_Nodes));
//   target.InsertNodes(insertion, editor::PASTE_STEP_LABEL);
//
// Who calls it:
//   - The editor's commands (Workspace.cpp, GraphPanel.cpp) through the functions on the workspace below.
//   - Tests.

#pragma once

#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "Core/BasicTypes.h"
#include "Editor/Document.h"
#include "Editor/DocumentFile.h"
#include "Reflect/Registry.h"

namespace editor
{
	// DocumentNode::m_Type of a reroute
	inline constexpr const char* REROUTE_CLIPBOARD_NAME = "Reroute";
	// How far a paste away from the cursor, and a duplicate, go from the originals along each axis, in canvas units.
	inline constexpr f32 PASTE_OFFSET = 48.0f;
	// The most steps of PASTE_OFFSET such a copy moves while it looks for a free place.
	inline constexpr u32 MAXIMUM_PASTE_STEP_COUNT = 64;
	// Limits of a clipboard text: more than this is refused, so that foreign text cannot stall the editor.
	inline constexpr u32 MAXIMUM_CLIPBOARD_NODE_COUNT = 4096;
	inline constexpr std::size_t MAXIMUM_CLIPBOARD_BYTE_COUNT = 16u * 1024u * 1024u;
	// The largest distance of a pasted node from the origin along an axis, in canvas units.
	inline constexpr f32 MAXIMUM_CLIPBOARD_COORDINATE = 1.0e6f;

	// DocumentFile::m_Type of the clipboard text of `document`.
	std::string ClipboardType(const IDocument& document);

	// The nodes of `document` marked in `selection` (by view index) with the links among them, in view order. A node that
	// is neither a reroute nor of a type in NodeTypes() is left out.
	DocumentFile CopyNodes(const IDocument& document, const ui::SelectionBitset& selection);

	// Reads a clipboard text whose m_Type is `type`. False with the first problem in `error`, `file` untouched: not JSON,
	// not this format, a newer version, another type, no node, too much text or too many nodes, an index out of range, two
	// links into one input, a number that is not finite, or a value that does not list exactly the four numbers of
	// DocumentValue::m_Value.
	bool ReadClipboardText
	(
		const reflect::Registry& registry,
		std::string_view text,
		std::string_view type,
		DocumentFile& file,
		std::string* error
	);

	// The nodes of `file` that a document with `nodeTypes` can add, at the positions of the file, with their values and
	// the links among them. `file` is a result of CopyNodes or ReadClipboardText. `skippedTypes` receives each node type
	// the document does not have, once; those nodes and their links are left out. A copy is never the active node.
	NodeInsertion PlanNodeInsertion
	(
		const DocumentFile& file,
		const std::vector<NodeType>& nodeTypes,
		bool canAddReroute,
		std::vector<std::string>& skippedTypes
	);

	// How far to move `insertion`. With `cursorWorld`, the top left corner of its nodes goes there. Without, it moves
	// PASTE_OFFSET down and right, and further in the same steps (at most MAXIMUM_PASTE_STEP_COUNT of them) while a node
	// would land exactly on one of `existingNodes`.
	ui::Vec2 ChoosePasteDelta
	(
		const NodeInsertion& insertion,
		const ui::Vec2* cursorWorld,
		std::span<const ui::NodeRow> existingNodes
	);

	void MoveInsertion(NodeInsertion& insertion, ui::Vec2 delta);

	// `position` for a new node, moved PASTE_OFFSET down and right in the same steps while it would cover the top left
	// corner of one of `existingNodes`.
	ui::Vec2 ChooseFreePosition(ui::Vec2 position, std::span<const ui::NodeRow> existingNodes);

	struct Workspace;

	// The commands on the open document and the canvas selection.
	// They use the system clipboard of the current ImGui context and put the outcome in the workspace log.
	//
	// Commands:
	//   - Pasted and duplicated nodes become the selection.
	//   - Cut, paste and duplicate are one undo step each.
	//
	// Returns false, with the clipboard unchanged, when nothing is selected or the selection cannot be written so that a paste
	// reads it.
	bool CopySelectedNodes(Workspace& workspace);

	// Removes the selected nodes only after CopySelectedNodes succeeded. Selected frames stay.
	void CutSelectedNodes(Workspace& workspace);

	// `cursorWorld`: the world position under the pointer when it is over the canvas, else null.
	void PasteClipboardNodes(Workspace& workspace, const ui::Vec2* cursorWorld);

	// Leaves the clipboard as it is.
	void DuplicateSelectedNodes(Workspace& workspace);
} // namespace editor
