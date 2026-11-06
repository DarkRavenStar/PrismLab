// source/editor/NodeSettingsInspector.cpp
// Reflection-driven inspector: one ImGui widget per field of a reflect::TypeInfo, attributes decide the drag range and tooltip.
#include <cstdio>
#include <cstdlib>
#include <string>

#include <editor/NodeSettingsInspector.h>
#include <scene/SceneJson.h>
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
namespace
{
const reflect::TypeInfo* g_NodeSettingsType = nullptr;

// "m_CardWidth" -> "Card Width"
std::string FieldLabel(const char* fieldName)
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

f64 NumberAttribute(const reflect::FieldInfo& field, const char* key, f64 fallback)
{
    const reflect::Attribute* attribute = reflect::FindAttribute(field.m_Attributes, field.m_AttributeCount, key);
    return (attribute && attribute->m_Value[0]) ? std::strtod(attribute->m_Value, nullptr) : fallback;
}

bool DrawStruct(void* object, const reflect::TypeInfo& type);

bool DrawField(void* object, const reflect::FieldInfo& field)
{
    unsigned char* address = static_cast<unsigned char*>(object) + field.m_Offset;
    const std::string label = FieldLabel(field.m_Name);
    const reflect::TypeInfo* type = field.m_Type;
    if (type && field.m_Container == reflect::ContainerKind::ARRAY && type->m_Kind == reflect::TypeKind::F32)
    {
        // f32 m_Position[3] and the like: one row of drag fields.
        ImGui::PushID(field.m_Name);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(label.c_str());
        ImGui::SameLine(ImGui::GetContentRegionAvail().x * 0.42f + 20.0f);
        ImGui::SetNextItemWidth(-1.0f);
        const f32 arraySpeed = static_cast<f32>(NumberAttribute(field, "step", 0.05));
        const bool isArrayChanged = ImGui::DragScalarN
        (
            "##v",
            ImGuiDataType_Float,
            address,
            static_cast<int>(field.m_Count),
            arraySpeed,
            nullptr,
            nullptr,
            "%.3f"
        );
        const reflect::Attribute* arrayTooltip =
            reflect::FindAttribute(field.m_Attributes, field.m_AttributeCount, "tooltip");
        if (arrayTooltip && arrayTooltip->m_Value[0] && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
        {
            ImGui::SetTooltip("%s", arrayTooltip->m_Value);
        }
        ImGui::PopID();
        return isArrayChanged;
    }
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
    const f32 speed = static_cast<f32>(NumberAttribute(field, "step", 0.05));
    switch (type->m_Kind)
    {
        case reflect::TypeKind::BOOL:
            changed = ImGui::Checkbox("##v", reinterpret_cast<bool*>(address));
            break;
        case reflect::TypeKind::F32:
        {
            const f32 minValue = static_cast<f32>(NumberAttribute(field, "min", 0.0));
            const f32 maxValue = static_cast<f32>(NumberAttribute(field, "max", 0.0));
            changed = ImGui::DragFloat("##v", reinterpret_cast<f32*>(address), speed, minValue, maxValue, "%.0f");
            break;
        }
        case reflect::TypeKind::I32:
        case reflect::TypeKind::U32:
        {
            const bool isSigned = type->m_Kind == reflect::TypeKind::I32;
            int value =
                isSigned ? *reinterpret_cast<i32*>(address) : static_cast<int>(*reinterpret_cast<u32*>(address));
            const int minValue = static_cast<int>(NumberAttribute(field, "min", 0.0));
            const int maxValue = static_cast<int>(NumberAttribute(field, "max", 0.0));
            if (ImGui::DragInt("##v", &value, speed < 1.0f ? 1.0f : speed, minValue, maxValue))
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
        case reflect::TypeKind::STRING:
        {
            std::string* text = reinterpret_cast<std::string*>(address);
            char buffer[256];
            std::snprintf(buffer, sizeof(buffer), "%s", text->c_str());
            if (ImGui::InputText("##v", buffer, sizeof(buffer)))
            {
                *text = buffer;
                changed = true;
            }
            break;
        }
        case reflect::TypeKind::ENUM:
        {
            const i64 current = reflect::ReadEnum(address, *type);
            const char* currentName = "?";
            for (u32 valueIndex = 0; valueIndex < type->m_EnumValueCount; ++valueIndex)
            {
                if (type->m_EnumValues[valueIndex].m_Value == current)
                {
                    currentName = type->m_EnumValues[valueIndex].m_Name;
                }
            }
            if (ImGui::BeginCombo("##v", currentName))
            {
                for (u32 valueIndex = 0; valueIndex < type->m_EnumValueCount; ++valueIndex)
                {
                    if (ImGui::Selectable
                        (
                            type->m_EnumValues[valueIndex].m_Name,
                            type->m_EnumValues[valueIndex].m_Value == current
                        ))
                    {
                        reflect::WriteEnum(address, *type, type->m_EnumValues[valueIndex].m_Value);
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
    const reflect::Attribute* tooltip = reflect::FindAttribute(field.m_Attributes, field.m_AttributeCount, "tooltip");
    if (tooltip && tooltip->m_Value[0] && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
    {
        ImGui::SetTooltip("%s", tooltip->m_Value);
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
    scene::RegisterSceneReflection(registry);  // NodeRecord, LocalTransform, SceneTables: the outliner inspector and the scene file
    std::string errors;
    if (!reflect::FinalizeRegistry(registry, &errors))
    {
        return false;
    }
    g_NodeSettingsType = reflect::FindType(registry, "editor::NodeSettings");
    return g_NodeSettingsType != nullptr;
}

bool IsReflectionAvailable()
{
    return g_NodeSettingsType != nullptr;
}

bool DrawNodeSettingsInspector(NodeSettings& settings)
{
    return g_NodeSettingsType ? DrawStruct(&settings, *g_NodeSettingsType) : false;
}

bool DrawReflectedStruct(void* object, const reflect::TypeInfo& type)
{
    return DrawStruct(object, type);
}
#else
bool RegisterEditorReflection()
{
    return false;
}

bool IsReflectionAvailable()
{
    return false;
}

bool DrawNodeSettingsInspector(NodeSettings&)
{
    return false;
}
#endif
}  // namespace editor
