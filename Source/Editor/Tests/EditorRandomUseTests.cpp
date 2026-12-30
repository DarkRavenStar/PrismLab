// Source/Editor/Tests/EditorRandomUseTests.cpp
// Random use of the editor in frames without a window or a renderer.
//
// The actions:
//   - Clicks, double and right clicks, drags and wheel turns on the controls the frame recorded (UI/WidgetTable.h).
//   - Key presses with modifiers, typed text, menu file commands and random document edits.
//
// What must hold:
//   - After every action the document view must be sound.
//   - A material document must survive saving and loading, checked at the start, every few actions and at the end.
//   - At the end of a session the undo tree must walk back and forward to the same document.
//   - Over a run the input must have had effects (InputEffects).
//
// Not reached:
//   - The bundled tours (the session's tour folder is empty).
//   - The question before unsaved work is thrown away (a scripted run discards at once).
//   - The "file changed" question (nothing else writes the file).
//   - Autosave recovery, and the pictures a renderer draws.
//
// Saved files go to the session's own temporary folder, copied text to its own clipboard.
//
// Replay: a session is decided by its seed and prints it, so a failure can be replayed:
//   PRISMLAB_EDITOR_USE_FIRST_SEED (default 1), PRISMLAB_EDITOR_USE_SEEDS (default 8), PRISMLAB_EDITOR_USE_STEPS
//   (default 100), PRISMLAB_EDITOR_USE_TRACE=1 prints every action to stderr before it runs.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <set>
#include <string>
#include <system_error>
#include <vector>

#include "doctest/doctest.h"
#include "imgui.h"

#include "Editor/Document.h"
#include "Editor/DocumentFile.h"
#include "Editor/DocumentSave.h"
#include "Editor/FileHandling.h"
#include "Editor/MaterialDocument.h"
#include "Editor/MaterialXFile.h"
#include "Editor/NodeClipboard.h"
#include "Editor/PrivateClipboard.h"
#include "Editor/Tour.h"
#include "Editor/Workspace.h"
#include "Material/NodeCatalog.h"
#include "Reflect/Registry.h"
#include "Test/RandomSource.h"
#include "UI/Theme.h"
#include "Undo/UndoHistory.h"

namespace
{
	constexpr f32 DISPLAY_WIDTH = 1600.0f;
	constexpr f32 DISPLAY_HEIGHT = 900.0f;
	constexpr f32 FRAMES_PER_SECOND = 60.0f;
	// the dock layout and a new window take some frames to appear
	constexpr u32 SETTLE_FRAMES = 6;
	constexpr u32 DEFAULT_STEP_COUNT = 100;
	// farthest a drag moves from its start, in pixels
	constexpr i32 DRAG_REACH = 300;
	// largest graph the random document edits grow: keeps a run from spending its time in layout
	constexpr u32 NODE_LIMIT = 120;
	// actions between two save and load checks of a material document
	constexpr u32 FILE_CHECK_INTERVAL = 10;

	// A scene a session starts with, and whether it makes a material document: the only kind with a file.
	struct SessionScene
	{
		const char* m_Name = "";
		bool m_IsMaterial = false;
	};

	// Seed n starts with row n modulo the count, so consecutive seeds take every row; half of them are material.
	constexpr SessionScene SCENES[] =
	{
		{ .m_Name = "empty" },
		{ .m_Name = "material_empty", .m_IsMaterial = true },
		{ .m_Name = "material" },
		{ .m_Name = "pbr", .m_IsMaterial = true },
		{ .m_Name = "showcase" },
		{ .m_Name = editor::NEW_DOCUMENT_SCENE, .m_IsMaterial = true },
		{ .m_Name = "stress" },
		{ .m_Name = "pbr", .m_IsMaterial = true },
	};

	constexpr u32 DEFAULT_SEED_COUNT = static_cast<u32>(std::size(SCENES));

	// What input actions alone changed, over all sessions of a run. The random document edits are not counted, so a
	// count stays 0 when the injected input does nothing.
	struct InputEffects
	{
		u32 m_PopupOpenCount = 0; // a menu or popup that was closed before the action is open after it
		u32 m_SelectionChangeCount = 0;
		u32 m_DocumentChangeCount = 0; // another document, another undo step, or other node or link counts
	};

