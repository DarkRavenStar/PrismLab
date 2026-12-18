// Source/Render/Tests/StatsPanelTests.cpp
// The ImGui stats panel runs headless (one frame with a dummy display, no backend, and draws something), and preview pixels
// reach an SDL_Texture of a software renderer on the dummy video driver.

#include <vector>

#include "SDL3/SDL.h"
#include "doctest/doctest.h"
#include "imgui.h"

#include "Reflect/Registry.h"
#include "Render/RenderReflection.h"
#include "UI/SDLTextureUpload.h"
#include "UI/StatsPanel.h"

TEST_CASE("StatsPanelDrawsAFrame")
{
	ImGuiContext* context = ImGui::CreateContext();
	ImGuiIO& io = ImGui::GetIO();
	io.IniFilename = nullptr;
	io.DisplaySize = ImVec2(640.0f, 480.0f);
	unsigned char* pixels = nullptr;
	int width = 0;
	int height = 0;
	// headless: build the atlas ourselves, no renderer backend
	io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);

	render::FrameStats stats;
	stats.m_InstancesTotal = 1000;
	stats.m_InstancesVisible = 250;
	stats.m_DrawCalls = 5;
	stats.m_CpuMs = 0.1f;
	// Corrupt or external stats must not read beyond the fixed-size frame slot arrays.
	stats.m_FrameDataSlotCount = render::FRAME_SLOT_COUNT + 1;
	render::StatsHistory history;
	render::PushStats(history, stats);
	render::Capabilities capabilities;

	for (int frame = 0; frame < 3; ++frame) // a new window draws nothing on its first frame (it sizes itself first)
	{
		ImGui::NewFrame();
		render::DrawStatsWindow("Renderer stats", nullptr, stats, &capabilities, &history);
		ImGui::Render();
	}
	CHECK(ImGui::GetDrawData()->TotalVtxCount > 0);
	CHECK((history.m_Next == 1 && history.m_CpuMs[0] == 0.1f));
	ImGui::DestroyContext(context);
}

// The panel lists FrameStats from the registry: one read-only row per field, nothing hand-written, and it draws.
TEST_CASE("StatsPanelListsFrameStatsFromTheRegistry")
{
	reflect::Registry registry = reflect::MakeRegistry();
	render::RegisterRenderReflection(registry);
	std::string errors;
	REQUIRE(reflect::FinalizeRegistry(registry, &errors));
	render::StatsRows rows;
	REQUIRE(render::BindStatsRows(rows, registry));
	REQUIRE(rows.m_Type != nullptr);
	size_t fieldRowCount = 0;

	for (const ui::InspectorRow& row : rows.m_Rows)
	{
		if (row.m_Widget != ui::InspectorWidget::GROUP_BEGIN &&
			row.m_Widget != ui::InspectorWidget::GROUP_END)
		{
			++fieldRowCount;
			CHECK((row.m_IsReadOnly || row.m_Widget == ui::InspectorWidget::READ_ONLY_TEXT));
		}
	}

	CHECK(fieldRowCount == rows.m_Type->m_FieldCount);

	ImGuiContext* context = ImGui::CreateContext();
	ImGuiIO& io = ImGui::GetIO();
	io.IniFilename = nullptr;
	io.DisplaySize = ImVec2(640.0f, 480.0f);
	unsigned char* pixels = nullptr;
	int width = 0;
	int height = 0;
	io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
	render::FrameStats stats;
	stats.m_InstancesTotal = 7;

	for (int frame = 0; frame < 3; ++frame)
	{
		ImGui::NewFrame();
		render::DrawStatsWindow("Renderer stats", nullptr, stats, nullptr, nullptr, &rows);
		ImGui::Render();
	}

	CHECK(ImGui::GetDrawData()->TotalVtxCount > 0);
	ImGui::DestroyContext(context);
}

TEST_CASE("PreviewPixelsUploadToAnSDLTexture")
{
	SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
	REQUIRE(SDL_Init(SDL_INIT_VIDEO));
	SDL_Window* window = SDL_CreateWindow("test", 64, 64, 0);
	SDL_Renderer* renderer = window ? SDL_CreateRenderer(window, "software") : nullptr;
	REQUIRE(renderer != nullptr);
	std::vector<u8> rgba(4 * 4 * 4, 200);
	SDL_Texture* texture = nullptr;
	CHECK(render::UploadRGBAToSDLTexture(renderer, texture, rgba.data(), 4, 4));
	REQUIRE(texture != nullptr);
	float width = 0.0f;
	float height = 0.0f;
	SDL_GetTextureSize(texture, &width, &height);
	CHECK((width == 4.0f && height == 4.0f));
	rgba.assign(8 * 2 * 4, 10);
	// a new size recreates the texture
	CHECK(render::UploadRGBAToSDLTexture(renderer, texture, rgba.data(), 8, 2));

	SDL_GetTextureSize(texture, &width, &height);
	CHECK((width == 8.0f && height == 2.0f));
	SDL_DestroyTexture(texture);
	SDL_DestroyRenderer(renderer);
	SDL_DestroyWindow(window);
	SDL_Quit();
}

// The editor's frame order: ImGui records the last frame's texture (DrawWorkspace), then the panel update resizes the picture,
// then ImGui renders. The replaced texture must still be a live texture at that render, and go at the next update.
TEST_CASE("AResizedTextureOutlivesTheFrameThatRecordedIt")
{
	SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
	REQUIRE(SDL_Init(SDL_INIT_VIDEO));
	SDL_Window* window = SDL_CreateWindow("test", 64, 64, 0);
	SDL_Renderer* renderer = window ? SDL_CreateRenderer(window, "software") : nullptr;
	REQUIRE(renderer != nullptr);
	std::vector<u8> rgba(4 * 4 * 4, 200);
	SDL_Texture* texture = nullptr;
	SDL_Texture* retired = nullptr;
	REQUIRE(render::UploadRGBAToSDLTextureDeferringOld(renderer, texture, retired, rgba.data(), 4, 4));
	CHECK(retired == nullptr);

	// frame 2: recorded with the frame-1 texture, then the panel resizes, then the draw data renders
	SDL_Texture* recorded = texture;
	render::ReleaseRetiredSDLTexture(retired);
	rgba.assign(8 * 2 * 4, 10);
	REQUIRE(render::UploadRGBAToSDLTextureDeferringOld(renderer, texture, retired, rgba.data(), 8, 2));
	CHECK(texture != recorded);
	CHECK(retired == recorded);
	float width = 0.0f;
	float height = 0.0f;
	CHECK(SDL_GetTextureSize(recorded, &width, &height));
	CHECK((width == 4.0f && height == 4.0f));
	CHECK(SDL_RenderTexture(renderer, recorded, nullptr, nullptr));

	// frame 3: recorded with the new texture; the update releases the old one
	render::ReleaseRetiredSDLTexture(retired);
	CHECK(retired == nullptr);
	CHECK(SDL_RenderTexture(renderer, texture, nullptr, nullptr));

	// a texture kept at its size is updated in place, nothing retired
	SDL_Texture* kept = texture;
	REQUIRE(render::UploadRGBAToSDLTextureDeferringOld(renderer, texture, retired, rgba.data(), 8, 2));
	CHECK(texture == kept);
	CHECK(retired == nullptr);
	SDL_DestroyTexture(texture);
	SDL_DestroyRenderer(renderer);
	SDL_DestroyWindow(window);
	SDL_Quit();
}
