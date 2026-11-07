// source/editor/NodeSettingsInspector.cpp
// Reflection-driven inspector: one ImGui widget per field of a reflect::TypeInfo, attributes decide the drag range and tooltip.
#include <cstdlib>
#include <string>

#include <editor/NodeSettingsInspector.h>
#include <scene/SceneJson.h>
#include <ui/Canvas.h>
#include <ui/Inspector.h>

#include "imgui.h"

#if defined(PRISMLAB_HAS_REFLECT)
#include <reflect/Registry.h>

REFLECT_DECLARE_MODULE(prismlab_editor_lib);
#endif

namespace editor
{
NodeSettings ReadNodeSettings(const ui::NodeRow& row)
{
    NodeSettings settings;
    settings.m_ShowThumbnail = (row.m_Flags & ui::NODE_SHOW_PREVIEW) != 0;
    settings.m_IsBypassed = (row.m_Flags & ui::NODE_BYPASSED) != 0;
    settings.m_IsCollapsed = (row.m_Flags & ui::NODE_COLLAPSED) != 0;
    settings.m_IsActive = (row.m_Flags & ui::NODE_ACTIVE) != 0;
    settings.m_Width = row.m_Width > 0.0f ? row.m_Width : ui::NODE_WIDTH;
    return settings;
}

void ApplyNodeSettings(
    IDocument& doc,
    std::span<const u8> selection,
    u32 node,
    const NodeSettings& before,
    const NodeSettings& after
)
{
    if (before.m_ShowThumbnail != after.m_ShowThumbnail)
    {
        doc.ToggleFlag(selection, ui::NODE_SHOW_PREVIEW);
    }
    if (before.m_IsBypassed != after.m_IsBypassed)
    {
        doc.ToggleFlag(selection, ui::NODE_BYPASSED);
    }
    if (before.m_IsCollapsed != after.m_IsCollapsed)
    {
        doc.ToggleFlag(selection, ui::NODE_COLLAPSED);
    }
    if (before.m_IsActive != after.m_IsActive)
    {
        doc.SetActiveNode(after.m_IsActive ? node : ui::INVALID_INDEX);
    }
    if (before.m_Width != after.m_Width)
    {
        doc.SetNodeWidth(node, after.m_Width);
    }
}

#if defined(PRISMLAB_HAS_REFLECT)
bool RegisterEditorReflection(reflect::Registry& registry)
{
    MetaRegister_prismlab_editor_lib(registry);
    scene::RegisterSceneReflection(registry);  // NodeRecord, LocalTransform, SceneTables: the outliner inspector and the scene file
    return true;
}

bool BindNodeSettingsInspector(NodeSettingsInspector& inspector, const reflect::Registry& registry)
{
    inspector.m_Type = reflect::FindType(registry, "editor::NodeSettings");
    inspector.m_Rows.clear();
    if (inspector.m_Type != nullptr)
    {
        ui::BuildInspectorRows(*inspector.m_Type, inspector.m_Rows);
    }
    return inspector.m_Type != nullptr;
}

bool IsReflectionAvailable(const NodeSettingsInspector& inspector)
{
    return inspector.m_Type != nullptr;
}

bool DrawNodeSettingsInspector(const NodeSettingsInspector& inspector, NodeSettings& settings)
{
    if (inspector.m_Type == nullptr)
    {
        return false;
    }
    // The generic inspector (ui/Inspector.h) returns the edits; this panel applies them to its copy at once and the
    // workspace turns the difference into undoable document commands.
    std::vector<ui::FieldEdit> edits;
    ui::DrawInspector(inspector.m_Rows, &settings, inspector.m_Type->m_Id, edits);
    for (const ui::FieldEdit& edit : edits)
    {
        ui::ApplyFieldEdit(&settings, edit, true);
    }
    return !edits.empty();
}
#else
bool RegisterEditorReflection(reflect::Registry&)
{
    return false;
}

bool BindNodeSettingsInspector(NodeSettingsInspector&, const reflect::Registry&)
{
    return false;
}

bool IsReflectionAvailable(const NodeSettingsInspector&)
{
    return false;
}

bool DrawNodeSettingsInspector(const NodeSettingsInspector&, NodeSettings&)
{
    return false;
}
#endif
}  // namespace editor
