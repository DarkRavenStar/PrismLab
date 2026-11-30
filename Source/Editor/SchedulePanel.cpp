// Source/Editor/SchedulePanel.cpp
// entity store Schedule panel: rows from entities::Schedule, frame history ring, four tabs (see SchedulePanel.h).
#include "Editor/SchedulePanel.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>

#include "imgui.h"

#include "Ui/Tooltip.h"

namespace editor
{
	namespace
	{
		constexpr f32 NANOSECONDS_PER_MILLISECOND = 1.0e6f;
		constexpr f32 LANE_HEIGHT = 26.0f;
		constexpr f32 LANE_GAP = 4.0f;
		constexpr f32 LANE_LABEL_WIDTH = 70.0f;
		constexpr f32 TIME_AXIS_HEIGHT = 18.0f;
		constexpr f32 MIN_BAR_LABEL_WIDTH = 46.0f;  // pixels a bar needs before its name is written in it
		constexpr f32 HUE_STEP = 0.137f;  // golden-ratio-like step so neighbouring system ids get different hues
		constexpr f32 BAR_SATURATION = 0.55f;
		constexpr f32 BAR_VALUE = 0.75f;
		constexpr f32 PLOT_HEIGHT = 120.0f;
		constexpr u32 NO_SCHEDULE_ROW = ~0u; // in SchedulePanel::m_RowOfSystem: a system without a row

// The text after the last "::" ("scene::entities::Compose" -> "Compose").
		std::string ShortSystemName(const std::string& qualified)
		{
			const std::size_t cut = qualified.rfind("::");
			return cut == std::string::npos ? qualified : qualified.substr(cut + 2);
		}

		ImU32 SystemColor(u32 systemId)
		{
			const f32 hue = std::fmod(static_cast<f32>(systemId) * HUE_STEP, 1.0f);
			return ImColor::HSV(hue, BAR_SATURATION, BAR_VALUE);
		}

		void AppendName(std::string& list, const std::string& name)
		{
			if (!list.empty())
			{
				list += ", ";
			}
			list += name;
		}

		// The index of the column of the access row's type, panel.m_AccessColumns.size() when there is none yet.
		std::size_t FindAccessColumn(const SchedulePanel& panel, const entities::AccessRow& access)
		{
			std::size_t index = 0;
			while (index < panel.m_AccessColumns.size() &&
				(panel.m_AccessColumns[index].m_IsSingleton != access.m_IsSingleton ||
					panel.m_AccessColumns[index].m_TypeIndex != access.m_TypeIndex))
			{
				++index;
			}
			return index;
		}

		ScheduleSeriesSummary SeriesStats(const f32* values, u32 stride, u32 count)
		{
			ScheduleSeriesSummary stats;
			if (count == 0)
			{
				return stats;
			}
			f32 sum = 0.0f;
			stats.m_Min = std::numeric_limits<f32>::max();
			for (u32 i = 0; i < count; ++i)
			{
				const f32 value = values[static_cast<std::size_t>(i) * stride];
				stats.m_Min = std::min(stats.m_Min, value);
				stats.m_Max = std::max(stats.m_Max, value);
				sum += value;
			}
			stats.m_Avg = sum / static_cast<f32>(count);
			return stats;
		}

// Ring values oldest first, for the plot.
		void OrderedFrameMs(const SchedulePanel& panel, std::vector<f32>& out)
		{
			out.clear();
			const u32 start = panel.m_HistoryCount < SCHEDULE_HISTORY_FRAMES ? 0 : panel.m_HistoryNext;
			for (u32 i = 0; i < panel.m_HistoryCount; ++i)
			{
				out.push_back(panel.m_FrameMs[(start + i) % SCHEDULE_HISTORY_FRAMES]);
			}
		}

