// source/editor/NodeSettingsInspector.h
// Inspector widgets generated from engine/reflect type tables. Available when the build has metagen (PRISMLAB_HAS_REFLECT);
// cross builds without a host metagen (Android) keep the hand-written inspector.
#pragma once

#include <span>
#include <vector>

#include <editor/Document.h>
#include <editor/NodeSettings.h>
#include <ui/Inspector.h>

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
    std::vector<ui::InspectorRow> m_Rows;  // built once from m_Type (ui/Inspector.h)
};

// Adds the editor's reflected types to `registry` (the application calls this once at start-up, before Finalize).
// False when reflection is not built in.
bool RegisterEditorReflection(reflect::Registry& registry);
// Looks the NodeSettings type up in a finalized registry. False when reflection is not built in or the type is missing.
bool BindNodeSettingsInspector(NodeSettingsInspector& inspector, const reflect::Registry& registry);
bool IsReflectionAvailable(const NodeSettingsInspector& inspector);

// Settings of a node as the canvas row shows them.
NodeSettings ReadNodeSettings(const ui::NodeRow& row);
// Applies the differences between `before` and `after` to the document (undoable): flags on every selected node,
// the active node, the width of `node`.
void ApplyNodeSettings
(
    IDocument& document,
    std::span<const u8> selection,
    u32 node,
    const NodeSettings& before,
    const NodeSettings& after
);

// Draws one widget per reflected field of NodeSettings (checkbox, drag, combo, nested struct). True when the user changed
// something this frame. Returns false and draws nothing when reflection is not available.
bool DrawNodeSettingsInspector(const NodeSettingsInspector& inspector, NodeSettings& settings);
}  // namespace editor
