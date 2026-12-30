// Source/Editor/Tests/OutlinerPanelTests.cpp
// The Outliner tree, drawn headless (no renderer backend): only the rows in view are submitted, and the kept lines are
// listed again only after a change of the rows or of an open state.

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <span>
#include <string>

#include "doctest/doctest.h"
#include "imgui.h"

#include "imgui_internal.h"

#include "Editor/NodeSettingsInspector.h"
#include "Editor/OutlinerPanel.h"
#include "Material/NodeCatalog.h"
#include "Platform/ContentURI.h"
#include "Platform/FilePath.h"
#include "Reflect/Registry.h"
#include "Render/ModelAsset.h"
#include "Scene/SceneJSON.h"
#include "UI/Inspector.h"
#include "UI/WidgetTable.h"

namespace
{
	constexpr u32 CHILD_COUNT = 1000;
	constexpr u32 FIRST_FRAMES = 3; // a new window sizes itself before it draws
	constexpr f32 DISPLAY_SIZE = 800.0f;
	constexpr f32 WINDOW_SIZE = 600.0f;
	// pixels from the left edge of a row to its open / close arrow
	constexpr f32 ARROW_OFFSET = 6.0f;
	constexpr f32 NAME_OFFSET = 60.0f; // pixels from the left edge of a row to a letter of a top level name
	// longer than the double-click time: two clicks stay two clicks
	constexpr f32 SECONDS_PER_FRAME = 1.0f;
	constexpr f32 QUICK_SECONDS_PER_FRAME = 1.0f / 60.0f; // two clicks one after the other are a double click
	// in the value column of the inspector, right of the labels
	constexpr f32 DRAG_START_X = 400.0f;
	constexpr f32 DRAG_DISTANCE = 20.0f; // pixels, past the drag threshold
	constexpr f32 DRAG_SCAN_TOP = 100.0f; // below the toolbar and the first rows of the tree
	constexpr f32 DRAG_SCAN_STEP = 6.0f; // smaller than a widget's height

	platform::PlatformStatus ReadTestContent
	(
		const char* uri,
		void* userData,
		platform::ContentURIAppendFn append,
		void* destination
	)
	{
		MARK_UNUSED(uri);
		const std::string& content = *static_cast<const std::string*>(userData);
		const bool isAppended = append(destination, reinterpret_cast<const u8*>(content.data()), content.size());

		return isAppended ? platform::PlatformStatus::OK : platform::PlatformStatus::OUT_OF_MEMORY;
	}

	platform::PlatformStatus WriteTestContent(const char* uri, std::span<const u8> bytes, void* userData)
	{
		MARK_UNUSED(uri);
		static_cast<std::string*>(userData)->assign(bytes.begin(), bytes.end());

		return platform::PlatformStatus::OK;
	}

	void DrawFrame(editor::OutlinerPanel& panel)
	{
		ImGui::NewFrame();
		ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
		ImGui::SetNextWindowSize(ImVec2(WINDOW_SIZE, WINDOW_SIZE));
		editor::DrawOutlinerPanel(panel);
		ImGui::Render();
	}

	// Clicks one point, one input event per frame, then draws the frame that lists the result.
	void ClickAt(editor::OutlinerPanel& panel, ImVec2 position)
	{
		ImGuiIO& io = ImGui::GetIO();
		io.AddMousePosEvent(position.x, position.y);
		DrawFrame(panel);
		io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
		DrawFrame(panel);
		io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
		DrawFrame(panel);
		DrawFrame(panel);
	}

	// Clicks the arrow of the first drawn row.
	void ClickFirstArrow(editor::OutlinerPanel& panel)
	{
		const editor::OutlinerRowRect rect = panel.m_RowRects.front();
		ClickAt(panel, ImVec2(rect.m_MinX + ARROW_OFFSET, (rect.m_MinY + rect.m_MaxY) * 0.5f));
	}

	// Finds the widget of a vector of the transform by its field path without editing any candidate widget.
	f32 FindVectorField(editor::OutlinerPanel& panel, const char* fieldPath)
	{
		const ImGuiWindow* window = ImGui::FindWindowByName("Outliner");
		REQUIRE(window != nullptr);
		const ImGuiID group = ImHashStr("m_Local", 0, window->ID);
		const ImGuiID field = ImHashStr(fieldPath, 0, group);
		constexpr i32 FIRST_LINE = 0;
		const ImGuiID line = ImHashData(&FIRST_LINE, sizeof(FIRST_LINE), field);
		const ImGuiID values = ImHashStr("##v", 0, line);
		constexpr i32 POSITION_COMPONENT_COUNT = 3;

		for (f32 y = DRAG_SCAN_TOP; y < WINDOW_SIZE; y += DRAG_SCAN_STEP)
		{
			ImGui::GetIO().AddMousePosEvent(DRAG_START_X, y);
			DrawFrame(panel);
			const ImGuiID hovered = ImGui::GetCurrentContext()->HoveredId;

			for (i32 component = 0; component < POSITION_COMPONENT_COUNT; ++component)
			{
				const ImGuiID id = ImHashData(&component, sizeof(component), values);

				if (hovered == id)
				{
					return y;
				}
			}
		}

		return -1.0f;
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

	std::string ReadTextFile(const char* path)
	{
		std::ifstream stream(path, std::ios::binary);

		return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
	}
} // namespace

TEST_CASE("OutlinerDrawsTheRowsInViewFromAKeptTree")
{
	ImGuiContext* context = ImGui::CreateContext();
	ImGuiIO& io = ImGui::GetIO();
	io.IniFilename = nullptr;
	io.DisplaySize = ImVec2(DISPLAY_SIZE, DISPLAY_SIZE);
	io.DeltaTime = SECONDS_PER_FRAME;
	u8* pixels = nullptr;
	int width = 0;
	int height = 0;
	// headless: build the atlas ourselves, no renderer backend
	io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);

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

// The list takes the height of its first row for every row. A model file may hold a name with a line break.
TEST_CASE("ANameWithLineBreaksKeepsTheHeightOfItsRow")
{
	ImGuiContext* context = ImGui::CreateContext();
	ImGuiIO& io = ImGui::GetIO();
	io.IniFilename = nullptr;
	io.DisplaySize = ImVec2(DISPLAY_SIZE, DISPLAY_SIZE);
	io.DeltaTime = SECONDS_PER_FRAME;
	u8* pixels = nullptr;
	int width = 0;
	int height = 0;
	io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);

	const auto countDrawnRows = [](const char* rootName)
	{
		editor::OutlinerPanel panel;
		const scene::NodeHandle root = scene::CreateNode(panel.m_Scene, { .m_Name = rootName });

		for (u32 child = 0; child < CHILD_COUNT; ++child)
		{
			scene::CreateNode(panel.m_Scene, { .m_Parent = root, .m_Name = "child" });
		}

		for (u32 frame = 0; frame < FIRST_FRAMES; ++frame)
		{
			DrawFrame(panel);
		}

		return panel.m_DrawnRowCount;
	};

	const u32 usualCount = countDrawnRows("root");
	REQUIRE(usualCount > 2);
	CHECK(countDrawnRows("root\npart\nof\nthe\nmodel") == usualCount);

	ImGui::DestroyContext(context);
}

TEST_CASE("OutlinerRenameKeepsClosedNodesClosed")
{
	ImGuiContext* context = ImGui::CreateContext();
	ImGuiIO& io = ImGui::GetIO();
	io.IniFilename = nullptr;
	io.DisplaySize = ImVec2(DISPLAY_SIZE, DISPLAY_SIZE);
	io.DeltaTime = SECONDS_PER_FRAME;
	u8* pixels = nullptr;
	int width = 0;
	int height = 0;
	// headless: build the atlas ourselves, no renderer backend
	io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);

	editor::OutlinerPanel panel;
	const scene::NodeHandle root = scene::CreateNode(panel.m_Scene, { .m_Name = "root" });
	const scene::NodeHandle arm = scene::CreateNode(panel.m_Scene, { .m_Parent = root, .m_Name = "arm" });
	const scene::NodeHandle hand = scene::CreateNode(panel.m_Scene, { .m_Parent = arm, .m_Name = "hand" });

	for (u32 frame = 0; frame < FIRST_FRAMES; ++frame)
	{
		DrawFrame(panel);
	}

	REQUIRE(panel.m_RowRects.size() == 3);
	REQUIRE(panel.m_RowRects[1].m_Node == arm);
	const editor::OutlinerRowRect armRect = panel.m_RowRects[1];
	ClickAt(panel, ImVec2(armRect.m_MinX + ARROW_OFFSET, (armRect.m_MinY + armRect.m_MaxY) * 0.5f));
	REQUIRE(!IsDrawn(panel, hand));

	// The closed node itself, then its parent.
	for (const scene::NodeHandle renamed : { arm, root })
	{
		editor::OutlinerBeginRename(panel, renamed);
		DrawFrame(panel);
		DrawFrame(panel);
		CHECK(panel.m_Renaming == renamed);
		CHECK(IsDrawn(panel, arm));
		CHECK(!IsDrawn(panel, hand));
		editor::OutlinerCommitRename(panel);
		DrawFrame(panel);
		CHECK(!IsDrawn(panel, hand));
	}

	ImGui::DestroyContext(context);
}