		void DrawHeader(const SchedulePanel& panel, const entities::Schedule& schedule)
		{
			const ScheduleSeriesSummary frame = FrameMsStats(panel);
			ImGui::Text
			(
				"frame %.3f ms   min %.3f  avg %.3f  max %.3f  (last %u frames)   %u systems in %u stages   %u sync nodes",
				schedule.LastFrameMs(),
				static_cast<double>(frame.m_Min),
				static_cast<double>(frame.m_Avg),
				static_cast<double>(frame.m_Max),
				panel.m_HistoryCount,
				static_cast<u32>(schedule.Systems().size()),
				static_cast<u32>(schedule.Stages().size()),
				schedule.LastFrameSyncNodes()
			);
			if (!schedule.BuildErrors().empty())
			{
				ImGui::TextColored
				(
					ImVec4(1.0f, 0.4f, 0.3f, 1.0f),
					"schedule build error: %s",
					schedule.BuildErrors().front().c_str()
				);
			}
		}

		void DrawSystemsTab(const SchedulePanel& panel, const entities::Schedule& schedule)
		{
			constexpr ImGuiTableFlags flags = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
				ImGuiTableFlags_ScrollY | ImGuiTableFlags_ScrollX | ImGuiTableFlags_Resizable |
				ImGuiTableFlags_SizingFixedFit;
			if (!ImGui::BeginTable("##systems", 12, flags))
			{
				return;
			}
			ImGui::TableSetupScrollFreeze(0, 1);
			ImGui::TableSetupColumn("Stage");
			ImGui::TableSetupColumn("System");
			ImGui::TableSetupColumn("Reads");
			ImGui::TableSetupColumn("Writes");
			ImGui::TableSetupColumn("Last ms");
			ImGui::TableSetupColumn("Min");
			ImGui::TableSetupColumn("Avg");
			ImGui::TableSetupColumn("Max");
			ImGui::TableSetupColumn("Thread");
			ImGui::TableSetupColumn("Chunks");
			ImGui::TableSetupColumn("Rows");
			ImGui::TableSetupColumn("Chunking");
			ImGui::TableHeadersRow();
			for (const SchedulePanelSystemRow& row : panel.m_Systems)
			{
				const entities::SystemInfo& system = *schedule.Systems()[row.m_System];
				const ScheduleSeriesSummary stats = SystemMsStats(panel, row.m_System);
				ImGui::TableNextRow();
				ImGui::TableNextColumn();
				ImGui::TextUnformatted(panel.m_StageNames[row.m_Stage].c_str());
				ImGui::TableNextColumn();
				ImGui::PushStyleColor(ImGuiCol_Text, SystemColor(row.m_System) | 0xFF000000u);
				ImGui::TextUnformatted(row.m_Name.c_str());
				ImGui::PopStyleColor();
				if (ImGui::IsItemHovered())
				{
					ImGui::SetTooltip("%s%s", system.m_Name.c_str(), system.m_Enabled ? "" : "\n(disabled)");
				}
				ImGui::TableNextColumn();
				ImGui::TextUnformatted(row.m_Reads.c_str());
				ImGui::TableNextColumn();
				ImGui::TextUnformatted(row.m_Writes.c_str());
				ImGui::TableNextColumn();
				ImGui::Text("%.3f", system.m_LastMs);
				ImGui::TableNextColumn();
				ImGui::Text("%.3f", static_cast<double>(stats.m_Min));
				ImGui::TableNextColumn();
				ImGui::Text("%.3f", static_cast<double>(stats.m_Avg));
				ImGui::TableNextColumn();
				ImGui::Text("%.3f", static_cast<double>(stats.m_Max));
				ImGui::TableNextColumn();
				ImGui::Text("%u", system.m_LastThread);
				ImGui::TableNextColumn();
				ImGui::Text("%u", system.m_LastChunks);
				ImGui::TableNextColumn();
				ImGui::Text("%u", system.m_LastRows);
				ImGui::TableNextColumn();
				ImGui::TextUnformatted(system.m_SerialChunks ? system.m_SerialReason.c_str() : "parallel chunks");
			}
			ImGui::EndTable();
		}