	struct EditorSnapshot
	{
		u32 m_DocumentSerial = 0;
		u32 m_CurrentStep = 0;
		u32 m_StepCount = 0;
		u32 m_NodeCount = 0;
		u32 m_LinkCount = 0;
		std::vector<u32> m_SelectedNodes = {};
		bool m_IsPopupOpen = false;
	};

	constexpr const char* TYPED_TEXTS[] =
	{
		"0",
		"-1",
		"1e39",
		"-1e39",
		"nan",
		"inf",
		"3.14159",
		"",
		"a",
		"Mix",
		"noise",
		"%s%n%x",
		"\\/:*?\"<>|",
		"\xC3\xA9\xE4\xB8\xAD\xF0\x9F\x98\x80",
		"                                ",
		"a very long name that goes on and on and on and on and on and on and on and on and on and on and on and on and on",
	};

	constexpr ImGuiKey KEYS[] =
	{
		ImGuiKey_A,
		ImGuiKey_B,
		ImGuiKey_C,
		ImGuiKey_D,
		ImGuiKey_E,
		ImGuiKey_F,
		ImGuiKey_G,
		ImGuiKey_H,
		ImGuiKey_I,
		ImGuiKey_J,
		ImGuiKey_K,
		ImGuiKey_L,
		ImGuiKey_M,
		ImGuiKey_N,
		ImGuiKey_O,
		ImGuiKey_P,
		ImGuiKey_Q,
		ImGuiKey_R,
		ImGuiKey_S,
		ImGuiKey_T,
		ImGuiKey_U,
		ImGuiKey_V,
		ImGuiKey_W,
		ImGuiKey_X,
		ImGuiKey_Y,
		ImGuiKey_Z,
		ImGuiKey_0,
		ImGuiKey_1,
		ImGuiKey_2,
		ImGuiKey_Delete,
		ImGuiKey_Backspace,
		ImGuiKey_Enter,
		ImGuiKey_Escape,
		ImGuiKey_Tab,
		ImGuiKey_Space,
		ImGuiKey_Home,
		ImGuiKey_End,
		ImGuiKey_LeftArrow,
		ImGuiKey_RightArrow,
		ImGuiKey_UpArrow,
		ImGuiKey_DownArrow,
		ImGuiKey_F1,
		ImGuiKey_F2,
		ImGuiKey_F3,
		ImGuiKey_F5,
	};

	const reflect::Registry& Registry()
	{
		static const reflect::Registry registry = []
		{
			reflect::Registry created = reflect::MakeRegistry();
			editor::RegisterEditorReflection(created);
			material::RegisterNodeRecords(created);
			std::string errors;
			REQUIRE_MESSAGE(reflect::FinalizeRegistry(created, &errors), errors);

			return created;
		}();

		return registry;
	}

	// One random session: the editor without a window, its own private clipboard and a folder for the files it saves.
	struct EditorSession
	{
		EditorSession(u32 seed, const char* scene)
			: m_Random(engine::test::MakeRandomSource(seed))
			, m_Seed(seed)
			, m_ShouldTrace(engine::test::EnvironmentNumber("PRISMLAB_EDITOR_USE_TRACE", 0) != 0)
		{
			m_Context = ImGui::CreateContext();
			ImGuiIO& io = ImGui::GetIO();
			io.IniFilename = nullptr;
			// as the editor sets them: without keyboard navigation Escape closes no popup
			io.ConfigFlags |= ImGuiConfigFlags_DockingEnable | ImGuiConfigFlags_NavEnableKeyboard;
			io.DisplaySize = ImVec2(DISPLAY_WIDTH, DISPLAY_HEIGHT);
			u8* pixels = nullptr;
			int width = 0;
			int height = 0;
			// headless: build the atlas ourselves
			io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
			editor::InstallPrivateClipboard(ImGui::GetPlatformIO(), m_Clipboard);
			ui::SetCurrentContext(&m_Ui);

			// the clock keeps two test runs at the same time apart
			const std::string runName = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
			m_Folder = std::filesystem::temp_directory_path() / ("prismlab_editor_use_" + std::to_string(seed) + "_" + runName);
			std::filesystem::create_directories(m_Folder);

			m_Workspace = std::make_unique<editor::Workspace>();
			// an empty folder of the session: with "" the tours would be read from the folder the test starts in
			const std::u8string tourFolderText = (m_Folder / "tours" / "").u8string();
			m_TourFolder.assign(tourFolderText.begin(), tourFolderText.end());
			const editor::WorkspaceOptions options =
			{
				.m_Scene = scene,
				.m_TourFolder = m_TourFolder.c_str(),
				// File > Bundled Examples must not depend on the folder the test starts in
				.m_ExampleFolder = PRISMLAB_EXAMPLES_FOLDER,
				.m_IsScripted = true,
			};

			const app::EngineContext engine = { .m_Registry = &Registry() };
			editor::InitializeWorkspace(*m_Workspace, options, engine);
			m_Workspace->m_Probe = &m_Probe;
			// the Outliner's Save and Load start from here, not from the folder the test starts in
			const std::u8string folderText = (m_Folder / "").u8string();
			m_Workspace->m_OutlinerPanel.m_SceneFolder.assign(folderText.begin(), folderText.end());
			RunFrames(SETTLE_FRAMES);
		}

