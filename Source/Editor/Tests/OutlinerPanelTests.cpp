// Source/Editor/Tests/OutlinerPanelTests.cpp
// The Outliner tree, drawn headless (no renderer backend): only the rows in view are submitted, and the kept lines are
// listed again only after a change of the rows, of an open state or of the renamed node.
#include "doctest/doctest.h"
#include "imgui.h"

#include "Editor/OutlinerPanel.h"

namespace
{
	constexpr u32 CHILD_COUNT = 1000;
	constexpr u32 FIRST_FRAMES = 3; // a new window sizes itself before it draws
	constexpr f32 DISPLAY_SIZE = 800.0f;
	constexpr f32 WINDOW_SIZE = 600.0f;
	constexpr f32 ARROW_OFFSET = 6.0f; // pixels from the left edge of a row to its open / close arrow
	constexpr f32 SECONDS_PER_FRAME = 1.0f; // longer than the double-click time: two clicks stay two clicks

	void DrawFrame(editor::OutlinerPanel& panel)
	{
		ImGui::NewFrame();
		ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
		ImGui::SetNextWindowSize(ImVec2(WINDOW_SIZE, WINDOW_SIZE));
		editor::DrawOutlinerPanel(panel);
		ImGui::Render();
	}

	// Clicks the arrow of the first drawn row, one input event per frame, then draws the frame that lists the result.
	void ClickFirstArrow(editor::OutlinerPanel& panel)
	{
		const editor::OutlinerRowRect rect = panel.m_RowRects.front();
		ImGuiIO& io = ImGui::GetIO();
		io.AddMousePosEvent(rect.m_MinX + ARROW_OFFSET, (rect.m_MinY + rect.m_MaxY) * 0.5f);
		DrawFrame(panel);
		io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
		DrawFrame(panel);
		io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
		DrawFrame(panel);
		DrawFrame(panel);
	}

	bool IsDrawn(const editor::OutlinerPanel& panel, scene::NodeHandle node)
	{
		for (const editor::OutlinerRowRect& rect : panel.m_RowRects)
		{
			if (rect.m_Node == node)
			{
				return true;
			}
		}
		return false;
	}
} // namespace

TEST_CASE("OutlinerDrawsTheRowsInViewFromAKeptTree")
{
	ImGuiContext* context = ImGui::CreateContext();
	ImGuiIO& io = ImGui::GetIO();
	io.IniFilename = nullptr;
	io.DisplaySize = ImVec2(DISPLAY_SIZE, DISPLAY_SIZE);
	io.DeltaTime = SECONDS_PER_FRAME;
	unsigned char* pixels = nullptr;
	int width = 0;
	int height = 0;
	io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height); // headless: build the atlas ourselves, no renderer backend

	editor::OutlinerPanel panel;
	const scene::NodeHandle root = scene::CreateNode(panel.m_Scene, { .m_Name = "root" });
	scene::NodeHandle last;
	for (u32 child = 0; child < CHILD_COUNT; ++child)
	{
		last = scene::CreateNode(panel.m_Scene, { .m_Parent = root, .m_Name = "child" });
	}
	for (u32 frame = 0; frame < FIRST_FRAMES; ++frame)
	{
		DrawFrame(panel);
	}
	CHECK(panel.m_Tree.m_Lines.size() == CHILD_COUNT + 1);
	CHECK(panel.m_DrawnRowCount > 0);
	CHECK(panel.m_DrawnRowCount < CHILD_COUNT / 4);
	CHECK(panel.m_RowRects.size() == panel.m_DrawnRowCount);
	CHECK(!IsDrawn(panel, last));

	// A selection changes the count, not the lines.
	const u32 buildCount = panel.m_Tree.m_LineBuildCount;
	editor::OutlinerSelect(panel, last, false);
	DrawFrame(panel);
	CHECK(panel.m_Tree.m_LineBuildCount == buildCount);
	CHECK(panel.m_SelectionCount == 1);

	// A new node changes the rows.
	editor::OutlinerAddNode(panel, {}, "loose");
	DrawFrame(panel);
	CHECK(panel.m_Tree.m_LineBuildCount == buildCount + 1);
	CHECK(panel.m_Tree.m_Lines.size() == CHILD_COUNT + 2);

	// Closing the first node leaves it and the other root; opening it brings the children back.
	REQUIRE(!panel.m_RowRects.empty());
	REQUIRE(panel.m_RowRects.front().m_Node == root);
	ClickFirstArrow(panel);
	CHECK(panel.m_Tree.m_Lines.size() == 2);
	CHECK(panel.m_DrawnRowCount == 2);
	ClickFirstArrow(panel);
	CHECK(panel.m_Tree.m_Lines.size() == CHILD_COUNT + 2);

	// The renamed node is submitted far below the view too: its text field has to exist to take the keyboard.
	editor::OutlinerBeginRename(panel, last);
	DrawFrame(panel);
	CHECK(IsDrawn(panel, last));

	ImGui::DestroyContext(context);
}
