// Source/Editor/PerformancePanel.cpp

#include "Editor/PerformancePanel.h"

#include <algorithm>
#include <cmath>

#include "imgui.h"

#include "UI/Theme.h"
#include "UI/Tooltip.h"

namespace
{
	constexpr f32 BYTES_PER_KIB = 1024.0f;
	constexpr f32 BYTES_PER_MIB = 1024.0f * 1024.0f;
	constexpr f32 PANEL_SPARKLINE_HEIGHT = 72.0f; // at UI scale 1
	constexpr f32 HUD_SPARKLINE_WIDTH = 220.0f;
	constexpr f32 HUD_SPARKLINE_HEIGHT = 40.0f;
	constexpr f32 HUD_MARGIN = 8.0f; // from the corner of the work area
	constexpr f32 HUD_BACKGROUND_ALPHA = 0.8f;
	constexpr u32 HUD_PLACEMENT_SETTLE_FRAMES = 4; // the dock layout takes a few frames to settle
	constexpr const char* IDLE_POWER_SAVE_LABEL = "IDLE (power-save)";
	// The sparkline's top: at least this much above the 60 FPS line, so both budget lines show on a fast frame.
	constexpr f32 SPARKLINE_HEADROOM = 1.25f;
	// ... and at most this many 60 FPS budgets high: slower frames are drawn at the top edge, so the budget lines keep
	// their place on a slow device instead of being pressed onto the bottom edge.
	constexpr f32 SPARKLINE_MAX_BUDGETS = 4.0f;
	constexpr f32 PERCENTILE_50 = 0.50f;
	constexpr f32 PERCENTILE_95 = 0.95f;
	constexpr u8 BUDGET_LINE_ALPHA = 140;

	// The history in time order, oldest first; returns how many values it wrote.
	u32 CopyHistoryInOrder(const editor::PerformancePanel& panel, f32* out)
	{
		const u32 start = panel.m_Count < editor::PERFORMANCE_HISTORY_FRAMES ? 0 : panel.m_Next;

		for (u32 i = 0; i < panel.m_Count; ++i)
		{
			out[i] = panel.m_FrameMs[(start + i) % editor::PERFORMANCE_HISTORY_FRAMES];
		}

		return panel.m_Count;
	}

	f32 NearestRank(const f32* sorted, u32 count, f32 fraction)
	{
		const u32 rank = static_cast<u32>(std::ceil(fraction * static_cast<f32>(count)));

		return sorted[std::clamp(rank, 1u, count) - 1];
	}