// The checkbox lies on top of the row, which spans the window: the click has to reach the checkbox, not the row.
TEST_CASE("OutlinerVisibilityCheckboxTakesTheClick")
{
	ImGuiContext* context = ImGui::CreateContext();
	ImGuiIO& io = ImGui::GetIO();
	io.IniFilename = nullptr;
	io.DisplaySize = ImVec2(DISPLAY_SIZE, DISPLAY_SIZE);
	io.DeltaTime = SECONDS_PER_FRAME;
	u8* pixels = nullptr;
	int width = 0;
	int height = 0;
	// headless: build the atlas ourselves, no renderer backend
	io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);

	editor::OutlinerPanel panel;
	const scene::NodeHandle node = scene::CreateNode(panel.m_Scene, { .m_Name = "box" });

	for (u32 frame = 0; frame < FIRST_FRAMES; ++frame)
	{
		DrawFrame(panel);
	}

	REQUIRE(panel.m_RowRects.size() == 1);

	const editor::OutlinerRowRect rect = panel.m_RowRects.front();
	ClickAt(panel, ImVec2(rect.m_VisibilityX, rect.m_VisibilityY));

	scene::NodeRecord record;
	REQUIRE(scene::FindNodeRecord(panel.m_Scene, node, record));
	CHECK(!record.m_IsVisible);
	// the row under the checkbox did not take the click
	CHECK(!scene::IsSelected(panel.m_Scene, node));

	ImGui::DestroyContext(context);
}

// A drag that rests for some frames with the button down is still one drag, so one undo step.
TEST_CASE("OutlinerInspectorDragWithAPauseIsOneUndoStep")
{
	ImGuiContext* context = ImGui::CreateContext();
	ImGuiIO& io = ImGui::GetIO();
	io.IniFilename = nullptr;
	io.DisplaySize = ImVec2(DISPLAY_SIZE, DISPLAY_SIZE);
	io.DeltaTime = SECONDS_PER_FRAME;
	u8* pixels = nullptr;
	int width = 0;
	int height = 0;
	// headless: build the atlas ourselves, no renderer backend
	io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);

	reflect::Registry registry = reflect::MakeRegistry();
	editor::RegisterEditorReflection(registry);
	material::RegisterNodeRecords(registry);
	std::string errors;
	REQUIRE(reflect::FinalizeRegistry(registry, &errors));
	editor::OutlinerPanel panel;
	editor::BindOutliner(panel, { .m_Registry = &registry });
	const scene::NodeHandle node = scene::CreateNode(panel.m_Scene, { .m_Name = "box" });
	editor::OutlinerSelect(panel, node, false);

	for (u32 frame = 0; frame < FIRST_FRAMES; ++frame)
	{
		DrawFrame(panel);
	}

	const auto stepCount = [&]()
	{
		return undo::StepCount(panel.m_History.m_Undo);
	};

	const auto moveTo = [&](f32 x, f32 y)
	{
		io.AddMousePosEvent(x, y);
		DrawFrame(panel);
	};

	const auto setButton = [&](bool isDown)
	{
		io.AddMouseButtonEvent(ImGuiMouseButton_Left, isDown);
		DrawFrame(panel);
	};

	const u32 beforeScan = stepCount();
	const f32 fieldY = FindVectorField(panel, "m_Local.m_Position");
	REQUIRE(fieldY >= 0.0f);
	CHECK(stepCount() == beforeScan);

	const u32 before = stepCount();
	moveTo(DRAG_START_X, fieldY);
	setButton(true);
	moveTo(DRAG_START_X + DRAG_DISTANCE, fieldY);
	DrawFrame(panel); // the mouse rests, the button stays down
	DrawFrame(panel);
	moveTo(DRAG_START_X + 2.0f * DRAG_DISTANCE, fieldY);
	setButton(false);
	CHECK(stepCount() == before + 1);

	// The arrow keys on a number that Space holds are one step as well.
	io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
	moveTo(DRAG_START_X, fieldY);
	const u32 beforeKeys = stepCount();
	const ImGuiID number = context->HoveredId;
	ImGui::ActivateItemByID(number);
	DrawFrame(panel);
	DrawFrame(panel);
	REQUIRE(context->ActiveId == number);
	io.AddKeyEvent(ImGuiKey_RightArrow, true);
	DrawFrame(panel);
	DrawFrame(panel);
	DrawFrame(panel);
	io.AddKeyEvent(ImGuiKey_RightArrow, false);
	DrawFrame(panel);
	ImGui::ClearActiveID();
	DrawFrame(panel);
	CHECK(stepCount() == beforeKeys + 1);

	// A number typed into one field is applied when the next field is taken; the drag of that one is a step of its own.
	const f32 scaleY = FindVectorField(panel, "m_Local.m_Scale");
	REQUIRE(scaleY >= 0.0f);
	moveTo(DRAG_START_X, fieldY);
	const u32 beforeTyped = stepCount();
	io.AddKeyEvent(ImGuiMod_Ctrl, true);
	DrawFrame(panel);
	setButton(true);
	setButton(false);
	io.AddKeyEvent(ImGuiMod_Ctrl, false);
	DrawFrame(panel);
	REQUIRE(io.WantTextInput);
	io.AddInputCharactersUTF8("5");
	DrawFrame(panel);
	moveTo(DRAG_START_X, scaleY);
	setButton(true);
	DrawFrame(panel);
	moveTo(DRAG_START_X + DRAG_DISTANCE, scaleY);
	moveTo(DRAG_START_X + 2.0f * DRAG_DISTANCE, scaleY);
	setButton(false);
	DrawFrame(panel);
	CHECK(stepCount() == beforeTyped + 2);

	// A drag that comes back to where it started records nothing.
	const u32 unchanged = stepCount();
	moveTo(DRAG_START_X, fieldY);
	setButton(true);
	moveTo(DRAG_START_X + DRAG_DISTANCE, fieldY);
	CHECK(stepCount() == unchanged + 1);
	moveTo(DRAG_START_X, fieldY);
	setButton(false);
	CHECK(stepCount() == unchanged);

	ImGui::DestroyContext(context);
}

// The two types the editor shows in an inspector: a new field without a tooltip fails here.
TEST_CASE("EveryInspectorFieldHasATooltip")
{
	reflect::Registry registry = reflect::MakeRegistry();
	editor::RegisterEditorReflection(registry);
	material::RegisterNodeRecords(registry);
	std::string errors;
	REQUIRE(reflect::FinalizeRegistry(registry, &errors));
	const reflect::TypeInfo* types[] =
	{
		reflect::FindType(registry, "editor::NodeSettings"),
		scene::NodeRecordType(registry),
	};

	for (const reflect::TypeInfo* type : types)
	{
		REQUIRE(type != nullptr);
		std::vector<ui::InspectorRow> rows;
		ui::BuildInspectorRows(*type, rows);
		CHECK(!rows.empty());

		for (const ui::InspectorRow& row : rows)
		{
			if (row.m_Widget != ui::InspectorWidget::GROUP_END)
			{
				INFO(row.m_FieldPath);
				CHECK(!row.m_Tooltip.empty());
			}
		}
	}
}

