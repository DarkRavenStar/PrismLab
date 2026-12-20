// Source/Render/UI/StatsPanel.cpp
// ImGui renderer stats panel.

#include "StatsPanel.h"

#include <algorithm>
#include <cfloat>

#include "imgui.h"

#include "Reflect/Registry.h"

namespace
{

	// The fallback when the reflected rows are not available: a hand-written list of the FrameStats fields. A field
	// added to FrameStats shows in the reflected rows at once but here only when added by hand; this is the place that drifts.
	void DrawStatsText(const render::FrameStats& stats)
	{
		ImGui::SeparatorText("Scene");
		ImGui::Text("Instances: %u total, %u visible", stats.m_InstancesTotal, stats.m_InstancesVisible);

		if (stats.m_InstancesOccluded != 0)
		{
			ImGui::Text("Occluded (Hi-Z): %u inside the frustum, hidden by this frame's depth", stats.m_InstancesOccluded);
		}

		ImGui::Text
		(
			"Draw calls: %u (%u mesh changes, %u pipeline changes)",
			stats.m_DrawCalls,
			stats.m_MeshChanges,
			stats.m_PipelineChanges
		);

		ImGui::Text("Draw stream: %u words", stats.m_StreamWords);
		ImGui::Text
		(
			"Passes: %u render + %u compute (frame graph), attachment traffic %.1f KiB",
			stats.m_RenderPasses,
			stats.m_ComputePasses,
			static_cast<double>(stats.m_AttachmentBytes) / 1024.0
		);

		ImGui::Text("Triangles: %llu", static_cast<unsigned long long>(stats.m_TrianglesSubmitted));

		ImGui::SeparatorText("CPU");
		ImGui::Text("Cull %.3f ms | keys + sort %.3f ms | stream %.3f ms", stats.m_CullMs, stats.m_SortMs, stats.m_StreamMs);

		ImGui::Text("Total %.3f ms", stats.m_CpuMs);
		ImGui::SeparatorText("Upload");
		ImGui::Text
		(
			"%u dirty rows, %.1f KiB this frame, %.3f ms",
			stats.m_DirtyRowsUploaded,
			static_cast<double>(stats.m_BytesUploaded) / 1024.0,
			stats.m_UploadMs
		);
	}
} // namespace

namespace render
{
	void PushStats(StatsHistory& history, const render::FrameStats& stats)
	{
		history.m_CpuMs[history.m_Next] = stats.m_CpuMs;
		history.m_Next = (history.m_Next + 1) % STATS_HISTORY_FRAMES;
	}

	bool BindStatsRows(StatsRows& rows, const reflect::Registry& registry)
	{
		rows.m_Type = reflect::FindType(registry, "render::FrameStats");
		rows.m_Rows.clear();

		if (rows.m_Type == nullptr)
		{
			return false;
		}

		ui::BuildInspectorRows(*rows.m_Type, rows.m_Rows);

		return true;
	}

	void DrawStatsContents(
		const render::FrameStats& stats,
		const Capabilities* caps,
		const StatsHistory* history,
		const StatsRows* rows
	)
	{
		if (caps != nullptr)
		{
			ImGui::Text("GPU backend: %s", caps->m_Driver);
		}

		if (rows != nullptr && rows->m_Type != nullptr)
		{
			ui::FieldEdits edits; // the stats rows are read-only, so this stays empty
			ui::DrawInspector(rows->m_Rows, &stats, rows->m_Type->m_Id, edits);
		}
		else
		{
			DrawStatsText(stats);
		}

		if (stats.m_FrameDataSlotCount != 0)
		{
			ImGui::SeparatorText("Vulkan frame data");

			for (u32 slot = 0; slot < std::min(stats.m_FrameDataSlotCount, FRAME_SLOT_COUNT); ++slot)
			{
				ImGui::Text
				(
					"Slot %u: peak %u / %u bytes, %u rollovers",
					slot,
					stats.m_FrameDataPeakBytes[slot],
					stats.m_FrameDataCapacityBytes[slot],
					stats.m_FrameDataRollovers[slot]
				);
			}

			ImGui::Text
			(
				"Lifetime peaks: %u bytes used, %u bytes capacity, %u rollovers",
				stats.m_FrameDataLifetimePeakBytes,
				stats.m_FrameDataLifetimePeakCapacityBytes,
				stats.m_FrameDataLifetimePeakRollovers
			);
		}

		if (history != nullptr)
		{
			ImGui::PlotLines
			(
				"CPU ms",
				history->m_CpuMs,
				static_cast<int>(STATS_HISTORY_FRAMES),
				static_cast<int>(history->m_Next),
				nullptr,
				0.0f,
				FLT_MAX,
				ImVec2(0.0f, 48.0f)
			);
		}
	}

	void DrawStatsWindow(
		const char* title,
		bool* open,
		const render::FrameStats& stats,
		const Capabilities* caps,
		const StatsHistory* history,
		const StatsRows* rows
	)
	{
		if (ImGui::Begin(title, open))
		{
			DrawStatsContents(stats, caps, history, rows);
		}

		ImGui::End();
	}
} // namespace render
