// Source/UI/Inspector.cpp
#include "UI/Inspector.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <utility>

#include "imgui.h"

#include "UI/Theme.h"
#include "UI/Tooltip.h"
#include "UI/ValueDrag.h"

namespace ui
{
	namespace
	{
		constexpr f32 LABEL_COLUMN_FRACTION = 0.42f;
		constexpr f32 LABEL_COLUMN_PADDING = 20.0f;
		constexpr f64 DEFAULT_DRAG_STEP = 0.05;
		constexpr f32 MINIMUM_INTEGER_DRAG_SPEED = 1.0f;
		// Drag fields to a line: a position, a rotation quaternion, a colour. A longer array takes more lines.
		constexpr u32 MAXIMUM_ARRAY_DRAG_COUNT = 4;
		// The most bytes one widget reads or changes: a full line of drag fields (a scalar or an enum is smaller).
		constexpr u32 MAXIMUM_EDITED_BYTES = MAXIMUM_ARRAY_DRAG_COUNT * sizeof(f32);
		// bytes of the text of a read-only row, terminator included
		constexpr u32 VALUE_TEXT_CAPACITY = 256;
		constexpr u32 SCALAR_TEXT_CAPACITY = 64; // bytes of one formatted element of a list
		constexpr char CUT_LIST_END[] = ", ...]"; // ends a list that does not fit

		const char* NumberText(const reflect::FieldInfo& field, const char* key)
		{
			const reflect::Attribute* attribute =
				reflect::FindAttribute(field.m_Attributes, field.m_AttributeCount, key);

			return (attribute != nullptr && attribute->m_Value[0] != '\0') ? attribute->m_Value
																		   : nullptr;
		}

		f64 NumberAttribute(const reflect::FieldInfo& field, const char* key, f64 fallback)
		{
			const char* text = NumberText(field, key);

			return text != nullptr ? std::strtod(text, nullptr) : fallback;
		}

		f64 LowestValue(reflect::TypeCode type)
		{
			switch (type)
			{
			case reflect::TypeCode::F32: return -static_cast<f64>(std::numeric_limits<f32>::max());
			case reflect::TypeCode::I32: return static_cast<f64>(std::numeric_limits<i32>::min());
			default: return 0.0;
			}
		}

		f64 HighestValue(reflect::TypeCode type)
		{
			switch (type)
			{
			case reflect::TypeCode::F32: return static_cast<f64>(std::numeric_limits<f32>::max());
			case reflect::TypeCode::I32: return static_cast<f64>(std::numeric_limits<i32>::max());
			case reflect::TypeCode::U32: return static_cast<f64>(std::numeric_limits<u32>::max());
			default: return 0.0;
			}
		}

		// No range unless the field declares "min" or "max"; the side it leaves out is open up to the limit of its type.
		void ReadRange(const reflect::FieldInfo& field, InspectorRow& row)
		{
			if (NumberText(field, "min") == nullptr && NumberText(field, "max") == nullptr)
			{
				return;
			}

			row.m_Minimum = NumberAttribute(field, "min", LowestValue(field.m_Type->m_Type));
			row.m_Maximum = NumberAttribute(field, "max", HighestValue(field.m_Type->m_Type));
		}