TEST_CASE("OutlinerRemembersUnsavedEdits")
{
	reflect::Registry registry = reflect::MakeRegistry();
	editor::RegisterEditorReflection(registry);
	material::RegisterNodeRecords(registry);
	std::string errors;
	REQUIRE(reflect::FinalizeRegistry(registry, &errors));
	editor::OutlinerPanel panel;
	editor::BindOutliner(panel, { .m_Registry = &registry });
	std::snprintf(panel.m_ScenePath, sizeof(panel.m_ScenePath), "%s", "outliner_tests_scene.json");
	CHECK(!panel.m_HasUnsavedEdits);
	editor::OutlinerAddNode(panel, {}, "kept");
	CHECK(panel.m_HasUnsavedEdits);
	REQUIRE(editor::OutlinerSave(panel));
	CHECK(!panel.m_HasUnsavedEdits);
	// Load over an unsaved edit only asks: the edit is still there.
	editor::OutlinerAddNode(panel, {}, "unsaved");
	CHECK(!editor::OutlinerRequestLoad(panel));
	CHECK(panel.m_IsLoadConfirmPending);
	CHECK(scene::NodeCount(panel.m_Scene) == 2);
	// "Discard and load".
	REQUIRE(editor::OutlinerLoad(panel));
	CHECK(!panel.m_HasUnsavedEdits);
	CHECK(!panel.m_IsLoadConfirmPending);
	CHECK(scene::NodeCount(panel.m_Scene) == 1);
	CHECK(editor::OutlinerRequestLoad(panel)); // nothing unsaved: loads at once
	std::remove("outliner_tests_scene.json");
}

TEST_CASE("OutlinerSaysThatALoadedSceneWasMigrated")
{
	reflect::Registry registry = reflect::MakeRegistry();
	editor::RegisterEditorReflection(registry);
	material::RegisterNodeRecords(registry);
	std::string errors;
	REQUIRE(reflect::FinalizeRegistry(registry, &errors));
	editor::OutlinerPanel panel;
	editor::BindOutliner(panel, { .m_Registry = &registry });
	const char* const path = "outliner_tests_layout.json"; // the status names the file: not a word the check looks for
	std::snprintf(panel.m_ScenePath, sizeof(panel.m_ScenePath), "%s", path);

	// A scene file written with another transform layout (any layout hash that is neither 0 nor this build's).
	std::FILE* const file = std::fopen(path, "wb");
	REQUIRE(file != nullptr);
	std::fputs("{ \"m_FileVersion\": 1, \"m_LocalsLayoutHash\": 12345 }\n", file);
	REQUIRE(std::fclose(file) == 0);

	REQUIRE(editor::OutlinerLoad(panel));
	CHECK(panel.m_Status.find("migrated") != std::string::npos);
	std::remove(path);
}

// The host fills the Outliner with the built-in model (its path is "") when the editor starts.
TEST_CASE("OutlinerNewPanelShowsTheBuiltInModel")
{
	const render::ModelAsset model = render::MakeMaterialGridModel(3, 2);
	editor::OutlinerPanel panel;
	CHECK(editor::SetOutlinerModel(panel, model, ""));
	// a root and one node per instance
	CHECK(scene::NodeCount(panel.m_Scene) == 1 + model.m_Instances.size());

	CHECK(!panel.m_HasUnsavedEdits);
	CHECK(!editor::SetOutlinerModel(panel, model, "")); // the same model again keeps the scene
}

TEST_CASE("OutlinerUndoBackToTheSavedSceneIsNotUnsaved")
{
	constexpr const char* SCENE_PATH = "outliner_saved_step_tests_scene.json";
	reflect::Registry registry = reflect::MakeRegistry();
	editor::RegisterEditorReflection(registry);
	material::RegisterNodeRecords(registry);
	std::string errors;
	REQUIRE(reflect::FinalizeRegistry(registry, &errors));
	std::filesystem::remove(SCENE_PATH);
	editor::OutlinerPanel panel;
	editor::BindOutliner(panel, { .m_Registry = &registry });
	std::snprintf(panel.m_ScenePath, sizeof(panel.m_ScenePath), "%s", SCENE_PATH);
	const scene::NodeHandle node = editor::OutlinerAddNode(panel, {}, "first");
	CHECK(panel.m_HasUnsavedEdits);
	REQUIRE(editor::OutlinerSave(panel));
	// A root made a root again changes nothing.
	editor::OutlinerReparent(panel, node, {});
	CHECK(!panel.m_HasUnsavedEdits);

	editor::OutlinerBeginRename(panel, node);
	std::snprintf(panel.m_RenameBuffer, sizeof(panel.m_RenameBuffer), "%s", "second");
	REQUIRE(editor::OutlinerCommitRename(panel));
	CHECK(panel.m_HasUnsavedEdits);
	REQUIRE(editor::OutlinerUndo(panel));
	CHECK(!panel.m_HasUnsavedEdits);
	REQUIRE(editor::OutlinerRedo(panel));
	CHECK(panel.m_HasUnsavedEdits);

	// The saved state moves with a save: undoing from it leaves an unsaved scene.
	REQUIRE(editor::OutlinerSave(panel));
	CHECK(!panel.m_HasUnsavedEdits);
	REQUIRE(editor::OutlinerUndo(panel));
	CHECK(panel.m_HasUnsavedEdits);
	REQUIRE(editor::OutlinerRedo(panel));
	CHECK(!panel.m_HasUnsavedEdits);

	// Adding a node is a step like the others: undoing it returns to the saved scene.
	editor::OutlinerAddNode(panel, {}, "third");
	CHECK(panel.m_HasUnsavedEdits);
	REQUIRE(editor::OutlinerUndo(panel));
	CHECK(!panel.m_HasUnsavedEdits);
	std::filesystem::remove(SCENE_PATH);
}

TEST_CASE("OutlinerUndoReversesAddAndDelete")
{
	editor::OutlinerPanel panel;
	const scene::NodeHandle root = editor::OutlinerAddNode(panel, {}, "root");
	const scene::NodeHandle first = editor::OutlinerAddNode(panel, root, "first");
	const scene::NodeHandle leaf = editor::OutlinerAddNode(panel, first, "leaf");
	const scene::NodeHandle second = editor::OutlinerAddNode(panel, root, "second");
	const u64 before = scene::SceneChecksum(panel.m_Scene);
	const scene::NodeHandle added = editor::OutlinerAddNode(panel, root, "added");
	const u64 withAdded = scene::SceneChecksum(panel.m_Scene);
	editor::OutlinerSelect(panel, first, false);
	editor::OutlinerDeleteSelection(panel);
	CHECK(scene::NodeCount(panel.m_Scene) == 3);
	const u64 afterDelete = scene::SceneChecksum(panel.m_Scene);

	// Undo, undo: the delete comes back with the same handles and order, then the addition goes.
	REQUIRE(editor::OutlinerUndo(panel));
	CHECK(scene::SceneChecksum(panel.m_Scene) == withAdded);
	CHECK(scene::IsAlive(panel.m_Scene, first));
	CHECK(scene::IsAlive(panel.m_Scene, leaf));
	CHECK(scene::ParentOf(panel.m_Scene, leaf) == first);
	REQUIRE(editor::OutlinerUndo(panel));
	CHECK(scene::SceneChecksum(panel.m_Scene) == before);
	CHECK(!scene::IsAlive(panel.m_Scene, added));
	CHECK(scene::IsAlive(panel.m_Scene, second));
	CHECK(scene::CheckInvariants(panel.m_Scene).m_IsValid);

	REQUIRE(editor::OutlinerRedo(panel));
	CHECK(scene::SceneChecksum(panel.m_Scene) == withAdded);
	REQUIRE(editor::OutlinerRedo(panel));
	CHECK(scene::SceneChecksum(panel.m_Scene) == afterDelete);
	CHECK(!scene::IsAlive(panel.m_Scene, leaf));

	// An edit older than the delete can still be undone.
	REQUIRE(editor::OutlinerUndo(panel));
	editor::OutlinerBeginRename(panel, leaf);
	std::snprintf(panel.m_RenameBuffer, sizeof(panel.m_RenameBuffer), "%s", "renamed");
	REQUIRE(editor::OutlinerCommitRename(panel));
	editor::OutlinerSelect(panel, first, false);
	editor::OutlinerDeleteSelection(panel);
	REQUIRE(editor::OutlinerUndo(panel));
	REQUIRE(editor::OutlinerUndo(panel));
	CHECK(scene::SceneChecksum(panel.m_Scene) == withAdded);
}

