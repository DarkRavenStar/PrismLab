// Source/Editor/NavigationSelection.h
// Copies the visible graph state and selection so history navigation can select the rows it changed.

#pragma once

#include <array>
#include <string>
#include <vector>

#include "UI/Canvas.h"

namespace editor
{
	struct NavigationSocketSnapshot
	{
		f32 m_Value = 0.0f;
		ui::ColorRGBA m_Color;
		std::array<f32, ui::MAX_VECTOR_COMPONENTS> m_Vector{};
		u32 m_SourceNodeKey = 0;
		u32 m_SourceOutputPosition = 0;
		bool m_IsLinked = false;
	};

	struct NavigationNodeSnapshot
	{
		u32 m_Key = 0;
		ui::Vec2 m_Position;
		f32 m_Width = 0.0f;
		u32 m_Flags = 0;
		u16 m_OutputCount = 0;
		u16 m_InputCount = 0;
		std::vector<NavigationSocketSnapshot> m_Sockets;
		bool m_IsSelected = false;
	};

	struct NavigationFrameSnapshot
	{
		std::string m_Title;
		ui::Vec2 m_Position;
		ui::Vec2 m_Size;
		u8 m_NestingDepth = 0;
		bool m_IsSelected = false;
	};

	struct NavigationSnapshot
	{
		std::vector<NavigationNodeSnapshot> m_Nodes;
		std::vector<NavigationFrameSnapshot> m_Frames;
	};

	// Replaces the snapshot with selected graph properties and node and frame selection.
	void CaptureNavigationSnapshot(NavigationSnapshot& snapshot, const ui::GraphView& view, const ui::CanvasState& canvas);

	// Selects new rows and rows whose recorded properties changed; otherwise restores surviving selection.
	void SelectNavigationChanges(const NavigationSnapshot& before, const ui::GraphView& after, ui::CanvasState& canvas);
} // namespace editor
