// Source/Editor/Tests/ModelViewerPanelTests.cpp
// The Model Viewer picture, drawn headless (no renderer backend): which mouse input reaches its camera, and that this input
// neither moves nor scrolls the window. Also the way back to the resting view of the material preview (ViewportSlot.h).

#include <cmath>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <string>
#include <system_error>
#include <vector>

#include "SDL3/SDL.h"
#include "doctest/doctest.h"
#include "imgui.h"

#include "imgui_internal.h"

#include "Editor/BundledFile.h"
#include "Editor/ModelViewerPanel.h"
#include "Editor/ViewportSlot.h"
#include "UI/MSDFText.h"
#include "UI/WidgetTable.h"

namespace
{
	constexpr u32 FIRST_FRAMES = 3; // a new window sizes itself before it draws
	constexpr f32 DISPLAY_SIZE = 800.0f;
	constexpr f32 WINDOW_WIDTH = 800.0f;
	constexpr f32 WINDOW_HEIGHT = 600.0f;
	// added under the picture so that the window can scroll
	constexpr f32 CONTENT_BELOW_HEIGHT = 2000.0f;
	constexpr f32 SECONDS_PER_FRAME = 1.0f; // longer than the double-click time
	// two clicks on following frames are a double click
	constexpr f32 DOUBLE_CLICK_SECONDS_PER_FRAME = 1.0f / 60.0f;
	constexpr u32 PICTURE_SIZE = 512;
	constexpr f32 PICTURE_X = 200.0f; // a point on the picture
	constexpr f32 PICTURE_Y = 200.0f;
	constexpr f32 BELOW_PICTURE_Y = 550.0f; // inside the window, under the square picture
	constexpr f32 OUTSIDE_WINDOW_Y = 700.0f;
	constexpr f32 DRAG_X = 40.0f; // pixels to the right
	constexpr f32 DRAG_Y = 30.0f; // pixels down
	constexpr f32 TOLERANCE = 1e-5f; // radians

	struct WindowState
	{
		ImVec2 m_Position;
		f32 m_ScrollY = 0.0f;
	};

	// One frame of the panel; the window's position and scroll afterwards.
	WindowState DrawFrame(editor::ModelViewerPanel& panel)
	{
		ImGui::NewFrame();
		ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Once);
		ImGui::SetNextWindowSize(ImVec2(WINDOW_WIDTH, WINDOW_HEIGHT), ImGuiCond_Once);
		editor::DrawModelViewerPanel(panel);
		ImGui::Begin("Model Viewer");
		ImGui::Dummy(ImVec2(1.0f, CONTENT_BELOW_HEIGHT));
		const WindowState state =
		{
			.m_Position = ImGui::GetWindowPos(),
			.m_ScrollY = ImGui::GetScrollY(),
		};

		ImGui::End();
		ImGui::Render();

		return state;
	}

	WindowState MoveTo(editor::ModelViewerPanel& panel, f32 x, f32 y)
	{
		ImGui::GetIO().AddMousePosEvent(x, y);

		return DrawFrame(panel);
	}

	WindowState SetLeftButton(editor::ModelViewerPanel& panel, bool isDown)
	{
		ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, isDown);

		return DrawFrame(panel);
	}

	// One wheel event and the frames in which a scroll would arrive.
	WindowState TurnWheel(editor::ModelViewerPanel& panel, f32 notches)
	{
		ImGui::GetIO().AddMouseWheelEvent(0.0f, notches);
		DrawFrame(panel);

		return DrawFrame(panel);
	}

	// Unsets an environment variable for the scope and puts the earlier value back after it.
	struct ScopedUnsetVariable
	{
		const char* m_Name;
		std::string m_PreviousValue;
		bool m_HadValue = false;

		explicit ScopedUnsetVariable(const char* name)
			: m_Name(name)
		{
			const char* previous = SDL_getenv(name);
			m_HadValue = previous != nullptr;

			if (m_HadValue)
			{
				m_PreviousValue = previous;
				SDL_unsetenv_unsafe(name);
			}
		}

		~ScopedUnsetVariable()
		{
			if (m_HadValue)
			{
				SDL_setenv_unsafe(m_Name, m_PreviousValue.c_str(), 1);
			}
		}

		ScopedUnsetVariable(const ScopedUnsetVariable&) = delete;
		ScopedUnsetVariable& operator=(const ScopedUnsetVariable&) = delete;
	};

	// A headless ImGui context and a panel that holds a picture (any texture number: nothing is rendered).
	ImGuiContext* CreatePanelContext(editor::ModelViewerPanel& panel)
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

		panel.m_Texture = 1;
		panel.m_TextureWidth = PICTURE_SIZE;
		panel.m_TextureHeight = PICTURE_SIZE;

		for (u32 frame = 0; frame < FIRST_FRAMES; ++frame)
		{
			DrawFrame(panel);
		}

		return context;
	}
} // namespace