TEST_CASE("OutlinerFailedAddKeepsUndoHistory")
{
	editor::OutlinerPanel panel;
	const scene::NodeHandle node = editor::OutlinerAddNode(panel, {}, "first");
	editor::OutlinerBeginRename(panel, node);
	std::snprintf(panel.m_RenameBuffer, sizeof(panel.m_RenameBuffer), "%s", "second");
	REQUIRE(editor::OutlinerCommitRename(panel));
	const scene::NodeHandle staleParent = { .m_Index = node.m_Index, .m_Generation = node.m_Generation + 1 };
	CHECK(editor::OutlinerAddNode(panel, staleParent, "child").m_Generation == 0);
	REQUIRE(editor::OutlinerUndo(panel));
	scene::NodeRecord record;
	REQUIRE(scene::FindNodeRecord(panel.m_Scene, node, record));
	CHECK(record.m_Name == "first");
}

TEST_CASE("OutlinerRefusesToTruncateALongUtf8Name")
{
	editor::OutlinerPanel panel;
	const std::string name = std::string(sizeof(panel.m_RenameBuffer) - 2, 'a') + "\xc3\xa9";
	const scene::NodeHandle node = editor::OutlinerAddNode(panel, {}, name);
	editor::OutlinerBeginRename(panel, node);
	CHECK(panel.m_Renaming.m_Generation == 0);
	CHECK(!editor::OutlinerCommitRename(panel));
	scene::NodeRecord record;
	REQUIRE(scene::FindNodeRecord(panel.m_Scene, node, record));
	CHECK(record.m_Name == name);
}

TEST_CASE("OutlinerRenamesANameThatFillsTheRenameBufferExactly")
{
	editor::OutlinerPanel panel;
	const std::string name(sizeof(panel.m_RenameBuffer) - 1, 'a');
	const scene::NodeHandle node = editor::OutlinerAddNode(panel, {}, name);
	editor::OutlinerBeginRename(panel, node);
	CHECK(panel.m_Renaming == node);
	CHECK(std::string(panel.m_RenameBuffer) == name);
}

// The panel writes back the local transform and the visibility only, so the links to the model have no editor.
TEST_CASE("OutlinerShowsImportLinksReadOnly")
{
	reflect::Registry registry = reflect::MakeRegistry();
	editor::RegisterEditorReflection(registry);
	material::RegisterNodeRecords(registry);
	std::string errors;
	REQUIRE(reflect::FinalizeRegistry(registry, &errors));
	editor::OutlinerPanel panel;
	editor::BindOutliner(panel, { .m_Registry = &registry });
	u32 linkRowCount = 0;

	for (const ui::InspectorRow& row : panel.m_NodeRecordRows)
	{
		const bool isLink = row.m_FieldPath == "m_ModelInstance" || row.m_FieldPath == "m_SourceNode";
		linkRowCount += isLink ? 1 : 0;

		if (row.m_Widget != ui::InspectorWidget::GROUP_END)
		{
			INFO(row.m_FieldPath);
			CHECK(row.m_IsReadOnly == isLink);
		}
	}

	CHECK(linkRowCount == 2);
}

// Ctrl+Alt+Z is the workspace's "earlier": the focused Outliner leaves it alone and keeps Ctrl+Z.
TEST_CASE("OutlinerLeavesAltHistoryKeysToTheWorkspace")
{
	ImGuiContext* context = ImGui::CreateContext();
	ImGuiIO& io = ImGui::GetIO();
	io.IniFilename = nullptr;
	io.DisplaySize = ImVec2(DISPLAY_SIZE, DISPLAY_SIZE);
	io.DeltaTime = SECONDS_PER_FRAME;
	u8* pixels = nullptr;
	int width = 0;
	int height = 0;
	// headless: build the atlas ourselves, no renderer backend
	io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);

	editor::OutlinerPanel panel;
	const scene::NodeHandle node = editor::OutlinerAddNode(panel, {}, "first");
	editor::OutlinerBeginRename(panel, node);
	std::snprintf(panel.m_RenameBuffer, sizeof(panel.m_RenameBuffer), "%s", "second");
	REQUIRE(editor::OutlinerCommitRename(panel));

	for (u32 frame = 0; frame < FIRST_FRAMES; ++frame)
	{
		DrawFrame(panel);
	}

	const auto pressZ = [&](bool isAltDown)
	{
		io.AddKeyEvent(ImGuiMod_Ctrl, true);
		io.AddKeyEvent(ImGuiMod_Alt, isAltDown);
		io.AddKeyEvent(ImGuiKey_Z, true);
		DrawFrame(panel);
		DrawFrame(panel); // an event ImGui holds back for a frame arrives here
		io.AddKeyEvent(ImGuiKey_Z, false);
		io.AddKeyEvent(ImGuiMod_Alt, false);
		io.AddKeyEvent(ImGuiMod_Ctrl, false);
		DrawFrame(panel);
		DrawFrame(panel);
	};

	scene::NodeRecord record;

	pressZ(true);
	CHECK(!panel.m_IsHistoryKeyConsumed);
	REQUIRE(scene::FindNodeRecord(panel.m_Scene, node, record));
	CHECK(record.m_Name == "second");

	pressZ(false);
	CHECK(panel.m_IsHistoryKeyConsumed);
	REQUIRE(scene::FindNodeRecord(panel.m_Scene, node, record));
	CHECK(record.m_Name == "first");

	ImGui::DestroyContext(context);
}

TEST_CASE("an X typed in the frame after F2 does not delete the node that is being renamed")
{
	ImGuiContext* context = ImGui::CreateContext();
	ImGuiIO& io = ImGui::GetIO();
	io.IniFilename = nullptr;
	io.DisplaySize = ImVec2(DISPLAY_SIZE, DISPLAY_SIZE);
	io.DeltaTime = SECONDS_PER_FRAME;
	u8* pixels = nullptr;
	int width = 0;
	int height = 0;
	// headless: build the atlas ourselves, no renderer backend
	io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);

	editor::OutlinerPanel panel;
	const scene::NodeHandle node = editor::OutlinerAddNode(panel, {}, "first");
	editor::OutlinerSelect(panel, node, false);

	for (u32 frame = 0; frame < FIRST_FRAMES; ++frame)
	{
		DrawFrame(panel);
	}

	// The field of the new name takes the keyboard a frame or two later; a fast typist is there first.
	io.AddKeyEvent(ImGuiKey_F2, true);
	DrawFrame(panel);
	io.AddKeyEvent(ImGuiKey_F2, false);
	io.AddKeyEvent(ImGuiKey_X, true);
	DrawFrame(panel);
	io.AddKeyEvent(ImGuiKey_X, false);
	DrawFrame(panel);
	DrawFrame(panel);

	scene::NodeRecord record;
	CHECK(scene::FindNodeRecord(panel.m_Scene, node, record));

	ImGui::DestroyContext(context);
}

TEST_CASE("OutlinerDeleteWithCtrlOrAltDeletesNothing")
{
	ImGuiContext* context = ImGui::CreateContext();
	ImGuiIO& io = ImGui::GetIO();
	io.IniFilename = nullptr;
	io.DisplaySize = ImVec2(DISPLAY_SIZE, DISPLAY_SIZE);
	io.DeltaTime = SECONDS_PER_FRAME;
	u8* pixels = nullptr;
	int width = 0;
	int height = 0;
	// headless: build the atlas ourselves, no renderer backend
	io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);

	editor::OutlinerPanel panel;
	const scene::NodeHandle node = editor::OutlinerAddNode(panel, {}, "first");
	editor::OutlinerSelect(panel, node, false);

	for (u32 frame = 0; frame < FIRST_FRAMES; ++frame)
	{
		DrawFrame(panel);
	}

	const auto setKey = [&](ImGuiKey key, bool isDown)
	{
		io.AddKeyEvent(key, isDown);
		DrawFrame(panel);
		DrawFrame(panel); // an event ImGui holds back for a frame arrives here
	};

	const auto pressDeleteWith = [&](ImGuiKey modifier)
	{
		setKey(modifier, true);
		setKey(ImGuiKey_Delete, true);
		setKey(ImGuiKey_Delete, false);
		setKey(modifier, false);
	};

	scene::NodeRecord record;

	pressDeleteWith(ImGuiMod_Ctrl);
	CHECK(scene::FindNodeRecord(panel.m_Scene, node, record));
	pressDeleteWith(ImGuiMod_Alt);
	CHECK(scene::FindNodeRecord(panel.m_Scene, node, record));

	setKey(ImGuiKey_Delete, true);
	setKey(ImGuiKey_Delete, false);
	CHECK(!scene::FindNodeRecord(panel.m_Scene, node, record));

	// X deletes as Delete does: the graph under the mouse leaves both keys to a focused Outliner with a selection
	const scene::NodeHandle other = editor::OutlinerAddNode(panel, {}, "second");
	editor::OutlinerSelect(panel, other, false);
	setKey(ImGuiMod_Ctrl, true);
	setKey(ImGuiKey_X, true);
	setKey(ImGuiKey_X, false);
	setKey(ImGuiMod_Ctrl, false);
	CHECK(scene::FindNodeRecord(panel.m_Scene, other, record));
	setKey(ImGuiKey_X, true);
	setKey(ImGuiKey_X, false);
	CHECK(!scene::FindNodeRecord(panel.m_Scene, other, record));

	ImGui::DestroyContext(context);
}

