// source/editor/inspector_reflect.cpp
// Reflection-driven inspector: one ImGui widget per field of a reflect::TypeInfo, attributes decide the drag range and tooltip.
#include <cstdlib>
#include <string>

#include <editor/inspector_reflect.h>
#include <ui/Canvas.h>

#include "imgui.h"

#if defined(PRISMLAB_HAS_REFLECT)
#include <reflect/Registry.h>

REFLECT_DECLARE_MODULE(prismlab_editor_lib);
#endif

namespace editor
{
NodeSettings ReadNodeSettings(const ui::NodeRow& row)
{
    NodeSettings s;
    s.m_Thumbnail = (row.m_Flags & ui::NODE_SHOW_PREVIEW) != 0;
    s.m_Bypass = (row.m_Flags & ui::NODE_BYPASSED) != 0;
    s.m_Collapsed = (row.m_Flags & ui::NODE_COLLAPSED) != 0;
    s.m_Active = (row.m_Flags & ui::NODE_ACTIVE) != 0;
    s.m_Width = row.m_Width > 0.0f ? row.m_Width : ui::NODE_WIDTH;
    return s;
}

void ApplyNodeSettings(
    IDocument& doc,
    std::span<const u8> selection,
    u32 node,
    const NodeSettings& before,
    const NodeSettings& after
)
{
    if (before.m_Thumbnail != after.m_Thumbnail)
    {
        doc.ToggleFlag(selection, ui::NODE_SHOW_PREVIEW);
    }
    if (before.m_Bypass != after.m_Bypass)
    {
        doc.ToggleFlag(selection, ui::NODE_BYPASSED);
    }
    if (before.m_Collapsed != after.m_Collapsed)
    {
        doc.ToggleFlag(selection, ui::NODE_COLLAPSED);
    }
    if (before.m_Active != after.m_Active)
    {
        doc.SetActive(after.m_Active ? node : ui::INVALID_INDEX);
    }
    if (before.m_Width != after.m_Width)
    {
        doc.SetNodeWidth(node, after.m_Width);
    }
}

#if defined(PRISMLAB_HAS_REFLECT)
namespace
{
const reflect::TypeInfo* g_nodeSettingsType = nullptr;

// "m_CardWidth" -> "Card Width"
std::string Label(const char* fieldName)
{
    std::string name = fieldName;
    if (name.rfind("m_", 0) == 0)
    {
        name.erase(0, 2);
    }
    std::string out;
    for (std::size_t i = 0; i < name.size(); ++i)
    {
        if (i > 0 && name[i] >= 'A' && name[i] <= 'Z' && name[i - 1] >= 'a' && name[i - 1] <= 'z')
        {
            out += ' ';
        }
        out += name[i];
    }
    return out;
}

f64 Number(const reflect::FieldInfo& field, const char* key, f64 fallback)
{
    const reflect::Attribute* a = reflect::FindAttribute(field.m_Attributes, field.m_AttributeCount, key);
    return (a && a->m_Value[0]) ? std::strtod(a->m_Value, nullptr) : fallback;
}

bool DrawStruct(void* object, const reflect::TypeInfo& type);

bool DrawField(void* base, const reflect::FieldInfo& field)
{
    unsigned char* address = static_cast<unsigned char*>(base) + field.m_Offset;
    const std::string label = Label(field.m_Name);
    const reflect::TypeInfo* type = field.m_Type;
    if (!type || field.m_Container != reflect::ContainerKind::NONE)
    {
        ImGui::TextDisabled("%s: (container)", label.c_str());
        return false;
    }
    bool changed = false;
    ImGui::PushID(field.m_Name);
    ImGui::AlignTextToFramePadding();
    if (type->m_Kind != reflect::TypeKind::STRUCT)
    {
        ImGui::TextUnformatted(label.c_str());
        ImGui::SameLine(ImGui::GetContentRegionAvail().x * 0.42f + 20.0f);
        ImGui::SetNextItemWidth(-1.0f);
    }
    const f32 speed = static_cast<f32>(Number(field, "step", 0.05));
    switch (type->m_Kind)
    {
        case reflect::TypeKind::BOOL:
            changed = ImGui::Checkbox("##v", reinterpret_cast<bool*>(address));
            break;
        case reflect::TypeKind::F32:
        {
            const f32 lo = static_cast<f32>(Number(field, "min", 0.0));
            const f32 hi = static_cast<f32>(Number(field, "max", 0.0));
            changed = ImGui::DragFloat("##v", reinterpret_cast<f32*>(address), speed, lo, hi, "%.0f");
            break;
        }
        case reflect::TypeKind::I32:
        case reflect::TypeKind::U32:
        {
            const bool isSigned = type->m_Kind == reflect::TypeKind::I32;
            int value =
                isSigned ? *reinterpret_cast<i32*>(address) : static_cast<int>(*reinterpret_cast<u32*>(address));
            const int lo = static_cast<int>(Number(field, "min", 0.0));
            const int hi = static_cast<int>(Number(field, "max", 0.0));
            if (ImGui::DragInt("##v", &value, speed < 1.0f ? 1.0f : speed, lo, hi))
            {
                if (isSigned)
                {
                    *reinterpret_cast<i32*>(address) = value;
                }
                else
                {
                    *reinterpret_cast<u32*>(address) = static_cast<u32>(value);
                }
                changed = true;
            }
            break;
        }
        case reflect::TypeKind::ENUM:
        {
            const i64 current = reflect::ReadEnum(address, *type);
            const char* shown = "?";
            for (u32 v = 0; v < type->m_EnumValueCount; ++v)
            {
                if (type->m_EnumValues[v].m_Value == current)
                {
                    shown = type->m_EnumValues[v].m_Name;
                }
            }
            if (ImGui::BeginCombo("##v", shown))
            {
                for (u32 v = 0; v < type->m_EnumValueCount; ++v)
                {
                    if (ImGui::Selectable(type->m_EnumValues[v].m_Name, type->m_EnumValues[v].m_Value == current))
                    {
                        reflect::WriteEnum(address, *type, type->m_EnumValues[v].m_Value);
                        changed = true;
                    }
                }
                ImGui::EndCombo();
            }
            break;
        }
        case reflect::TypeKind::STRUCT:
            if (ImGui::TreeNodeEx(label.c_str(), ImGuiTreeNodeFlags_DefaultOpen))
            {
                changed = DrawStruct(address, *type);
                ImGui::TreePop();
            }
            break;
        default:
            ImGui::TextDisabled("(unsupported type)");
            break;
    }
    const reflect::Attribute* tip = reflect::FindAttribute(field.m_Attributes, field.m_AttributeCount, "tooltip");
    if (tip && tip->m_Value[0] && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
    {
        ImGui::SetTooltip("%s", tip->m_Value);
    }
    ImGui::PopID();
    return changed;
}

bool DrawStruct(void* object, const reflect::TypeInfo& type)
{
    bool changed = false;
    for (const reflect::FieldInfo& field : reflect::Fields(type))
    {
        changed = DrawField(object, field) || changed;
    }
    return changed;
}
}  // namespace

bool RegisterEditorReflection()
{
    reflect::Registry& registry = reflect::GlobalRegistry();
    MetaRegister_prismlab_editor_lib(registry);
    std::string errors;
    if (!reflect::FinalizeRegistry(registry, &errors))
    {
        return false;
    }
    g_nodeSettingsType = reflect::FindType(registry, "editor::NodeSettings");
    return g_nodeSettingsType != nullptr;
}

bool ReflectionAvailable()
{
    return g_nodeSettingsType != nullptr;
}

bool DrawNodeSettingsInspector(NodeSettings& settings)
{
    return g_nodeSettingsType ? DrawStruct(&settings, *g_nodeSettingsType) : false;
}
#else
bool RegisterEditorReflection()
{
    return false;
}

bool ReflectionAvailable()
{
    return false;
}

bool DrawNodeSettingsInspector(NodeSettings&)
{
    return false;
}
#endif
}  // namespace editor