		void AppendRows(
			const reflect::TypeInfo& type,
			const std::string& pathPrefix,
			u32 baseOffset,
			bool isReadOnly,
			std::vector<InspectorRow>& rows
		)
		{
			for (const reflect::FieldInfo& field : reflect::Fields(type))
			{
				if ((field.m_Flags & reflect::field_flags::TRANSIENT) != 0 ||
					field.m_Type == nullptr)
				{
					continue;
				}

				InspectorRow row;
				row.m_Label = InspectorLabel(field.m_Name);
				row.m_FieldPath = pathPrefix.empty() ? std::string(field.m_Name)
													 : pathPrefix + "." + field.m_Name;
				row.m_FieldType = field.m_Type;
				row.m_Offset = baseOffset + field.m_Offset;
				row.m_IsReadOnly = isReadOnly;
				const reflect::Attribute* tooltip =
					reflect::FindAttribute(field.m_Attributes, field.m_AttributeCount, "tooltip");

				row.m_Tooltip = tooltip != nullptr ? tooltip->m_Value : "";
				ReadRange(field, row);
				row.m_Step = NumberAttribute(field, "step", DEFAULT_DRAG_STEP);
				row.m_Container = field.m_Container;
				row.m_ElementCount = field.m_Count;
				row.m_VectorOperations = field.m_VectorOperations;

				if (field.m_Container == reflect::ContainerType::ARRAY &&
					field.m_Type->m_Type == reflect::TypeCode::F32)
				{
					row.m_Widget = InspectorWidget::DRAG_FLOAT_ARRAY;
					rows.push_back(row);
					continue;
				}

				if (field.m_Container != reflect::ContainerType::NONE)
				{
					row.m_Widget = InspectorWidget::READ_ONLY_TEXT;
					rows.push_back(row);
					continue;
				}

				switch (field.m_Type->m_Type)
				{
				case reflect::TypeCode::BOOL: row.m_Widget = InspectorWidget::CHECKBOX; break;
				case reflect::TypeCode::F32: row.m_Widget = InspectorWidget::DRAG_FLOAT; break;
				case reflect::TypeCode::I32:
				case reflect::TypeCode::U32: row.m_Widget = InspectorWidget::DRAG_INT; break;
				case reflect::TypeCode::ENUM: row.m_Widget = InspectorWidget::COMBO; break;
				case reflect::TypeCode::STRUCT:
				{
					row.m_Widget = InspectorWidget::GROUP_BEGIN;
					rows.push_back(row);
					AppendRows(*field.m_Type, row.m_FieldPath, row.m_Offset, isReadOnly, rows);
					InspectorRow end;
					end.m_Widget = InspectorWidget::GROUP_END;
					rows.push_back(end);
					continue;
				}
				default: row.m_Widget = InspectorWidget::READ_ONLY_TEXT; break;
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

		// The text of one value, formatted into `buffer` unless the value or a constant already is the text. A type without a
		// text form shows its name.
		const char* DescribeScalar(
			const reflect::TypeInfo& type,
			const unsigned char* address,
			std::span<char> buffer
		)
		{
			char* text = buffer.data();
			const size_t capacity = buffer.size();

			switch (type.m_Type)
			{
			case reflect::TypeCode::BOOL: return *address != 0 ? "true" : "false";
			case reflect::TypeCode::I8:
				std::snprintf(text, capacity, "%d", static_cast<int>(ReadValue<i8>(address)));
				break;
			case reflect::TypeCode::U8:
				std::snprintf(text, capacity, "%u", static_cast<unsigned>(ReadValue<u8>(address)));
				break;
			case reflect::TypeCode::I16:
				std::snprintf(text, capacity, "%d", static_cast<int>(ReadValue<i16>(address)));
				break;
			case reflect::TypeCode::U16:
				std::snprintf(text, capacity, "%u", static_cast<unsigned>(ReadValue<u16>(address)));
				break;
			case reflect::TypeCode::I32:
				std::snprintf(text, capacity, "%d", static_cast<int>(ReadValue<i32>(address)));
				break;
			case reflect::TypeCode::U32:
				std::snprintf(text, capacity, "%u", static_cast<unsigned>(ReadValue<u32>(address)));
				break;
			case reflect::TypeCode::I64:
				std::snprintf
				(
					text,
					capacity,
					"%lld",
					static_cast<long long>(ReadValue<i64>(address))
				);

				break;
			case reflect::TypeCode::U64:
				std::snprintf
				(
					text,
					capacity,
					"%llu",
					static_cast<unsigned long long>(ReadValue<u64>(address))
				);

				break;
			case reflect::TypeCode::F32:
				std::snprintf(text, capacity, "%.3f", static_cast<double>(ReadValue<f32>(address)));
				break;
			case reflect::TypeCode::F64:
				std::snprintf(text, capacity, "%.3f", static_cast<double>(ReadValue<f64>(address)));
				break;
			case reflect::TypeCode::STRING:
				return reinterpret_cast<const std::string*>(address)->c_str();
			default: std::snprintf(text, capacity, "(%s)", type.m_Name); break;
			}

			return text;
		}

		// "[first, second]" for the array or the std::vector at `address`, cut with "..." where `buffer` ends.
		const char* DescribeElements(
			const InspectorRow& row,
			const unsigned char* address,
			std::span<char> buffer
		)
		{
			u64 count = row.m_ElementCount;
			u32 stride = row.m_FieldType->m_Size;
			const unsigned char* elements = address;

			if (row.m_Container == reflect::ContainerType::VECTOR)
			{
				const reflect::VectorOperations* operations = row.m_VectorOperations;

				if (operations == nullptr)
				{
					return "(vector)";
				}

				count = operations->m_ElementCount(address);
				stride = operations->m_ElementSize;
				// m_Data has no const form; it only hands out the pointer.
				elements = static_cast<const unsigned char*>
				(
					operations->m_Data(const_cast<unsigned char*>(address))
				);
			}

			if (buffer.size() <= sizeof CUT_LIST_END)
			{
				return "[...]";
			}

			size_t length = 0;
			buffer[length++] = '[';

			for (u64 index = 0; index < count; ++index)
			{
				char scalar[SCALAR_TEXT_CAPACITY];
				const char* element =
					DescribeScalar(*row.m_FieldType, elements + index * stride, scalar);

				const char* separator = index == 0 ? "" : ", ";
				const size_t addedLength = std::strlen(separator) + std::strlen(element);

				// Room stays for the end of a cut list, so every earlier element can be followed by it.
				if (length + addedLength + sizeof CUT_LIST_END > buffer.size())
				{
					std::snprintf
					(
						buffer.data() + length,
						buffer.size() - length,
						"%s...]",
						separator
					);

					return buffer.data();
				}

				std::snprintf
				(
					buffer.data() + length,
					buffer.size() - length,
					"%s%s",
					separator,
					element
				);

				length += addedLength;
			}

			std::snprintf(buffer.data() + length, buffer.size() - length, "]");

			return buffer.data();
		}

		// A declared bound in the integer type of the field.
		template <typename T>
		T BoundAs(f64 bound)
		{
			return static_cast<T>(std::clamp
			(
				bound,
				static_cast<f64>(std::numeric_limits<T>::min()),
				static_cast<f64>(std::numeric_limits<T>::max())
			));
		}

		// One integer drag field in the type of the value: an unsigned field never shows or stores a negative number.
		template <typename T>
		bool DrawIntegerEditor(
			const InspectorRow& row,
			ImGuiDataType dataType,
			ImGuiSliderFlags flags,
			u8* bytes
		)
		{
			const bool hasRange = row.m_Maximum > row.m_Minimum;
			const T minimum = BoundAs<T>(row.m_Minimum);
			const T maximum = BoundAs<T>(row.m_Maximum);
			T value = ReadValue<T>(bytes);
			const f32 speed = std::max(static_cast<f32>(row.m_Step), MINIMUM_INTEGER_DRAG_SPEED);

			if (!ImGui::DragScalar
				(
					"##v",
					dataType,
					&value,
					speed,
					hasRange ? &minimum : nullptr,
					hasRange ? &maximum : nullptr,
					nullptr,
					flags
				))
			{
				return false;
			}

			std::memcpy(bytes, &value, sizeof value);

			return true;
		}

		// A combo box over the values of an enum type, editing the enum stored in `bytes`. True when the user picked a value.
		bool DrawEnumCombo(const reflect::TypeInfo& type, u8* bytes)
		{
			const i64 current = reflect::ReadEnum(bytes, type);
			const char* currentName = "?";

			for (u32 index = 0; index < type.m_EnumValueCount; ++index)
			{
				if (type.m_EnumValues[index].m_Value == current)
				{
					currentName = type.m_EnumValues[index].m_Name;
				}
			}

			bool changed = false;

			if (!ImGui::BeginCombo("##v", currentName))
			{
				return changed;
			}

			for (u32 index = 0; index < type.m_EnumValueCount; ++index)
			{
				if (ImGui::Selectable
					(
						type.m_EnumValues[index].m_Name,
						type.m_EnumValues[index].m_Value == current
					))
				{
					reflect::WriteEnum(bytes, type, type.m_EnumValues[index].m_Value);
					changed = true;
				}

				ui::ItemTooltip("Select this value for the property.");
			}

			ImGui::EndCombo();

			return changed;
		}

		// Draws one line of an editable row's widget on a copy of `byteCount` bytes of the field (at most
		// MAXIMUM_EDITED_BYTES). True when the user changed it.
		bool DrawEditor(const InspectorRow& row, u8* bytes, u32 byteCount)
		{
			// A declared range also holds for a typed value (Ctrl+click), not only for a drag.
			const ImGuiSliderFlags rangeFlags = row.m_Maximum > row.m_Minimum
				? ImGuiSliderFlags_AlwaysClamp
				: ImGuiSliderFlags_None;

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
				f32 value = ReadValue<f32>(bytes);

				if (ImGui::DragFloat
					(
						"##v",
						&value,
						static_cast<f32>(row.m_Step),
						static_cast<f32>(row.m_Minimum),
						static_cast<f32>(row.m_Maximum),
						"%.3f",
						rangeFlags
					))
				{
					std::memcpy(bytes, &value, sizeof value);

					return true;
				}

				return false;
			}
			case InspectorWidget::DRAG_FLOAT_ARRAY:
			{
				f32 values[MAXIMUM_ARRAY_DRAG_COUNT];
				const u32 count = byteCount / static_cast<u32>(sizeof(f32));
				std::memcpy(values, bytes, count * sizeof(f32));
				const bool hasRange = row.m_Maximum > row.m_Minimum;
				const f32 minimum = static_cast<f32>(row.m_Minimum);
				const f32 maximum = static_cast<f32>(row.m_Maximum);

				if (ImGui::DragScalarN
					(
						"##v",
						ImGuiDataType_Float,
						values,
						static_cast<int>(count),
						static_cast<f32>(row.m_Step),
						hasRange ? &minimum : nullptr,
						hasRange ? &maximum : nullptr,
						"%.3f",
						rangeFlags
					))
				{
					std::memcpy(bytes, values, count * sizeof(f32));

					return true;
				}

				return false;
			}
			case InspectorWidget::DRAG_INT:
				return row.m_FieldType->m_Type == reflect::TypeCode::I32
					? DrawIntegerEditor<i32>(row, ImGuiDataType_S32, rangeFlags, bytes)
					: DrawIntegerEditor<u32>(row, ImGuiDataType_U32, rangeFlags, bytes);
			case InspectorWidget::COMBO: return DrawEnumCombo(*row.m_FieldType, bytes);
			default: return false;
			}
		}

		bool IsDragWidget(InspectorWidget widget)
		{
			return widget == InspectorWidget::DRAG_FLOAT ||
				widget == InspectorWidget::DRAG_FLOAT_ARRAY || widget == InspectorWidget::DRAG_INT;
		}

		// The widgets of one editable row. An array of more than MAXIMUM_ARRAY_DRAG_COUNT elements takes several lines,
		// each editing its own elements; an edit carries the whole field. The widgets work on a copy on the stack: an
		// edit is rare, so the field goes to the heap only when it changed.
		void DrawEditableRow(
			const InspectorRow& row,
			const unsigned char* address,
			u64 rootTypeId,
			std::vector<FieldEdit>& edits
		)
		{
			const u32 fieldByteCount = row.m_FieldType->m_Size * row.m_ElementCount;
			const bool hasSeveralLines = fieldByteCount > MAXIMUM_EDITED_BYTES;

			if (hasSeveralLines)
			{
				// the lines start in one column, and the tooltip of the row covers all of them
				ImGui::BeginGroup();
			}

			for (u32 lineBegin = 0; lineBegin < fieldByteCount; lineBegin += MAXIMUM_EDITED_BYTES)
			{
				const u32 lineByteCount =
					std::min(fieldByteCount - lineBegin, MAXIMUM_EDITED_BYTES);

				u8 editedBytes[MAXIMUM_EDITED_BYTES] = {};
				std::memcpy(editedBytes, address + lineBegin, lineByteCount);
				ImGui::PushID(static_cast<int>(lineBegin));
				ImGui::SetNextItemWidth(-1.0f);
				const ValueDragInput dragInput = BeginValueDragWidget();
				const bool isEdited = DrawEditor(row, editedBytes, lineByteCount);
				EndValueDragWidget(dragInput);

				if (isEdited)
				{
					std::vector<u8> oldBytes(address, address + fieldByteCount);
					std::vector<u8> newBytes = oldBytes;
					std::memcpy(newBytes.data() + lineBegin, editedBytes, lineByteCount);
					edits.push_back({ .m_TypeId = rootTypeId,
									  .m_FieldPath = row.m_FieldPath,
									  .m_Offset = row.m_Offset,
									  .m_OldBytes = std::move(oldBytes),
									  .m_NewBytes = std::move(newBytes) });
				}

				ImGui::PopID();
			}

			if (hasSeveralLines)
			{
				ImGui::EndGroup();
			}
		}
	} // namespace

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
			if (i > 0 && name[i] >= 'A' && name[i] <= 'Z' && name[i - 1] >= 'a' &&
				name[i - 1] <= 'z')
			{
				label += ' ';
			}