TEST_CASE("AContextMenuDoesNotStayForANodeOfTheNextModel")
{
	ImGuiContext* context = ImGui::CreateContext();
	ImGuiIO& io = ImGui::GetIO();
	io.IniFilename = nullptr;
	io.DisplaySize = ImVec2(DISPLAY_SIZE, DISPLAY_SIZE);
	io.DeltaTime = SECONDS_PER_FRAME;
	u8* pixels = nullptr;
	i32 width = 0;
	i32 height = 0;
	io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
	editor::OutlinerPanel panel;
	const scene::NodeHandle oldNode = scene::CreateNode(panel.m_Scene, { .m_Name = "old" });

	for (u32 frame = 0; frame < FIRST_FRAMES; ++frame)
	{
		DrawFrame(panel);
	}

	REQUIRE(panel.m_RowRects.size() == 1);
	const editor::OutlinerRowRect rect = panel.m_RowRects.front();
	io.AddMousePosEvent((rect.m_MinX + rect.m_MaxX) * 0.5f, (rect.m_MinY + rect.m_MaxY) * 0.5f);
	DrawFrame(panel);
	io.AddMouseButtonEvent(ImGuiMouseButton_Right, true);
	DrawFrame(panel);
	io.AddMouseButtonEvent(ImGuiMouseButton_Right, false);
	DrawFrame(panel);
	DrawFrame(panel);
	REQUIRE(panel.m_ContextNode == oldNode);

	// the model that was loading arrives, and its root takes the slot of the old node
	editor::SetOutlinerModel(panel, render::ModelAsset{}, "next.gltf");
	REQUIRE(scene::NodeCount(panel.m_Scene) == 1);
	const scene::NodeHandle newNode = scene::HandleAt(panel.m_Scene, 0);
	REQUIRE(newNode.m_Index == oldNode.m_Index);
	REQUIRE(newNode != oldNode);
	DrawFrame(panel);
	DrawFrame(panel);
	CHECK(IsDrawn(panel, newNode));
	CHECK(panel.m_ContextNode != newNode);
	ImGui::DestroyContext(context);
}

TEST_CASE("OutlinerRefusesModelOverUnsavedEdits")
{
	constexpr const char* SCENE_PATH = "outliner_model_tests_scene.json";
	reflect::Registry registry = reflect::MakeRegistry();
	editor::RegisterEditorReflection(registry);
	material::RegisterNodeRecords(registry);
	std::string errors;
	REQUIRE(reflect::FinalizeRegistry(registry, &errors));
	editor::OutlinerPanel panel;
	editor::BindOutliner(panel, { .m_Registry = &registry });
	std::snprintf(panel.m_ScenePath, sizeof(panel.m_ScenePath), "%s", SCENE_PATH);
	panel.m_ModelKey = "first.gltf";
	CHECK(editor::OutlinerMayTakeModel(panel, "second.gltf", true)); // nothing unsaved
	editor::OutlinerAddNode(panel, {}, "unsaved");
	CHECK(!editor::OutlinerMayTakeModel(panel, "second.gltf", true));
	CHECK(panel.m_IsModelChangeWaiting);
	// the model of the scene keeps the edits
	CHECK(editor::OutlinerMayTakeModel(panel, "first.gltf", true));

	CHECK(!panel.m_IsModelChangeWaiting);
	// Choosing the loaded model again withdraws the offer.
	CHECK(!editor::OutlinerMayTakeModel(panel, "second.gltf", true));
	CHECK(!editor::OutlinerMayTakeModel(panel, "first.gltf", false));
	CHECK(!panel.m_IsModelChangeWaiting);
	// "Discard edits and show the model" allows one load.
	panel.m_IsModelChangeAllowed = true;
	CHECK(editor::OutlinerMayTakeModel(panel, "second.gltf", true));
	CHECK(!editor::OutlinerMayTakeModel(panel, "third.gltf", true));
	// A save lets the waiting model through.
	REQUIRE(editor::OutlinerSave(panel));
	CHECK(editor::OutlinerMayTakeModel(panel, "third.gltf", true));
	std::remove(SCENE_PATH);
}

TEST_CASE("OutlinerEditAfterDiscardingForAModelIsKept")
{
	editor::OutlinerPanel panel;
	panel.m_ModelKey = "first.gltf";
	editor::OutlinerAddNode(panel, {}, "unsaved");
	CHECK(!editor::OutlinerMayTakeModel(panel, "second.gltf", true));
	// "Discard edits and show the model", then another edit before a model arrived.
	panel.m_IsModelChangeAllowed = true;
	editor::OutlinerAddNode(panel, {}, "later");
	CHECK(!editor::OutlinerMayTakeModel(panel, "third.gltf", true));
	CHECK(panel.m_IsModelChangeWaiting);
}

// The host asks every frame: undoing the edits a model waits behind must not let it in, which would clear the redo.
TEST_CASE("OutlinerUndoWhileAModelWaitsKeepsTheRedo")
{
	editor::OutlinerPanel panel;
	panel.m_ModelKey = "first.gltf";
	editor::OutlinerAddNode(panel, {}, "unsaved");
	CHECK(!editor::OutlinerMayTakeModel(panel, "second.gltf", true));
	REQUIRE(editor::OutlinerUndo(panel));
	CHECK(!editor::OutlinerMayTakeModel(panel, "second.gltf", true));
	CHECK(panel.m_IsModelChangeWaiting);
	CHECK(editor::OutlinerNeedsItsModel(panel, "second.gltf"));
	CHECK(editor::OutlinerRedo(panel));
	CHECK(scene::NodeCount(panel.m_Scene) == 1);
	// "Discard edits and show the model" still lets it in.
	REQUIRE(editor::OutlinerUndo(panel));
	CHECK(!editor::OutlinerMayTakeModel(panel, "second.gltf", true));
	panel.m_IsModelChangeAllowed = true;
	CHECK(editor::OutlinerMayTakeModel(panel, "second.gltf", true));
}

TEST_CASE("OutlinerAsksBeforeReplacingAForeignFile")
{
	constexpr const char* FOREIGN_PATH = "outliner_replace_tests_foreign.json";
	constexpr const char* FREE_PATH = "outliner_replace_tests_free.json";
	constexpr const char* FOREIGN_TEXT = "somebody else's file";
	reflect::Registry registry = reflect::MakeRegistry();
	editor::RegisterEditorReflection(registry);
	material::RegisterNodeRecords(registry);
	std::string errors;
	REQUIRE(reflect::FinalizeRegistry(registry, &errors));
	std::filesystem::remove(FREE_PATH);
	std::ofstream(FOREIGN_PATH, std::ios::binary | std::ios::trunc) << FOREIGN_TEXT;
	editor::OutlinerPanel panel;
	editor::BindOutliner(panel, { .m_Registry = &registry });
	std::snprintf(panel.m_ScenePath, sizeof(panel.m_ScenePath), "%s", FOREIGN_PATH);
	editor::OutlinerAddNode(panel, {}, "mine");

	// The Save button only asks: the file and the unsaved edit stay.
	CHECK(!editor::OutlinerRequestSave(panel));
	CHECK(panel.m_IsSaveConfirmPending);
	CHECK(panel.m_HasUnsavedEdits);
	CHECK(ReadTextFile(FOREIGN_PATH) == FOREIGN_TEXT);

	// "Replace file". The file is then the panel's own, and Save does not ask again.
	REQUIRE(editor::OutlinerSave(panel));
	CHECK(!panel.m_IsSaveConfirmPending);
	CHECK(ReadTextFile(FOREIGN_PATH) != FOREIGN_TEXT);
	editor::OutlinerAddNode(panel, {}, "more");
	CHECK(editor::OutlinerRequestSave(panel));

	// Another spelling of the same file is the same file.
	std::snprintf(panel.m_ScenePath, sizeof(panel.m_ScenePath), "./%s", FOREIGN_PATH);
	CHECK(!editor::OutlinerWouldReplaceForeignFile(panel));

	// A path without a file is written at once.
	std::snprintf(panel.m_ScenePath, sizeof(panel.m_ScenePath), "%s", FREE_PATH);
	CHECK(editor::OutlinerRequestSave(panel));

	// A loaded file is the panel's own too.
	editor::OutlinerPanel loader;
	editor::BindOutliner(loader, { .m_Registry = &registry });
	std::snprintf(loader.m_ScenePath, sizeof(loader.m_ScenePath), "%s", FOREIGN_PATH);
	CHECK(editor::OutlinerWouldReplaceForeignFile(loader));
	REQUIRE(editor::OutlinerLoad(loader));
	CHECK(editor::OutlinerRequestSave(loader));

	std::filesystem::remove(FOREIGN_PATH);
	std::filesystem::remove(FREE_PATH);
}