		~EditorSession()
		{
			m_Workspace.reset();
			ui::SetCurrentContext(nullptr);
			ImGui::DestroyContext(m_Context);
			std::error_code ignored;
			std::filesystem::remove_all(m_Folder, ignored);
		}

		EditorSession(const EditorSession&) = delete;
		EditorSession& operator=(const EditorSession&) = delete;

		engine::test::RandomSource m_Random;
		u32 m_Seed = 0;
		u32 m_Step = 0;
		bool m_ShouldTrace = false;
		ImGuiContext* m_Context = nullptr;
		ui::Context m_Ui;
		editor::PrivateClipboard m_Clipboard;
		editor::WidgetProbe m_Probe;
		std::unique_ptr<editor::Workspace> m_Workspace;
		std::filesystem::path m_Folder;
		std::string m_TourFolder;
		InputEffects m_Effects;
		std::set<std::string> m_ErrorLines;

		u32 Pick(u32 count)
		{
			return m_Random.Below(count);
		}

		i32 PickAround(i32 reach)
		{
			return static_cast<i32>(Pick(static_cast<u32>(reach) * 2u + 1u)) - reach;
		}

		void Trace(const std::string& action)
		{
			if (m_ShouldTrace)
			{
				std::fprintf(stderr, "seed %u step %u: %s\n", m_Seed, m_Step, action.c_str());
				std::fflush(stderr);
			}
		}

		// One frame as the editor host runs it: the tour pointer's input first, then the editor.
		void RunFrame()
		{
			editor::TourPointerBeforeFrame(*m_Workspace, ImGui::GetIO());
			ImGui::NewFrame();
			editor::DrawWorkspace(*m_Workspace, FRAMES_PER_SECOND);
			ImGui::Render();
			DropCopiedPath();
		}

		// A copied path (the model viewer's folder fields show absolute ones) pasted into the Outliner's path field would
		// let its Save write outside the session folder. Copied nodes are JSON and stay.
		void DropCopiedPath()
		{
			const std::string& copied = m_Clipboard.m_Text;
			const bool isNodeText = !copied.empty() && copied.front() == '{';

			if (!isNodeText && copied.find_first_of("/\\:") != std::string::npos)
			{
				m_Clipboard.m_Text.clear();
			}
		}

		EditorSnapshot TakeSnapshot() const
		{
			const editor::IDocument& document = *m_Workspace->m_Document;
			const ui::GraphView view = document.View();
			const undo::UndoHistory* history = document.History();
			EditorSnapshot snapshot =
			{
				.m_DocumentSerial = m_Workspace->m_DocumentSerial,
				.m_NodeCount = static_cast<u32>(view.m_Nodes.size()),
				.m_LinkCount = static_cast<u32>(view.m_Links.size()),
				.m_IsPopupOpen = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel),
			};

			if (history != nullptr)
			{
				snapshot.m_CurrentStep = history->m_Current;
				snapshot.m_StepCount = static_cast<u32>(history->m_Steps.size());
			}

			m_Workspace->m_Canvas.m_IsNodeSelected.CollectSetBits(snapshot.m_SelectedNodes);

			return snapshot;
		}

		void CountEffects(const EditorSnapshot& before)
		{
			const EditorSnapshot after = TakeSnapshot();
			const bool isDocumentChanged = after.m_DocumentSerial != before.m_DocumentSerial ||
				after.m_CurrentStep != before.m_CurrentStep ||
				after.m_StepCount != before.m_StepCount ||
				after.m_NodeCount != before.m_NodeCount ||
				after.m_LinkCount != before.m_LinkCount;
			m_Effects.m_PopupOpenCount += after.m_IsPopupOpen && !before.m_IsPopupOpen ? 1u : 0u;
			m_Effects.m_SelectionChangeCount += after.m_SelectedNodes != before.m_SelectedNodes ? 1u : 0u;
			m_Effects.m_DocumentChangeCount += isDocumentChanged ? 1u : 0u;
		}