			label += name[i];
		}

		return label;
	}

	const char* InspectorValueText(
		const InspectorRow& row,
		const void* object,
		std::span<char> buffer
	)
	{
		if (row.m_FieldType == nullptr || buffer.empty())
		{
			return "";
		}

		const unsigned char* address = static_cast<const unsigned char*>(object) + row.m_Offset;

		if (row.m_Container != reflect::ContainerType::NONE)
		{
			return DescribeElements(row, address, buffer);
		}

		return DescribeScalar(*row.m_FieldType, address, buffer);
	}

	void BuildInspectorRows(const reflect::TypeInfo& type, std::vector<InspectorRow>& rows)
	{
		rows.clear();
		const bool isReadOnly =
			reflect::FindAttribute(type.m_Attributes, type.m_AttributeCount, "stats") != nullptr;
		AppendRows(type, "", 0, isReadOnly, rows);
	}

	void ApplyFieldEdit(void* object, const FieldEdit& edit, bool isForward)
	{
		const std::vector<u8>& bytes = isForward ? edit.m_NewBytes : edit.m_OldBytes;
		std::memcpy
		(
			static_cast<unsigned char*>(object) + edit.m_Offset,
			bytes.data(),
			bytes.size()
		);
	}

	bool DrawInspector(
		std::span<const InspectorRow> rows,
		const void* object,
		u64 rootTypeId,
		std::vector<FieldEdit>& edits
	)
	{
		const size_t editCountBefore = edits.size();
		int openGroupDepth = 0;
		int hiddenGroupDepth = 0; // inside a collapsed group: rows are skipped until its GROUP_END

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
				const bool isGroupOpen =
					ImGui::TreeNodeEx(row.m_Label.c_str(), ImGuiTreeNodeFlags_DefaultOpen);

				ItemTooltip(row.m_Tooltip.c_str());

				if (isGroupOpen)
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
			ImGui::SameLine
			(
				ImGui::GetContentRegionAvail().x * LABEL_COLUMN_FRACTION +
				Scaled(LABEL_COLUMN_PADDING)
			);

			const bool isShownAsText =
				row.m_IsReadOnly || row.m_Widget == InspectorWidget::READ_ONLY_TEXT;

			if (isShownAsText)
			{
				char text[VALUE_TEXT_CAPACITY];
				ImGui::TextDisabled("%s", InspectorValueText(row, object, text));
			}
			else
			{
				DrawEditableRow(row, address, rootTypeId, edits);
			}

			if (!isShownAsText && IsDragWidget(row.m_Widget))
			{
				ValueDragTooltip(row.m_Tooltip.c_str());
			}
			else
			{
				ItemTooltip(row.m_Tooltip.c_str());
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
} // namespace ui