	// The frame times as a line over the two frame budgets (120 FPS and 60 FPS), in a box `width` x `height` at the cursor.
	void DrawFrameTimeSparkline(const editor::PerformancePanel& panel, f32 width, f32 height)
	{
		f32 values[editor::PERFORMANCE_HISTORY_FRAMES];
		const u32 count = CopyHistoryInOrder(panel, values);
		const ImVec2 low = ImGui::GetCursorScreenPos();
		const ImVec2 high(low.x + width, low.y + height);
		ImGui::Dummy(ImVec2(width, height));
		ImDrawList* draw = ImGui::GetWindowDrawList();
		draw->AddRectFilled(low, high, ui::ThemeColor(ui::ColorRole::CANVAS_BACKGROUND));
		// Lines and labels stay inside the box: a label above a line near the top or a long one in a narrow panel would
		// otherwise print over the statistics around it.
		draw->PushClipRect(low, high, true);

		f32 top = editor::FRAME_BUDGET_60_FPS_MS * SPARKLINE_HEADROOM;

		for (u32 i = 0; i < count; ++i)
		{
			top = std::max(top, values[i]);
		}

		top = std::min(top, editor::FRAME_BUDGET_60_FPS_MS * SPARKLINE_MAX_BUDGETS);

		const auto heightOf = [&](f32 milliseconds)
		{
			return high.y - height * std::min(milliseconds / top, 1.0f);
		};

		// The labels alternate between the left and the right end, so two close lines never print over each other.
		bool isLabelRight = false;

		for (const editor::FrameBudgetLine& budget : editor::FRAME_BUDGET_LINES)
		{
			const f32 y = heightOf(budget.m_Milliseconds);
			const u32 color = ui::WithAlpha(ui::ThemeColor(budget.m_Color), BUDGET_LINE_ALPHA);
			draw->AddLine(ImVec2(low.x, y), ImVec2(high.x, y), color);
			const f32 inset = ui::Scaled(2.0f);
			const f32 labelX =
				isLabelRight
				? std::max(low.x + inset, high.x - inset - ImGui::CalcTextSize(budget.m_Label).x)
				: low.x + inset;

			isLabelRight = !isLabelRight;
			// above its line, or below it when the line is too near the top for the text to fit
			const f32 labelY = std::clamp(y - ImGui::GetFontSize(), low.y, std::max(low.y, high.y - ImGui::GetFontSize()));

			draw->AddText(ImVec2(labelX, labelY), color, budget.m_Label);
		}

		if (count < 2)
		{
			draw->PopClipRect();

			return;
		}

		const f32 step = width / static_cast<f32>(editor::PERFORMANCE_HISTORY_FRAMES - 1);
		const f32 firstX = high.x - step * static_cast<f32>(count - 1);
		const u32 lineColor = ui::ThemeColor(ui::ColorRole::ACCENT_HOVERED);

		for (u32 i = 1; i < count; ++i)
		{
			const ImVec2 from(firstX + step * static_cast<f32>(i - 1), heightOf(values[i - 1]));
			const ImVec2 to(firstX + step * static_cast<f32>(i), heightOf(values[i]));
			draw->AddLine(from, to, lineColor, ui::Scaled(1.0f));
		}

		draw->PopClipRect();
	}

	void TextGPUMilliseconds(const editor::PerformanceSample& sample)
	{
		if (sample.m_GpuMs >= 0.0f)
		{
			ImGui::Text("GPU ms: %.2f", static_cast<double>(sample.m_GpuMs));
		}
		else
		{
			ImGui::TextUnformatted("GPU ms: n/a (no picture drawn, or no GPU timestamps)");
		}
	}

	void TextMemory(const editor::PerformanceContext& context)
	{
		if (context.m_HasPersistentHeap)
		{
			ImGui::Text
			(
				"Persistent Heap: %.1f MiB (peak %.1f MiB)",
				static_cast<double>(static_cast<f32>(context.m_PersistentHeapBytes) / BYTES_PER_MIB),
				static_cast<double>(static_cast<f32>(context.m_PersistentHeapPeakBytes) / BYTES_PER_MIB)
			);
		}
		else
		{
			ImGui::TextUnformatted("Persistent Heap: n/a (counted in Debug builds only)");
		}

		if (context.m_HasScratchArena)
		{
			ImGui::Text
			(
				"Scratch Arena: peak %.1f KiB (main thread) of %.0f MiB reserved",
				static_cast<double>(static_cast<f32>(context.m_ScratchPeakBytes) / BYTES_PER_KIB),
				static_cast<double>(static_cast<f32>(context.m_ScratchReservedBytes) / BYTES_PER_MIB)
			);
		}
		else
		{
			ImGui::TextUnformatted("Scratch Arena: n/a");
		}
	}

	void TextDevice(const editor::PerformanceContext& context)
	{
		ImGui::Text("Device: %s", context.m_Device[0] != '\0' ? context.m_Device : "n/a (not reported)");

		ImGui::Text("Backend: %s", context.m_Backend[0] != '\0' ? context.m_Backend : "n/a");
		ImGui::Text("Culling: %s", context.m_Culling[0] != '\0' ? context.m_Culling : "n/a");
		ImGui::Text
		(
			"Resolution: %u x %u px, UI scale %.2f",
			context.m_PixelWidth,
			context.m_PixelHeight,
			static_cast<double>(context.m_UIScale)
		);

		ImGui::Text("Thermal: %s", editor::ThermalLevelName(context.m_Thermal.m_Level));
	}
} // namespace