		void RunFrames(u32 count)
		{
			for (u32 frame = 0; frame < count; ++frame)
			{
				RunFrame();
			}
		}

		void MoveMouse(ImVec2 point)
		{
			ImGui::GetIO().AddMousePosEvent(point.x, point.y);
			RunFrame();
		}

		void PressMouse(int button, bool isDown)
		{
			ImGui::GetIO().AddMouseButtonEvent(button, isDown);
			RunFrame();
		}

		// The centre of a random visible control of the last frame and its name; the middle of the display when there is none.
		ImVec2 PickWidget(std::string& name)
		{
			const ui::WidgetTable& table = m_Workspace->m_Widgets;
			std::vector<u32> visible;

			for (u32 row = 0; row < table.m_Count; ++row)
			{
				if (table.m_Rows[row].m_IsVisible)
				{
					visible.push_back(row);
				}
			}

			if (visible.empty())
			{
				name = "(no control)";

				return ImVec2(DISPLAY_WIDTH * 0.5f, DISPLAY_HEIGHT * 0.5f);
			}

			const ui::WidgetRow& row = table.m_Rows[visible[Pick(static_cast<u32>(visible.size()))]];
			name = row.m_Name;
			// anywhere inside the control: sliders and fields react to where they are hit
			const f32 alongX = 0.1f + 0.8f * static_cast<f32>(Pick(1000)) / 1000.0f;
			const f32 alongY = 0.1f + 0.8f * static_cast<f32>(Pick(1000)) / 1000.0f;

			return ImVec2
			(
				row.m_Rect.min.x + (row.m_Rect.max.x - row.m_Rect.min.x) * alongX,
				row.m_Rect.min.y + (row.m_Rect.max.y - row.m_Rect.min.y) * alongY
			);
		}

		ImVec2 PickPoint()
		{
			return ImVec2
			(
				static_cast<f32>(Pick(static_cast<u32>(DISPLAY_WIDTH))),
				static_cast<f32>(Pick(static_cast<u32>(DISPLAY_HEIGHT)))
			);
		}

		void Click(ImVec2 point, int button, u32 times)
		{
			MoveMouse(point);

			for (u32 click = 0; click < times; ++click)
			{
				PressMouse(button, true);
				PressMouse(button, false);
			}
		}

		void Drag(ImVec2 from, ImVec2 to, int button)
		{
			constexpr u32 MOVES = 5;
			MoveMouse(from);
			PressMouse(button, true);

			for (u32 move = 1; move <= MOVES; ++move)
			{
				const f32 along = static_cast<f32>(move) / static_cast<f32>(MOVES);
				MoveMouse(ImVec2(from.x + (to.x - from.x) * along, from.y + (to.y - from.y) * along));
			}

			// sometimes Escape or a second button arrives while the first is held
			if (Pick(12) == 0)
			{
				PressKey(ImGuiKey_Escape, 0);
			}

			PressMouse(button, false);
		}

		// modifiers: bit 0 Ctrl, bit 1 Shift, bit 2 Alt
		void PressKey(ImGuiKey key, u32 modifiers)
		{
			ImGuiIO& io = ImGui::GetIO();
			constexpr ImGuiKey MODIFIERS[] = { ImGuiMod_Ctrl, ImGuiMod_Shift, ImGuiMod_Alt };

			for (u32 bit = 0; bit < 3; ++bit)
			{
				if ((modifiers & (1u << bit)) != 0)
				{
					io.AddKeyEvent(MODIFIERS[bit], true);
				}
			}

			io.AddKeyEvent(key, true);
			RunFrame();
			io.AddKeyEvent(key, false);

			for (u32 bit = 0; bit < 3; ++bit)
			{
				if ((modifiers & (1u << bit)) != 0)
				{
					io.AddKeyEvent(MODIFIERS[bit], false);
				}
			}

			RunFrame();
		}

		u32 PickNodes(ui::SelectionBitset& selection, u32 nodeCount)
		{
			selection.Assign(nodeCount, false);
			const u32 wanted = 1 + Pick(std::min(nodeCount, 4u));

			for (u32 i = 0; i < wanted; ++i)
			{
				selection.Set(Pick(nodeCount));
			}

			return selection.Count();
		}

