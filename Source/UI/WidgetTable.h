// Source/UI/WidgetTable.h
// Where the named widgets of the editor were drawn in the last frame.
//
// How it works:
//   - Code records a name and the screen rectangle of Dear ImGui's last item right after it draws a control.
//   - The tour's virtual pointer (Editor/Tour.h TourPointer) and the tests look the name up.
//   - The table is filled only while a tour plays or a test probe asks (m_IsRecording).
//     Otherwise a record call returns at once.
//   - It is a fixed array of plain rows: a warm frame allocates nothing.
//   - The debugger shows the rows (Source/Editor/Editor.natvis).
//
// Names:
//   - A name is "<source file stem>/<ImGui call>/<label>", as Source/Editor/Tests/WidgetNames.txt lists them.
//   - So a tour step can be made from a line of that file.
//   - For example "ModelViewerPanel/SliderFloat/Exposure", "Workspace/MenuItem/Minimap", "OutlinerPanel/Button/Save".
//
// Repeated names:
//   - A label that repeats (one "##enabled" per light, one "##v" per Inspector field) or is made at run time ("(dynamic)")
//     is recorded once per item under the same name.
//   - "<name>/item:N" finds the Nth of them in drawing order, from 0.
//
// USAGE:
//   ImGui::SliderFloat("Exposure", &request.m_Exposure, 0.1f, 8.0f);
//   ui::RecordWidget(panel.m_Widgets, "ModelViewerPanel/SliderFloat/Exposure");
//   const ui::WidgetRow* row = ui::FindWidgetRow(table, "ModelViewerPanel/SliderFloat/Exposure"); // null: not drawn
//   const ui::WidgetRow* second = ui::FindWidgetRow(table, "ModelViewerPanel/Checkbox/##enabled/item:1");
//
// Who calls it: the editor panels and Workspace.cpp, ui::DrawInspector and the canvas, TourPointer.cpp (lookups), the tests.

#pragma once

#include <string_view>

#include "Core/BasicTypes.h"
#include "UI/CanvasMath.h"

namespace ui
{
	// Rows one frame records: every control of the open panels with room to spare. Rows past it are dropped and counted.
	inline constexpr u32 WIDGET_TABLE_CAPACITY = 1024;
	// Bytes of a name with its terminating zero; a longer name is cut.
	inline constexpr u32 WIDGET_NAME_CAPACITY = 96;
	// The suffix of a name that picks one of several rows of that name: "<name>/item:N".
	inline constexpr std::string_view WIDGET_ITEM_SUFFIX = "/item:";

	struct WidgetRow
	{
		char m_Name[WIDGET_NAME_CAPACITY] = {};
		ui::Rect m_Rect; // screen pixels
		// The centre is inside the visible part of the widget's window: not scrolled away or clipped by a parent.
		bool m_IsVisible = false;
	};

	struct WidgetTable
	{
		WidgetRow m_Rows[WIDGET_TABLE_CAPACITY];
		u32 m_Count = 0; // rows recorded in the last frame, from the first
		u32 m_DroppedCount = 0; // rows the last frame could not keep
		bool m_IsRecording = false; // this frame records; set by BeginWidgetFrame
		// A name to scroll into view when it is drawn (the pointer's target was clipped); empty: none. Cleared once done.
		char m_ScrollTarget[WIDGET_NAME_CAPACITY] = {};
	};

	// Starts a frame of records: forgets the last frame's rows when `isRecording`; keeps them otherwise, so a lookup between
	// frames still finds what the last recording frame drew. Call once per frame before the panels draw.
	void BeginWidgetFrame(WidgetTable& table, bool isRecording);

	// Records Dear ImGui's last item under `name`. Does nothing when `table` is null or not recording.
	void RecordWidget(WidgetTable* table, const char* name);

	// The same with a printf-style name, formatted only while the table records.
	void RecordWidgetFormat(WidgetTable* table, const char* format, ...);

	// Records `rect` (screen pixels) under `name`, for a place that is not ImGui's last item (a row, a title bar).
	void RecordWidgetRect(WidgetTable* table, const ui::Rect& rect, bool isVisible, const char* name);

	// The first row called `name` in the last recorded frame, or for "<name>/item:N" the Nth row called <name>; null when it
	// was not drawn.
	const WidgetRow* FindWidgetRow(const WidgetTable& table, std::string_view name);

	// Asks the frame that draws the widget `name` next to scroll its window so the widget is in view.
	void RequestWidgetScroll(WidgetTable& table, std::string_view name);
} // namespace ui