		// One row per system, one column per touched type; "R", "W" or "RW". Writers are drawn warm so contention stands out.
		void DrawAccessTab(const SchedulePanel& panel)
		{
			constexpr ImGuiTableFlags flags = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
				ImGuiTableFlags_ScrollY | ImGuiTableFlags_ScrollX | ImGuiTableFlags_SizingFixedFit;
			const std::size_t columnCount = panel.m_AccessColumns.size();
			if (columnCount == 0 || !ImGui::BeginTable("##access", static_cast<int>(columnCount) + 1, flags))
			{
				return;
			}
			ImGui::TableSetupScrollFreeze(1, 1);
			ImGui::TableSetupColumn("System");
			for (const SchedulePanelAccessColumn& column : panel.m_AccessColumns)
			{
				ImGui::TableSetupColumn(column.m_Label.c_str());
			}
			ImGui::TableHeadersRow();
			for (std::size_t rowIndex = 0; rowIndex < panel.m_Systems.size(); ++rowIndex)
			{
				ImGui::TableNextRow();
				ImGui::TableNextColumn();
				ImGui::TextUnformatted(panel.m_Systems[rowIndex].m_Name.c_str());
				for (std::size_t columnIndex = 0; columnIndex < columnCount; ++columnIndex)
				{
					ImGui::TableNextColumn();
					const ScheduleAccess access = panel.m_AccessCells[rowIndex * columnCount + columnIndex];
					if (access == ScheduleAccess::NONE)
					{
						continue;
					}
					const char* text = access == ScheduleAccess::READ ? "R"
						: access == ScheduleAccess::WRITE             ? "W"
																	  : "RW";
					const ImVec4 color = access == ScheduleAccess::READ ? ImVec4(0.45f, 0.8f, 0.5f, 1.0f)
																		: ImVec4(1.0f, 0.55f, 0.3f, 1.0f);
					ImGui::TextColored(color, "%s", text);
				}
			}
			ImGui::EndTable();
		}

		// Lists the systems whose span overlaps `systemId`'s span in the last frame.
		void OverlapTooltip(const entities::SystemSpanCapture& capture, const entities::Schedule& schedule, u32 systemId)
		{
			const entities::SystemSpan& self = capture.m_Spans[systemId];
			const entities::SystemInfo& info = *schedule.Systems()[systemId];
			ImGui::BeginTooltip();
			ImGui::Text("%s", info.m_Name.c_str());
			ImGui::Text
			(
				"%.3f ms on thread %u, started %.3f ms into the frame",
				static_cast<double>(self.m_EndNs - self.m_BeginNs) / static_cast<double>(NANOSECONDS_PER_MILLISECOND),
				self.m_Thread,
				static_cast<double>(self.m_BeginNs - capture.m_FrameStartNs) /
					static_cast<double>(NANOSECONDS_PER_MILLISECOND)
			);
			std::string together;
			for (u32 other = 0; other < capture.m_Spans.size(); ++other)
			{
				const entities::SystemSpan& span = capture.m_Spans[other];
				if (other != systemId && span.m_EndNs != 0 && span.m_BeginNs < self.m_EndNs &&
					self.m_BeginNs < span.m_EndNs)
				{
					AppendName(together, ShortSystemName(schedule.Systems()[other]->m_Name));
				}
			}
			ImGui::Text("ran at the same time as: %s", together.empty() ? "(nothing)" : together.c_str());
			ImGui::EndTooltip();
		}