		f32 PickValue()
		{
			constexpr f32 VALUES[] = { 0.0f, 1.0f, -1.0f, 0.5f, 2.0f, 1.0e-30f, 1.0e6f, -1.0e6f, 3.4e38f };

			return VALUES[Pick(static_cast<u32>(std::size(VALUES)))];
		}

		// One edit through the document interface, with indices that are valid now.
		void EditDocument()
		{
			editor::IDocument& document = *m_Workspace->m_Document;
			const ui::GraphView view = document.View();
			const u32 nodeCount = static_cast<u32>(view.m_Nodes.size());
			const u32 socketCount = static_cast<u32>(view.m_Sockets.size());
			const u32 linkCount = static_cast<u32>(view.m_Links.size());
			const u32 typeCount = static_cast<u32>(document.NodeTypes().size());
			const ui::Vec2 position =
			{
				static_cast<f32>(PickAround(2000)),
				static_cast<f32>(PickAround(2000)),
			};

			ui::SelectionBitset nodes;
			ui::SelectionBitset frames;
			frames.Assign(static_cast<u32>(view.m_Frames.size()), false);
			const u32 edit = Pick(20);
			Trace("document edit " + std::to_string(edit) + " on " + std::to_string(nodeCount) + " nodes");

			if (edit <= 2 && typeCount > 0 && nodeCount < NODE_LIMIT)
			{
				document.AddNode(Pick(typeCount), position);
			}
			else if (edit <= 7 && socketCount > 1)
			{
				document.Connect(Pick(socketCount), Pick(socketCount));
			}
			else if (edit == 8 && socketCount > 0 && typeCount > 0 && nodeCount < NODE_LIMIT)
			{
				document.AddLinkedNode(Pick(typeCount), position, Pick(socketCount));
			}
			else if (edit == 9 && linkCount > 0)
			{
				document.Disconnect(Pick(linkCount));
			}
			else if (edit == 10 && linkCount > 0 && socketCount > 1)
			{
				document.MoveLink(Pick(linkCount), Pick(socketCount), Pick(socketCount));
			}
			else if (edit == 11 && nodeCount > 0)
			{
				PickNodes(nodes, nodeCount);
				document.DeleteSelection(nodes, frames);
			}
			else if (edit == 12 && nodeCount > 0)
			{
				PickNodes(nodes, nodeCount);
				document.DeleteAndReconnect(nodes);
			}
			else if (edit == 13 && nodeCount > 0)
			{
				PickNodes(nodes, nodeCount);
				document.WrapInFrame(nodes, TYPED_TEXTS[Pick(static_cast<u32>(std::size(TYPED_TEXTS)))]);
			}
			else if (edit == 14 && nodeCount > 0)
			{
				PickNodes(nodes, nodeCount);
				document.ToggleFlag(nodes, 1u << Pick(4));
			}
			else if (edit == 15 && socketCount > 0)
			{
				const u32 socket = Pick(socketCount);

				if (view.m_Sockets[socket].m_HasValue)
				{
					document.SetSocketComponent(socket, Pick(view.m_Sockets[socket].m_ComponentCount), PickValue());
				}
			}
			else if (edit == 16 && nodeCount > 0)
			{
				// within the range the inspector offers: no user can set another width
				document.SetNodeWidth(Pick(nodeCount), std::clamp(static_cast<f32>(PickAround(1000)), 160.0f, 480.0f));
			}
			else if (edit == 17 && document.History() != nullptr)
			{
				document.JumpToStep(Pick(static_cast<u32>(document.History()->m_Steps.size())));
			}
			else if (edit == 18 && nodeCount > 0 && nodeCount < NODE_LIMIT)
			{
				PickNodes(nodes, nodeCount);
				m_Workspace->m_Canvas.m_IsNodeSelected = nodes;
				m_Workspace->m_Canvas.m_IsFrameSelected = frames;

				if (Pick(2) == 0)
				{
					editor::DuplicateSelectedNodes(*m_Workspace);
				}
				else
				{
					editor::CopySelectedNodes(*m_Workspace);
					editor::PasteClipboardNodes(*m_Workspace, nullptr);
				}
			}
			else if (edit == 19)
			{
				if (Pick(2) == 0)
				{
					document.Undo();
				}
				else
				{
					document.Redo();
				}
			}
		}