TEST_CASE("OutlinerAsksBeforeReplacingAForeignContentURI")
{
	constexpr const char* FOREIGN_TEXT = "somebody else's scene";
	std::string content = FOREIGN_TEXT;
	const platform::ContentURIHandler previous = platform::GetContentURIHandler();
	platform::SetContentURIHandler
	(
		{
			.m_Read = ReadTestContent,
			.m_Write = WriteTestContent,
			.m_UserData = &content,
		}
	);

	reflect::Registry registry = reflect::MakeRegistry();
	editor::RegisterEditorReflection(registry);
	material::RegisterNodeRecords(registry);
	std::string errors;
	REQUIRE(reflect::FinalizeRegistry(registry, &errors));
	editor::OutlinerPanel panel;
	editor::BindOutliner(panel, { .m_Registry = &registry });
	std::snprintf(panel.m_ScenePath, sizeof(panel.m_ScenePath), "%s", "content://test/scene.json");
	editor::OutlinerAddNode(panel, {}, "mine");
	CHECK(!editor::OutlinerRequestSave(panel));
	CHECK(panel.m_IsSaveConfirmPending);
	CHECK(content == FOREIGN_TEXT);

	// "Replace file"; the content is then the panel's own.
	REQUIRE(editor::OutlinerSave(panel));
	CHECK(content != FOREIGN_TEXT);
	editor::OutlinerAddNode(panel, {}, "more");
	CHECK(editor::OutlinerRequestSave(panel));
	platform::SetContentURIHandler(previous);
}

TEST_CASE("OutlinerAsksBeforeReplacingAChangeAnotherProgramMade")
{
	constexpr const char* SCENE_PATH = "outliner_changed_tests_scene.json";
	constexpr const char* CHANGED_TEXT = "another program's change";
	reflect::Registry registry = reflect::MakeRegistry();
	editor::RegisterEditorReflection(registry);
	material::RegisterNodeRecords(registry);
	std::string errors;
	REQUIRE(reflect::FinalizeRegistry(registry, &errors));
	editor::OutlinerPanel panel;
	editor::BindOutliner(panel, { .m_Registry = &registry });
	std::snprintf(panel.m_ScenePath, sizeof(panel.m_ScenePath), "%s", SCENE_PATH);
	editor::OutlinerAddNode(panel, {}, "mine");
	REQUIRE(editor::OutlinerSave(panel));
	std::ofstream(SCENE_PATH, std::ios::binary | std::ios::trunc) << CHANGED_TEXT;
	editor::OutlinerAddNode(panel, {}, "more");
	CHECK(!editor::OutlinerRequestSave(panel));
	CHECK(panel.m_IsSaveConfirmPending);
	CHECK(ReadTextFile(SCENE_PATH) == CHANGED_TEXT);

	// "Replace file"; the content is then the panel's own again.
	REQUIRE(editor::OutlinerSave(panel));
	editor::OutlinerAddNode(panel, {}, "again");
	CHECK(editor::OutlinerRequestSave(panel));
	std::filesystem::remove(SCENE_PATH);
}

TEST_CASE("ASceneFileSavedWithAnotherModelSaysSoWhenItIsLoaded")
{
	constexpr const char* SCENE_PATH = "outliner_other_model_tests_scene.json";
	reflect::Registry registry = reflect::MakeRegistry();
	editor::RegisterEditorReflection(registry);
	material::RegisterNodeRecords(registry);
	std::string errors;
	REQUIRE(reflect::FinalizeRegistry(registry, &errors));
	const render::ModelAsset model;

	// "" is the key of the built-in model
	for (const char* savedKey : { "models/car.glb", "" })
	{
		editor::OutlinerPanel panel;
		editor::BindOutliner(panel, { .m_Registry = &registry });
		std::snprintf(panel.m_ScenePath, sizeof(panel.m_ScenePath), "%s", SCENE_PATH);
		REQUIRE(editor::SetOutlinerModel(panel, model, savedKey));
		editor::OutlinerAddNode(panel, {}, "saved");
		REQUIRE(editor::OutlinerSave(panel));

		// the same model, also from another folder: nothing to say
		REQUIRE(editor::OutlinerLoad(panel));
		CHECK(panel.m_Status.find("another model") == std::string::npos);

		// The rows of the file name the parts of its own model by number: on another model they move the wrong parts.
		REQUIRE(editor::SetOutlinerModel(panel, model, "models/helmet.glb"));
		REQUIRE(editor::OutlinerLoad(panel));
		CHECK(panel.m_Status.find("another model") != std::string::npos);

		// Saved from here it belongs to the model that is shown.
		REQUIRE(editor::OutlinerSave(panel));
		REQUIRE(editor::OutlinerLoad(panel));
		CHECK(panel.m_Status.find("another model") == std::string::npos);
	}

	std::remove(SCENE_PATH);
}

TEST_CASE("ASceneFileSavedWithAChangedModelSaysSoWhenItIsLoaded")
{
	constexpr const char* SCENE_PATH = "outliner_changed_model_tests_scene.json";
	reflect::Registry registry = reflect::MakeRegistry();
	editor::RegisterEditorReflection(registry);
	material::RegisterNodeRecords(registry);
	std::string errors;
	REQUIRE(reflect::FinalizeRegistry(registry, &errors));
	render::ModelAsset before;
	before.m_Instances.resize(1);
	render::ModelAsset after;
	after.m_Instances.resize(2);

	editor::OutlinerPanel panel;
	editor::BindOutliner(panel, { .m_Registry = &registry });
	std::snprintf(panel.m_ScenePath, sizeof(panel.m_ScenePath), "%s", SCENE_PATH);
	REQUIRE(editor::SetOutlinerModel(panel, before, "a/car.glb"));
	editor::OutlinerAddNode(panel, {}, "saved");
	REQUIRE(editor::OutlinerSave(panel));
	REQUIRE(editor::OutlinerLoad(panel));
	CHECK(panel.m_Status.find("has changed") == std::string::npos);

	// the file of the same name holds other parts now
	REQUIRE(editor::SetOutlinerModel(panel, after, "b/car.glb"));
	REQUIRE(editor::OutlinerLoad(panel));
	CHECK(panel.m_Status.find("has changed") != std::string::npos);

	std::remove(SCENE_PATH);
}

TEST_CASE("ASceneFileSaysThatTheModelChangedAlsoWhenTheSameFileIsShownAgain")
{
	constexpr const char* SCENE_PATH = "outliner_same_model_tests_scene.json";
	reflect::Registry registry = reflect::MakeRegistry();
	editor::RegisterEditorReflection(registry);
	material::RegisterNodeRecords(registry);
	std::string errors;
	REQUIRE(reflect::FinalizeRegistry(registry, &errors));
	render::ModelAsset before;
	before.m_Instances.resize(1);
	render::ModelAsset after;
	after.m_Instances.resize(2);

	editor::OutlinerPanel panel;
	editor::BindOutliner(panel, { .m_Registry = &registry });
	std::snprintf(panel.m_ScenePath, sizeof(panel.m_ScenePath), "%s", SCENE_PATH);
	REQUIRE(editor::SetOutlinerModel(panel, before, "a/car.glb"));
	editor::OutlinerAddNode(panel, {}, "saved");
	REQUIRE(editor::OutlinerSave(panel));

	// exported again under the same path, then loaded again: the scene and its edits stay
	CHECK(!editor::SetOutlinerModel(panel, after, "a/car.glb"));
	REQUIRE(editor::OutlinerLoad(panel));
	CHECK(panel.m_Status.find("has changed") != std::string::npos);

	std::remove(SCENE_PATH);
}