TEST_CASE("TextStyleClampHandlesNegativeFieldRange")
{
	ui::MSDFAtlas atlas;
	atlas.m_PixelsPerEm = 1.0f;
	atlas.m_FieldRangePixels = -1.0f;
	ui::TextStyle style;
	style.m_Weight = 1.0f;
	style.m_OutlineWidth = 1.0f;
	style.m_ShadowSoftness = 1.0f;
	style.m_ShadowOffsetX = 1.0f;
	const ui::TextStyle result = ui::ClampTextStyle(atlas, style);
	CHECK(result.m_Weight == 0.0f);
	CHECK(result.m_OutlineWidth == 0.0f);
	CHECK(result.m_ShadowSoftness == 0.0f);
	CHECK(result.m_ShadowOffsetX == 0.0f);
}

TEST_CASE("ModelViewerSelectionKeepsThePreviousPathWhenTheNewPathDoesNotFit")
{
	char path[16] = "old/model.glb";
	i32 index = 1;
	CHECK(!editor::SelectAssetFile("a-long-folder-name", "model.glb", 2, index, path, sizeof(path)));
	CHECK(index == 1);
	CHECK(std::string(path) == "old/model.glb");
	CHECK(editor::SelectAssetFile("new", "model.glb", 2, index, path, sizeof(path)));
	CHECK(index == 2);
	CHECK(std::string(path) == "new/model.glb");
}

TEST_CASE("ModelViewerSelectionTakesAPathThatFillsTheBufferAndRefusesOneByteLess")
{
	constexpr char JOINED[] = "new/model.glb";

	char exact[sizeof(JOINED)] = "old";
	i32 index = 1;
	CHECK(editor::SelectAssetFile("new", "model.glb", 2, index, exact, sizeof(exact)));
	CHECK(index == 2);
	CHECK(std::string(exact) == JOINED);

	char oneShort[sizeof(JOINED) - 1] = "old";
	index = 1;
	CHECK(!editor::SelectAssetFile("new", "model.glb", 2, index, oneShort, sizeof(oneShort)));
	CHECK(index == 1);
	CHECK(std::string(oneShort) == "old");
}

TEST_CASE("AModelFolderTooLongForItsFieldIsCutBetweenCharacters")
{
	const ScopedUnsetVariable modelsVariable("PRISMLAB_MODELS");
	std::string folder = "xx"; // the field ends inside one of the two-byte characters that follow

	while (folder.size() < editor::ASSET_PATH_CAPACITY + 8)
	{
		folder += "\xc3\xa9";
	}

	SDL_setenv_unsafe("PRISMLAB_MODELS", folder.c_str(), 1);
	editor::ModelViewerPanel panel;
	ImGuiContext* context = CreatePanelContext(panel);
	SDL_unsetenv_unsafe("PRISMLAB_MODELS");

	CHECK(folder.starts_with(panel.m_ModelFolder));
	CHECK(std::string(panel.m_ModelFolder).size() == editor::ASSET_PATH_CAPACITY - 2);
	ImGui::DestroyContext(context);
}