		// What the host does for the File menu: it picks a path (ours) and calls the file function.
		void AnswerFileRequest()
		{
			const editor::FileRequest request = editor::TakeFileRequest(*m_Workspace, false);
			const std::string document = (m_Folder / "document.prismdoc").string();
			const std::string materialX = (m_Folder / "material.mtlx").string();

			switch (request)
			{
				case editor::FileRequest::SAVE_DOCUMENT: editor::SaveDocumentToPath(*m_Workspace, document.c_str()); break;
				case editor::FileRequest::OPEN_DOCUMENT: editor::OpenDocumentFromPath(*m_Workspace, document.c_str()); break;
				case editor::FileRequest::EXPORT_MATERIALX: editor::ExportMaterialXFile(*m_Workspace, materialX.c_str()); break;
				case editor::FileRequest::IMPORT_MATERIALX: editor::ImportMaterialXFile(*m_Workspace, materialX.c_str()); break;
				case editor::FileRequest::NONE: break;
			}

			m_Workspace->m_IsQuitRequested = false;
		}

		void CollectErrors()
		{
			for (const editor::LogLine& line : m_Workspace->m_Log)
			{
				if (line.m_Level == editor::LogLevel::ERR)
				{
					m_ErrorLines.insert(line.m_Text);
				}
			}
		}