		void DrawTimeline(const SchedulePanel& panel, const entities::Schedule& schedule)
		{
			const entities::SystemSpanCapture& capture = schedule.LastFrameSpans();
			u32 laneCount = 1;
			u32 ranCount = 0;
			for (const entities::SystemSpan& span : capture.m_Spans)
			{
				if (span.m_EndNs != 0)
				{
					laneCount = std::max(laneCount, span.m_Thread + 1);
					++ranCount;
				}
			}
			if (ranCount == 0)
			{
				ImGui::TextDisabled("No frame captured yet: the capture runs while this window is open.");
				return;
			}
			const f32 frameNs = static_cast<f32>(std::max<u64>(capture.m_FrameEndNs - capture.m_FrameStartNs, 1));
			const f32 width = std::max(ImGui::GetContentRegionAvail().x - LANE_LABEL_WIDTH, 100.0f);
			const ImVec2 origin = ImGui::GetCursorScreenPos();
			const f32 left = origin.x + LANE_LABEL_WIDTH;
			ImDrawList* drawList = ImGui::GetWindowDrawList();
			const ImU32 textColor = ImGui::GetColorU32(ImGuiCol_Text);
			const ImU32 laneColor = ImGui::GetColorU32(ImGuiCol_FrameBg);
			// Time axis: a tick per millisecond when there is room, else per tenth of the frame.
			const f32 frameMs = frameNs / NANOSECONDS_PER_MILLISECOND;
			for (u32 tick = 0; tick <= 10; ++tick)
			{
				const f32 x = left + width * static_cast<f32>(tick) / 10.0f;
				drawList->AddLine
				(
					ImVec2(x, origin.y + TIME_AXIS_HEIGHT - 4.0f),
					ImVec2(x, origin.y + TIME_AXIS_HEIGHT),
					textColor
				);
				char label[24];
				std::snprintf
				(
					label,
					sizeof(label),
					"%.2f",
					static_cast<double>(frameMs * static_cast<f32>(tick) / 10.0f)
				);
				drawList->AddText(ImVec2(x + 2.0f, origin.y), textColor, label);
			}
			const f32 lanesTop = origin.y + TIME_AXIS_HEIGHT;
			for (u32 lane = 0; lane < laneCount; ++lane)
			{
				const f32 top = lanesTop + static_cast<f32>(lane) * (LANE_HEIGHT + LANE_GAP);
				drawList->AddRectFilled(ImVec2(left, top), ImVec2(left + width, top + LANE_HEIGHT), laneColor);
				char label[24];
				std::snprintf(label, sizeof(label), lane == 0 ? "thread 0 (main)" : "thread %u", lane);
				drawList->AddText(ImVec2(origin.x, top + 5.0f), textColor, label);
			}
			ImGui::Dummy(ImVec2
			(
				LANE_LABEL_WIDTH + width,
				TIME_AXIS_HEIGHT + static_cast<f32>(laneCount) * (LANE_HEIGHT + LANE_GAP)
			));
			const ImVec2 mouse = ImGui::GetIO().MousePos;
			u32 hovered = ~0u;
			for (const SchedulePanelSystemRow& row : panel.m_Systems)
			{
				if (row.m_System >= capture.m_Spans.size())
				{
					continue;
				}
				const entities::SystemSpan& span = capture.m_Spans[row.m_System];
				if (span.m_EndNs == 0)
				{
					continue;
				}
				const f32 x0 = left + width * static_cast<f32>(span.m_BeginNs - capture.m_FrameStartNs) / frameNs;
				const f32 x1 = std::max
				(
					left + width * static_cast<f32>(span.m_EndNs - capture.m_FrameStartNs) / frameNs,
					x0 + 1.5f
				);
				const f32 top = lanesTop + static_cast<f32>(span.m_Thread) * (LANE_HEIGHT + LANE_GAP);
				const ImVec2 min(x0, top + 1.0f);
				const ImVec2 max(x1, top + LANE_HEIGHT - 1.0f);
				drawList->AddRectFilled(min, max, SystemColor(row.m_System), 2.0f);
				if (x1 - x0 >= MIN_BAR_LABEL_WIDTH)
				{
					drawList->PushClipRect(min, max, true);
					drawList->AddText(ImVec2(x0 + 3.0f, top + 5.0f), IM_COL32(0, 0, 0, 255), row.m_Name.c_str());
					drawList->PopClipRect();
				}
				if (mouse.x >= min.x && mouse.x <= max.x && mouse.y >= min.y && mouse.y <= max.y)
				{
					hovered = row.m_System;
				}
			}
			if (hovered != ~0u && ImGui::IsWindowHovered())
			{
				OverlapTooltip(capture, schedule, hovered);
			}
		}

