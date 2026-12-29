// Source/Editor/WorkspaceParts.h
// What the .cpp files of the workspace share and nothing outside them needs.
//
// What is in it:
//   - The commands, sizes and small drawing helpers.
//   - The functions one of these files calls in another.
//   - The public interface is Workspace.h.
//
// Who calls it:
//   - Workspace.cpp, WorkspaceMenus.cpp, NodeLibraryPanel.cpp, InspectorPanel.cpp, ViewportPanel.cpp.
//   - GraphPanel.cpp, NodeSearch.cpp, CommandPalette.cpp, TourOverlay.cpp, DocumentQuestions.cpp.

#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <string_view>

#include "imgui.h"

#include "Core/BasicTypes.h"
#include "Editor/Workspace.h"
#include "UI/Canvas.h"
#include "UI/Theme.h"

namespace editor
{
	constexpr const char* PREVIEW_NODE_TOOLTIP = "Make this the preview node, one at a time (Ctrl+Shift+click on the canvas). "
												 "The viewport of a material graph keeps showing the material.";
	constexpr f32 HEADING_FONT_SIZE = 15.0f;
	constexpr f32 ROW_HEIGHT = 26.0f;
	constexpr f32 SWATCH_ROUNDING = 3.0f;
	// small scenes open readable (cropped) instead of fitted at 35 percent
	constexpr f32 INITIAL_MIN_ZOOM = 0.62f;
	constexpr std::array<const char*, ui::MAX_VECTOR_COMPONENTS> COMPONENT_RESET_LABELS =
	{
		"Reset x to default",
		"Reset y to default",
		"Reset z to default",
	};

	inline ImVec4 ToImVec4(u32 packed)
	{
		return ImGui::ColorConvertU32ToFloat4(packed);
	}

	inline ui::Vec2 FromImVec2(ImVec2 value)
	{
		return ui::Vec2{ .x = value.x, .y = value.y };
	}

	// Small dot in front of the next item, in the given colour; advances nothing. Its centre goes to the middle of a pixel:
	// a dot of a few pixels between two of them has a flat side.
	inline void DrawDot(ImDrawList* drawList, ImVec2 center, f32 radius, u32 color)
	{
		const ImVec2 pixelMiddle(std::floor(center.x) + 0.5f, std::floor(center.y) + 0.5f);
		drawList->AddCircleFilled(pixelMiddle, radius, color, 14);
	}

	// The colour square of a node category, `side` pixels wide, around the height `centerY`. It starts and ends on whole pixels:
	// between two of them its edges and round corners would come out uneven.
	inline void DrawCategorySwatch(ImDrawList* drawList, f32 left, f32 centerY, f32 side, ui::NodeCategory category)
	{
		const f32 wholeSide = std::round(side);
		const ImVec2 topLeft(std::round(left), std::round(centerY - wholeSide * 0.5f));
		const ImVec2 bottomRight(topLeft.x + wholeSide, topLeft.y + wholeSide);
		drawList->AddRectFilled(topLeft, bottomRight, ui::NodeCategoryColor(category), ui::Scaled(SWATCH_ROUNDING));
	}