		void Act()
		{
			const u32 action = Pick(16);
			// actions up to here are input events; the ones above edit the document directly
			constexpr u32 LAST_INPUT_ACTION = 10;
			const bool isInput = action <= LAST_INPUT_ACTION;
			const EditorSnapshot before = isInput ? TakeSnapshot() : EditorSnapshot{};
			std::string name;

			switch (action)
			{
				case 0:
				case 1:
				case 2:
				case 3:
				{
					const ImVec2 point = PickWidget(name);
					Trace("click " + name);
					Click(point, ImGuiMouseButton_Left, 1);

					break;
				}

				case 4:
				{
					const ImVec2 point = PickWidget(name);
					Trace("double click " + name);
					Click(point, ImGuiMouseButton_Left, 2);

					break;
				}

				case 5:
				{
					const ImVec2 point = Pick(2) == 0 ? PickWidget(name) : PickPoint();
					Trace("right click " + name);
					Click(point, ImGuiMouseButton_Right, 1);

					break;
				}

				case 6:
				{
					const ImVec2 from = Pick(2) == 0 ? PickWidget(name) : PickPoint();
					const ImVec2 to
					(
						from.x + static_cast<f32>(PickAround(DRAG_REACH)),
						from.y + static_cast<f32>(PickAround(DRAG_REACH))
					);

					const int button = Pick(5) == 0 ? ImGuiMouseButton_Middle : ImGuiMouseButton_Left;
					Trace("drag " + name + " from " + std::to_string(from.x) + "," + std::to_string(from.y));
					Drag(from, to, button);

					break;
				}

				case 7:
				{
					MoveMouse(Pick(2) == 0 ? PickWidget(name) : PickPoint());
					Trace("wheel " + name);
					ImGui::GetIO().AddMouseWheelEvent(static_cast<f32>(PickAround(2)), static_cast<f32>(PickAround(20)));
					RunFrame();

					break;
				}

				case 8:
				case 9:
				{
					const ImGuiKey key = KEYS[Pick(static_cast<u32>(std::size(KEYS)))];
					constexpr u32 MODIFIER_SETS[] = { 0, 0, 1, 1, 2, 3, 4 };
					const u32 modifiers = MODIFIER_SETS[Pick(static_cast<u32>(std::size(MODIFIER_SETS)))];
					Trace(std::string("key ") + ImGui::GetKeyName(key) + " modifiers " + std::to_string(modifiers));
					PressKey(key, modifiers);

					break;
				}

				case 10:
				{
					const char* text = TYPED_TEXTS[Pick(static_cast<u32>(std::size(TYPED_TEXTS)))];
					Trace(std::string("type ") + text);
					ImGui::GetIO().AddInputCharactersUTF8(text);
					RunFrame();

					if (Pick(2) == 0)
					{
						PressKey(ImGuiKey_Enter, 0);
					}

					break;
				}

				default: EditDocument(); break;
			}

			AnswerFileRequest();
			RunFrames(2);
			CollectErrors();

			if (isInput)
			{
				CountEffects(before);
			}
		}
	};

	// Every index of the view points inside its table, every link joins an output to an input, and every number is finite.
	std::string FindViewFault(const editor::IDocument& document)
	{
		const ui::GraphView view = document.View();
		const std::size_t socketCount = view.m_Sockets.size();
		std::vector<u8> role(socketCount, 0); // 1 output, 2 input
		u32 previousFirst = 0;

		for (std::size_t i = 0; i < view.m_Nodes.size(); ++i)
		{
			const ui::NodeRow& node = view.m_Nodes[i];
			const std::size_t end = static_cast<std::size_t>(node.m_FirstSocket) + node.m_OutputCount + node.m_InputCount;

			if (node.m_FirstSocket < previousFirst || end > socketCount)
			{
				return "node " + std::to_string(i) + " has sockets outside the socket table";
			}

			previousFirst = node.m_FirstSocket;

			if (!std::isfinite(node.m_Position.x) || !std::isfinite(node.m_Position.y) || !std::isfinite(node.m_Width))
			{
				return "node " + std::to_string(i) + " has a position or width that is not finite";
			}

			for (std::size_t socket = node.m_FirstSocket; socket < end; ++socket)
			{
				role[socket] = socket < node.m_FirstSocket + static_cast<std::size_t>(node.m_OutputCount) ? 1 : 2;
			}
		}

		std::vector<u8> isFed(socketCount, 0);

		for (std::size_t i = 0; i < view.m_Links.size(); ++i)
		{
			const ui::LinkRow& link = view.m_Links[i];

			if (link.m_FromSocket >= socketCount || link.m_ToSocket >= socketCount)
			{
				return "link " + std::to_string(i) + " names a socket that does not exist";
			}

			if (role[link.m_FromSocket] != 1 || role[link.m_ToSocket] != 2)
			{
				return "link " + std::to_string(i) + " does not go from an output to an input";
			}

			if (isFed[link.m_ToSocket] != 0)
			{
				return "two links feed the input of link " + std::to_string(i);
			}

			isFed[link.m_ToSocket] = 1;
		}

		for (const ui::FrameRow& frame : view.m_Frames)
		{
			if (!std::isfinite(frame.m_Position.x) ||
				!std::isfinite(frame.m_Position.y) ||
				!std::isfinite(frame.m_Size.x) ||
				!std::isfinite(frame.m_Size.y))
			{
				return "a frame has a position or size that is not finite";
			}
		}

		const undo::UndoHistory* history = document.History();

		if (history != nullptr && history->m_Current >= history->m_Steps.size())
		{
			return "the current undo step is past the end of the history";
		}

		return {};
	}

	// The document as its file would hold it; empty for a document that has no file form.
	std::string DocumentText(const editor::Workspace& workspace)
	{
		const editor::MaterialDocument* document = editor::AsMaterialDocument(workspace);

		if (document == nullptr)
		{
			return {};
		}

		return editor::WriteDocumentText(Registry(), editor::DescribeDocumentFile(*document));
	}

	// Saving the text, loading it and saving again must give the same text.
	void CheckFileRoundTrip(const std::string& text)
	{
		editor::DocumentFile file;
		std::string error;
		REQUIRE_MESSAGE(editor::ReadDocumentText(Registry(), text, file, &error), error);
		REQUIRE_MESSAGE(editor::ValidateDocumentFile(file, &error), error);
		u32 skippedLinkCount = 0;
		const std::unique_ptr<editor::MaterialDocument> loaded =
			editor::BuildDocumentFromFile(file, "loaded", &error, &skippedLinkCount);

		REQUIRE_MESSAGE(loaded != nullptr, error);
		CHECK(skippedLinkCount == 0);
		CHECK(editor::WriteDocumentText(Registry(), editor::DescribeDocumentFile(*loaded)) == text);
	}

	// Undo to the root and redo the same number of steps: the same document.
	void CheckUndoRoundTrip(EditorSession& session)
	{
		editor::IDocument& document = *session.m_Workspace->m_Document;
		const undo::UndoHistory* history = document.History();

		if (history == nullptr)
		{
			return;
		}

		const std::string before = DocumentText(*session.m_Workspace);
		const u32 current = history->m_Current;
		u32 count = 0;

		while (document.Undo())
		{
			++count;
			const std::string fault = FindViewFault(document);
			REQUIRE_MESSAGE(fault.empty(), "while undoing: " << fault);
		}

		session.RunFrames(2);

		for (u32 step = 0; step < count; ++step)
		{
			REQUIRE_MESSAGE(document.Redo(), "redo stopped after " << step << " of " << count << " steps");
			const std::string fault = FindViewFault(document);
			REQUIRE_MESSAGE(fault.empty(), "while redoing: " << fault);
		}

		session.RunFrames(2);
		CHECK(document.History()->m_Current == current);
		CHECK(DocumentText(*session.m_Workspace) == before);
	}
} // namespace

