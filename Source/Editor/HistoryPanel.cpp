// Source/Editor/HistoryPanel.cpp

#include "Editor/HistoryPanel.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "imgui.h"

#include "imgui_internal.h"

#include "UI/Theme.h"
#include "UI/Tooltip.h"
#include "UI/WidgetTable.h"
#include "Undo/HistoryRows.h"
#include "Undo/UndoHistory.h"

namespace
{
	constexpr f32 COLUMN_WIDTH = 16.0f;  // pixels between two branch columns
	// The largest part of the panel's width that the graph may take: the labels stay in view however many branches there are.
	constexpr f32 GRAPH_MAXIMUM_SHARE = 0.4f;
	constexpr f32 DOT_RADIUS = 4.5f;
	constexpr int DOT_SEGMENTS = 16; // Dear ImGui's own choice for so small a circle shows its corners
	constexpr f32 CURRENT_DOT_GROWTH = 1.0f; // added to the radius of the current step's dot
	constexpr f32 LINE_THICKNESS = 1.5f;
	constexpr u64 MILLISECONDS_PER_SECOND = 1000;
	constexpr u64 SECONDS_PER_MINUTE = 60;
	constexpr u64 SECONDS_PER_HOUR = 3600;
	constexpr f64 BYTES_PER_MIB = 1024.0 * 1024.0;

	// The graph sizes at the UI scale (UI/Theme.h).
	f32 ColumnWidth()
	{
		return ui::Scaled(COLUMN_WIDTH);
	}

	f32 DotRadius()
	{
		return ui::Scaled(DOT_RADIUS);
	}

	f32 LineThickness()
	{
		return ui::Scaled(LINE_THICKNESS);
	}

// "12 s", "4 min", "2 h": how long ago a step was made.
	void FormatAge(char* text, std::size_t size, u64 ageMs)
	{
		const u64 seconds = ageMs / MILLISECONDS_PER_SECOND;

		if (seconds < SECONDS_PER_MINUTE)
		{
			std::snprintf(text, size, "%llu s", static_cast<unsigned long long>(seconds));
		}
		else if (seconds < SECONDS_PER_HOUR)
		{
			std::snprintf(text, size, "%llu min", static_cast<unsigned long long>(seconds / SECONDS_PER_MINUTE));
		}
		else
		{
			std::snprintf(text, size, "%llu h", static_cast<unsigned long long>(seconds / SECONDS_PER_HOUR));
		}
	}

	// Where the rows are laid out on screen, shared by the line and row passes.
	struct HistoryGeometry
	{
		ImVec2 m_Origin;
		f32 m_RowHeight;
		f32 m_GraphWidth;
		u32 m_LastColumn; // branches past it are drawn on it
		u32 m_LineColor;
		u32 m_CurrentColor;
		ui::WidgetTable* m_Widgets; // not owned
		bool m_HaveRowsMovedUnderPress; // HistoryLayout
		u32 m_CurrentAtPress; // HistoryLayout
	};

	// The dots are centred on the middle of a pixel in x and y: a small dot centred between two pixels has a flat side.
	f32 HistoryColumnX(const HistoryGeometry& geometry, u32 column)
	{
		const f32 columnWidth = ColumnWidth();

		const u32 shownColumn = std::min(column, geometry.m_LastColumn);

		return std::floor(geometry.m_Origin.x + columnWidth * 0.5f + static_cast<f32>(shownColumn) * columnWidth) + 0.5f;
	}

	f32 HistoryRowY(const HistoryGeometry& geometry, u32 row)
	{
		return std::floor(geometry.m_Origin.y + (static_cast<f32>(row) + 0.5f) * geometry.m_RowHeight) + 0.5f;
	}