namespace editor
{
	void PushPerformanceSample(PerformancePanel& panel, const PerformanceSample& sample)
	{
		panel.m_Last = sample;
		panel.m_FrameMs[panel.m_Next] = sample.m_FrameMs;
		panel.m_Next = (panel.m_Next + 1) % PERFORMANCE_HISTORY_FRAMES;
		panel.m_Count = std::min(panel.m_Count + 1, PERFORMANCE_HISTORY_FRAMES);
		++panel.m_SampleSerial;
	}

	FrameTimePercentiles ComputeFrameTimePercentiles(const PerformancePanel& panel)
	{
		if (panel.m_Count == 0)
		{
			return {};
		}

		if (panel.m_PercentilesSerial == panel.m_SampleSerial)
		{
			return panel.m_CachedPercentiles;
		}

		f32 sorted[PERFORMANCE_HISTORY_FRAMES];
		const u32 count = CopyHistoryInOrder(panel, sorted);
		std::sort(sorted, sorted + count);
		panel.m_CachedPercentiles =
		{
			.m_P50 = NearestRank(sorted, count, PERCENTILE_50),
			.m_P95 = NearestRank(sorted, count, PERCENTILE_95),
		};

		panel.m_PercentilesSerial = panel.m_SampleSerial;

		return panel.m_CachedPercentiles;
	}

	f32 AverageFramesPerSecond(const PerformancePanel& panel)
	{
		f32 total = 0.0f;

		for (u32 i = 0; i < panel.m_Count; ++i)
		{
			total += panel.m_FrameMs[i];
		}

		return total > 0.0f ? 1000.0f * static_cast<f32>(panel.m_Count) / total : 0.0f;
	}

	const char* ThermalLevelName(platform::ThermalLevel level)
	{
		switch (level)
		{
			case platform::ThermalLevel::NONE: return "none";
			case platform::ThermalLevel::LIGHT: return "light";
			case platform::ThermalLevel::MODERATE: return "moderate";
			case platform::ThermalLevel::SEVERE: return "severe";
			case platform::ThermalLevel::CRITICAL: return "critical";
			case platform::ThermalLevel::EMERGENCY: return "emergency";
			case platform::ThermalLevel::SHUTDOWN: return "shutdown";
			case platform::ThermalLevel::UNKNOWN: break;
		}

		return "unknown";
	}

	void DrawPerformancePanel(const PerformancePanel& panel)
	{
		if (!ImGui::Begin("Performance"))
		{
			ImGui::End();

			return;
		}

		const PerformanceSample& sample = panel.m_Last;
		const FrameTimePercentiles percentiles = ComputeFrameTimePercentiles(panel);
		ImGui::SeparatorText("Frame");
		ImGui::Text("FPS: %.1f", static_cast<double>(AverageFramesPerSecond(panel)));

		if (panel.m_IsIdleThrottled)
		{
			ImGui::TextColored
			(
				ImGui::ColorConvertU32ToFloat4(ui::ThemeColor(ui::ColorRole::STATUS_WARNING)),
				"%s",
				IDLE_POWER_SAVE_LABEL
			);

			ui::ItemTooltip("Nothing changed, so the editor rests at a low frame rate. Move the mouse to leave it.");
		}

		ImGui::Text
		(
			"Frame ms: %.2f (p50 %.2f, p95 %.2f over %u frames)",
			static_cast<double>(sample.m_FrameMs),
			static_cast<double>(percentiles.m_P50),
			static_cast<double>(percentiles.m_P95),
			panel.m_Count
		);

		DrawFrameTimeSparkline(panel, ImGui::GetContentRegionAvail().x, ui::Scaled(PANEL_SPARKLINE_HEIGHT));

		ImGui::Text
		(
			"CPU ms: %.2f (canvas %.2f, rest of the UI %.2f)",
			static_cast<double>(sample.m_CpuMs),
			static_cast<double>(sample.m_CanvasMs),
			static_cast<double>(std::max(sample.m_CpuMs - sample.m_CanvasMs, 0.0f))
		);

		TextGPUMilliseconds(sample);
		ImGui::SeparatorText("Work");
		ImGui::Text("Draws: %u", sample.m_DrawCount);
		ImGui::Text("Triangles: %llu", static_cast<unsigned long long>(sample.m_TriangleCount));
		ImGui::Text("Upload KiB: %.1f", static_cast<double>(static_cast<f32>(sample.m_UploadBytes) / BYTES_PER_KIB));

		ImGui::SeparatorText("Memory");
		TextMemory(panel.m_Context);
		ImGui::SeparatorText("Device");
		TextDevice(panel.m_Context);
		ImGui::End();
	}