TEST_CASE("AFreshModelViewerWithoutTheVariablesListsTheBundledAssets")
{
	const ScopedUnsetVariable modelsVariable("PRISMLAB_MODELS");
	const ScopedUnsetVariable environmentsVariable("PRISMLAB_ENVIRONMENTS");
	editor::ModelViewerPanel panel;
	ImGuiContext* context = CreatePanelContext(panel);

	const std::vector<std::string> models =
	{
		"ClearCoatCarPaint.glb",
		"FlightHelmet_1k.glb",
		"SciFiHelmet_1k.glb",
		"ToyCar.glb",
	};

	const std::vector<std::string> environments =
	{
		"Courtyard.exr",
		"Studio.exr",
	};

	CHECK(panel.m_ModelFileNames == models);
	CHECK(panel.m_EnvironmentFileNames == environments);

	// a phone cannot list the package folder: its manifest must name the same files
	std::string manifest;
	REQUIRE(editor::ReadBundledText((std::string(panel.m_ModelFolder) + "/Bundled.txt").c_str(), manifest));
	std::vector<std::string> listedModels;
	editor::AppendManifestNames(manifest, { ".glb" }, listedModels);
	CHECK(listedModels == models);
	std::vector<std::string> listedEnvironments;
	editor::AppendManifestNames(manifest, { ".hdr", ".exr" }, listedEnvironments);
	CHECK(listedEnvironments == environments);

	// Picking a listed file gives a path that opens.
	char path[editor::ASSET_PATH_CAPACITY] = {};
	i32 index = -1;
	REQUIRE(editor::SelectAssetFile(panel.m_EnvironmentFolder, "Courtyard.exr", 0, index, path, sizeof(path)));
	CHECK(std::filesystem::is_regular_file(path));

	ImGui::DestroyContext(context);
}

TEST_CASE("ATextFileAboveTheSizeLimitIsNotRead")
{
	std::random_device entropy;
	const std::filesystem::path path =
		std::filesystem::temp_directory_path() / ("prismlab_large_text_" + std::to_string(entropy()));

	std::ofstream(path).close();
	std::string text;

	// the file is extended without writing its bytes
	std::error_code error;
	std::filesystem::resize_file(path, editor::MAXIMUM_BUNDLED_TEXT_BYTES + 1, error);
	REQUIRE(!error);
	CHECK(!editor::ReadBundledText(path.string().c_str(), text));
	std::filesystem::resize_file(path, 1, error);
	REQUIRE(!error);
	CHECK(editor::ReadBundledText(path.string().c_str(), text));
	std::filesystem::remove(path, error);
}

// A recovered scene brings its model back from a folder the list does not show.
TEST_CASE("AModelOutsideTheModelFolderIsNamedByTheList")
{
	editor::ModelViewerPanel panel;
	ImGuiContext* context = CreatePanelContext(panel);
	editor::ChooseModel(panel, "elsewhere/chair_of_the_lost_run.glb");

	ImGui::NewFrame();
	ImGui::LogToBuffer(); // what the panel shows, as text
	editor::DrawModelViewerPanel(panel);
	const std::string shown = context->LogBuffer.c_str();
	ImGui::LogFinish();
	ImGui::Render();
	CHECK(shown.find("chair_of_the_lost_run.glb") != std::string::npos);
	CHECK(shown.find("(built-in sphere)") == std::string::npos);

	ImGui::DestroyContext(context);
}

// The folder of the panel may be relative to the working folder, and a recovered scene names its model in full.
TEST_CASE("TheListFindsAModelThatIsNamedInFull")
{
	editor::ModelViewerPanel panel;
	ImGuiContext* context = CreatePanelContext(panel);
	REQUIRE(!panel.m_ModelFileNames.empty());
	char path[editor::ASSET_PATH_CAPACITY] = {};
	REQUIRE(editor::JoinAssetPath(panel.m_ModelFolder, panel.m_ModelFileNames[0].c_str(), path, sizeof path));
	const std::filesystem::path given(reinterpret_cast<const char8_t*>(path));
	const std::u8string full = std::filesystem::absolute(given).generic_u8string();
	editor::ChooseModel(panel, std::string(reinterpret_cast<const char*>(full.data()), full.size()));
	CHECK(panel.m_ModelIndex == 0);

	ImGui::DestroyContext(context);
}

