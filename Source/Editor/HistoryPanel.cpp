// Source/Editor/HistoryPanel.cpp
#include "Editor/HistoryPanel.h"

#include <cstdio>

#include "imgui.h"

#include "UI/Theme.h"
#include "UI/Tooltip.h"
#include "Undo/HistoryRows.h"
#include "Undo/UndoHistory.h"

namespace editor
{
	namespace
	{
		constexpr f32 COLUMN_WIDTH = 16.0f;  // pixels between two branch columns
		constexpr f32 DOT_RADIUS = 4.5f;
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
				std::snprintf
				(
					text,
					size,
					"%llu min",
					static_cast<unsigned long long>(seconds / SECONDS_PER_MINUTE)
				);
			}
			else
			{
				std::snprintf
				(
					text,
					size,
					"%llu h",
					static_cast<unsigned long long>(seconds / SECONDS_PER_HOUR)
				);
			}
		}
	}  // namespace

	HistoryPanelResult DrawHistoryPanel(
		const undo::UndoHistory& history,
		undo::HistoryLayout& layout
	)
	{
		HistoryPanelResult result;
		const bool canUndo = undo::CanUndo(history);
		const bool canRedo = undo::CanRedo(history);
		const bool canLater = history.m_Current + 1 < history.m_Steps.size();
		auto button =
			[&result](const char* label, bool isEnabled, HistoryAction action, const char* tooltip)
		{
			ImGui::BeginDisabled(!isEnabled);

			if (ImGui::SmallButton(label))
			{
				result.m_Action = action;
			}

			ImGui::EndDisabled();
			ui::ItemTooltip(tooltip);
			ImGui::SameLine();
		};

		button("Undo", canUndo, HistoryAction::UNDO, "Back to the parent state (Ctrl+Z)");
		button("Redo", canRedo, HistoryAction::REDO, "Down the branch undone last (Ctrl+Shift+Z)");
		button
		(
			"Earlier",
			canUndo || history.m_Current > 0,
			HistoryAction::EARLIER,
			"The state made before this one, on any branch (Ctrl+Alt+Z, Vim g-)"
		);

		button
		(
			"Later",
			canLater,
			HistoryAction::LATER,
			"The state made after this one, on any branch (Ctrl+Alt+Shift+Z, Vim g+)"
		);

		ImGui::NewLine();
		// the root is the state before the first step
		const u32 stepCount = undo::StepCount(history) - 1;
		ImGui::TextDisabled
		(
			"%u %s kept, %.1f / %.0f MiB%s",
			stepCount,
			stepCount == 1 ? "step" : "steps",
			static_cast<f64>(undo::HistoryBytes(history)) / BYTES_PER_MIB,
			static_cast<f64>(history.m_ByteLimit) / BYTES_PER_MIB,
			undo::IsModified(history) ? ", modified" : ""
		);

		ImGui::Separator();

		undo::RefreshHistoryRows(history, layout);
		const std::vector<undo::HistoryRow>& rows = layout.m_Rows;
		const u32 rowCount = static_cast<u32>(rows.size());
		const f32 graphWidth =
			static_cast<f32>(layout.m_ColumnCount) * ColumnWidth() + ColumnWidth() * 0.5f;
		const f32 rowHeight = ImGui::GetTextLineHeightWithSpacing();
		const u64 now = undo::NowMs(history);
		const u32 lineColor = ui::ThemeColor(ui::ColorRole::TEXT_DIMMED);
		const u32 currentColor = ui::ThemeColor(ui::ColorRole::ACCENT);
		const u32 savedColor = ui::ThemeColor(ui::ColorRole::STATUS_OK);
		ImGui::BeginChild("##history_rows");
		ImDrawList* drawList = ImGui::GetWindowDrawList();
		const ImVec2 origin = ImGui::GetCursorScreenPos();
		auto columnX = [&](u32 column)
		{
			return origin.x + ColumnWidth() * 0.5f + static_cast<f32>(column) * ColumnWidth();
		};

		auto rowY = [&](u32 row)
		{
			return origin.y + (static_cast<f32>(row) + 0.5f) * rowHeight;
		};

		// The lines come first, so the dots lie on them. A line can cross the visible part with both of its rows outside it.
		const f32 visibleTop = drawList->GetClipRectMin().y - LineThickness();
		const f32 visibleBottom = drawList->GetClipRectMax().y + LineThickness();

		for (u32 r = 0; r < rowCount; ++r)
		{
			const undo::HistoryRow& row = rows[r];
			const undo::UndoStep& step = history.m_Steps[row.m_Step];

			// The line to the parent: down this row's column, then across to the parent's column at the parent's row.
			if (step.m_Parent != undo::NO_STEP)
			{
				const u32 parentRow = rowCount - 1 - step.m_Parent;

				if (rowY(r) > visibleBottom || rowY(parentRow) < visibleTop)
				{
					continue;
				}

				const ImVec2 from(columnX(row.m_Column), rowY(r));
				const ImVec2 corner(columnX(row.m_Column), rowY(parentRow) - rowHeight * 0.5f);
				const ImVec2 to(columnX(row.m_ParentColumn), rowY(parentRow));
				drawList->AddLine(from, corner, lineColor, LineThickness());
				drawList->AddLine(corner, to, lineColor, LineThickness());
			}
		}

		// Only the rows in view are submitted; all have one height, so the scroll range is that of the whole list.
		ImGuiListClipper clipper;
		clipper.Begin(static_cast<int>(rowCount), rowHeight);

		while (clipper.Step())
		{
			for (u32 r = static_cast<u32>(clipper.DisplayStart);
				 r < static_cast<u32>(clipper.DisplayEnd);
				 ++r)
			{
				const undo::HistoryRow& row = rows[r];
				const undo::UndoStep& step = history.m_Steps[row.m_Step];
				const ImVec2 dot(columnX(row.m_Column), rowY(r));

				if (row.m_IsCurrent)
				{
					drawList->AddCircleFilled(dot, DotRadius() + 1.0f, currentColor);
				}
				else if (row.m_IsOnCurrentPath)
				{
					drawList->AddCircleFilled(dot, DotRadius(), lineColor);
				}
				else
				{
					drawList->AddCircle(dot, DotRadius(), lineColor, 0, LineThickness());
				}

				ImGui::SetCursorScreenPos
				(
					ImVec2(origin.x + graphWidth, origin.y + static_cast<f32>(r) * rowHeight)
				);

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
					textColor = currentColor;
				}
				else if (row.m_IsSaved)
				{
					textColor = savedColor;
				}

				ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(textColor));

				if (ImGui::Selectable
					(
						label,
						row.m_IsCurrent,
						ImGuiSelectableFlags_None,
						ImVec2(0.0f, 0.0f)
					) &&
					!row.m_IsCurrent)
				{
					result.m_Action = HistoryAction::JUMP;
					result.m_Step = row.m_Step;
				}

				ImGui::PopStyleColor();

				if (ImGui::IsItemHovered())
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
		}

		ImGui::EndChild();

		return result;
	}
} // namespace editor