	void DrawHistoryButton
	(
		editor::HistoryPanelResult& result,
		const char* label,
		bool isEnabled,
		editor::HistoryAction action,
		const char* tooltip,
		ui::WidgetTable* widgets
	)
	{
		ImGui::BeginDisabled(!isEnabled);

		if (ImGui::SmallButton(label))
		{
			result.m_Action = action;
		}

		ui::RecordWidgetFormat(widgets, "HistoryPanel/SmallButton/%s", label);
		ImGui::EndDisabled();
		ui::ItemTooltip(tooltip);
		ImGui::SameLine();
	}

	void DrawHistoryButtons(const undo::UndoHistory& history, editor::HistoryPanelResult& result, ui::WidgetTable* widgets)
	{
		const bool canUndo = undo::CanUndo(history);
		const bool canRedo = undo::CanRedo(history);
		const bool canLater = history.m_Current + 1 < history.m_Steps.size();

		DrawHistoryButton(result, "Undo", canUndo, editor::HistoryAction::UNDO, "Back to the parent state (Ctrl+Z)", widgets);

		DrawHistoryButton
		(
			result,
			"Redo",
			canRedo,
			editor::HistoryAction::REDO,
			"Down the branch undone last (Ctrl+Shift+Z)",
			widgets
		);

		DrawHistoryButton
		(
			result,
			"Earlier",
			canUndo || history.m_Current > 0,
			editor::HistoryAction::EARLIER,
			"The state made before this one, on any branch (Ctrl+Alt+Z)",
			widgets
		);

		DrawHistoryButton
		(
			result,
			"Later",
			canLater,
			editor::HistoryAction::LATER,
			"The state made after this one, on any branch (Ctrl+Alt+Shift+Z)",
			widgets
		);
	}

	void DrawHistorySummary(const undo::UndoHistory& history)
	{
		// the root is the state before the first step
		const u32 totalSteps = undo::StepCount(history);
		const u32 stepCount = totalSteps > 0 ? totalSteps - 1 : 0;
		ImGui::TextDisabled
		(
			"%u %s kept, %.1f / %.0f MiB%s",
			stepCount,
			stepCount == 1 ? "step" : "steps",
			static_cast<f64>(undo::HistoryBytes(history)) / BYTES_PER_MIB,
			static_cast<f64>(history.m_ByteLimit) / BYTES_PER_MIB,
			undo::IsModified(history) ? ", modified" : ""
		);

		if (history.m_RefusedChangeCount > 0)
		{
			// The edit is in the document but the history could not take it (its payload would pass 4 GB).
			const ImVec4 warningColor = ImGui::ColorConvertU32ToFloat4(ui::ThemeColor(ui::ColorRole::STATUS_WARNING));
			const char* const verb = history.m_RefusedChangeCount == 1 ? "edit was" : "edits were";
			ImGui::TextColored(warningColor, "%u %s too large to record: cannot be undone", history.m_RefusedChangeCount, verb);
		}
	}

	// The lines come first, so the dots lie on them. A line can cross the visible part with both of its rows outside it.
	void DrawHistoryLines
	(
		const undo::UndoHistory& history,
		const std::vector<undo::HistoryRow>& rows,
		const HistoryGeometry& geometry,
		ImDrawList* drawList
	)
	{
		const u32 rowCount = static_cast<u32>(rows.size());
		const f32 visibleTop = drawList->GetClipRectMin().y - LineThickness();
		const f32 visibleBottom = drawList->GetClipRectMax().y + LineThickness();

		for (u32 r = 0; r < rowCount; ++r)
		{
			const undo::HistoryRow& row = rows[r];
			const undo::UndoStep& step = history.m_Steps[row.m_Step];

			// The line to the parent: down this row's column, then across to the parent's column at the parent's row.
			if (step.m_Parent == undo::NO_STEP)
			{
				continue;
			}

			const u32 parentRow = rowCount - 1 - step.m_Parent;
			const f32 rowY = HistoryRowY(geometry, r);
			const f32 parentY = HistoryRowY(geometry, parentRow);

			if (rowY > visibleBottom || parentY < visibleTop)
			{
				continue;
			}

			const f32 columnX = HistoryColumnX(geometry, row.m_Column);
			const ImVec2 from(columnX, rowY);
			const ImVec2 corner(columnX, parentY - geometry.m_RowHeight * 0.5f);
			const ImVec2 to(HistoryColumnX(geometry, row.m_ParentColumn), parentY);
			drawList->AddLine(from, corner, geometry.m_LineColor, LineThickness());
			drawList->AddLine(corner, to, geometry.m_LineColor, LineThickness());
		}
	}