TEST_CASE("AModelPathTooLongForItsFieldIsNoModel")
{
	editor::ModelViewerPanel panel;
	ImGuiContext* context = CreatePanelContext(panel);
	editor::ChooseModel(panel, "elsewhere/chair.glb");
	editor::ChooseModel(panel, std::string(editor::ASSET_PATH_CAPACITY, 'a') + "/table.glb");
	CHECK(std::string(panel.m_Request.m_ModelPath) == "elsewhere/chair.glb"); // the choice stays, as for a list entry

	ImGui::DestroyContext(context);
}

TEST_CASE("ModelViewerPictureDragOrbitsAndKeepsTheWindow")
{
	editor::ModelViewerPanel panel;
	ImGuiContext* context = CreatePanelContext(panel);

	MoveTo(panel, PICTURE_X, PICTURE_Y);
	CHECK(panel.m_Orbit.m_Yaw == render::VIEWER_START_YAW); // pointing alone turns nothing
	SetLeftButton(panel, true);
	CHECK(panel.m_IsPictureHeld);
	const WindowState dragged = MoveTo(panel, PICTURE_X + DRAG_X, PICTURE_Y + DRAG_Y);
	const f32 yaw = render::VIEWER_START_YAW - DRAG_X * render::CAMERA_RADIANS_PER_PIXEL;
	const f32 pitch = render::VIEWER_START_PITCH + DRAG_Y * render::CAMERA_RADIANS_PER_PIXEL;
	CHECK(std::fabs(panel.m_Orbit.m_Yaw - yaw) <= TOLERANCE);
	CHECK(std::fabs(panel.m_Orbit.m_Pitch - pitch) <= TOLERANCE);
	CHECK(dragged.m_Position.x == 0.0f);
	CHECK(dragged.m_Position.y == 0.0f);

	// The drag started on the picture: it goes on over the controls.
	const f32 yawOnPicture = panel.m_Orbit.m_Yaw;
	MoveTo(panel, PICTURE_X - 400.0f, PICTURE_Y);
	CHECK(panel.m_IsPictureHeld);
	const f32 yawOverControls = render::TurnAngle(yawOnPicture, (DRAG_X + 400.0f) * render::CAMERA_RADIANS_PER_PIXEL);
	CHECK(std::fabs(panel.m_Orbit.m_Yaw - yawOverControls) <= TOLERANCE);

	SetLeftButton(panel, false);
	CHECK(!panel.m_IsPictureHeld);
	const f32 releasedYaw = panel.m_Orbit.m_Yaw;
	MoveTo(panel, PICTURE_X, PICTURE_Y);
	CHECK(panel.m_Orbit.m_Yaw == releasedYaw);

	ImGui::DestroyContext(context);
}

TEST_CASE("ModelViewerPictureWheelZoomsWithoutScrolling")
{
	editor::ModelViewerPanel panel;
	ImGuiContext* context = CreatePanelContext(panel);

	MoveTo(panel, PICTURE_X, PICTURE_Y);
	DrawFrame(panel);
	const WindowState overPicture = TurnWheel(panel, -1.0f);
	CHECK(panel.m_Orbit.m_DistanceScale > 1.0f);
	CHECK(overPicture.m_ScrollY == 0.0f);

	// The same wheel under the picture scrolls the window and leaves the camera.
	const f32 distanceScale = panel.m_Orbit.m_DistanceScale;
	MoveTo(panel, PICTURE_X, BELOW_PICTURE_Y);
	DrawFrame(panel);
	const WindowState underPicture = TurnWheel(panel, -1.0f);
	CHECK(panel.m_Orbit.m_DistanceScale == distanceScale);
	CHECK(underPicture.m_ScrollY > 0.0f);

	ImGui::DestroyContext(context);
}

