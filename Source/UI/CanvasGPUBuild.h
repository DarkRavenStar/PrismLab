// Source/UI/CanvasGPUBuild.h
// Fills the GPU tables of a CanvasState (CanvasGPU.h) from the graph view of the frame: one card record per node, one pin record per
// drawn socket (in node order, so a run of cards owns a run of pins), one wire record per link, and the camera. A record is written
// only when it differs from the stored one, so a frame that only pans or zooms leaves every table untouched.

#pragma once

#include "UI/Canvas.h"

namespace ui
{
	// Drawing constants the CPU canvas and the GPU tables share.
	inline constexpr f32 CANVAS_LINK_WIDTH = 2.2f; // graph units
	inline constexpr u32 CANVAS_LINK_ALPHA = 205;
	inline constexpr f32 CANVAS_SELECTED_LINK_OUTLINE_WIDTH = 5.0f; // pixels at UI scale 1
	inline constexpr f32 CANVAS_GRID_MIN_SCREEN_SPACING = 14.0f; // pixels at UI scale 1
	inline constexpr u32 CANVAS_GRID_MAJOR_INTERVAL = 4;
	inline constexpr f32 CANVAS_SOCKET_RING_WIDTH = 1.5f; // graph units
	inline constexpr f32 CANVAS_SOCKET_HOVER_SCALE = 1.35f;

	struct NodeOutline
	{
		u32 m_Color = 0;
		f32 m_Width = 1.0f; // pixels at UI scale 1
	};

	// Outline colour by priority: selected, error, active, search match, hover, normal.
	NodeOutline PickNodeOutline(const NodeRow& node, bool isSelected, bool isHovered);

	// Thicker when hovered or selected, a little thicker when a node at one end is selected.
	f32 LinkWidthScale(bool isHot, bool isHighlighted);

	struct CanvasGPUBuildInput
	{
		Vec2 m_Origin; // screen position of the canvas
		Vec2 m_ScreenSize;
		bool m_IsLowZoom = false;
		bool m_ShowsGrid = true;
		u32 m_DraggedLinkType = INVALID_INDEX; // INVALID_INDEX when no link is dragged
		bool m_IsLinkFromOutput = true;
	};

	// Updates `state.m_GpuScene` (tables, dirty ranges, camera). Call after ComputeLayout, once per frame.
	void BuildCanvasGPUScene(CanvasState& state, const GraphView& graph, const CanvasGPUBuildInput& input);
} // namespace ui