	void DrawHistoryDot(ImDrawList* drawList, const undo::HistoryRow& row, const ImVec2& dot, const HistoryGeometry& geometry)
	{
		if (row.m_IsCurrent)
		{
			drawList->AddCircleFilled(dot, DotRadius() + ui::Scaled(CURRENT_DOT_GROWTH), geometry.m_CurrentColor, DOT_SEGMENTS);
		}
		else if (row.m_IsOnCurrentPath)
		{
			drawList->AddCircleFilled(dot, DotRadius(), geometry.m_LineColor, DOT_SEGMENTS);
		}
		else
		{
			drawList->AddCircle(dot, DotRadius(), geometry.m_LineColor, DOT_SEGMENTS, LineThickness());
		}
	}

	void DrawHistoryRow
	(
		const undo::HistoryRow& row,
		const undo::UndoStep& step,
		u32 rowIndex,
		u64 now,
		const HistoryGeometry& geometry,
		ImDrawList* drawList,
		editor::HistoryPanelResult& result
	)
	{
		const u32 savedColor = ui::ThemeColor(ui::ColorRole::STATUS_OK);
		DrawHistoryDot
		(
			drawList,
			row,
			ImVec2(HistoryColumnX(geometry, row.m_Column), HistoryRowY(geometry, rowIndex)),
			geometry
		);

		ImGui::SetCursorScreenPos(ImVec2
		(
			geometry.m_Origin.x + geometry.m_GraphWidth,
			geometry.m_Origin.y + static_cast<f32>(rowIndex) * geometry.m_RowHeight
		));

		char age[24];
		FormatAge(age, sizeof(age), now >= step.m_TimeMs ? now - step.m_TimeMs : 0);
		char label[160];
		std::snprintf
		(
			label,
			sizeof(label),
			"%3u  %s%s##step%u",
			row.m_Step,
			step.m_Label,
			row.m_IsSaved ? "  (saved)" : "",
			row.m_Step
		);

		u32 textColor = ImGui::GetColorU32(ImGuiCol_Text);

		if (row.m_IsCurrent)
		{
			textColor = geometry.m_CurrentColor;
		}
		else if (row.m_IsSaved)
		{
			textColor = savedColor;
		}

		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(textColor));

		const bool isClicked = ImGui::Selectable(label, row.m_IsCurrent, ImGuiSelectableFlags_None, ImVec2(0.0f, 0.0f));

		// When the press itself recorded a step, this row moves away from under the mouse before the button comes up
		// (DrawHistoryPanel), and ImGui reports no click. Such a release counts as a click here, with two exceptions: a press
		// that was taken back (a long press, a second finger) is released off the screen, and a press on the row that was
		// current at that moment must not undo the new step.
		const bool isReleased = ImGui::IsItemDeactivated() && ImGui::IsMouseReleased(ImGuiMouseButton_Left);
		const bool hasStayed = ImGui::IsMousePosValid() && !ImGui::IsMouseDragPastThreshold(ImGuiMouseButton_Left);
		const bool wasCurrent = row.m_Step == geometry.m_CurrentAtPress;
		const bool isClickedWhileMoving = geometry.m_HaveRowsMovedUnderPress && isReleased && hasStayed && !wasCurrent;

		if ((isClicked || isClickedWhileMoving) && !row.m_IsCurrent)
		{
			result.m_Action = editor::HistoryAction::JUMP;
			result.m_Step = row.m_Step;
		}

