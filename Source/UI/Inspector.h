// Source/UI/Inspector.h
// A generic inspector over reflected structs: one row per field, drawn with ImGui, edits returned as byte records.
//
// How it works:
//   - BuildInspectorRows turns a reflect::TypeInfo into plain rows (host-free: no ImGui call, testable).
//   - DrawInspector walks the rows with ImGui and returns FieldEdit records instead of writing through.
//   - So the caller can put each edit in the undo tree (Source/Undo, a byte patch per field).
//   - Or it applies the edit at once with ApplyFieldEdit.
//
// Attributes:
//   - A new field on a tagged struct changes the rows with no inspector code.
//   - Attributes read: min, max, step, tooltip.
//   - The type attribute `stats` marks a statistics struct: every row is read-only.
//
// USAGE:
//   std::vector<ui::InspectorRow> rows;  ui::BuildInspectorRows(*type, rows);      // once per type
//   ui::FieldEdits edits;                                                          // kept between frames
//   ui::ClearFieldEdits(edits);
//   ui::DrawInspector(rows, &object, type->m_Id, edits);                           // every frame, inside a window
//   for (const ui::FieldEdit& edit : ui::EditsOf(edits)) { ui::ApplyFieldEdit(&object, edit, true); }
//
// Who calls it: the node settings inspector (editor), the stats panel, the frame graph and model viewer panels.

#pragma once

#include <span>
#include <string>
#include <vector>

#include "Core/BasicTypes.h"
#include "Reflect/Registry.h"

namespace ui
{
	struct WidgetTable;

	enum class InspectorWidget : u8
	{
		CHECKBOX,
		DRAG_FLOAT,
		DRAG_FLOAT_ARRAY, // f32 name[N]: N drag fields, up to four to a line (a position, a scale)
		DRAG_INT,
		COMBO,
		GROUP_BEGIN, // a nested struct: the rows up to the matching GROUP_END belong to it
		GROUP_END,
		READ_ONLY_TEXT, // statistics, strings, anything without an editor
	};

	struct InspectorRow
	{
		InspectorWidget m_Widget = InspectorWidget::READ_ONLY_TEXT;
		std::string m_Label; // "m_SpecularSize" -> "Specular Size"
		std::string m_FieldPath; // "m_Position.x": names from the root struct, joined by '.'
		std::string m_Tooltip;
		// of one element for a container; null for GROUP_END
		const reflect::TypeInfo* m_FieldType = nullptr;
		u32 m_Offset = 0; // bytes from the root object
		reflect::ContainerType m_Container = reflect::ContainerType::NONE;
		u32 m_ElementCount = 1; // ARRAY: N
		// VECTOR: its length and its elements
		const reflect::VectorOperations* m_VectorOperations = nullptr;
		f64 m_Minimum = 0.0;
		// minimum == maximum == 0: no range. A field that declares one of "min" and "max" gets the limit of its type
		// for the other.
		f64 m_Maximum = 0.0;
		f64 m_Step = 0.05;
		bool m_IsReadOnly = false;
	};

	// One user edit of one field, in bytes: enough to apply, undo and redo it without knowing the type.
	struct FieldEdit
	{
		u64 m_TypeId = 0; // id of the root struct
		std::string m_FieldPath;
		u32 m_Offset = 0;
		std::vector<u8> m_OldBytes;
		std::vector<u8> m_NewBytes;
	};

	// The edits of a frame, kept by the caller from frame to frame: the first m_Count rows are this frame's, and the rows
	// behind them keep their memory, so a drag that edits a field on every frame takes nothing from the heap once the rows
	// have their size.
	struct FieldEdits
	{
		std::vector<FieldEdit> m_Rows;
		u32 m_Count = 0;
		// Where DrawInspector records its controls as "Inspector/<ImGui call>/<label>" (UI/WidgetTable.h); null: nowhere.
		ui::WidgetTable* m_Widgets = nullptr; // not owned
	};

	// Drops the edits; the rows keep their memory.
	void ClearFieldEdits(FieldEdits& edits);

	// A row for one more edit (a reused one when there is one), every field to be written by the caller.
	FieldEdit& AppendFieldEdit(FieldEdits& edits);

	std::span<const FieldEdit> EditsOf(const FieldEdits& edits);

	// Rows of `type` in field order, nested structs as GROUP_BEGIN ... GROUP_END. Transient fields are skipped; containers
	// are listed read-only.
	void BuildInspectorRows(const reflect::TypeInfo& type, std::vector<InspectorRow>& rows);

	// "m_SpecularSize" -> "Specular Size".
	std::string InspectorLabel(const char* fieldName);

	// The text a read-only row shows for `object`: the value, a container as the list "[a, b]" (ending in "..." when it
	// does not fit `buffer`), "(TypeName)" for a type without a text form. The result points into `buffer`, into a string
	// of the object or to constant text. Takes nothing from the heap.
	const char* InspectorValueText(const InspectorRow& row, const void* object, std::span<char> buffer);

	// Writes the new (isForward) or old bytes of `edit` into `object`.
	void ApplyFieldEdit(void* object, const FieldEdit& edit, bool isForward);

	// True while a text field has lost the keyboard and has not been drawn since: Dear ImGui gives the typed text to the next
	// widget drawn with the same ID. The rows of every object have the same IDs, so an inspector that is about to show another
	// object first draws the previous one once more.
	bool HasUnappliedText();

	// True while a slider or a number is held for the arrow keys (Space on it, until Space or Enter lets it go). As with the
	// mouse button of a drag, its changes are one undo step until then.
	bool IsValueHeldByKeyboard();

	// True in the frame in which a control becomes active. That control changes nothing in this frame yet: a change reported
	// now is text typed into another field, applied because that field lost the keyboard.
	bool IsControlJustTaken();

	// True when the mouse button was just released from the second click of a double click. A question drawn where the button
	// that opened it was, or where the previous question was, must not take that click as its answer.
	bool IsDoubleClickEnding();

	// Draws the name of a field and moves on to `columnX`, where its control starts (as ImGui::SameLine counts it). A name that
	// does not fit before the column ends in "..." and shows whole as a tooltip.
	void DrawFieldName(const char* name, f32 columnX);

	// Draws the rows for `object` (ImGui, inside a window). Appends one FieldEdit per widget the user changed this frame to
	// `edits`; `object` itself is not modified. Returns true when something was appended. `rootTypeId` fills FieldEdit::m_TypeId.
	bool DrawInspector(std::span<const InspectorRow> rows, const void* object, u64 rootTypeId, FieldEdits& edits);
} // namespace ui
