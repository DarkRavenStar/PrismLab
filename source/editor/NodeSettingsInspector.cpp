// source/editor/NodeSettingsInspector.cpp
// Reflection-driven inspector: one ImGui widget per field of a reflect::TypeInfo, attributes decide the drag range and tooltip.
#include <cstdlib>
#include <string>

#include <editor/NodeSettingsInspector.h>
#include <scene/SceneJson.h>
#include <ui/Canvas.h>
#include <ui/Inspector.h>
#if defined(PRISMLAB_HAS_REFLECT)
#include <ui/UiReflection.h>
#endif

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

void WriteNodeSettings(ui::NodeRow& row, const NodeSettings& settings)
{
    const auto setFlag = [&row](u32 flag, bool isOn)
    {
        row.m_Flags = isOn ? (row.m_Flags | flag) : (row.m_Flags & ~flag);
    };
    setFlag(ui::NODE_SHOW_PREVIEW, settings.m_ShowThumbnail);
    setFlag(ui::NODE_BYPASSED, settings.m_IsBypassed);
    setFlag(ui::NODE_COLLAPSED, settings.m_IsCollapsed);
    setFlag(ui::NODE_ACTIVE, settings.m_IsActive);
    row.m_Width = settings.m_Width;
}

#if defined(PRISMLAB_HAS_REFLECT)
bool RegisterEditorReflection(reflect::Registry& registry)
{
    MetaRegister_prismlab_editor_lib(registry);
    ui::RegisterUiReflection(registry);  // CanvasStats (plotted in the trace), FontSettings, TextStyle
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

bool DrawNodeSettingsInspector(const NodeSettingsInspector& inspector, NodeSettings& settings, std::vector<ui::FieldEdit>& edits)
{
    if (inspector.m_Type == nullptr)
    {
        return false;
    }
    // The generic inspector (ui/Inspector.h) returns the edits; this panel applies them to its copy at once and the
    // workspace hands them to the document as field-level undo steps (NodeFieldEdit.h).
    const size_t firstEdit = edits.size();
    ui::DrawInspector(inspector.m_Rows, &settings, inspector.m_Type->m_Id, edits);
    for (size_t i = firstEdit; i < edits.size(); ++i)
    {
        ui::ApplyFieldEdit(&settings, edits[i], true);
    }
    return edits.size() > firstEdit;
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

bool DrawNodeSettingsInspector(const NodeSettingsInspector&, NodeSettings&, std::vector<ui::FieldEdit>&)
{
    return false;
}
#endif
}  // namespace editor
