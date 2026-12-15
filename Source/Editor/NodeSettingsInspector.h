// Source/Editor/NodeSettingsInspector.h
// Inspector widgets generated from Source/Reflect type tables.

#pragma once

#include <span>
#include <vector>

#include "Editor/Document.h"
#include "Editor/NodeSettings.h"
#include "UI/Inspector.h"

namespace reflect
{
	struct TypeInfo;
	struct Registry;
}  // namespace reflect

namespace editor
{
	// The inspector's view of the application's registry: the reflected type it draws. Owned by the Workspace.
	struct NodeSettingsInspector
	{
		const reflect::TypeInfo* m_Type = nullptr;
		std::vector<ui::InspectorRow> m_Rows; // built once from m_Type (UI/Inspector.h)
	};

	// Adds the editor's reflected types to `registry` (the application calls this once at start-up, before Finalize).
	// The generated registration code is part of every build, so this cannot fail.
	void RegisterEditorReflection(reflect::Registry& registry);

	// Looks the NodeSettings type up in a finalized registry. False when the type is missing from the registry.
	bool BindNodeSettingsInspector
	(
		NodeSettingsInspector& inspector,
		const reflect::Registry& registry
	);

	bool IsReflectionAvailable(const NodeSettingsInspector& inspector);

	// Settings of a node as the canvas row shows them.
	NodeSettings ReadNodeSettings(const ui::NodeRow& row);

	// The settings as the row stores them: a width of 0, which stands for the default width, stays 0. Undo steps are
	// made from and applied to these, so that they put back exactly what was there.
	NodeSettings ReadStoredNodeSettings(const ui::NodeRow& row);

	// The inverse of ReadNodeSettings: stores `settings` in the row (flags and width). It does not clear the active flag of other
	// nodes; PlanNodeFieldChanges (NodeFieldEdit.h) records those as changes of their own.
	void WriteNodeSettings(ui::NodeRow& row, const NodeSettings& settings);

	// Draws one widget per reflected field of NodeSettings (checkbox, drag, combo, nested struct). Appends one ui::FieldEdit per
	// field the user changed this frame to `edits` (also applied to `settings`, so the next widgets of the frame see it); the
	// document turns them into undo steps (IDocument::EditNodeFields). True when something changed. Returns false and draws
	// nothing when reflection is not available.
	bool DrawNodeSettingsInspector
	(
		const NodeSettingsInspector& inspector,
		NodeSettings& settings,
		std::vector<ui::FieldEdit>& edits
	);
} // namespace editor