TEST_CASE("ALostDeviceBringsBackTheModelWhoseEditsKeepAnotherOneWaiting")
{
	editor::OutlinerPanel panel;
	editor::OutlinerAddNode(panel, {}, "edit");
	// no model was on screen yet: there is none to bring back
	CHECK(!editor::OutlinerMayTakeModel(panel, "second.gltf", true));
	CHECK(!editor::OutlinerNeedsItsModel(panel, "second.gltf"));

	panel.m_ModelKey = "first.gltf";
	CHECK(!editor::OutlinerMayTakeModel(panel, "second.gltf", true));
	CHECK(editor::OutlinerNeedsItsModel(panel, "second.gltf"));
	// the other model is still loading: nothing waits yet, but it will
	panel.m_IsModelChangeWaiting = false;
	CHECK(editor::OutlinerNeedsItsModel(panel, "second.gltf"));
	CHECK(!editor::OutlinerNeedsItsModel(panel, "first.gltf"));
	// "Discard edits and show the model"
	panel.m_IsModelChangeAllowed = true;
	CHECK(!editor::OutlinerNeedsItsModel(panel, "second.gltf"));
}

TEST_CASE("OutlinerLoadWinsOverAWaitingModel")
{
	constexpr const char* SCENE_PATH = "outliner_load_over_model_tests_scene.json";
	reflect::Registry registry = reflect::MakeRegistry();
	editor::RegisterEditorReflection(registry);
	material::RegisterNodeRecords(registry);
	std::string errors;
	REQUIRE(reflect::FinalizeRegistry(registry, &errors));
	editor::OutlinerPanel panel;
	editor::BindOutliner(panel, { .m_Registry = &registry });
	std::snprintf(panel.m_ScenePath, sizeof(panel.m_ScenePath), "%s", SCENE_PATH);
	panel.m_ModelKey = "first.gltf";
	editor::OutlinerAddNode(panel, {}, "saved");
	REQUIRE(editor::OutlinerSave(panel));
	editor::OutlinerAddNode(panel, {}, "unsaved");
	CHECK(!editor::OutlinerMayTakeModel(panel, "second.gltf", true));
	// Load asks first; "Discard and load" then reads the saved file. The waiting model may not replace it.
	CHECK(!editor::OutlinerRequestLoad(panel));
	REQUIRE(editor::OutlinerLoad(panel));
	CHECK(!editor::OutlinerMayTakeModel(panel, "second.gltf", true));
	CHECK(!panel.m_IsModelChangeWaiting);
	CHECK(editor::OutlinerMayTakeModel(panel, "first.gltf", true));
	std::remove(SCENE_PATH);
}

TEST_CASE("ADoubleClickOnTheArrowOfANodeRenamesNothing")
{
	ImGuiContext* context = ImGui::CreateContext();
	ImGuiIO& io = ImGui::GetIO();
	io.IniFilename = nullptr;
	io.DisplaySize = ImVec2(DISPLAY_SIZE, DISPLAY_SIZE);
	io.DeltaTime = QUICK_SECONDS_PER_FRAME;
	u8* pixels = nullptr;
	int width = 0;
	int height = 0;
	io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
	editor::OutlinerPanel panel;
	const scene::NodeHandle parent = scene::CreateNode(panel.m_Scene, { .m_Name = "parent" });
	scene::CreateNode(panel.m_Scene, { .m_Parent = parent, .m_Name = "child" });

	for (u32 frame = 0; frame < FIRST_FRAMES; ++frame)
	{
		DrawFrame(panel);
	}

	REQUIRE(!panel.m_RowRects.empty());
	ClickFirstArrow(panel);
	ClickFirstArrow(panel);
	CHECK(panel.m_Renaming.m_Generation == 0);

	// the name itself still takes a double click, once the clicks on the arrow are long enough ago
	const u32 waitFrames = 2 * static_cast<u32>(io.MouseDoubleClickTime / QUICK_SECONDS_PER_FRAME);

	for (u32 frame = 0; frame < waitFrames; ++frame)
	{
		DrawFrame(panel);
	}

	const editor::OutlinerRowRect rect = panel.m_RowRects.front();
	const ImVec2 name(rect.m_MinX + NAME_OFFSET, (rect.m_MinY + rect.m_MaxY) * 0.5f);
	ClickAt(panel, name);
	ClickAt(panel, name);
	CHECK(panel.m_Renaming == parent);

	ImGui::DestroyContext(context);
}

TEST_CASE("ADoubleClickOnLoadStillAsksBeforeItDiscardsEdits")
{
	constexpr const char* SCENE_FILE = "outliner_tests_double_click.json";
	reflect::Registry registry = reflect::MakeRegistry();
	editor::RegisterEditorReflection(registry);
	material::RegisterNodeRecords(registry);
	std::string errors;
	REQUIRE(reflect::FinalizeRegistry(registry, &errors));
	ImGuiContext* context = ImGui::CreateContext();
	ImGuiIO& io = ImGui::GetIO();
	io.IniFilename = nullptr;
	io.DisplaySize = ImVec2(DISPLAY_SIZE, DISPLAY_SIZE);
	io.DeltaTime = QUICK_SECONDS_PER_FRAME;
	u8* pixels = nullptr;
	int width = 0;
	int height = 0;
	io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
	const auto widgets = std::make_unique<ui::WidgetTable>();
	ui::BeginWidgetFrame(*widgets, true);
	editor::OutlinerPanel panel;
	editor::BindOutliner(panel, { .m_Registry = &registry });
	panel.m_Widgets = widgets.get();
	std::snprintf(panel.m_ScenePath, sizeof(panel.m_ScenePath), "%s", SCENE_FILE);
	editor::OutlinerAddNode(panel, {}, "saved");
	REQUIRE(editor::OutlinerSave(panel));
	editor::OutlinerAddNode(panel, {}, "unsaved");

	for (u32 frame = 0; frame < FIRST_FRAMES; ++frame)
	{
		DrawFrame(panel);
	}

	const ui::WidgetRow* load = ui::FindWidgetRow(*widgets, "OutlinerPanel/Button/Load");
	REQUIRE(load != nullptr);
	const ui::Vec2 center = (load->m_Rect.min + load->m_Rect.max) * 0.5f;
	const ImVec2 onLoad(center.x, center.y);
	ui::BeginWidgetFrame(*widgets, false);
	ClickAt(panel, onLoad);
	REQUIRE(panel.m_IsLoadConfirmPending);
	ClickAt(panel, onLoad); // soon after the first: the second half of a double click
	CHECK(panel.m_HasUnsavedEdits);
	CHECK(panel.m_IsLoadConfirmPending);
	CHECK(scene::NodeCount(panel.m_Scene) == 2);

	// a click of its own answers the question
	const u32 waitFrames = 2 * static_cast<u32>(io.MouseDoubleClickTime / QUICK_SECONDS_PER_FRAME);

	for (u32 frame = 0; frame < waitFrames; ++frame)
	{
		DrawFrame(panel);
	}

	ClickAt(panel, onLoad);
	CHECK(!panel.m_IsLoadConfirmPending);
	CHECK(scene::NodeCount(panel.m_Scene) == 1);

	ImGui::DestroyContext(context);
	std::remove(SCENE_FILE);
}

TEST_CASE("ADragPayloadThatIsNotExactlyOneNodeHandleIsNotRead")
{
	scene::NodeHandle dragged = { .m_Index = 7, .m_Generation = 3 };
	const scene::NodeHandle source = { .m_Index = 11, .m_Generation = 5 };
	ImGuiPayload payload;
	payload.Data = const_cast<scene::NodeHandle*>(&source);

	payload.DataSize = static_cast<int>(sizeof(source));
	CHECK(editor::ReadDraggedNode(&payload, dragged));
	CHECK(dragged.m_Index == 11);
	CHECK(dragged.m_Generation == 5);

	dragged = { .m_Index = 7, .m_Generation = 3 };
	payload.DataSize = 4; // shorter than a node handle
	CHECK_FALSE(editor::ReadDraggedNode(&payload, dragged));
	payload.DataSize = static_cast<int>(sizeof(source)) + 4; // longer
	CHECK_FALSE(editor::ReadDraggedNode(&payload, dragged));
	payload.DataSize = static_cast<int>(sizeof(source));
	payload.Data = nullptr;
	CHECK_FALSE(editor::ReadDraggedNode(&payload, dragged));
	CHECK_FALSE(editor::ReadDraggedNode(nullptr, dragged));
	CHECK(dragged.m_Index == 7); // every refusal left it as it was
	CHECK(dragged.m_Generation == 3);
}

