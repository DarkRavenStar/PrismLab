// Source/Editor/StressPanel.cpp
// Renderer Stress panel: builds the stress scene on demand, culls it each frame with the chosen path, shows the numbers.
#include "Editor/StressPanel.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>

#include "imgui.h"

#include "Profile/Profile.h"
#include "UI/Theme.h"
#include "UI/Tooltip.h"

namespace
{
	using namespace editor;

	constexpr u32 STRESS_INSTANCE_COUNTS[] = { 1000, 10000, 50000, 100000 };
	constexpr const char* STRESS_COUNT_LABELS[] = { "1 000", "10 000", "50 000", "100 000" };
	constexpr f32 ORBIT_RADIANS_PER_FRAME = 0.004f;
	constexpr f32 DEFAULT_ASPECT = 16.0f / 9.0f;
	// dots drawn per layer, so 100k instances stay cheap to draw
	constexpr u32 MAP_POINT_BUDGET = 8000;

	f64 NowMs()
	{
		using Clock = std::chrono::steady_clock;

		return std::chrono::duration<f64, std::milli>(Clock::now().time_since_epoch()).count();
	}

	// The x / z translation of a 3x4 affine is m_Values[3] and m_Values[11].
	StressMapBounds MeasureMapBounds(const std::vector<render::StressInstance>& instances)
	{
		StressMapBounds bounds =
		{
			.m_MinX = 1e30f,
			.m_MaxX = -1e30f,
			.m_MinZ = 1e30f,
			.m_MaxZ = -1e30f,
		};

		for (const render::StressInstance& instance : instances)
		{
			bounds.m_MinX = std::min(bounds.m_MinX, instance.m_WorldFromLocal.m_Values[3]);
			bounds.m_MaxX = std::max(bounds.m_MaxX, instance.m_WorldFromLocal.m_Values[3]);
			bounds.m_MinZ = std::min(bounds.m_MinZ, instance.m_WorldFromLocal.m_Values[11]);
			bounds.m_MaxZ = std::max(bounds.m_MaxZ, instance.m_WorldFromLocal.m_Values[11]);
		}

		return bounds;
	}

	void FormatOverlay(StressPanel& panel);

	void StepStressFrame(StressPanel& panel)
	{
		PROFILE_ZONE("stress.step");

		if (panel.m_Context.m_Jobs == nullptr)
		{
			return;
		}

		if (panel.m_BuiltInstanceCount != STRESS_INSTANCE_COUNTS[panel.m_InstanceCountIndex])
		{
			RebuildStressScene(panel);
		}

		if (panel.m_IsRunning && panel.m_IsOrbiting)
		{
			panel.m_OrbitAngle += ORBIT_RADIANS_PER_FRAME;
		}

		const render::StressCameraState camera = render::MakeStressCamera
		(
			panel.m_BuiltInstanceCount,
			2.0f,
			DEFAULT_ASPECT,
			panel.m_OrbitAngle
		);

		const render::CullView view = render::MakeCullView
		(
			camera.m_ViewProjection,
			camera.m_Position,
			camera.m_FarDistance,
			render::PassType::FORWARD
		);

		render::FrameStats stats;
		render::PrepareDrawStreamSystem
		(
			panel.m_Context,
			panel.m_Scene.m_Instances,
			panel.m_Scene.m_Materials,
			view,
			panel.m_Scratch,
			panel.m_DrawStream,
			stats
		);

		panel.m_Stats = stats;
		FormatOverlay(panel);
		panel.m_History[panel.m_HistoryWriteIndex % STRESS_HISTORY_LENGTH] = stats.m_CpuMs;
		++panel.m_HistoryWriteIndex;
		++panel.m_FrameCount;
	}