		void DrawDependencies(const SchedulePanel& panel)
		{
			ImGui::Separator();
			ImGui::Text
			(
				"Dependencies (%u): the system on the right waits for the one on the left",
				static_cast<u32>(panel.m_Dependencies.size())
			);
			constexpr ImGuiTableFlags flags =
				ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit;
			if (!ImGui::BeginTable("##dependencies", 3, flags))
			{
				return;
			}
			ImGui::TableSetupColumn("Finishes first");
			ImGui::TableSetupColumn("Then runs");
			ImGui::TableSetupColumn("Because");
			ImGui::TableHeadersRow();
			for (const entities::SystemDependency& edge : panel.m_Dependencies)
			{
				ImGui::TableNextRow();
				ImGui::TableNextColumn();
				ImGui::TextUnformatted(ScheduleSystemName(panel, edge.m_From));
				ImGui::TableNextColumn();
				ImGui::TextUnformatted(ScheduleSystemName(panel, edge.m_To));
				ImGui::TableNextColumn();
				ImGui::TextUnformatted(edge.m_Reason.c_str());
			}
			ImGui::EndTable();
		}

		void DrawHistoryTab(const SchedulePanel& panel)
		{
			std::vector<f32> ordered;
			OrderedFrameMs(panel, ordered);
			const ScheduleSeriesSummary stats = FrameMsStats(panel);
			char overlay[96];
			std::snprintf
			(
				overlay,
				sizeof(overlay),
				"min %.3f  avg %.3f  max %.3f ms",
				static_cast<double>(stats.m_Min),
				static_cast<double>(stats.m_Avg),
				static_cast<double>(stats.m_Max)
			);
			ImGui::PlotLines
			(
				"##framems",
				ordered.data(),
				static_cast<int>(ordered.size()),
				0,
				overlay,
				0.0f,
				std::max(stats.m_Max * 1.1f, 0.001f),
				ImVec2(ImGui::GetContentRegionAvail().x, PLOT_HEIGHT)
			);
			ImGui::TextDisabled
			(
				"%u frames kept; the schedule time of one frame, scheduling thread view (Schedule::RunFrame).",
				panel.m_HistoryCount
			);
		}
	} // namespace

	ScheduleSeriesSummary FrameMsStats(const SchedulePanel& panel)
	{
		return SeriesStats(panel.m_FrameMs.data(), 1, panel.m_HistoryCount);
	}

	ScheduleSeriesSummary SystemMsStats(const SchedulePanel& panel, u32 systemIndex)
	{
		const std::size_t stride = panel.m_SystemMs.empty() ? 0 : panel.m_SystemMs.size() / SCHEDULE_HISTORY_FRAMES;
		if (systemIndex >= stride)
		{
			return {};
		}
		return SeriesStats(panel.m_SystemMs.data() + systemIndex, static_cast<u32>(stride), panel.m_HistoryCount);
	}

