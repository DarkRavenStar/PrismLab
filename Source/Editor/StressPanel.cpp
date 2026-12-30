// Source/Editor/StressPanel.cpp
// Renderer Stress panel: builds the stress scene on demand, culls it each frame with the chosen path, shows the numbers.

#include "Editor/StressPanel.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>

#include "imgui.h"

#include "Editor/PerformancePanel.h"
#include "Profile/Profile.h"
#include "Render/CameraControls.h"
#include "UI/Theme.h"
#include "UI/Tooltip.h"
#include "UI/WidgetTable.h"

namespace
{
	constexpr u32 STRESS_INSTANCE_COUNTS[] = { 1000, 10000, 20000, 50000, 100000, 400000 };
	constexpr const char* STRESS_COUNT_LABELS[] = { "1 000", "10 000", "20 000", "50 000", "100 000", "400 000" };
	static_assert(std::size(STRESS_COUNT_LABELS) == std::size(STRESS_INSTANCE_COUNTS));
	constexpr const char* PARTICLE_COUNT_LABELS[] = { "5 000", "20 000", "100 000" };
	// in the order of editor::StressCullChoice
	constexpr const char* CULL_CHOICE_LABELS[] = { "Auto", "CPU", "GPU" };
	constexpr f32 CULL_COMBO_WIDTH = 80.0f;
	static_assert(std::size(PARTICLE_COUNT_LABELS) == std::size(editor::STRESS_PARTICLE_COUNTS));
	constexpr f32 ORBIT_RADIANS_PER_SECOND = 0.24f;
	constexpr f32 MAX_ORBIT_STEP_SECONDS = 0.25f; // no jump after a pause
	constexpr f32 DEFAULT_ASPECT = 16.0f / 9.0f;
	// dots drawn per layer, so 100k instances stay cheap to draw
	constexpr u32 MAP_POINT_BUDGET = 8000;
	// Sizes in pixels at UI scale 1 (ui::Scaled).
	constexpr f32 MAP_PADDING = 12.0f;
	constexpr f32 MAP_ROUNDING = 6.0f;
	constexpr f32 MAP_DOT_SIZE = 1.5f; // every instance
	constexpr f32 MAP_VISIBLE_DOT_SIZE = 2.2f; // the instances the camera sees
	constexpr f32 MAP_CAMERA_RADIUS = 5.0f;
	constexpr f32 MAP_MIN_HEIGHT = 80.0f;
	constexpr f32 COUNT_COMBO_WIDTH = 130.0f;
	constexpr f32 PLOT_HEIGHT = 54.0f;
	constexpr f32 OVERLAY_OFFSET = 6.0f; // the statistics box from the picture's corner
	constexpr f32 OVERLAY_PADDING_X = 6.0f; // the text inside that box
	constexpr f32 OVERLAY_PADDING_Y = 4.0f;
	constexpr f32 OVERLAY_ROUNDING = 4.0f;
	constexpr f32 MIN_PICTURE_SIDE = 64.0f;

	f64 NowMs()
	{
		using Clock = std::chrono::steady_clock;

		return std::chrono::duration<f64, std::milli>(Clock::now().time_since_epoch()).count();
	}

	// The lattice and the circle of the camera around it, which runs outside the lattice.
	// The x / z translation of a 3x4 affine is m_Values[3] and m_Values[11].
	editor::StressMapBounds MeasureMapBounds(const std::vector<render::StressInstance>& instances, u32 instanceCount)
	{
		editor::StressMapBounds bounds =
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

		const render::StressCameraState camera =
			render::MakeStressCamera(instanceCount, editor::STRESS_LATTICE_SPACING, DEFAULT_ASPECT, 0.0f);

		const f32 orbitRadius = camera.m_Position.z; // at angle 0 the camera stands on the z axis
		bounds.m_MinX = std::min(bounds.m_MinX, -orbitRadius);
		bounds.m_MaxX = std::max(bounds.m_MaxX, orbitRadius);
		bounds.m_MinZ = std::min(bounds.m_MinZ, -orbitRadius);
		bounds.m_MaxZ = std::max(bounds.m_MaxZ, orbitRadius);

		return bounds;
	}

	void UpdateShownStats(editor::StressPanel& panel);