TEST_CASE("RandomUseOfTheEditorKeepsTheDocumentUndoAndFilesRight")
{
	const u32 firstSeed = engine::test::EnvironmentNumber("PRISMLAB_EDITOR_USE_FIRST_SEED", 1);
	const u32 seedCount = engine::test::EnvironmentNumber("PRISMLAB_EDITOR_USE_SEEDS", DEFAULT_SEED_COUNT);
	const u32 stepCount = engine::test::EnvironmentNumber("PRISMLAB_EDITOR_USE_STEPS", DEFAULT_STEP_COUNT);

	InputEffects effects;

	for (u32 run = 0; run < seedCount; ++run)
	{
		const u32 seed = firstSeed + run;
		const SessionScene& sessionScene = SCENES[seed % std::size(SCENES)];
		const char* scene = sessionScene.m_Name;
		CAPTURE(seed);
		CAPTURE(scene);
		CAPTURE(stepCount);
		// before the session starts: a crash leaves no other trace of the seed
		std::fprintf
		(
			stderr,
			"editor use: seed %u scene %s, %u steps; repeat with PRISMLAB_EDITOR_USE_FIRST_SEED=%u "
			"PRISMLAB_EDITOR_USE_SEEDS=1 PRISMLAB_EDITOR_USE_STEPS=%u\n",
			seed,
			scene,
			stepCount,
			seed,
			stepCount
		);

		std::fflush(stderr);
		const std::unique_ptr<EditorSession> session = std::make_unique<EditorSession>(seed, scene);

		if (sessionScene.m_IsMaterial)
		{
			const std::string startText = DocumentText(*session->m_Workspace);
			REQUIRE_MESSAGE(!startText.empty(), "a material scene made no material document");
			CheckFileRoundTrip(startText);
		}

		for (session->m_Step = 0; session->m_Step < stepCount; ++session->m_Step)
		{
			session->Act();
			const std::string fault = FindViewFault(*session->m_Workspace->m_Document);
			REQUIRE_MESSAGE(fault.empty(), "step " << session->m_Step << ": " << fault);

			// a menu may have replaced the start document: whatever material document is open now is checked
			if (session->m_Step % FILE_CHECK_INTERVAL == 0)
			{
				const std::string stepText = DocumentText(*session->m_Workspace);

				if (!stepText.empty())
				{
					CAPTURE(session->m_Step);
					CheckFileRoundTrip(stepText);
				}
			}
		}

		for (const std::string& line : session->m_ErrorLines)
		{
			std::fprintf(stderr, "editor use: seed %u error line: %s\n", seed, line.c_str());
		}

		CheckUndoRoundTrip(*session);
		const std::string text = DocumentText(*session->m_Workspace);

		if (!text.empty())
		{
			CheckFileRoundTrip(text);
		}

		effects.m_PopupOpenCount += session->m_Effects.m_PopupOpenCount;
		effects.m_SelectionChangeCount += session->m_Effects.m_SelectionChangeCount;
		effects.m_DocumentChangeCount += session->m_Effects.m_DocumentChangeCount;
	}

	std::fprintf
	(
		stderr,
		"editor use: input opened %u popups, changed the selection %u times and the document %u times\n",
		effects.m_PopupOpenCount,
		effects.m_SelectionChangeCount,
		effects.m_DocumentChangeCount
	);

	// A shortened run may miss one of these by chance. A run of at least the default size has hundreds of input actions:
	// clicks on recorded controls (menus among them), right clicks and drags on the graph, and keys.
	if (seedCount >= DEFAULT_SEED_COUNT && stepCount >= DEFAULT_STEP_COUNT)
	{
		CHECK_MESSAGE(effects.m_PopupOpenCount > 0u, "no input opened a menu or popup");
		CHECK_MESSAGE(effects.m_SelectionChangeCount > 0u, "no input changed the node selection");
		CHECK_MESSAGE(effects.m_DocumentChangeCount > 0u, "no input changed the document");
	}
}
