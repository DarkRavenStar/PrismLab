// apps/editor/main.cpp
// PrismLab editor host: SDL3 window, Dear ImGui docking, dark theme. `--smoke` renders 3 frames headless and exits.
#include <cstdio>
#include <cstring>

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include "imgui.h"
#include "imgui_impl_sdl3.h"
#include "imgui_impl_sdlrenderer3.h"
#include "kit/base/log.h"
#include "kit/profile/profile.h"
#include "prismlab/version.h"
#include "ui/theme.h"

namespace
{
constexpr int SMOKE_FRAME_COUNT = 3;
constexpr int WINDOW_WIDTH = 1280;
constexpr int WINDOW_HEIGHT = 720;

struct Options
{
    bool smoke = false;
    const char* tracePath = nullptr;
};

Options ParseOptions(int argc, char** argv)
{
    Options options;
    for (int i = 1; i < argc; ++i)
    {
        if (std::strcmp(argv[i], "--smoke") == 0)
        {
            options.smoke = true;
        }
        else if (std::strcmp(argv[i], "--trace") == 0 && i + 1 < argc)
        {
            options.tracePath = argv[++i];
        }
    }
    return options;
}

void DrawFrame(int frameIndex)
{
    KIT_PROFILE_ZONE("DrawFrame");
    ImGui::DockSpaceOverViewport(0, ImGui::GetMainViewport());
    ImGui::Begin("Welcome");
    ImGui::Text("PrismLab %s", prismlab::Version());
    ImGui::Text("frame %d", frameIndex);
    ImGui::TextDisabled("Node graph material workbench (scaffolding)");
    ImGui::End();
}
}  // namespace

int main(int argc, char** argv)
{
    const Options options = ParseOptions(argc, argv);
    if (options.smoke)
    {
        SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");  // no display needed
    }
    if (options.tracePath)
    {
        kit::ProfileBegin(options.tracePath);
    }
    if (!SDL_Init(SDL_INIT_VIDEO))
    {
        KIT_LOG_ERROR("SDL_Init failed: %s", SDL_GetError());
        return 1;
    }
    SDL_Window* window = SDL_CreateWindow("PrismLab", WINDOW_WIDTH, WINDOW_HEIGHT, SDL_WINDOW_RESIZABLE);
    SDL_Renderer* renderer = window ? SDL_CreateRenderer(window, options.smoke ? "software" : nullptr) : nullptr;
    if (!window || !renderer)
    {
        KIT_LOG_ERROR("window or renderer creation failed: %s", SDL_GetError());
        SDL_Quit();
        return 1;
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable | ImGuiConfigFlags_NavEnableKeyboard;
    if (options.smoke)
    {
        io.IniFilename = nullptr;  // headless runs must not write imgui.ini
    }
    prismlab::ui::ApplyTheme(ImGui::GetStyle());
    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer3_Init(renderer);

    int frames = 0;
    bool running = true;
    while (running)
    {
        KIT_PROFILE_ZONE("Frame");
        SDL_Event event;
        while (SDL_PollEvent(&event))
        {
            ImGui_ImplSDL3_ProcessEvent(&event);
            if (event.type == SDL_EVENT_QUIT)
            {
                running = false;
            }
        }
        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();
        DrawFrame(frames);
        ImGui::Render();
        const ImVec4 canvas = ImGui::GetStyle().Colors[ImGuiCol_DockingEmptyBg];
        SDL_SetRenderDrawColorFloat(renderer, canvas.x, canvas.y, canvas.z, 1.0f);
        SDL_RenderClear(renderer);
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);
        SDL_RenderPresent(renderer);
        KIT_PROFILE_FRAME_MARK();
        ++frames;
        if (options.smoke && frames >= SMOKE_FRAME_COUNT)
        {
            running = false;
        }
    }

    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    if (options.tracePath)
    {
        kit::ProfileEnd();
    }
    if (options.smoke)
    {
        std::printf("smoke ok: %d frames, driver %s\n", frames, "dummy");
    }
    return 0;
}
