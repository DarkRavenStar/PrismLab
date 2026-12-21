// Source/UI/WidgetTable.cpp

#include "UI/WidgetTable.h"

#include <charconv>
#include <cstdarg>
#include <cstdio>
#include <cstring>

#include "imgui.h"

#include "imgui_internal.h"

namespace
{
	// Whether `point` is inside the part of the current window ImGui draws to (its clip rectangle).
	bool IsInCurrentClipRect(ui::Vec2 point)
	{
		const ImGuiWindow* window = ImGui::GetCurrentWindowRead();

		if (window == nullptr)
		{
			return false;
		}

		return window->ClipRect.Contains(ImVec2(point.x, point.y));
	}

	// Copies `name` into a new row; false when the table is full (the row is counted as dropped).
	bool AppendRow(ui::WidgetTable& table, const char* name, const ui::Rect& rect, bool isVisible)
	{
		if (table.m_Count >= ui::WIDGET_TABLE_CAPACITY)
		{
			++table.m_DroppedCount;

			return false;
		}

		ui::WidgetRow& row = table.m_Rows[table.m_Count];
		std::snprintf(row.m_Name, sizeof(row.m_Name), "%s", name);
		row.m_Rect = rect;
		row.m_IsVisible = isVisible;
		++table.m_Count;

		return true;
	}

	// The last item is the widget the pointer waits for: scroll it into view once.
	void ScrollToRequestedItem(ui::WidgetTable& table, const char* name)
	{
		if (table.m_ScrollTarget[0] == '\0')
		{
			return;
		}

		const bool isRequested = std::strcmp(table.m_ScrollTarget, name) == 0;

		if (!isRequested)
		{
			return;
		}

		ImGui::ScrollToItem(ImGuiScrollFlags_KeepVisibleCenterY);
		table.m_ScrollTarget[0] = '\0';
	}

	// A name split into the recorded name and which of its rows: "a/b/item:2" is "a/b" and 2; a name without the suffix is
	// itself and 0.
	struct ItemName
	{
		std::string_view m_Base;
		u32 m_Index = 0;
	};

	ItemName SplitItemName(std::string_view name)
	{
		const std::size_t suffix = name.rfind(ui::WIDGET_ITEM_SUFFIX);

		if (suffix == std::string_view::npos)
		{
			return { .m_Base = name, .m_Index = 0 };
		}

		const std::string_view digits = name.substr(suffix + ui::WIDGET_ITEM_SUFFIX.size());
		u32 index = 0;
		const std::from_chars_result parsed = std::from_chars(digits.data(), digits.data() + digits.size(), index);
		const bool isWholeNumber = parsed.ec == std::errc{} && parsed.ptr == digits.data() + digits.size();

		const bool hasDigits = !digits.empty();

		if (!hasDigits || !isWholeNumber)
		{
			return { .m_Base = name, .m_Index = 0 };
		}

		return { .m_Base = name.substr(0, suffix), .m_Index = index };
	}

	void RecordLastItem(ui::WidgetTable& table, const char* name)
	{
		const ImVec2 min = ImGui::GetItemRectMin();
		const ImVec2 max = ImGui::GetItemRectMax();
		const ui::Rect rect =
		{
			.min = { .x = min.x, .y = min.y },
			.max = { .x = max.x, .y = max.y },
		};

		const bool isVisible = IsInCurrentClipRect(ui::RectCenter(rect));
		ScrollToRequestedItem(table, name);
		AppendRow(table, name, rect, isVisible);
	}
} // namespace

namespace ui
{
	void BeginWidgetFrame(WidgetTable& table, bool isRecording)
	{
		table.m_IsRecording = isRecording;

		if (isRecording)
		{
			table.m_Count = 0;
			table.m_DroppedCount = 0;
		}
	}

	void RecordWidget(WidgetTable* table, const char* name)
	{
		if (table == nullptr || !table->m_IsRecording)
		{
			return;
		}

		RecordLastItem(*table, name);
	}

	void RecordWidgetFormat(WidgetTable* table, const char* format, ...)
	{
		if (table == nullptr || !table->m_IsRecording)
		{
			return;
		}

		char name[WIDGET_NAME_CAPACITY];
		std::va_list arguments;
		va_start(arguments, format);
		std::vsnprintf(name, sizeof(name), format, arguments);
		va_end(arguments);
		RecordLastItem(*table, name);
	}

	void RecordWidgetRect(WidgetTable* table, const ui::Rect& rect, bool isVisible, const char* name)
	{
		if (table == nullptr || !table->m_IsRecording)
		{
			return;
		}

		AppendRow(*table, name, rect, isVisible);
	}

	const WidgetRow* FindWidgetRow(const WidgetTable& table, std::string_view name)
	{
		const ItemName item = SplitItemName(name);
		u32 seen = 0;

		for (u32 i = 0; i < table.m_Count; ++i)
		{
			if (item.m_Base != table.m_Rows[i].m_Name)
			{
				continue;
			}

			if (seen == item.m_Index)
			{
				return &table.m_Rows[i];
			}

			++seen;
		}

		return nullptr;
	}

	void RequestWidgetScroll(WidgetTable& table, std::string_view name)
	{
		const std::size_t length = name.size() < WIDGET_NAME_CAPACITY - 1 ? name.size() : WIDGET_NAME_CAPACITY - 1;
		std::memcpy(table.m_ScrollTarget, name.data(), length);
		table.m_ScrollTarget[length] = '\0';
	}
} // namespace ui