	// ImGuiStyleVar_WindowPadding of x, y pixels at UI scale 1 (ui::Scaled); pop it with ImGui::PopStyleVar.
	inline void PushScaledWindowPadding(f32 x, f32 y)
	{
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(ui::Scaled(x), ui::Scaled(y)));
	}

	// The last frame of the shortest headless run (--smoke, three frames); the dock layout has its final size by then.
	constexpr u64 STARTUP_OPTIONS_FRAME = 2;

	enum class Command : u8
	{
		UNDO,
		REDO,
		EARLIER,
		LATER,
		SHOW_HISTORY,
		START_TOUR,
		SHOW_SHORTCUTS,
		FIT_ALL,
		FIT_SELECTION,
		SELECT_ALL,
		DELETE_SELECTION,
		DELETE_AND_RECONNECT,
		CUT,
		COPY,
		PASTE,
		DUPLICATE,
		BYPASS,
		FRAME_SELECTION,
		ADD_NODE,
		TOGGLE_MINIMAP,
		TOGGLE_GRID,
		RESET_LAYOUT,
		SCENE_MATERIAL,
		SCENE_STRESS,
		SCENE_SHOWCASE,
		SCENE_EMPTY,
		IMPORT_MATERIALX,
		EXPORT_MATERIALX,
		NEW_DOCUMENT,
		OPEN_DOCUMENT,
		SAVE_DOCUMENT,
		SAVE_DOCUMENT_AS,
		PREFERENCES,
		TOGGLE_IDLE_POWER_SAVE,
		TOGGLE_PERFORMANCE_HUD,
		SHOW_PERFORMANCE,
		UI_SCALE_INCREASE,
		UI_SCALE_DECREASE,
		UI_SCALE_RESET,
		// BUNDLED_TOURS[1] .. BUNDLED_TOURS[9] (the first is START_TOUR): keep these in the tours' order
		START_TOUR_2,
		START_TOUR_3,
		START_TOUR_4,
		START_TOUR_5,
		START_TOUR_6,
		START_TOUR_7,
		START_TOUR_8,
		START_TOUR_9,
		START_TOUR_10,
		COUNT,
	};

	// Workspace.cpp

	// Selects `node` and nothing else.
	void SelectOnly(Workspace& workspace, u32 node);

	void BringWindowToFront(const char* name);

	void RunCommand(Workspace& workspace, Command command);

	// RunCommand for a menu or the palette, which give the keyboard back to the panel that had it.
	void RunPickedCommand(Workspace& workspace, Command command);

	bool IsCommandEnabled(const Workspace& workspace, Command command);

	void ApplyPanelSetup(Workspace& workspace, std::string_view setup);

	// WorkspaceMenus.cpp

	void DrawMenuBar(Workspace& workspace);

	void DrawStatusBar(Workspace& workspace);

	// NodeLibraryPanel.cpp, InspectorPanel.cpp, ViewportPanel.cpp and GraphPanel.cpp

	void DrawLibrary(Workspace& workspace);

	void DrawInspector(Workspace& workspace);

	void DrawViewport(Workspace& workspace);

	void DrawGraph(Workspace& workspace);

	// NodeSearch.cpp

	// Opens the add-node search; `fromSocket` is the socket a dragged link started at, ui::INVALID_INDEX for a plain add.
	void OpenSearch(Workspace& workspace, ui::Vec2 worldPosition, u32 fromSocket);

	void DrawSearchPopup(Workspace& workspace);

	void KeepWindowInWorkArea();

	bool DrawQueryInput(const char* label, const char* hint, char* query, std::size_t capacity);

	bool IsQueryFieldLeft();

	bool IsEnterKeyPressed();

	bool MoveChoiceWithArrowKeys(i32& choice, size_t hitCount);

	void BeginResultList(const char* id, f32 rowHeight, size_t rowCount, u32 visibleRows);

	// CommandPalette.cpp

	const char* CommandTooltip(Command command);

	void OpenCommandPalette(Workspace& workspace);

	void DrawCommandPalette(Workspace& workspace);

	// TourOverlay.cpp

	void BeginPendingTour(Workspace& workspace);

	void ApplyStartupTour(Workspace& workspace);

	void DrawTourOverlay(Workspace& workspace);

	// DocumentQuestions.cpp

	void ClearDiscardQuestion(Workspace& workspace);

	f32 PathWrapPosition();

	void DrawOverwriteQuestion(Workspace& workspace);

	void DrawDiscardQuestion(Workspace& workspace);

	void DrawRecoveryQuestion(Workspace& workspace);

	void RetryQuitAfterTextEdit(Workspace& workspace);

	bool IsPermissionCurrent(const Workspace& workspace);
} // namespace editor