namespace
{
	// Draws one frame in which a drag from outside the panel is under way (the source is submitted before the panel, as a drag
	// from another window is), carrying `size` bytes under `type`.
	void DrawFrameWithExternalDrag(editor::OutlinerPanel& panel, const char* type, const void* data, size_t size)
	{
		ImGui::NewFrame();
		const ImGuiDragDropFlags flags = ImGuiDragDropFlags_SourceExtern | ImGuiDragDropFlags_SourceNoPreviewTooltip;
		const bool isDragStarted = ImGui::BeginDragDropSource(flags);

		if (isDragStarted)
		{
			ImGui::SetDragDropPayload(type, data, size);
			ImGui::EndDragDropSource();
		}

		ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
		ImGui::SetNextWindowSize(ImVec2(WINDOW_SIZE, WINDOW_SIZE));
		editor::DrawOutlinerPanel(panel);
		ImGui::Render();
	}

	// A tree far taller than the window, then frames with a drag that carries the handle of the last node (cut to or padded
	// to `payloadSize` bytes) under `type`. True when the last node, which is far outside the view, is drawn anyway.
	bool IsFarNodeDrawnWhileDragging(const char* type, size_t payloadSize)
	{
		ImGuiContext* context = ImGui::CreateContext();
		ImGuiIO& io = ImGui::GetIO();
		io.IniFilename = nullptr;
		io.DisplaySize = ImVec2(DISPLAY_SIZE, DISPLAY_SIZE);
		io.DeltaTime = SECONDS_PER_FRAME;
		u8* pixels = nullptr;
		int width = 0;
		int height = 0;
		io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);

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

		REQUIRE(!IsDrawn(panel, last));

		// the handle's bytes at the front of a zeroed buffer, so a longer payload is the handle plus padding
		constexpr size_t PADDING_SIZE = 4;
		u8 bytes[sizeof(scene::NodeHandle) + PADDING_SIZE] = {};
		std::memcpy(bytes, &last, sizeof(last));
		REQUIRE(payloadSize <= sizeof(bytes));

		for (u32 frame = 0; frame < FIRST_FRAMES; ++frame)
		{
			DrawFrameWithExternalDrag(panel, type, bytes, payloadSize);
		}

		const bool isDrawn = IsDrawn(panel, last);
		ImGui::DestroyContext(context);

		return isDrawn;
	}
} // namespace

TEST_CASE("OutlinerDrawsOnlyTheNodeOfADragThatCarriesExactlyOneNodeHandle")
{
	constexpr const char* NODE_TYPE = "SCENE_NODE";
	constexpr size_t HANDLE_SIZE = sizeof(scene::NodeHandle);
	constexpr size_t PADDING_SIZE = 4;

	// A node drag keeps its node drawn wherever the node is: the drag preview needs the row.
	CHECK(IsFarNodeDrawnWhileDragging(NODE_TYPE, HANDLE_SIZE));

	// A payload of the right type that is not exactly one handle names no node.
	CHECK_FALSE(IsFarNodeDrawnWhileDragging(NODE_TYPE, PADDING_SIZE));
	CHECK_FALSE(IsFarNodeDrawnWhileDragging(NODE_TYPE, HANDLE_SIZE + PADDING_SIZE));

	// Another drag's payload, even one that happens to be handle sized, is not a node drag.
	CHECK_FALSE(IsFarNodeDrawnWhileDragging("FILE_PATH", HANDLE_SIZE));
}

// An installed app may start in a folder it cannot write. Here the working directory has a folder where the default scene
// file would go, so a save that used it would fail on every platform.
TEST_CASE("OutlinerSavesAndLoadsItsDefaultPathInTheSceneFolder")
{
	reflect::Registry registry = reflect::MakeRegistry();
	editor::RegisterEditorReflection(registry);
	material::RegisterNodeRecords(registry);
	std::string errors;
	REQUIRE(reflect::FinalizeRegistry(registry, &errors));

	const std::filesystem::path before = std::filesystem::current_path();
	const std::filesystem::path root = std::filesystem::absolute("outliner_scene_folder_tests");
	std::filesystem::remove_all(root);
	std::filesystem::create_directories(root / "start" / "scene.json");
	std::filesystem::create_directories(root / "preferences");
	std::filesystem::current_path(root / "start");

	{
		editor::OutlinerPanel panel;
		editor::BindOutliner(panel, { .m_Registry = &registry });
		CHECK(editor::OutlinerSceneFile(panel) == "scene.json");
		CHECK(!editor::OutlinerSave(panel)); // without a scene folder the path is the working directory's

		const std::u8string folder = (root / "preferences" / "").u8string();
		panel.m_SceneFolder.assign(reinterpret_cast<const char*>(folder.data()), folder.size());
		editor::OutlinerAddNode(panel, {}, "kept");
		CHECK(!editor::OutlinerWouldReplaceForeignFile(panel));
		CHECK(editor::OutlinerSave(panel));
		CHECK(std::filesystem::is_regular_file(root / "preferences" / "scene.json"));
		CHECK(panel.m_Status.find("preferences") != std::string::npos);
		editor::OutlinerAddNode(panel, {}, "unsaved");
		CHECK(editor::OutlinerLoad(panel));
		CHECK(scene::NodeCount(panel.m_Scene) == 1);

		// an absolute path and a content:// URI are not moved into the folder
		const std::u8string absolute = (root / "elsewhere.json").u8string();
		std::snprintf(panel.m_ScenePath, sizeof(panel.m_ScenePath), "%s", reinterpret_cast<const char*>(absolute.c_str()));
		CHECK(editor::OutlinerSceneFile(panel) == panel.m_ScenePath);
		std::snprintf(panel.m_ScenePath, sizeof(panel.m_ScenePath), "%s", "content://provider/scene.json");
		CHECK(editor::OutlinerSceneFile(panel) == panel.m_ScenePath);
	}

	std::filesystem::current_path(before);
	std::filesystem::remove_all(root);
}

// Windows answers a question about a plain path only below 260 characters, while the save itself takes longer ones.
TEST_CASE("ASceneFileWithALongPathIsNotReplacedWithoutAQuestion")
{
	reflect::Registry registry = reflect::MakeRegistry();
	editor::RegisterEditorReflection(registry);
	material::RegisterNodeRecords(registry);
	std::string errors;
	REQUIRE(reflect::FinalizeRegistry(registry, &errors));

	// both short enough for a temporary file beside the scene, together over the limit
	constexpr size_t FOLDER_LENGTH = 70;
	constexpr size_t NAME_LENGTH = 190;
	constexpr size_t PLAIN_PATH_LIMIT = 260;
	const std::filesystem::path folder = std::filesystem::absolute(std::string(FOLDER_LENGTH, 'f'));
	std::filesystem::create_directories(folder);
	const std::u8string folderText = (folder / "").u8string();
	const std::string sceneFolder(reinterpret_cast<const char*>(folderText.data()), folderText.size());
	const std::string name = std::string(NAME_LENGTH, 'n') + ".json";
	const std::string path = sceneFolder + name;
	REQUIRE(path.size() > PLAIN_PATH_LIMIT);

	editor::OutlinerPanel first;
	editor::BindOutliner(first, { .m_Registry = &registry });
	first.m_SceneFolder = sceneFolder;
	std::snprintf(first.m_ScenePath, sizeof(first.m_ScenePath), "%s", name.c_str());
	editor::OutlinerAddNode(first, {}, "theirs");
	REQUIRE(editor::OutlinerSave(first));

	editor::OutlinerPanel second;
	editor::BindOutliner(second, { .m_Registry = &registry });
	second.m_SceneFolder = sceneFolder;
	std::snprintf(second.m_ScenePath, sizeof(second.m_ScenePath), "%s", name.c_str());
	editor::OutlinerAddNode(second, {}, "mine");
	CHECK(!editor::OutlinerRequestSave(second));
	CHECK(second.m_IsSaveConfirmPending);

	std::filesystem::remove(platform::MakeFilePath(path));
	std::filesystem::remove_all(folder);
}