	void StepStressFrame(editor::StressPanel& panel)
	{
		PROFILE_ZONE("stress.step");

		if (panel.m_Context.m_Jobs == nullptr)
		{
			return;
		}

		if (panel.m_BuiltInstanceCount != STRESS_INSTANCE_COUNTS[panel.m_InstanceCountIndex])
		{
			editor::RebuildStressScene(panel);
		}

		if (panel.m_IsRunning && panel.m_IsOrbiting)
		{
			const f32 seconds = panel.m_FixedFrameSeconds > 0.0f ? panel.m_FixedFrameSeconds : ImGui::GetIO().DeltaTime;
			const f32 step = std::min(seconds, MAX_ORBIT_STEP_SECONDS) * ORBIT_RADIANS_PER_SECOND;
			panel.m_OrbitAngle = render::TurnAngle(panel.m_OrbitAngle, step);
		}

		// The renderer culls, sorts and streams the same instances for its picture: do not do it twice. Its stats
		// (cull / sort / stream ms, draws) are the ones shown.
		if (editor::IsStressPictureShown(panel))
		{
			panel.m_IsDrawStreamStale = true;
			panel.m_Stats = panel.m_PictureStats;
			UpdateShownStats(panel);
			panel.m_History[panel.m_HistoryWriteIndex] = panel.m_Stats.m_CpuMs;
			panel.m_HistoryWriteIndex = (panel.m_HistoryWriteIndex + 1) % editor::STRESS_HISTORY_LENGTH;
			++panel.m_FrameCount;

			return;
		}

		const render::StressCameraState camera = render::MakeStressCamera
		(
			panel.m_BuiltInstanceCount,
			editor::STRESS_LATTICE_SPACING,
			DEFAULT_ASPECT,
			panel.m_OrbitAngle
		);

		const render::CullView view =
			render::MakeCullView(camera.m_ViewProjection, camera.m_Position, camera.m_FarDistance, render::PassType::FORWARD);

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

		panel.m_IsDrawStreamStale = false;
		panel.m_Stats = stats;
		UpdateShownStats(panel);
		panel.m_History[panel.m_HistoryWriteIndex] = stats.m_CpuMs;
		panel.m_HistoryWriteIndex = (panel.m_HistoryWriteIndex + 1) % editor::STRESS_HISTORY_LENGTH;
		++panel.m_FrameCount;
	}

	// Updates the panel's numbers for one frame. While Run is on it steps the scene every frame. With Run off it steps only
	// in the first frame, after a rebuild, and once for the Map when the 3D picture had replaced the CPU cull of its draw
	// stream.
	void StepStressPanel(editor::StressPanel& panel)
	{
		const bool isPictureShown = editor::IsStressPictureShown(panel);

		if (isPictureShown)
		{
			// no CPU cull while the renderer's picture is shown, even with Run off: the Map needs a fresh one when it comes back
			panel.m_IsDrawStreamStale = true;
		}

		const bool isDrawStreamDue = panel.m_IsDrawStreamStale && !isPictureShown;

		if (panel.m_IsRunning ||
			panel.m_FrameCount == 0 ||
			isDrawStreamDue ||
			panel.m_BuiltInstanceCount != STRESS_INSTANCE_COUNTS[panel.m_InstanceCountIndex])
		{
			StepStressFrame(panel);
		}
		else
		{
			if (isPictureShown)
			{
				// Run is off, but the renderer draws the picture again for a new size or another choice:
				// its numbers belong to it
				panel.m_Stats = panel.m_PictureStats;
			}

			UpdateShownStats(panel); // the numbers of the frame Run stopped at, which the texts may not show yet
		}
	}