TEST_CASE("ModelViewerPictureDoubleClickGoesBackToTheFirstView")
{
	editor::ModelViewerPanel panel;
	ImGuiContext* context = CreatePanelContext(panel);
	panel.m_Orbit =
	{
		.m_Yaw = 2.0f,
		.m_Pitch = 1.0f,
		.m_DistanceScale = 2.0f,
	};

	MoveTo(panel, PICTURE_X, PICTURE_Y);
	DrawFrame(panel);

	// One click leaves the camera.
	ImGui::GetIO().DeltaTime = DOUBLE_CLICK_SECONDS_PER_FRAME;
	SetLeftButton(panel, true);
	SetLeftButton(panel, false);
	CHECK(panel.m_Orbit.m_Yaw == 2.0f);

	SetLeftButton(panel, true);
	SetLeftButton(panel, false);
	CHECK(panel.m_Orbit.m_Yaw == render::VIEWER_START_YAW);
	CHECK(panel.m_Orbit.m_Pitch == render::VIEWER_START_PITCH);
	CHECK(panel.m_Orbit.m_DistanceScale == 1.0f);

	ImGui::DestroyContext(context);
}

TEST_CASE("APreviewDoubleClickGoesBackToTheRestingView")
{
	editor::PreviewView view;
	view.m_Yaw = 1.0f;
	view.m_Camera =
	{
		.m_Pitch = 0.2f,
		.m_DistanceScale = 1.5f,
		.m_PanRight = 0.1f,
		.m_PanUp = 0.1f,
	};

	editor::ViewportInput input;
	input.m_IsHovered = true;
	input.m_WasDoubleClicked = true;

	editor::ControlPreviewView(view, render::MeshShape::SPHERE, input);
	CHECK(view.m_Yaw == 0.0f);
	CHECK(view.m_Camera == render::PreviewCamera{});
	CHECK(!input.m_WasDoubleClicked); // used up
}

TEST_CASE("ModelViewerPictureIgnoresADragThatStartedElsewhere")
{
	editor::ModelViewerPanel panel;
	ImGuiContext* context = CreatePanelContext(panel);

	MoveTo(panel, PICTURE_X, OUTSIDE_WINDOW_Y);
	SetLeftButton(panel, true);
	MoveTo(panel, PICTURE_X, PICTURE_Y);
	CHECK(!panel.m_IsPictureHeld);
	MoveTo(panel, PICTURE_X + DRAG_X, PICTURE_Y + DRAG_Y);
	SetLeftButton(panel, false);
	CHECK(panel.m_Orbit.m_Yaw == render::VIEWER_START_YAW);
	CHECK(panel.m_Orbit.m_Pitch == render::VIEWER_START_PITCH);

	ImGui::DestroyContext(context);
}

#if defined(_WIN32)
// Windows allows half of a surrogate pair in a file name, which no UTF-8 text can hold: the conversion of the C++ library
// throws on it, and nothing in the editor catches.
TEST_CASE("AFileNameThatIsNotUnicodeDoesNotStopTheScanOfItsFolder")
{
	const std::filesystem::path folder = std::filesystem::temp_directory_path() / "prismlab_broken_file_name_test";
	std::error_code error;
	std::filesystem::remove_all(folder, error);
	std::filesystem::create_directories(folder, error);
	const wchar_t brokenName[] = { L'a', static_cast<wchar_t>(0xD800), L'.', L'g', L'l', L'b', L'\0' };
	REQUIRE(std::ofstream(folder / brokenName, std::ios::binary).put('x').good());
	REQUIRE(std::ofstream(folder / "b.glb", std::ios::binary).put('x').good());

	std::vector<std::string> names;
	CHECK_NOTHROW(editor::ScanAssetFolder(folder.string().c_str(), { ".glb" }, names));
	REQUIRE(names.size() == 2); // the broken name is shown with a replacement character
	CHECK(names.back() == "b.glb");
	std::filesystem::remove_all(folder, error);
}
#endif