	void DrawPerformanceHUD(PerformancePanel& panel)
	{
		if (!panel.m_IsHUDVisible)
		{
			// hidden once: showing it again is the user's own choice, and it is saved
			panel.m_IsHUDShownByFlagOnly = false;

			return;
		}

		const ImGuiViewport* viewport = ImGui::GetMainViewport();
		const f32 margin = ui::Scaled(HUD_MARGIN);
		const ImVec2 corner = panel.m_HasHUDAnchor
			? ImVec2(panel.m_HUDAnchorX - margin, panel.m_HUDAnchorY + margin)
			: ImVec2(viewport->WorkPos.x + viewport->WorkSize.x - margin, viewport->WorkPos.y + margin);

		// First use only: after that the user's drag decides. The first frames follow the corner while the layout settles.
		const bool isSettling = panel.m_HUDFrameCount < HUD_PLACEMENT_SETTLE_FRAMES;
		++panel.m_HUDFrameCount;
		ImGui::SetNextWindowPos(corner, isSettling ? ImGuiCond_Always : ImGuiCond_FirstUseEver, ImVec2(1.0f, 0.0f));

		ImGui::SetNextWindowViewport(viewport->ID);
		ImGui::SetNextWindowBgAlpha(HUD_BACKGROUND_ALPHA);
		const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoDocking |
			ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
			ImGuiWindowFlags_NoNav;

		if (ImGui::Begin("Performance HUD", nullptr, flags))
		{
			const PerformanceSample& sample = panel.m_Last;
			const FrameTimePercentiles percentiles = ComputeFrameTimePercentiles(panel);

			if (panel.m_IsIdleThrottled)
			{
				ImGui::TextColored
				(
					ImGui::ColorConvertU32ToFloat4(ui::ThemeColor(ui::ColorRole::STATUS_WARNING)),
					"%s",
					IDLE_POWER_SAVE_LABEL
				);
			}

			ImGui::Text
			(
				"%.0f FPS  %.2f ms (p95 %.2f)",
				static_cast<double>(AverageFramesPerSecond(panel)),
				static_cast<double>(percentiles.m_P50),
				static_cast<double>(percentiles.m_P95)
			);

			ImGui::Text
			(
				"CPU %.2f ms  canvas %.2f ms",
				static_cast<double>(sample.m_CpuMs),
				static_cast<double>(sample.m_CanvasMs)
			);

			TextGPUMilliseconds(sample);
			ImGui::Text
			(
				"%u draws  %llu tris  %.1f KiB up",
				sample.m_DrawCount,
				static_cast<unsigned long long>(sample.m_TriangleCount),
				static_cast<double>(static_cast<f32>(sample.m_UploadBytes) / BYTES_PER_KIB)
			);

			DrawFrameTimeSparkline(panel, ui::Scaled(HUD_SPARKLINE_WIDTH), ui::Scaled(HUD_SPARKLINE_HEIGHT));
		}

		ImGui::End();
	}
} // namespace editor