	void DrawMap(const editor::StressPanel& panel, ImVec2 origin, ImVec2 size)
	{
		ImDrawList* drawList = ImGui::GetWindowDrawList();
		drawList->AddRectFilled
		(
			origin,
			ImVec2(origin.x + size.x, origin.y + size.y),
			ui::ThemeColor(ui::ColorRole::CANVAS_BACKGROUND),
			ui::Scaled(MAP_ROUNDING)
		);

		const std::vector<render::StressInstance>& instances = panel.m_Scene.m_SourceInstances;

		if (instances.empty())
		{
			return;
		}

		const editor::StressMapBounds& bounds = panel.m_MapBounds;
		const f32 pad = ui::Scaled(MAP_PADDING);
		const f32 scale = std::min
		(
			(size.x - 2.0f * pad) / std::max(bounds.m_MaxX - bounds.m_MinX, 1.0f),
			(size.y - 2.0f * pad) / std::max(bounds.m_MaxZ - bounds.m_MinZ, 1.0f)
		);

		auto toMap = [&](f32 x, f32 z)
		{
			return ImVec2(origin.x + pad + (x - bounds.m_MinX) * scale, origin.y + pad + (z - bounds.m_MinZ) * scale);
		};

		const u32 stride = static_cast<u32>(instances.size()) / MAP_POINT_BUDGET + 1;
		const f32 dotSize = ui::Scaled(MAP_DOT_SIZE);
		const f32 visibleDotSize = ui::Scaled(MAP_VISIBLE_DOT_SIZE);

		for (u32 i = 0; i < instances.size(); i += stride) // every instance, faint
		{
			const ImVec2 point = toMap(instances[i].m_WorldFromLocal.m_Values[3], instances[i].m_WorldFromLocal.m_Values[11]);

			drawList->AddRectFilled
			(
				point,
				ImVec2(point.x + dotSize, point.y + dotSize),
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

			const ImVec2 point =
				toMap(instances[rows[i]].m_WorldFromLocal.m_Values[3], instances[rows[i]].m_WorldFromLocal.m_Values[11]);

			drawList->AddRectFilled(point, ImVec2(point.x + visibleDotSize, point.y + visibleDotSize), colour);
		}

		const render::StressCameraState camera = render::MakeStressCamera
		(
			panel.m_BuiltInstanceCount,
			editor::STRESS_LATTICE_SPACING,
			DEFAULT_ASPECT,
			panel.m_OrbitAngle
		);

		const ImVec2 cam = toMap(camera.m_Position.x, camera.m_Position.z);
		drawList->AddCircleFilled(cam, ui::Scaled(MAP_CAMERA_RADIUS), ui::ThemeColor(ui::ColorRole::ACTIVE_NODE), 16);
	}

	// The renderer's picture, scaled to the free area with the statistics over its corner; false when there is no picture yet.
	bool DrawPicture(const editor::StressPanel& panel)
	{
		if (panel.m_TextureId == 0 || panel.m_TextureWidth == 0 || panel.m_TextureHeight == 0)
		{
			return false;
		}

		const ImVec2 available = ImGui::GetContentRegionAvail();
		const f32 aspect = static_cast<f32>(panel.m_TextureWidth) / static_cast<f32>(panel.m_TextureHeight);

		const f32 width = std::max(std::min(available.x, available.y * aspect), ui::Scaled(MIN_PICTURE_SIDE));

		const ImVec2 size(width, width / aspect);
		ImGui::Image(ImTextureRef(static_cast<ImTextureID>(panel.m_TextureId)), size);
		const ImVec2 corner = ImGui::GetItemRectMin();
		ImDrawList* drawList = ImGui::GetWindowDrawList();
		const ImVec2 textSize = ImGui::CalcTextSize(panel.m_OverlayText);
		const f32 offset = ui::Scaled(OVERLAY_OFFSET);
		const f32 paddingX = ui::Scaled(OVERLAY_PADDING_X);
		const f32 paddingY = ui::Scaled(OVERLAY_PADDING_Y);
		drawList->AddRectFilled
		(
			ImVec2(corner.x + offset, corner.y + offset),
			ImVec2(corner.x + offset + paddingX * 2.0f + textSize.x, corner.y + offset + paddingY * 2.0f + textSize.y),
			ui::ThemeColor(ui::ColorRole::OVERLAY_BACKGROUND),
			ui::Scaled(OVERLAY_ROUNDING)
		);

		drawList->AddText
		(
			ImVec2(corner.x + offset + paddingX, corner.y + offset + paddingY),
			ui::ThemeColor(ui::ColorRole::TEXT),
			panel.m_OverlayText
		);

		return true;
	}

	// The statistics over the picture, in the panel and in the Viewport slot.
	void FormatOverlay(editor::StressPanel& panel)
	{
		// The text is only drawn over the renderer's picture, which stays in the Viewport while the panel shows the Map: there the
		// panel's own numbers are those of its CPU cull.
		const bool isMapOverPicture = panel.m_TextureId != 0 && !panel.m_IsShownFromPicture;
		const render::FrameStats& stats = isMapOverPicture ? panel.m_PictureStats : panel.m_ShownStats;
		std::snprintf
		(
			panel.m_OverlayText,
			sizeof(panel.m_OverlayText),
			"instances %u   visible %u (%.1f%%)\ndraws %u   CPU %.3f ms   (cull %.3f, sort %.3f, stream %.3f)",
			stats.m_InstancesTotal,
			stats.m_InstancesVisible,
			stats.m_InstancesTotal
				? 100.0 * stats.m_InstancesVisible / stats.m_InstancesTotal
				: 0.0,
			stats.m_DrawCalls,
			static_cast<double>(stats.m_CpuMs),
			static_cast<double>(stats.m_CullMs),
			static_cast<double>(stats.m_SortMs),
			static_cast<double>(stats.m_StreamMs)
		);
	}

	// Takes the current frame's statistics into the texts when they are due: at once for another scene, another source of the
	// numbers or with Run off, else every READOUT_INTERVAL_SECONDS.
	void UpdateShownStats(editor::StressPanel& panel)
	{
		const f64 nowSeconds = ImGui::GetTime();
		const bool isFromPicture = editor::IsStressPictureShown(panel);
		// The renderer's first picture of a new scene comes a frame after the scene: its instance count tells the two apart.
		const bool isSameSource = panel.m_ShownSceneSerial == panel.m_SceneSerial &&
			panel.m_IsShownFromPicture == isFromPicture &&
			panel.m_ShownStats.m_InstancesTotal == panel.m_Stats.m_InstancesTotal;

		if (panel.m_IsRunning && isSameSource && nowSeconds - panel.m_ShownStatsSeconds < editor::READOUT_INTERVAL_SECONDS)
		{
			return;
		}

		panel.m_ShownStats = panel.m_Stats;
		panel.m_ShownStatsSeconds = nowSeconds;
		panel.m_ShownSceneSerial = panel.m_SceneSerial;
		panel.m_IsShownFromPicture = isFromPicture;
		FormatOverlay(panel);
	}

	// The area the 3D picture fills, in pixels (0 x 0 outside the 3D mode): the host renders the picture at this size
	// (StressPictureRequest). True when the panel shows the 3D picture.
	bool RecordPictureArea(editor::StressPanel& panel)
	{
		const ImVec2 pictureArea = ImGui::GetContentRegionAvail();
		const ImVec2 framebufferScale = ImGui::GetIO().DisplayFramebufferScale;
		const bool showsPicture = panel.m_DisplayMode == 1;
		panel.m_PictureAreaWidth = showsPicture ? static_cast<u32>(std::max(pictureArea.x * framebufferScale.x, 0.0f)) : 0;
		panel.m_PictureAreaHeight = showsPicture ? static_cast<u32>(std::max(pictureArea.y * framebufferScale.y, 0.0f)) : 0;

		return showsPicture;
	}

	// The entries of the instance count combo, each with the tooltip `tooltip`.
	void DrawInstanceCountChoices(editor::StressPanel& panel, const char* tooltip)
	{
		for (int choice = 0; choice < static_cast<int>(std::size(STRESS_INSTANCE_COUNTS)); ++choice)
		{
			const bool isSelected = panel.m_InstanceCountIndex == choice;

			if (ImGui::Selectable(STRESS_COUNT_LABELS[choice], isSelected))
			{
				panel.m_InstanceCountIndex = choice;
			}

			ui::RecordWidgetFormat(panel.m_Widgets, "StressPanel/Selectable/%s", STRESS_COUNT_LABELS[choice]);
			ui::ItemTooltip(tooltip);
		}
	}

	// The entries of the particle count combo.
	void DrawParticleCountChoices(editor::StressPanel& panel, const char* tooltip)
	{
		for (int choice = 0; choice < static_cast<int>(std::size(PARTICLE_COUNT_LABELS)); ++choice)
		{
			const bool isSelected = panel.m_ParticleCountIndex == choice;

			if (ImGui::Selectable(PARTICLE_COUNT_LABELS[choice], isSelected))
			{
				panel.m_ParticleCountIndex = choice;
			}

			ui::RecordWidgetFormat(panel.m_Widgets, "StressPanel/Selectable/Particles %s", PARTICLE_COUNT_LABELS[choice]);
			ui::ItemTooltip(tooltip);
		}
	}

	void DrawParticleControls(editor::StressPanel& panel)
	{
		ImGui::Checkbox("Particles", &panel.m_AreParticlesShown);
		ui::RecordWidget(panel.m_Widgets, "StressPanel/Checkbox/Particles");
		ui::ItemTooltip("Add a fountain of GPU particles to the 3D picture; they move while Run is on.");
		ImGui::SameLine();
		ImGui::BeginDisabled(!panel.m_AreParticlesShown);
		ImGui::SetNextItemWidth(ui::Scaled(COUNT_COMBO_WIDTH));
		constexpr const char* COUNT_TOOLTIP = "Number of particles of the fountain.";

		const bool isListOpen = ImGui::BeginCombo("Particle count", PARTICLE_COUNT_LABELS[panel.m_ParticleCountIndex]);
		ui::RecordWidget(panel.m_Widgets, "StressPanel/BeginCombo/Particle count");

		if (isListOpen)
		{
			DrawParticleCountChoices(panel, COUNT_TOOLTIP);
			ImGui::EndCombo();
		}
		else
		{
			ui::ItemTooltip(COUNT_TOOLTIP);
		}

		ImGui::EndDisabled();
	}

	void DrawCullChoices(editor::StressPanel& panel, const char* tooltip)
	{
		for (int choice = 0; choice < static_cast<int>(std::size(CULL_CHOICE_LABELS)); ++choice)
		{
			const editor::StressCullChoice value = static_cast<editor::StressCullChoice>(choice);

			if (ImGui::Selectable(CULL_CHOICE_LABELS[choice], panel.m_CullChoice == value))
			{
				panel.m_CullChoice = value;
			}

			ui::RecordWidgetFormat(panel.m_Widgets, "StressPanel/Selectable/Culling %s", CULL_CHOICE_LABELS[choice]);
			ui::ItemTooltip(tooltip);
		}
	}

	void DrawCullControl(editor::StressPanel& panel)
	{
		ImGui::SetNextItemWidth(ui::Scaled(CULL_COMBO_WIDTH));
		constexpr const char* CULL_TOOLTIP =
			"Culling of the 3D picture: Auto is the editor's choice (GPU for large scenes), or force CPU or GPU (CPU where "
			"the GPU cannot cull). The Map always culls on the CPU.";

		const bool isListOpen = ImGui::BeginCombo("Culling", CULL_CHOICE_LABELS[static_cast<int>(panel.m_CullChoice)]);
		ui::RecordWidget(panel.m_Widgets, "StressPanel/BeginCombo/Culling");

		if (isListOpen)
		{
			DrawCullChoices(panel, CULL_TOOLTIP);
			ImGui::EndCombo();
		}
		else
		{
			ui::ItemTooltip(CULL_TOOLTIP);
		}
	}

	void DrawStressControls(editor::StressPanel& panel)
	{
		ImGui::SetNextItemWidth(ui::Scaled(COUNT_COMBO_WIDTH));
		constexpr const char* INSTANCE_TOOLTIP =
			"Number of instances in the test scene; a change rebuilds the scene and restarts the CPU plot.";

		const bool isCountListOpen = ImGui::BeginCombo("Instances", STRESS_COUNT_LABELS[panel.m_InstanceCountIndex]);
		ui::RecordWidget(panel.m_Widgets, "StressPanel/BeginCombo/Instances");

		if (isCountListOpen)
		{
			DrawInstanceCountChoices(panel, INSTANCE_TOOLTIP);
			ImGui::EndCombo();
		}
		else
		{
			ui::ItemTooltip(INSTANCE_TOOLTIP);
		}

		ImGui::SameLine();
		DrawCullControl(panel);
		ImGui::Checkbox("Orbit", &panel.m_IsOrbiting);
		ui::RecordWidget(panel.m_Widgets, "StressPanel/Checkbox/Orbit");
		ui::ItemTooltip("Move the camera around the scene; it moves only while Run is on.");
		ImGui::SameLine();
		ImGui::Checkbox("Run", &panel.m_IsRunning);
		ui::RecordWidget(panel.m_Widgets, "StressPanel/Checkbox/Run");
		ui::ItemTooltip("Cull, sort and stream a new frame every time; when off, the last frame stays.");

		ImGui::RadioButton("Map", &panel.m_DisplayMode, 0);
		ui::RecordWidget(panel.m_Widgets, "StressPanel/RadioButton/Map");
		ui::ItemTooltip("Show the scene as a top-down map in this panel.");
		ImGui::SameLine();
		ImGui::RadioButton("3D", &panel.m_DisplayMode, 1);
		ui::RecordWidget(panel.m_Widgets, "StressPanel/RadioButton/3D");
		ui::ItemTooltip("Show the renderer's 3D picture in this panel; needs a GPU.");
		ImGui::SameLine();
		ImGui::Checkbox("Viewport", &panel.m_ShowsInViewport);
		ui::RecordWidget(panel.m_Widgets, "StressPanel/Checkbox/Viewport");
		ui::ItemTooltip("Also show the 3D picture, with its statistics, in the Viewport panel.");
		panel.m_WantsPicture = panel.m_DisplayMode == 1 || panel.m_ShowsInViewport;
		DrawParticleControls(panel);
	}

	void DrawStressNumbers(const editor::StressPanel& panel)
	{
		const render::FrameStats& s = panel.m_ShownStats;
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
		std::snprintf(overlay, sizeof(overlay), "CPU %.3f ms", static_cast<double>(s.m_CpuMs));

		ImGui::PushStyleColor(ImGuiCol_PlotLines, ui::ThemeColor(ui::ColorRole::ACCENT_HOVERED));
		ImGui::PlotLines
		(
			"##cpu",
			panel.m_History,
			static_cast<int>(editor::STRESS_HISTORY_LENGTH),
			static_cast<int>(panel.m_HistoryWriteIndex % editor::STRESS_HISTORY_LENGTH),
			overlay,
			0.0f,
			FLT_MAX,
			ImVec2(ImGui::GetContentRegionAvail().x, ui::Scaled(PLOT_HEIGHT))
		);

		ImGui::PopStyleColor();
	}
} // namespace

namespace editor
{
	void DrawStressPanel(StressPanel& panel)
	{
		if (!ImGui::Begin("Renderer Stress"))
		{
			panel.m_WantsPicture = false;
			panel.m_IsVisible = false;
			ImGui::End();

			return;
		}

		panel.m_IsVisible = true;
		DrawStressControls(panel);

		StepStressPanel(panel);

		DrawStressNumbers(panel);

		bool isPictureDrawn = RecordPictureArea(panel);

		if (isPictureDrawn)
		{
			isPictureDrawn = DrawPicture(panel);
		}

		if (isPictureDrawn)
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
			std::max(ImGui::GetContentRegionAvail().y, ui::Scaled(MAP_MIN_HEIGHT))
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
			{ .m_InstanceCount = count, .m_Spacing = STRESS_LATTICE_SPACING },
			DEFAULT_ASPECT,
			panel.m_Context.m_Allocator
		);

		panel.m_BuildMs = static_cast<f32>(NowMs() - startMs);
		panel.m_MapBounds = MeasureMapBounds(panel.m_Scene.m_SourceInstances, count);
		panel.m_BuiltInstanceCount = count;
		++panel.m_SceneSerial;
		panel.m_HistoryWriteIndex = 0;
		std::fill(std::begin(panel.m_History), std::end(panel.m_History), 0.0f);
	}

	StressPictureSize StressPictureRequest(const StressPanel& panel, u32 viewportWidth, u32 viewportHeight)
	{
		StressPictureSize size;

		if (panel.m_DisplayMode == 1)
		{
			size = { .m_Width = panel.m_PictureAreaWidth, .m_Height = panel.m_PictureAreaHeight };
		}

		const u64 viewportArea = static_cast<u64>(viewportWidth) * viewportHeight;
		const u64 panelArea = static_cast<u64>(size.m_Width) * size.m_Height;

		if (panel.m_ShowsInViewport && viewportArea > panelArea)
		{
			size = { .m_Width = viewportWidth, .m_Height = viewportHeight };
		}

		return size;
	}

	void DestroyStressPanel(StressPanel& panel)
	{
		render::DestroyStressScene(panel.m_Scene);
	}
} // namespace editor
