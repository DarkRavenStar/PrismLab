// Source/Editor/Tests/OutlinerRandomTests.cpp
// Random Outliner sessions.
//
// The operations, in any order:
//   - Add, delete, rename, reparent, move, hide, group, undo, redo, jump, save and load.
//
// Checked after every step:
//   - The tree must be sound.
//   - An undo step must give back exactly the tree it was taken from.
//   - A saved file must load as the tree it was saved from.
//   - The panel must never call a changed tree saved.
//
// A session is decided by its seed: PRISMLAB_OUTLINER_FIRST_SEED (default 1), PRISMLAB_OUTLINER_SEEDS (default 30).

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <string>
#include <system_error>
#include <vector>

#include "doctest/doctest.h"
#include "imgui.h"

#include "Editor/NodeSettingsInspector.h"
#include "Editor/OutlinerPanel.h"
#include "Material/NodeCatalog.h"
#include "Reflect/Registry.h"
#include "Scene/SceneHistory.h"
#include "Scene/SceneJSON.h"
#include "Test/RandomSource.h"
#include "Undo/UndoHistory.h"

namespace
{
	constexpr u32 DEFAULT_SEED_COUNT = 30; // about 3 s in a Debug build
	constexpr u32 ACTIONS_PER_SESSION = 400;
	constexpr u32 NODE_LIMIT = 60;
	constexpr f32 DISPLAY_SIZE = 800.0f;
	constexpr u32 NAME_COUNT = 14;

	const char* const NAMES[NAME_COUNT] =
	{
		"",
		"a",
		"Node",
		"  spaces  ",
		"\xc3\xbcn\xc3\xaf\x63ode \xe2\x98\x83",
		"quote\"and\\backslash",
		"line\nbreak",
		"tab\there",
		"##hidden",
		"###same id",
		// longer than a name field shows
		("0123456789012345678901234567890123456789012345678901234567890123"
		 "456789012345678901234567890123456789012345678901234567890123456"),
		"%s%n",
		"{\"m_Names\":[]}",
		"scene.json",
	};

	// a value a user can type into a transform field; now and then a very large one
	f32 RandomNumber(engine::test::RandomSource& random)
	{
		constexpr f32 STEP = 0.0009765625f;

		return (static_cast<f32>(random.Below(200000)) - 100000.0f) * STEP * (random.Chance(10) ? 1.0e6f : 1.0f);
	}

	void CollectHandles(editor::OutlinerPanel& panel, std::vector<scene::NodeHandle>& handles)
	{
		const u32 count = scene::NodeCount(panel.m_Scene);
		handles.clear();

		for (u32 row = 0; row < count; ++row)
		{
			handles.push_back(scene::HandleAt(panel.m_Scene, row));
		}
	}

	void AppendNode
	(
		scene::SceneTables& scene,
		const std::vector<std::vector<u32>>& children,
		u32 row,
		u32 depth,
		std::string& text
	)
	{
		scene::NodeRecord record;
		REQUIRE(scene::FindNodeRecord(scene, scene::HandleAt(scene, row), record));
		text += std::to_string(depth) + " [" + record.m_Name + "] " + (record.m_IsVisible ? "shown" : "hidden");

		for (const f32 value : record.m_Local.m_Position)
		{
			char number[32];
			std::snprintf(number, sizeof(number), " %a", static_cast<double>(value));
			text += number;
		}

		for (const f32 value : record.m_Local.m_Scale)
		{
			char number[32];
			std::snprintf(number, sizeof(number), " %a", static_cast<double>(value));
			text += number;
		}

		text += '\n';

		for (const u32 child : children[row])
		{
			AppendNode(scene, children, child, depth + 1, text);
		}
	}

	// The tree as the Outliner lists it, without handles or row numbers: siblings in their order under each parent.
	std::string TreeText(scene::SceneTables& scene)
	{
		const u32 count = scene::NodeCount(scene);
		std::vector<std::vector<u32>> children(count);
		std::vector<u32> roots;

		for (u32 row = 0; row < count; ++row)
		{
			const u32 parent = scene.m_Parents[row];

			if (parent == scene::NO_ROW)
			{
				roots.push_back(row);
			}
			else
			{
				REQUIRE(parent < count);
				children[parent].push_back(row);
			}
		}

		std::string text;

		for (const u32 root : roots)
		{
			AppendNode(scene, children, root, 0, text);
		}

		// a node that no root reaches sits in a loop of parents
		REQUIRE(std::count(text.begin(), text.end(), '\n') >= static_cast<std::ptrdiff_t>(count));

		return text;
	}