	void DrawMap(const StressPanel& panel, ImVec2 origin, ImVec2 size)
	{
		ImDrawList* drawList = ImGui::GetWindowDrawList();
		drawList->AddRectFilled
		(
			origin,
			ImVec2(origin.x + size.x, origin.y + size.y),
			ui::ThemeColor(ui::ColorRole::CANVAS_BACKGROUND),
			6.0f
		);

		const std::vector<render::StressInstance>& instances = panel.m_Scene.m_SourceInstances;

		if (instances.empty())
		{
			return;
		}

		const StressMapBounds& bounds = panel.m_MapBounds;
		const f32 pad = 12.0f;
		const f32 scale = std::min
		(
			(size.x - 2.0f * pad) / std::max(bounds.m_MaxX - bounds.m_MinX, 1.0f),
			(size.y - 2.0f * pad) / std::max(bounds.m_MaxZ - bounds.m_MinZ, 1.0f)
		);

		auto toMap = [&](f32 x, f32 z)
		{
			return ImVec2
			(
				origin.x + pad + (x - bounds.m_MinX) * scale,
				origin.y + pad + (z - bounds.m_MinZ) * scale
			);
		};

		const u32 stride = static_cast<u32>(instances.size()) / MAP_POINT_BUDGET + 1;

		for (u32 i = 0; i < instances.size(); i += stride) // every instance, faint
		{
			const ImVec2 point = toMap
			(
				instances[i].m_WorldFromLocal.m_Values[3],
				instances[i].m_WorldFromLocal.m_Values[11]
			);

			drawList->AddRectFilled
			(
				point,
				ImVec2(point.x + 1.5f, point.y + 1.5f),
				ui::WithAlpha(ui::ThemeColor(ui::ColorRole::TEXT_DIMMED), 70)
			);
		}
		// what the camera sees, in draw order
		const std::vector<u32>& rows = panel.m_DrawStream.m_InstanceRows;
		const u32 visibleStride = static_cast<u32>(rows.size()) / MAP_POINT_BUDGET + 1;
		const u32 colour = ui::ThemeColor(ui::ColorRole::ACCENT_HOVERED);

		for (u32 i = 0; i < rows.size(); i += visibleStride)
		{
			if (rows[i] >= instances.size())
			{
				continue;
			}

			const ImVec2 point = toMap
			(
				instances[rows[i]].m_WorldFromLocal.m_Values[3],
				instances[rows[i]].m_WorldFromLocal.m_Values[11]
			);

			drawList->AddRectFilled(point, ImVec2(point.x + 2.2f, point.y + 2.2f), colour);
		}

		const render::StressCameraState camera = render::MakeStressCamera
		(
			panel.m_BuiltInstanceCount,
			2.0f,
			DEFAULT_ASPECT,
			panel.m_OrbitAngle
		);

		const ImVec2 cam = toMap(camera.m_Position.x, camera.m_Position.z);
		drawList->AddCircleFilled(cam, 5.0f, ui::ThemeColor(ui::ColorRole::ACTIVE_NODE), 16);
	}

	// The renderer's picture, scaled to the free area with the statistics over its corner; false when there is no picture yet.
	bool DrawPicture(const StressPanel& panel)
	{
		if (panel.m_TextureId == 0 || panel.m_TextureWidth == 0 || panel.m_TextureHeight == 0)
		{
			return false;
		}

		const ImVec2 available = ImGui::GetContentRegionAvail();
		const f32 aspect =
			static_cast<f32>(panel.m_TextureWidth) / static_cast<f32>(panel.m_TextureHeight);

		const f32 width = std::max(std::min(available.x, available.y * aspect), 64.0f);
		const ImVec2 size(width, width / aspect);
		ImGui::Image(ImTextureRef(static_cast<ImTextureID>(panel.m_TextureId)), size);
		const ImVec2 corner = ImGui::GetItemRectMin();
		ImDrawList* drawList = ImGui::GetWindowDrawList();
		const ImVec2 textSize = ImGui::CalcTextSize(panel.m_OverlayText);
		drawList->AddRectFilled
		(
			ImVec2(corner.x + 6.0f, corner.y + 6.0f),
			ImVec2(corner.x + 18.0f + textSize.x, corner.y + 14.0f + textSize.y),
			ui::ThemeColor(ui::ColorRole::OVERLAY_BACKGROUND),
			4.0f
		);

		drawList->AddText
		(
			ImVec2(corner.x + 12.0f, corner.y + 10.0f),
			ui::ThemeColor(ui::ColorRole::TEXT),
			panel.m_OverlayText
		);

		return true;
	}

	// The statistics over the picture, in the panel and in the Viewport slot.
	void FormatOverlay(StressPanel& panel)
	{
		const render::FrameStats& stats = panel.m_Stats;
		std::snprintf
		(
			panel.m_OverlayText,
			sizeof(panel.m_OverlayText),
			"instances %u   visible %u (%.1f%%)\ndraws %u   CPU %.3f ms   (cull %.3f, sort %.3f, stream %.3f)",
			stats.m_InstancesTotal,
			stats.m_InstancesVisible,
			stats.m_InstancesTotal ? 100.0 * stats.m_InstancesVisible / stats.m_InstancesTotal
								   : 0.0,
			stats.m_DrawCalls,
			static_cast<double>(stats.m_CpuMs),
			static_cast<double>(stats.m_CullMs),
			static_cast<double>(stats.m_SortMs),
			static_cast<double>(stats.m_StreamMs)
		);
	}
} // namespace

