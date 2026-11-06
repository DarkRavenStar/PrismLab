// source/editor/NodeSettingsInspector.h
// Inspector widgets generated from engine/reflect type tables. Available when the build has metagen (PRISMLAB_HAS_REFLECT);
// cross builds without a host metagen (Android) keep the hand-written inspector.
#pragma once

#include <span>

#include <editor/Document.h>
#include <editor/NodeSettings.h>
#include <reflect/Registry.h>

namespace editor
{
// Registers the editor's reflected types (call once at start-up). False when reflection is not built in or Finalize failed.
bool RegisterEditorReflection();
bool IsReflectionAvailable();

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
bool DrawNodeSettingsInspector(NodeSettings& settings);

#if defined(PRISMLAB_HAS_REFLECT)
// The same widgets for any reflected struct (bool, numbers, f32 arrays, strings, enums, nested structs; vectors are listed as
// "(container)"). True when the user changed something this frame. Used by the outliner for scene::NodeRecord.
bool DrawReflectedStruct(void* object, const reflect::TypeInfo& type);
#endif
}  // namespace editor