		ui::RecordWidget(geometry.m_Widgets, "HistoryPanel/Selectable/(dynamic)");
		ui::RecordWidgetFormat(geometry.m_Widgets, "HistoryPanel/Selectable/state %u", row.m_Step);
		ImGui::PopStyleColor();

		const bool isTooltipWanted = ui::AreTooltipsShown() && ImGui::IsItemHovered();

		if (isTooltipWanted)
		{
			ImGui::SetTooltip
			(
				"State %u: %s\n%u change(s), made %s ago\nClick to go to this state.",
				row.m_Step,
				step.m_Label,
				step.m_ChangeCount,
				age
			);
		}
	}
} // namespace

namespace editor
{
	HistoryPanelResult DrawHistoryPanel(const undo::UndoHistory& history, undo::HistoryLayout& layout, ui::WidgetTable* widgets)
	{
		HistoryPanelResult result;
		DrawHistoryButtons(history, result, widgets);

		ImGui::NewLine();
		DrawHistorySummary(history);

		ImGui::Separator();

		// A press can record a new step before this panel is drawn (a typed number that was not confirmed yet). In that frame the
		// rows stay where they were when the user aimed at them.
		const bool isPressed = ImGui::IsMouseClicked(ImGuiMouseButton_Left);
		const bool areRowsHeld = isPressed && undo::HasOnlyNewSteps(history, layout);

		if (isPressed)
		{
			layout.m_HaveRowsMovedUnderPress = areRowsHeld;
			layout.m_CurrentAtPress = layout.m_Current;
		}

		if (!areRowsHeld)
		{
			undo::RefreshHistoryRows(history, layout);
		}

		const std::vector<undo::HistoryRow>& rows = layout.m_Rows;
		const u32 rowCount = static_cast<u32>(rows.size());
		ImGui::BeginChild("##history_rows");
		ImDrawList* drawList = ImGui::GetWindowDrawList();
		const f32 graphRoom = ImGui::GetContentRegionAvail().x * GRAPH_MAXIMUM_SHARE;
		const u32 fittingColumnCount = std::max(static_cast<u32>(graphRoom / ColumnWidth()), 1u);
		const u32 shownColumnCount = std::clamp(layout.m_ColumnCount, 1u, fittingColumnCount);
		const HistoryGeometry geometry =
		{
			.m_Origin = ImGui::GetCursorScreenPos(),
			.m_RowHeight = ImGui::GetTextLineHeightWithSpacing(),
			.m_GraphWidth = static_cast<f32>(shownColumnCount) * ColumnWidth() + ColumnWidth() * 0.5f,
			.m_LastColumn = shownColumnCount - 1,
			.m_LineColor = ui::ThemeColor(ui::ColorRole::TEXT_DIMMED),
			.m_CurrentColor = ui::ThemeColor(ui::ColorRole::ACCENT),
			.m_Widgets = widgets,
			.m_HaveRowsMovedUnderPress = layout.m_HaveRowsMovedUnderPress,
			.m_CurrentAtPress = layout.m_CurrentAtPress,
		};

		const u64 now = undo::NowMs(history);
		DrawHistoryLines(history, rows, geometry, drawList);

		// Only the rows in view are submitted; all have one height, so the scroll range is that of the whole list.
		ImGuiListClipper clipper;
		clipper.Begin(static_cast<int>(rowCount), geometry.m_RowHeight);

		while (clipper.Step())
		{
			for (u32 r = static_cast<u32>(clipper.DisplayStart); r < static_cast<u32>(clipper.DisplayEnd); ++r)
			{
				const undo::HistoryRow& row = rows[r];
				DrawHistoryRow(row, history.m_Steps[row.m_Step], r, now, geometry, drawList, result);
			}
		}

		ImGui::EndChild();

		return result;
	}
} // namespace editor