// Windows "Copy as path" puts quotes around the path.
TEST_CASE("AFolderPastedWithItsQuotesIsListed")
{
	const std::filesystem::path folder = std::filesystem::temp_directory_path() / "prismlab_quoted_folder_test";
	std::error_code error;
	std::filesystem::remove_all(folder, error);
	std::filesystem::create_directories(folder, error);
	REQUIRE(std::ofstream(folder / "b.glb", std::ios::binary).put('x').good());

	const std::string quoted = "\"" + folder.string() + "\"";
	std::vector<std::string> names;
	editor::ScanAssetFolder(quoted.c_str(), { ".glb" }, names);
	REQUIRE(names.size() == 1);

	char path[editor::ASSET_PATH_CAPACITY] = {};
	REQUIRE(editor::JoinAssetPath(quoted.c_str(), "b.glb", path, sizeof path));
	CHECK(std::string(path) == folder.string() + "/b.glb");
	std::filesystem::remove_all(folder, error);
}

TEST_CASE("AModelFolderThatCannotBeListedSaysSo")
{
	const ScopedUnsetVariable modelsVariable("PRISMLAB_MODELS");
	const ScopedUnsetVariable environmentsVariable("PRISMLAB_ENVIRONMENTS");
	SDL_setenv_unsafe("PRISMLAB_MODELS", "no-such-folder-for-this-test", 1);
	editor::ModelViewerPanel panel;
	ImGuiContext* context = CreatePanelContext(panel);
	SDL_unsetenv_unsafe("PRISMLAB_MODELS");

	ImGui::NewFrame();
	ImGui::LogToBuffer(); // what the panel shows, as text
	editor::DrawModelViewerPanel(panel);
	const std::string shown = context->LogBuffer.c_str();
	ImGui::LogFinish();
	ImGui::Render();
	CHECK(shown.find("Cannot list the model folder") != std::string::npos);
	CHECK(shown.find("Cannot list the environment folder") == std::string::npos);

	ImGui::DestroyContext(context);
}

// The folder is made after the panel started: opening its list reads it again.
TEST_CASE("AModelFolderThatAppearsLaterIsListedAndItsWarningGoes")
{
	const ScopedUnsetVariable modelsVariable("PRISMLAB_MODELS");
	std::random_device entropy; // a folder of this run alone: it is removed with what it holds
	const std::filesystem::path folder =
		std::filesystem::temp_directory_path() / ("prismlab_late_folder_test_" + std::to_string(entropy()));

	std::error_code error;
	const std::string folderText = folder.string();
	SDL_setenv_unsafe("PRISMLAB_MODELS", folderText.c_str(), 1);
	const auto widgets = std::make_unique<ui::WidgetTable>();
	ui::BeginWidgetFrame(*widgets, true);
	editor::ModelViewerPanel panel;
	panel.m_Widgets = widgets.get();
	ImGuiContext* context = CreatePanelContext(panel);
	SDL_unsetenv_unsafe("PRISMLAB_MODELS");
	REQUIRE(panel.m_IsModelFolderUnlisted);

	std::filesystem::create_directories(folder, error);
	REQUIRE(std::ofstream(folder / "late.glb", std::ios::binary).put('x').good());
	const ui::WidgetRow* combo = ui::FindWidgetRow(*widgets, "ModelViewerPanel/BeginCombo/Model");
	REQUIRE(combo != nullptr);
	REQUIRE(combo->m_IsVisible);
	const ui::Vec2 center = (combo->m_Rect.min + combo->m_Rect.max) * 0.5f;
	ui::BeginWidgetFrame(*widgets, false);
	MoveTo(panel, center.x, center.y);
	SetLeftButton(panel, true);
	SetLeftButton(panel, false);
	DrawFrame(panel);
	CHECK(panel.m_ModelFileNames.size() == 1);
	CHECK(!panel.m_IsModelFolderUnlisted);

	ImGui::DestroyContext(context);
	std::filesystem::remove_all(folder, error);
}

TEST_CASE("TheStatusOfAModelNamesMoreThanItsFirstWarning")
{
	CHECK(editor::DescribeModelWarnings({}).empty());
	CHECK(editor::DescribeModelWarnings({ "one" }) == "one");
	CHECK(editor::DescribeModelWarnings({ "one", "two" }) == "one\ntwo");
	CHECK(editor::DescribeModelWarnings({ "1", "2", "3", "4", "5", "6" }) == "1\n2\n3\n4\n(and 2 more)");
}
