// source/render/tests/StatsPanelTests.cpp
// The ImGui stats panel runs headless (one frame with a dummy display, no backend, and draws something), and preview pixels
// reach an SDL_Texture of a software renderer on the dummy video driver.
#include <vector>

#include <SDL3/SDL.h>
#include <imgui.h>
#include <test/TestFramework.h>

#include <render/RenderReflection.h>
#if defined(PRISMLAB_HAS_REFLECT)
#include <reflect/Registry.h>
#endif

#include "ui/SdlTextureUpload.h"
#include "ui/StatsPanel.h"

using namespace render;

TEST_CASE(StatsPanelDrawsAFrame)
{
    ImGuiContext* context = ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = ImVec2(640.0f, 480.0f);
    unsigned char* pixels = nullptr;
    int width = 0;
    int height = 0;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);  // headless: build the atlas ourselves, no renderer backend
    FrameStats stats;
    stats.m_InstancesTotal = 1000;
    stats.m_InstancesVisible = 250;
    stats.m_DrawCalls = 5;
    stats.m_CpuMs = 0.1f;
    StatsHistory history;
    PushStats(history, stats);
    Capabilities capabilities;
    for (int frame = 0; frame < 3; ++frame)  // a new window draws nothing on its first frame (it sizes itself first)
    {
        ImGui::NewFrame();
        DrawStatsWindow("Renderer stats", nullptr, stats, &capabilities, &history);
        ImGui::Render();
    }
    TEST_CHECK(ImGui::GetDrawData()->TotalVtxCount > 0);
    TEST_CHECK(history.m_Next == 1 && history.m_CpuMs[0] == 0.1f);
    ImGui::DestroyContext(context);
}

#if defined(PRISMLAB_HAS_REFLECT)
// The panel lists FrameStats from the registry: one read-only row per field, nothing hand-written, and it draws.
TEST_CASE(StatsPanelListsFrameStatsFromTheRegistry)
{
    reflect::Registry registry = reflect::MakeRegistry();
    TEST_REQUIRE(RegisterRenderReflection(registry));
    std::string errors;
    TEST_REQUIRE(reflect::FinalizeRegistry(registry, &errors));
    StatsRows rows;
    TEST_REQUIRE(BindStatsRows(rows, registry));
    TEST_REQUIRE(rows.m_Type != nullptr);
    size_t fieldRowCount = 0;
    for (const ui::InspectorRow& row : rows.m_Rows)
    {
        if (row.m_Widget != ui::InspectorWidget::GROUP_BEGIN && row.m_Widget != ui::InspectorWidget::GROUP_END)
        {
            ++fieldRowCount;
            TEST_CHECK(row.m_IsReadOnly || row.m_Widget == ui::InspectorWidget::READ_ONLY_TEXT);
        }
    }
    TEST_CHECK(fieldRowCount == rows.m_Type->m_FieldCount);

    ImGuiContext* context = ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = ImVec2(640.0f, 480.0f);
    unsigned char* pixels = nullptr;
    int width = 0;
    int height = 0;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
    FrameStats stats;
    stats.m_InstancesTotal = 7;
    for (int frame = 0; frame < 3; ++frame)
    {
        ImGui::NewFrame();
        DrawStatsWindow("Renderer stats", nullptr, stats, nullptr, nullptr, &rows);
        ImGui::Render();
    }
    TEST_CHECK(ImGui::GetDrawData()->TotalVtxCount > 0);
    ImGui::DestroyContext(context);
}
#endif

TEST_CASE(PreviewPixelsUploadToAnSdlTexture)
{
    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
    TEST_REQUIRE(SDL_Init(SDL_INIT_VIDEO));
    SDL_Window* window = SDL_CreateWindow("test", 64, 64, 0);
    SDL_Renderer* renderer = window ? SDL_CreateRenderer(window, "software") : nullptr;
    TEST_REQUIRE(renderer != nullptr);
    std::vector<u8> rgba(4 * 4 * 4, 200);
    SDL_Texture* texture = nullptr;
    TEST_CHECK(UploadRgbaToSdlTexture(renderer, texture, rgba.data(), 4, 4));
    TEST_REQUIRE(texture != nullptr);
    float width = 0.0f;
    float height = 0.0f;
    SDL_GetTextureSize(texture, &width, &height);
    TEST_CHECK(width == 4.0f && height == 4.0f);
    rgba.assign(8 * 2 * 4, 10);
    TEST_CHECK(UploadRgbaToSdlTexture(renderer, texture, rgba.data(), 8, 2));  // a new size recreates the texture
    SDL_GetTextureSize(texture, &width, &height);
    TEST_CHECK(width == 8.0f && height == 2.0f);
    SDL_DestroyTexture(texture);
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
}