	void RefreshScheduleRows(SchedulePanel& panel, const entities::Schedule& schedule)
	{
		const u32 systemCount = static_cast<u32>(schedule.Systems().size());
		if (panel.m_BuiltNumber == schedule.BuildNumber() && panel.m_BuiltSystemCount == systemCount)
		{
			return;
		}
		panel.m_BuiltNumber = schedule.BuildNumber();
		panel.m_BuiltSystemCount = systemCount;
		panel.m_StageNames = schedule.Stages();
		panel.m_Systems.clear();
		panel.m_AccessRows.clear();
		panel.m_Dependencies.clear();
		entities::CollectAccessRows(schedule, panel.m_AccessRows);
		schedule.CollectDependencies(panel.m_Dependencies);
		for (const auto& system : schedule.Systems())
		{
			SchedulePanelSystemRow row;
			row.m_System = system->m_Id;
			row.m_Stage = system->m_Stage;
			row.m_Name = ShortSystemName(system->m_Name);
			for (const entities::AccessRow& access : panel.m_AccessRows)
			{
				if (access.m_System != system->m_Id)
				{
					continue;
				}
				const std::string name = (access.m_IsSingleton ? "singleton " : "") + access.m_Name;
				if (access.m_IsRead)
				{
					AppendName(row.m_Reads, name);
				}
				if (access.m_IsWrite)
				{
					AppendName(row.m_Writes, name);
				}
			}
			panel.m_Systems.push_back(std::move(row));
		}
		// Stage by stage in registration order, which is the order the schedule is equivalent to.
		std::stable_sort
		(
			panel.m_Systems.begin(),
			panel.m_Systems.end(),
			[](const SchedulePanelSystemRow& a, const SchedulePanelSystemRow& b)
			{
				return a.m_Stage < b.m_Stage;
			}
		);
		BuildScheduleLookups(panel);
		// The history rows have one value per system of this graph: a new build starts a new history.
		panel.m_SystemMs.assign(static_cast<std::size_t>(systemCount) * SCHEDULE_HISTORY_FRAMES, 0.0f);
		panel.m_FrameMs.fill(0.0f);
		panel.m_HistoryCount = 0;
		panel.m_HistoryNext = 0;
	}

	void BuildScheduleLookups(SchedulePanel& panel)
	{
		panel.m_RowOfSystem.assign(panel.m_Systems.size(), NO_SCHEDULE_ROW);
		for (std::size_t rowIndex = 0; rowIndex < panel.m_Systems.size(); ++rowIndex)
		{
			const u32 systemId = panel.m_Systems[rowIndex].m_System;
			if (systemId >= panel.m_RowOfSystem.size())
			{
				panel.m_RowOfSystem.resize(systemId + 1, NO_SCHEDULE_ROW);
			}
			panel.m_RowOfSystem[systemId] = static_cast<u32>(rowIndex);
		}

		panel.m_AccessColumns.clear();
		for (const entities::AccessRow& access : panel.m_AccessRows)
		{
			if (FindAccessColumn(panel, access) == panel.m_AccessColumns.size())
			{
				panel.m_AccessColumns.push_back({
					.m_IsSingleton = access.m_IsSingleton,
					.m_TypeIndex = access.m_TypeIndex,
					.m_Label = (access.m_IsSingleton ? "singleton " : "") + access.m_Name,
				});
			}
		}

		const std::size_t columnCount = panel.m_AccessColumns.size();
		panel.m_AccessCells.assign(panel.m_Systems.size() * columnCount, ScheduleAccess::NONE);
		for (const entities::AccessRow& access : panel.m_AccessRows)
		{
			if (access.m_System >= panel.m_RowOfSystem.size() || panel.m_RowOfSystem[access.m_System] == NO_SCHEDULE_ROW)
			{
				continue;
			}
			ScheduleAccess& cell = panel.m_AccessCells
				[panel.m_RowOfSystem[access.m_System] * columnCount + FindAccessColumn(panel, access)];
			if (cell == ScheduleAccess::NONE) // the first row of a system and type decides
			{
				cell = !access.m_IsWrite ? ScheduleAccess::READ
					: access.m_IsRead    ? ScheduleAccess::READ_WRITE
										 : ScheduleAccess::WRITE;
			}
		}
	}

	const char* ScheduleSystemName(const SchedulePanel& panel, u32 systemId)
	{
		if (systemId >= panel.m_RowOfSystem.size() || panel.m_RowOfSystem[systemId] == NO_SCHEDULE_ROW)
		{
			return "?";
		}
		return panel.m_Systems[panel.m_RowOfSystem[systemId]].m_Name.c_str();
	}