	void DrawFrame(editor::OutlinerPanel& panel)
	{
		ImGui::NewFrame();
		ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
		ImGui::SetNextWindowSize(ImVec2(DISPLAY_SIZE, DISPLAY_SIZE));
		editor::DrawOutlinerPanel(panel);
		ImGui::Render();
	}
} // namespace

TEST_CASE("RandomOutlinerSessionsKeepTheTreeUndoAndFilesRight")
{
	reflect::Registry registry = reflect::MakeRegistry();
	editor::RegisterEditorReflection(registry);
	material::RegisterNodeRecords(registry);
	std::string errors;
	REQUIRE(reflect::FinalizeRegistry(registry, &errors));

	ImGuiContext* context = ImGui::CreateContext();
	ImGuiIO& io = ImGui::GetIO();
	io.IniFilename = nullptr;
	io.DisplaySize = ImVec2(DISPLAY_SIZE, DISPLAY_SIZE);
	u8* pixels = nullptr;
	int width = 0;
	int height = 0;
	io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);

	const u32 firstSeed = engine::test::EnvironmentNumber("PRISMLAB_OUTLINER_FIRST_SEED", 1);
	const u32 seedCount = engine::test::EnvironmentNumber("PRISMLAB_OUTLINER_SEEDS", DEFAULT_SEED_COUNT);
	const std::filesystem::path path =
		std::filesystem::temp_directory_path() / ("prismlab_outliner_random_" + std::to_string(firstSeed) + ".json");

	for (u32 seed = firstSeed; seed < firstSeed + seedCount; ++seed)
	{
		CAPTURE(seed);
		engine::test::RandomSource picker = engine::test::MakeRandomSource(seed);
		editor::OutlinerPanel panel;
		editor::BindOutliner(panel, { .m_Registry = &registry });
		std::snprintf(panel.m_ScenePath, sizeof(panel.m_ScenePath), "%s", path.string().c_str());

		std::map<u32, std::string> states;
		states[panel.m_History.m_Undo.m_Current] = TreeText(panel.m_Scene);
		std::string savedState = states.begin()->second;
		std::vector<scene::NodeHandle> handles;
		bool isInGroup = false;

		for (u32 action = 0; action < ACTIONS_PER_SESSION; ++action)
		{
			CAPTURE(action);
			CollectHandles(panel, handles);
			const u32 count = static_cast<u32>(handles.size());
			const scene::NodeHandle node = count == 0 ? scene::NodeHandle{} : handles[picker.Below(count)];
			const scene::NodeHandle other =
				count == 0 || picker.Chance(25) ? scene::NodeHandle{} : handles[picker.Below(count)];
			const u32 before = panel.m_History.m_Undo.m_Current;
			const std::string stateBefore = TreeText(panel.m_Scene);
			const u32 choice = picker.Below(16);
			bool isTimeTravel = false;
			CAPTURE(choice);

			switch (choice)
			{
				case 0:
				case 1:
				{
					if (count < NODE_LIMIT)
					{
						editor::OutlinerAddNode(panel, other, NAMES[picker.Below(NAME_COUNT)]);
					}

					break;
				}

				case 2:
				{
					editor::OutlinerSelect(panel, node, false);

					while (picker.Chance(50) && count != 0)
					{
						editor::OutlinerSelect(panel, handles[picker.Below(count)], true);
					}

					editor::OutlinerDeleteSelection(panel);

					break;
				}

				case 3:
				{
					editor::OutlinerBeginRename(panel, node);

					if (panel.m_Renaming.m_Generation != 0)
					{
						if (picker.Chance(80))
						{
							std::snprintf
							(
								panel.m_RenameBuffer,
								sizeof(panel.m_RenameBuffer),
								"%s",
								NAMES[picker.Below(NAME_COUNT)]
							);
						}

						editor::OutlinerCommitRename(panel);
					}

					break;
				}

				case 4:
				{
					editor::OutlinerReparent(panel, node, other);

					break;
				}

				case 5:
				{
					scene::NodeRecord record;

					if (scene::FindNodeRecord(panel.m_Scene, node, record))
					{
						for (u32 axis = 0; axis < 3; ++axis)
						{
							record.m_Local.m_Position[axis] = RandomNumber(picker);
							record.m_Local.m_Scale[axis] = RandomNumber(picker);
						}

						scene::EditSetLocal(panel.m_Scene, panel.m_History, node, record.m_Local, picker.Chance(30));
					}

					break;
				}

				case 6:
				{
					scene::EditSetVisible(panel.m_Scene, panel.m_History, node, picker.Chance(50));

					break;
				}

				case 7:
				{
					if (!isInGroup)
					{
						scene::BeginHistoryGroup(panel.m_History);
						isInGroup = true;
					}
					else
					{
						scene::EndHistoryGroup(panel.m_Scene, panel.m_History);
						isInGroup = false;
						states[panel.m_History.m_Undo.m_Current] = TreeText(panel.m_Scene);
					}

					break;
				}

				case 8:
				case 9:
				{
					if (!isInGroup)
					{
						isTimeTravel = editor::OutlinerUndo(panel);
					}

					break;
				}

				case 10:
				{
					if (!isInGroup)
					{
						isTimeTravel = editor::OutlinerRedo(panel);
					}

					break;
				}

				case 11:
				{
					if (!isInGroup)
					{
						const u32 steps = undo::StepCount(panel.m_History.m_Undo);
						isTimeTravel = scene::JumpToHistoryStep(panel.m_Scene, panel.m_History, picker.Below(steps));
					}

					break;
				}

				case 12:
				{
					if (!isInGroup)
					{
						REQUIRE(editor::OutlinerSave(panel));
						savedState = TreeText(panel.m_Scene);
						CHECK_FALSE(panel.m_HasUnsavedEdits);

						scene::SceneTables loaded;
						const std::string file = path.string();
						std::string error;
						REQUIRE(scene::LoadSceneFile(loaded, registry, file.c_str(), &error));
						REQUIRE(TreeText(loaded) == savedState);
					}

					break;
				}

				case 13:
				{
					if (!isInGroup && picker.Chance(20) && std::filesystem::exists(path))
					{
						if (editor::OutlinerLoad(panel))
						{
							CHECK_FALSE(panel.m_HasUnsavedEdits);
							states.clear();
							states[panel.m_History.m_Undo.m_Current] = TreeText(panel.m_Scene);
							savedState = states.begin()->second;

							continue;
						}
					}

					break;
				}

				case 14:
				{
					editor::UpdateOutliner(panel);
					DrawFrame(panel);

					break;
				}

				default:
				{
					editor::OutlinerSelect(panel, node, picker.Chance(50));

					break;
				}
			}

			const std::string state = TreeText(panel.m_Scene);
			const u32 current = panel.m_History.m_Undo.m_Current;

			if (isTimeTravel)
			{
				REQUIRE(states.count(current) == 1);
				REQUIRE(state == states[current]);
			}
			else if (!isInGroup)
			{
				// an edit the history did not take is an edit that cannot be undone
				// a continuation (choice 5) merges into the step before it
				const bool isUnrecorded = current == before && state != stateBefore;

				if (isUnrecorded)
				{
					CHECK(choice == 5);
				}

				if (current != before || state != stateBefore)
				{
					states[current] = state;
				}
			}

			const bool isEditByPanel = choice <= 4 || (choice >= 8 && choice <= 10);

			// The panel looks again after its own edits only; the direct edits above leave its flag as it was.
			if (isEditByPanel && current != before && !isInGroup && !panel.m_HasUnsavedEdits)
			{
				REQUIRE(state == savedState);
			}
		}

		if (isInGroup)
		{
			scene::EndHistoryGroup(panel.m_Scene, panel.m_History);
		}

		// all the way back is the tree the history started from
		while (editor::OutlinerUndo(panel))
		{
		}

		REQUIRE(TreeText(panel.m_Scene) == states[panel.m_History.m_Undo.m_Current]);
		DrawFrame(panel);
	}

	std::error_code ignored;
	std::filesystem::remove(path, ignored);
	ImGui::DestroyContext(context);
}