namespace editor
{
	void DrawStressPanel(StressPanel& panel)
	{
		if (!ImGui::Begin("Renderer Stress"))
		{
			panel.m_WantsPicture = false;
			ImGui::End();

			return;
		}

		ImGui::SetNextItemWidth(130.0f);
		constexpr const char* INSTANCE_TOOLTIP =
			"Number of instances in the test scene; a change rebuilds the scene and restarts the CPU plot.";

		if (ImGui::BeginCombo("Instances", STRESS_COUNT_LABELS[panel.m_InstanceCountIndex]))
		{
			for (int choice = 0; choice < 4; ++choice)
			{
				if (ImGui::Selectable
					(
						STRESS_COUNT_LABELS[choice],
						panel.m_InstanceCountIndex == choice
					))
				{
					panel.m_InstanceCountIndex = choice;
				}

				ui::ItemTooltip(INSTANCE_TOOLTIP);
			}

			ImGui::EndCombo();
		}
		else
		{
			ui::ItemTooltip(INSTANCE_TOOLTIP);
		}

		ImGui::SameLine();
		ImGui::Checkbox("Orbit", &panel.m_IsOrbiting);
		ui::ItemTooltip("Move the camera around the scene; it moves only while Run is on.");
		ImGui::SameLine();
		ImGui::Checkbox("Run", &panel.m_IsRunning);
		ui::ItemTooltip
		(
			"Cull, sort and stream a new frame every time; when off, the last frame stays."
		);

		ImGui::RadioButton("Map", &panel.m_DisplayMode, 0);
		ui::ItemTooltip("Show the scene as a top-down map in this panel.");
		ImGui::SameLine();
		ImGui::RadioButton("3D", &panel.m_DisplayMode, 1);
		ui::ItemTooltip("Show the renderer's 3D picture in this panel; needs a GPU.");
		ImGui::SameLine();
		ImGui::Checkbox("Viewport", &panel.m_ShowsInViewport);
		ui::ItemTooltip("Also show the 3D picture, with its statistics, in the Viewport panel.");
		panel.m_WantsPicture = panel.m_DisplayMode == 1 || panel.m_ShowsInViewport;

		if (panel.m_IsRunning || panel.m_FrameCount == 0 ||
			panel.m_BuiltInstanceCount != STRESS_INSTANCE_COUNTS[panel.m_InstanceCountIndex])
		{
			StepStressFrame(panel);
		}

		const render::FrameStats& s = panel.m_Stats;
		// Wrapped: the dock is often narrower than these two lines.
		ImGui::TextWrapped
		(
			"instances %u   visible %u (%.1f%%)   draws %u   pipeline changes %u   mesh changes %u   stream %u words",
			s.m_InstancesTotal,
			s.m_InstancesVisible,
			s.m_InstancesTotal ? 100.0 * s.m_InstancesVisible / s.m_InstancesTotal : 0.0,
			s.m_DrawCalls,
			s.m_PipelineChanges,
			s.m_MeshChanges,
			s.m_StreamWords
		);

		ImGui::TextWrapped
		(
			"CPU %.3f ms   cull %.3f   sort %.3f   stream %.3f   (scene build %.1f ms)",
			static_cast<double>(s.m_CpuMs),
			static_cast<double>(s.m_CullMs),
			static_cast<double>(s.m_SortMs),
			static_cast<double>(s.m_StreamMs),
			static_cast<double>(panel.m_BuildMs)
		);

		char overlay[48];
		const u32 last =
			(panel.m_HistoryWriteIndex + STRESS_HISTORY_LENGTH - 1) % STRESS_HISTORY_LENGTH;
		std::snprintf
		(
			overlay,
			sizeof(overlay),
			"CPU %.3f ms",
			static_cast<double>(panel.m_History[last])
		);

		ImGui::PushStyleColor(ImGuiCol_PlotLines, ui::ThemeColor(ui::ColorRole::ACCENT_HOVERED));
		ImGui::PlotLines
		(
			"##cpu",
			panel.m_History,
			static_cast<int>(STRESS_HISTORY_LENGTH),
			static_cast<int>(panel.m_HistoryWriteIndex % STRESS_HISTORY_LENGTH),
			overlay,
			0.0f,
			FLT_MAX,
			ImVec2(ImGui::GetContentRegionAvail().x, 54.0f)
		);

		ImGui::PopStyleColor();

		if (panel.m_DisplayMode == 1 && DrawPicture(panel))
		{
			ImGui::End();

			return;
		}

		ImGui::TextDisabled
		(
			panel.m_DisplayMode == 1
				? "no GPU picture available here; top view: dots = instances, bright = visible, orange = camera"
				: "top view: dots = instances, bright = visible, orange = camera"
		);

		const ImVec2 mapOrigin = ImGui::GetCursorScreenPos();
		const ImVec2 mapSize
		(
			ImGui::GetContentRegionAvail().x,
			std::max(ImGui::GetContentRegionAvail().y, 80.0f)
		);

		DrawMap(panel, mapOrigin, mapSize);
		ImGui::Dummy(mapSize);
		ImGui::End();
	}

	void RebuildStressScene(StressPanel& panel)
	{
		render::DestroyStressScene(panel.m_Scene);
		panel.m_Scene = render::StressScene{};
		const u32 count = STRESS_INSTANCE_COUNTS[panel.m_InstanceCountIndex];
		const f64 startMs = NowMs();
		render::CreateStressScene
		(
			panel.m_Scene,
			{ .m_InstanceCount = count },
			DEFAULT_ASPECT,
			panel.m_Context.m_Allocator
		);

		panel.m_BuildMs = static_cast<f32>(NowMs() - startMs);
		panel.m_MapBounds = MeasureMapBounds(panel.m_Scene.m_SourceInstances);
		panel.m_BuiltInstanceCount = count;
		panel.m_HistoryWriteIndex = 0;
		std::fill(std::begin(panel.m_History), std::end(panel.m_History), 0.0f);
	}

	void DestroyStressPanel(StressPanel& panel)
	{
		render::DestroyStressScene(panel.m_Scene);
	}
} // namespace editor