	void SampleSchedule(SchedulePanel& panel, const entities::Schedule& schedule)
	{
		const std::size_t systemCount = schedule.Systems().size();
		if (systemCount == 0 || panel.m_SystemMs.size() != systemCount * SCHEDULE_HISTORY_FRAMES)
		{
			return;
		}
		panel.m_FrameMs[panel.m_HistoryNext] = static_cast<f32>(schedule.LastFrameMs());
		for (std::size_t i = 0; i < systemCount; ++i)
		{
			panel.m_SystemMs[panel.m_HistoryNext * systemCount + i] = static_cast<f32>(schedule.Systems()[i]->m_LastMs);
		}
		panel.m_HistoryNext = (panel.m_HistoryNext + 1) % SCHEDULE_HISTORY_FRAMES;
		panel.m_HistoryCount = std::min(panel.m_HistoryCount + 1, SCHEDULE_HISTORY_FRAMES);
	}

	// Selects tab `index` once, on the first drawn frame, when a startup option asked for it (--app.open-panel=schedule-timeline).
	ImGuiTabItemFlags StartupTabFlags(SchedulePanel& panel, i32 index)
	{
		if (panel.m_StartupTab != index)
		{
			return ImGuiTabItemFlags_None;
		}
		return ImGuiTabItemFlags_SetSelected;
	}

	void DrawSchedulePanel(SchedulePanel& panel, entities::Schedule* schedule)
	{
		const bool isOpen = ImGui::Begin("entity store Schedule");
		if (schedule != nullptr)
		{
			schedule->SetSpanCapture(isOpen); // timestamps are read only while somebody looks at them
		}
		panel.m_IsVisible = isOpen;
		if (!isOpen)
		{
			ImGui::End();
			return;
		}
		if (schedule == nullptr || schedule->Systems().empty())
		{
			ImGui::TextDisabled("No entity store world is running. Start the editor with --scene-backend entities.");
			ImGui::End();
			return;
		}
		RefreshScheduleRows(panel, *schedule);
		if (schedule->FrameIndex() != panel.m_LastFrameIndex)
		{
			panel.m_LastFrameIndex = schedule->FrameIndex();
			SampleSchedule(panel, *schedule);
		}
		DrawHeader(panel, *schedule);
		const bool hasStartupTab = panel.m_StartupTab >= 0;
		if (ImGui::BeginTabBar("##scheduletabs"))
		{
			const bool isSystemsOpen = ImGui::BeginTabItem("Systems", nullptr, StartupTabFlags(panel, 0));
			ui::ItemTooltip
			(
				"Each system in stage order: what it reads and writes, its times in ms, its thread, chunks and rows."
			);
			if (isSystemsOpen)
			{
				DrawSystemsTab(panel, *schedule);
				ImGui::EndTabItem();
			}
			const bool isAccessOpen = ImGui::BeginTabItem("Access", nullptr, StartupTabFlags(panel, 1));
			ui::ItemTooltip
			(
				"Which system reads (R), writes (W) or reads and writes (RW) each component and singleton."
			);
			if (isAccessOpen)
			{
				DrawAccessTab(panel);
				ImGui::EndTabItem();
			}
			const bool isTimelineOpen = ImGui::BeginTabItem("Timeline", nullptr, StartupTabFlags(panel, 2));
			ui::ItemTooltip
			(
				"When each system of the last captured frame ran on each thread, and which systems wait for which."
			);
			if (isTimelineOpen)
			{
				DrawTimeline(panel, *schedule);
				DrawDependencies(panel);
				ImGui::EndTabItem();
			}
			const bool isHistoryOpen = ImGui::BeginTabItem("History", nullptr, StartupTabFlags(panel, 3));
			ui::ItemTooltip("Time of the whole schedule per frame in ms, with minimum, average and maximum.");
			if (isHistoryOpen)
			{
				DrawHistoryTab(panel);
				ImGui::EndTabItem();
			}
			ImGui::EndTabBar();
		}
		if (hasStartupTab)
		{
			panel.m_StartupTab = -1;
		}
		ImGui::End();
	}
} // namespace editor
