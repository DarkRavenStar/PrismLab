// engine/ui/src/Inspector.cpp
#include <ui/Inspector.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

#include "imgui.h"

namespace ui
{
namespace
{
constexpr f32 LABEL_COLUMN_FRACTION = 0.42f;
constexpr f32 LABEL_COLUMN_PADDING = 20.0f;
constexpr f64 DEFAULT_DRAG_STEP = 0.05;
constexpr f32 MINIMUM_INTEGER_DRAG_SPEED = 1.0f;
constexpr u32 MAXIMUM_ARRAY_DRAG_COUNT = 4;  // a position, a rotation quaternion, a colour

f64 NumberAttribute(const reflect::FieldInfo& field, const char* key, f64 fallback)
{
    const reflect::Attribute* attribute = reflect::FindAttribute(field.m_Attributes, field.m_AttributeCount, key);
    return (attribute != nullptr && attribute->m_Value[0] != '\0') ? std::strtod(attribute->m_Value, nullptr) : fallback;
}

void AppendRows
(
    const reflect::TypeInfo& type,
    const std::string& pathPrefix,
    u32 baseOffset,
    bool isReadOnly,
    std::vector<InspectorRow>& rows
)
{
    for (const reflect::FieldInfo& field : reflect::Fields(type))
    {
        if ((field.m_Flags & reflect::field_flags::TRANSIENT) != 0 || field.m_Type == nullptr)
        {
            continue;
        }
        InspectorRow row;
        row.m_Label = InspectorLabel(field.m_Name);
        row.m_FieldPath = pathPrefix.empty() ? std::string(field.m_Name) : pathPrefix + "." + field.m_Name;
        row.m_FieldType = field.m_Type;
        row.m_Offset = baseOffset + field.m_Offset;
        row.m_IsReadOnly = isReadOnly;
        const reflect::Attribute* tooltip = reflect::FindAttribute(field.m_Attributes, field.m_AttributeCount, "tooltip");
        row.m_Tooltip = tooltip != nullptr ? tooltip->m_Value : "";
        row.m_Minimum = NumberAttribute(field, "min", 0.0);
        row.m_Maximum = NumberAttribute(field, "max", 0.0);
        row.m_Step = NumberAttribute(field, "step", DEFAULT_DRAG_STEP);
        if (field.m_Container == reflect::ContainerKind::ARRAY && field.m_Type->m_Kind == reflect::TypeKind::F32)
        {
            row.m_Widget = InspectorWidget::DRAG_FLOAT_ARRAY;
            row.m_ElementCount = field.m_Count;
            rows.push_back(row);
            continue;
        }
        if (field.m_Container != reflect::ContainerKind::NONE)
        {
            row.m_Widget = InspectorWidget::READ_ONLY_TEXT;
            rows.push_back(row);
            continue;
        }
        switch (field.m_Type->m_Kind)
        {
            case reflect::TypeKind::BOOL:
                row.m_Widget = InspectorWidget::CHECKBOX;
                break;
            case reflect::TypeKind::F32:
                row.m_Widget = InspectorWidget::DRAG_FLOAT;
                break;
            case reflect::TypeKind::I32:
            case reflect::TypeKind::U32:
                row.m_Widget = InspectorWidget::DRAG_INT;
                break;
            case reflect::TypeKind::ENUM:
                row.m_Widget = InspectorWidget::COMBO;
                break;
            case reflect::TypeKind::STRUCT:
            {
                row.m_Widget = InspectorWidget::GROUP_BEGIN;
                rows.push_back(row);
                AppendRows(*field.m_Type, row.m_FieldPath, row.m_Offset, isReadOnly, rows);
                InspectorRow end;
                end.m_Widget = InspectorWidget::GROUP_END;
                rows.push_back(end);
                continue;
            }
            default:
                row.m_Widget = InspectorWidget::READ_ONLY_TEXT;
                break;
        }
        rows.push_back(row);
    }
}

template <typename T>
T ReadValue(const unsigned char* address)
{
    T value;
    std::memcpy(&value, address, sizeof value);
    return value;
}

// Formats a read-only value for display; unsupported kinds show their type name.
std::string DescribeValue(const InspectorRow& row, const unsigned char* address)
{
    if (row.m_FieldType == nullptr)
    {
        return "";
    }
    char buffer[64];
    switch (row.m_FieldType->m_Kind)
    {
        case reflect::TypeKind::BOOL:
            return *address != 0 ? "true" : "false";
        case reflect::TypeKind::I8:
            std::snprintf(buffer, sizeof buffer, "%d", static_cast<int>(ReadValue<i8>(address)));
            return buffer;
        case reflect::TypeKind::U8:
            std::snprintf(buffer, sizeof buffer, "%u", static_cast<unsigned>(ReadValue<u8>(address)));
            return buffer;
        case reflect::TypeKind::I16:
            std::snprintf(buffer, sizeof buffer, "%d", static_cast<int>(ReadValue<i16>(address)));
            return buffer;
        case reflect::TypeKind::U16:
            std::snprintf(buffer, sizeof buffer, "%u", static_cast<unsigned>(ReadValue<u16>(address)));
            return buffer;
        case reflect::TypeKind::I32:
            std::snprintf(buffer, sizeof buffer, "%d", static_cast<int>(ReadValue<i32>(address)));
            return buffer;
        case reflect::TypeKind::U32:
            std::snprintf(buffer, sizeof buffer, "%u", static_cast<unsigned>(ReadValue<u32>(address)));
            return buffer;
        case reflect::TypeKind::I64:
            std::snprintf(buffer, sizeof buffer, "%lld", static_cast<long long>(ReadValue<i64>(address)));
            return buffer;
        case reflect::TypeKind::U64:
            std::snprintf(buffer, sizeof buffer, "%llu", static_cast<unsigned long long>(ReadValue<u64>(address)));
            return buffer;
        case reflect::TypeKind::F32:
            std::snprintf(buffer, sizeof buffer, "%.3f", static_cast<double>(ReadValue<f32>(address)));
            return buffer;
        case reflect::TypeKind::F64:
            std::snprintf(buffer, sizeof buffer, "%.3f", static_cast<double>(ReadValue<f64>(address)));
            return buffer;
        case reflect::TypeKind::STRING:
            return *reinterpret_cast<const std::string*>(address);
        default:
            return std::string("(") + row.m_FieldType->m_Name + ")";
    }
}

// Draws one editable row's widget on a copy of the field's bytes. True when the user changed it.
bool DrawEditor(const InspectorRow& row, std::vector<u8>& bytes)
{
    switch (row.m_Widget)
    {
        case InspectorWidget::CHECKBOX:
        {
            bool value = bytes[0] != 0;
            if (ImGui::Checkbox("##v", &value))
            {
                bytes[0] = value ? 1 : 0;
                return true;
            }
            return false;
        }
        case InspectorWidget::DRAG_FLOAT:
        {
            f32 value = ReadValue<f32>(bytes.data());
            if (ImGui::DragFloat
                (
                    "##v",
                    &value,
                    static_cast<f32>(row.m_Step),
                    static_cast<f32>(row.m_Minimum),
                    static_cast<f32>(row.m_Maximum),
                    "%.3f"
                ))
            {
                std::memcpy(bytes.data(), &value, sizeof value);
                return true;
            }
            return false;
        }
        case InspectorWidget::DRAG_FLOAT_ARRAY:
        {
            f32 values[MAXIMUM_ARRAY_DRAG_COUNT];
            const u32 count = row.m_ElementCount < MAXIMUM_ARRAY_DRAG_COUNT ? row.m_ElementCount : MAXIMUM_ARRAY_DRAG_COUNT;
            std::memcpy(values, bytes.data(), count * sizeof(f32));
            if (ImGui::DragScalarN("##v", ImGuiDataType_Float, values, static_cast<int>(count), static_cast<f32>(row.m_Step), nullptr, nullptr, "%.3f"))
            {
                std::memcpy(bytes.data(), values, count * sizeof(f32));
                return true;
            }
            return false;
        }
        case InspectorWidget::DRAG_INT:
        {
            const bool isSigned = row.m_FieldType->m_Kind == reflect::TypeKind::I32;
            int value = isSigned ? static_cast<int>(ReadValue<i32>(bytes.data())) : static_cast<int>(ReadValue<u32>(bytes.data()));
            const f32 step = static_cast<f32>(row.m_Step);
            const f32 speed = step < MINIMUM_INTEGER_DRAG_SPEED ? MINIMUM_INTEGER_DRAG_SPEED : step;
            if (ImGui::DragInt("##v", &value, speed, static_cast<int>(row.m_Minimum), static_cast<int>(row.m_Maximum)))
            {
                if (isSigned)
                {
                    const i32 stored = value;
                    std::memcpy(bytes.data(), &stored, sizeof stored);
                }
                else
                {
                    const u32 stored = static_cast<u32>(value);
                    std::memcpy(bytes.data(), &stored, sizeof stored);
                }
                return true;
            }
            return false;
        }
        case InspectorWidget::COMBO:
        {
            const reflect::TypeInfo& type = *row.m_FieldType;
            const i64 current = reflect::ReadEnum(bytes.data(), type);
            const char* currentName = "?";
            for (u32 index = 0; index < type.m_EnumValueCount; ++index)
            {
                if (type.m_EnumValues[index].m_Value == current)
                {
                    currentName = type.m_EnumValues[index].m_Name;
                }
            }
            bool changed = false;
            if (ImGui::BeginCombo("##v", currentName))
            {
                for (u32 index = 0; index < type.m_EnumValueCount; ++index)
                {
                    if (ImGui::Selectable(type.m_EnumValues[index].m_Name, type.m_EnumValues[index].m_Value == current))
                    {
                        reflect::WriteEnum(bytes.data(), type, type.m_EnumValues[index].m_Value);
                        changed = true;
                    }
                }
                ImGui::EndCombo();
            }
            return changed;
        }
        default:
            return false;
    }
}
}  // namespace

std::string InspectorLabel(const char* fieldName)
{
    std::string name = fieldName;
    if (name.rfind("m_", 0) == 0)
    {
        name.erase(0, 2);
    }
    std::string label;
    for (size_t i = 0; i < name.size(); ++i)
    {
        if (i > 0 && name[i] >= 'A' && name[i] <= 'Z' && name[i - 1] >= 'a' && name[i - 1] <= 'z')
        {
            label += ' ';
        }
        label += name[i];
    }
    return label;
}

void BuildInspectorRows(const reflect::TypeInfo& type, std::vector<InspectorRow>& rows)
{
    rows.clear();
    const bool isReadOnly = reflect::FindAttribute(type.m_Attributes, type.m_AttributeCount, "stats") != nullptr;
    AppendRows(type, "", 0, isReadOnly, rows);
}

void ApplyFieldEdit(void* object, const FieldEdit& edit, bool isForward)
{
    const std::vector<u8>& bytes = isForward ? edit.m_NewBytes : edit.m_OldBytes;
    std::memcpy(static_cast<unsigned char*>(object) + edit.m_Offset, bytes.data(), bytes.size());
}

bool DrawInspector(std::span<const InspectorRow> rows, const void* object, u64 rootTypeId, std::vector<FieldEdit>& edits)
{
    const size_t editCountBefore = edits.size();
    int openGroupDepth = 0;
    int hiddenGroupDepth = 0;  // inside a collapsed group: rows are skipped until its GROUP_END
    for (const InspectorRow& row : rows)
    {
        if (row.m_Widget == InspectorWidget::GROUP_END)
        {
            if (hiddenGroupDepth > 0)
            {
                --hiddenGroupDepth;
            }
            else if (openGroupDepth > 0)
            {
                ImGui::TreePop();
                --openGroupDepth;
            }
            continue;
        }
        if (hiddenGroupDepth > 0)
        {
            if (row.m_Widget == InspectorWidget::GROUP_BEGIN)
            {
                ++hiddenGroupDepth;
            }
            continue;
        }
        if (row.m_Widget == InspectorWidget::GROUP_BEGIN)
        {
            ImGui::PushID(row.m_FieldPath.c_str());
            if (ImGui::TreeNodeEx(row.m_Label.c_str(), ImGuiTreeNodeFlags_DefaultOpen))
            {
                ++openGroupDepth;
            }
            else
            {
                ++hiddenGroupDepth;
            }
            ImGui::PopID();
            continue;
        }
        const unsigned char* address = static_cast<const unsigned char*>(object) + row.m_Offset;
        ImGui::PushID(row.m_FieldPath.c_str());
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(row.m_Label.c_str());
        ImGui::SameLine(ImGui::GetContentRegionAvail().x * LABEL_COLUMN_FRACTION + LABEL_COLUMN_PADDING);
        ImGui::SetNextItemWidth(-1.0f);
        if (row.m_IsReadOnly || row.m_Widget == InspectorWidget::READ_ONLY_TEXT)
        {
            const std::string text = DescribeValue(row, address);
            ImGui::TextDisabled("%s", text.c_str());
        }
        else
        {
            std::vector<u8> oldBytes(address, address + row.m_FieldType->m_Size * row.m_ElementCount);
            std::vector<u8> newBytes = oldBytes;
            if (DrawEditor(row, newBytes))
            {
                edits.push_back({ .m_TypeId = rootTypeId,
                                  .m_FieldPath = row.m_FieldPath,
                                  .m_Offset = row.m_Offset,
                                  .m_OldBytes = std::move(oldBytes),
                                  .m_NewBytes = std::move(newBytes) });
            }
        }
        if (!row.m_Tooltip.empty() && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
        {
            ImGui::SetTooltip("%s", row.m_Tooltip.c_str());
        }
        ImGui::PopID();
    }
    // A group left open by a malformed row list must not leak ImGui state.
    while (openGroupDepth-- > 0)
    {
        ImGui::TreePop();
    }
    return edits.size() > editCountBefore;
}
}  // namespace ui
