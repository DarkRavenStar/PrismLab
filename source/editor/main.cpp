// source/editor/main.cpp
// PrismLab editor host: SDL3 window, Dear ImGui docking, the editor workspace (editor/workspace.h).
// `--smoke` renders 3 frames headless and exits. `--screenshot out.png --after N` renders N frames headless (dummy video
// driver, software renderer: no window, no input) and writes the last one as a PNG. `--scene` picks a demo scene.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <app/version.h>
#include <core/Log.h>
#include <editor/capture.h>
#include <editor/model_viewer_gpu.h>
#include <editor/selftest.h>
#include <editor/stress_gpu.h>
#include <editor/theme.h>
#include <editor/touch.h>
#include <editor/workspace.h>
#include <profile/Profile.h>
#include <render/editor_preview.h>
#include <ui/Theme.h>

#include "imgui.h"
#include "imgui_impl_sdl3.h"
#include "imgui_impl_sdlrenderer3.h"

namespace
{
constexpr int SMOKE_FRAME_COUNT = 3;
constexpr int WINDOW_WIDTH = 1280;
constexpr int WINDOW_HEIGHT = 720;
constexpr int SHOT_WIDTH = 1920;
constexpr int SHOT_HEIGHT = 1080;
constexpr int SHOT_DEFAULT_AFTER = 8;
constexpr f32 PREVIEW_YAW_PER_PIXEL = 0.01f;  // radians of turn per pixel of drag in the Viewport panel
constexpr int FRAME_GRAPH_REFRESH_FRAMES = 30;  // how often the live frame graph is compared with the shown one
constexpr int TIMING_WARMUP_FRAMES = 4;  // font bakes and the dock layout make the first frames slow

struct FormatOptions
{
    bool smoke = false;
    const char* tracePath = nullptr;
    const char* screenshotPath = nullptr;
    int afterFrames = SHOT_DEFAULT_AFTER;
    int width = 0;
    int height = 0;
    bool reportTiming = false;
    bool selftest = false;
    bool sceneGiven = false;
    const char* demo = "";
    editor::WorkspaceOptions workspace;
};

FormatOptions ParseOptions(int argc, char** argv)
{
    FormatOptions options;
    for (int i = 1; i < argc; ++i)
    {
        const bool hasValue = i + 1 < argc;
        if (std::strcmp(argv[i], "--smoke") == 0)
        {
            options.smoke = true;
        }
        else if (std::strcmp(argv[i], "--trace") == 0 && hasValue)
        {
            options.tracePath = argv[++i];
        }
        else if (std::strcmp(argv[i], "--screenshot") == 0 && hasValue)
        {
            options.screenshotPath = argv[++i];
        }
        else if (std::strcmp(argv[i], "--after") == 0 && hasValue)
        {
            options.afterFrames = std::max(std::atoi(argv[++i]), 1);
        }
        else if (std::strcmp(argv[i], "--size") == 0 && hasValue)
        {
            std::sscanf(argv[++i], "%dx%d", &options.width, &options.height);
        }
        else if (std::strcmp(argv[i], "--scene") == 0 && hasValue)
        {
            options.workspace.m_Scene = argv[++i];
            options.sceneGiven = true;
        }
        else if (std::strcmp(argv[i], "--select") == 0 && hasValue)
        {
            options.workspace.m_Select = argv[++i];
        }
        else if (std::strcmp(argv[i], "--open") == 0 && hasValue)
        {
            options.workspace.m_Open = argv[++i];
        }
        else if (std::strcmp(argv[i], "--zoom") == 0 && hasValue)
        {
            options.workspace.m_HaveZoom = true;
            options.workspace.m_Zoom = static_cast<f32>(std::atof(argv[++i]));
        }
        else if (std::strcmp(argv[i], "--focus") == 0 && hasValue)
        {
            options.workspace.m_Focus = std::atoi(argv[++i]);
        }
        else if (std::strcmp(argv[i], "--reset-layout") == 0)
        {
            options.workspace.m_ResetLayout = true;
        }
        else if (std::strcmp(argv[i], "--demo") == 0 && hasValue)
        {
            options.demo = argv[++i];
        }
        else if (std::strcmp(argv[i], "--selftest") == 0)
        {
            options.selftest = true;
        }
        else if (std::strcmp(argv[i], "--report-timing") == 0)
        {
            options.reportTiming = true;
        }
    }
    return options;
}

// Bundled fonts (thirdparty/fonts, copied next to the executable or into the APK assets), read with SDL_LoadFile.
struct BundledFonts
{
    void* m_Ui = nullptr;
    size_t m_UiSize = 0;
    void* m_Bold = nullptr;
    size_t m_BoldSize = 0;
    void* m_Mono = nullptr;
    size_t m_MonoSize = 0;
};

void* LoadFontFile(const char* name, size_t& size)
{
    char path[512];
    const char* base = SDL_GetBasePath();
    std::snprintf(path, sizeof(path), "%sfonts/%s", base ? base : "", name);
    void* data = SDL_LoadFile(path, &size);
    if (!data)
    {
        CORE_LOG_WARNING("bundled font %s not found (%s), using the fallback", path, SDL_GetError());
    }
    return data;
}

// Two-finger gestures: SDL's pinch event zooms (wheel notches) and the finger centre pans (middle button held), see editor/touch.h.
// One finger stays with SDL's touch-to-mouse mapping (left button). While a gesture runs, SDL's synthesized mouse
// events are dropped so they do not fight the gesture. Returns true when the event was consumed.
bool HandleTouch(editor::TouchState& touch, const SDL_Event& event, ImGuiIO& io)
{
    editor::TouchPhase phase = editor::TouchPhase::MOVE;
    switch (event.type)
    {
        case SDL_EVENT_FINGER_DOWN:
            phase = editor::TouchPhase::DOWN;
            break;
        case SDL_EVENT_FINGER_MOTION:
            phase = editor::TouchPhase::MOVE;
            break;
        case SDL_EVENT_FINGER_UP:
        case SDL_EVENT_FINGER_CANCELED:
            phase = editor::TouchPhase::UP;
            break;
        case SDL_EVENT_PINCH_UPDATE:
            if (touch.m_Gesture)
            {
                io.AddMouseWheelEvent(0.0f, editor::PinchNotches(event.pinch.scale));
            }
            return false;
        case SDL_EVENT_MOUSE_MOTION:
            return touch.m_Gesture && event.motion.which == SDL_TOUCH_MOUSEID;
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
        case SDL_EVENT_MOUSE_BUTTON_UP:
            return touch.m_Gesture && event.button.which == SDL_TOUCH_MOUSEID;
        default:
            return false;
    }
    const editor::TouchResult result = editor::TouchUpdate
    (
        touch,
        static_cast<u64>(event.tfinger.fingerID),
        phase,
        event.tfinger.x * io.DisplaySize.x,
        event.tfinger.y * io.DisplaySize.y
    );
    if (result.m_GestureStarted)
    {
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);  // drop the first finger's left drag
        io.AddMousePosEvent(result.m_CenterX, result.m_CenterY);
        io.AddMouseButtonEvent(ImGuiMouseButton_Middle, true);
    }
    else if (result.m_GestureActive)
    {
        io.AddMousePosEvent(result.m_CenterX, result.m_CenterY);
    }
    else if (result.m_GestureEnded)
    {
        io.AddMouseButtonEvent(ImGuiMouseButton_Middle, false);
    }
    return false;  // finger events themselves are harmless to ImGui; SDL's mouse mapping continues for one finger
}

float Percentile(std::vector<float> values, float p)
{
    if (values.empty())
    {
        return 0.0f;
    }
    std::sort(values.begin(), values.end());
    const std::size_t index = static_cast<std::size_t>(p * static_cast<float>(values.size() - 1) + 0.5f);
    return values[index];
}
}  // namespace

int main(int argc, char** argv)
{
    FormatOptions options = ParseOptions(argc, argv);
    if (options.selftest && !options.sceneGiven)
    {
        options.workspace.m_Scene = "material";  // the scripted checks address the nodes of the material scene by index
    }
    const bool headless = options.smoke || options.selftest || options.screenshotPath != nullptr;
    if (headless)
    {
        SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");  // no display needed
    }
    if (options.tracePath)
    {
        profile::BeginCapture(options.tracePath);
    }
    if (!SDL_Init(SDL_INIT_VIDEO))
    {
        CORE_LOG_ERROR("SDL_Init failed: %s", SDL_GetError());
        return 1;
    }
    const int width = options.width > 0 ? options.width : (options.screenshotPath ? SHOT_WIDTH : WINDOW_WIDTH);
    const int height = options.height > 0 ? options.height : (options.screenshotPath ? SHOT_HEIGHT : WINDOW_HEIGHT);
    SDL_Window* window = SDL_CreateWindow("PrismLab", width, height, SDL_WINDOW_RESIZABLE);
    SDL_Renderer* renderer = window ? SDL_CreateRenderer(window, headless ? "software" : nullptr) : nullptr;
    if (!window || !renderer)
    {
        CORE_LOG_ERROR("window or renderer creation failed: %s", SDL_GetError());
        SDL_Quit();
        return 1;
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable | ImGuiConfigFlags_NavEnableKeyboard;
    if (headless)
    {
        io.IniFilename = nullptr;  // headless runs must not write imgui.ini
    }
#ifdef __ANDROID__
    io.IniFilename = nullptr;  // the working directory of an Android app is read-only
#endif
    editor::ApplyTheme(ImGui::GetStyle());
    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer3_Init(renderer);
    BundledFonts fonts;
    fonts.m_Ui = LoadFontFile("NotoSans-Regular.ttf", fonts.m_UiSize);
    fonts.m_Bold = LoadFontFile("NotoSans-Bold.ttf", fonts.m_BoldSize);
    fonts.m_Mono = LoadFontFile("CascadiaCode.ttf", fonts.m_MonoSize);
    ui::FontSources sources;
    sources.m_RegularData = fonts.m_Ui;
    sources.m_RegularSize = static_cast<i32>(fonts.m_UiSize);
    sources.m_BoldData = fonts.m_Bold;
    sources.m_BoldSize = static_cast<i32>(fonts.m_BoldSize);
    sources.m_MonospaceData = fonts.m_Mono;
    sources.m_MonospaceSize = static_cast<i32>(fonts.m_MonoSize);
    ui::LoadFonts(sources);

    static editor::Workspace workspace;  // large (text buffers): not on the stack
    editor::InitWorkspace(workspace, options.workspace);

    editor::SelfTest selftest;
    int frames = 0;
    int target = options.screenshotPath ? options.afterFrames : (options.smoke ? SMOKE_FRAME_COUNT : 0);
    bool running = true;
    std::vector<float> canvasMillis;
    std::vector<float> frameMillis;
    u32 visibleNodes = 0;
    u64 previousMicros = profile::CurrentTimeMicroseconds();
    f32 smoothedFps = 60.0f;
    editor::TouchState touch;
    static render::EditorPreview editorPreview;  // creates its GPU device on first use
    static editor::StressGpu stressGpu;  // the stress scene's 3D picture, same idea
    static editor::ModelViewerGpu modelViewerGpu;  // the Model Viewer panel's picture
    f32 previewYaw = 0.0f;
    std::string lastFrameGraphText;
    ui::View loggedView = workspace.m_Canvas.m_View;
    while (running)
    {
        PROFILE_ZONE("Frame");
        SDL_Event event;
        while (SDL_PollEvent(&event))
        {
            if (HandleTouch(touch, event, io))
            {
                continue;  // consumed by a two-finger gesture
            }
            ImGui_ImplSDL3_ProcessEvent(&event);
            if (event.type == SDL_EVENT_QUIT)
            {
                running = false;
            }
        }
        const u64 startMicros = profile::CurrentTimeMicroseconds();
        const f32 dt = static_cast<f32>(startMicros - previousMicros) * 1.0e-6f;
        previousMicros = startMicros;
        if (dt > 0.0f)
        {
            smoothedFps += (1.0f / dt - smoothedFps) * 0.1f;
        }
        if (options.selftest)
        {
            editor::SelfTestBeforeFrame(selftest, workspace);
        }
        else if (options.demo[0] != '\0')
        {
            editor::DemoBeforeFrame(options.demo, frames, workspace);
        }
        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();
        editor::DrawWorkspace(workspace, smoothedFps);
        if (!options.smoke)
        {
            // The renderer's live picture of the material (source/render/editor_preview.h): a new HLSL version recompiles in the
            // background, value edits rewrite the parameter block, no GPU or DXC keeps the CPU placeholder in the panel.
            editor::ViewportSlot& slot = editor::GetViewport(workspace);
            editor::ModelViewerPanel& modelViewer = workspace.m_ModelViewer;
            if (modelViewer.m_WantPicture)
            {
                SDL_Texture* modelPicture =
                    editor::UpdateModelViewerGpu(modelViewerGpu, renderer, modelViewer, workspace.m_Doc->Material());
                modelViewer.m_Texture = static_cast<u64>(reinterpret_cast<std::uintptr_t>(modelPicture));
                modelViewer.m_RendererAvailable = modelViewerGpu.m_Ready;
                modelViewer.m_TextureWidth = modelPicture ? editor::MODEL_VIEWER_PICTURE_SIZE : 0;
                modelViewer.m_TextureHeight = modelViewer.m_TextureWidth;
            }
            editor::StressPanel& stress = workspace.m_Stress;
            if (stress.m_WantPicture)
            {
                // The renderer's 3D picture of the stress scene (stress_gpu.h), shown in the panel and/or the Viewport.
                SDL_Texture* picture = editor::UpdateStressGpu(stressGpu, renderer, stress);
                stress.m_Texture = static_cast<u64>(reinterpret_cast<std::uintptr_t>(picture));
                stress.m_TextureWidth = picture ? editor::STRESS_PICTURE_WIDTH : 0;
                stress.m_TextureHeight = picture ? editor::STRESS_PICTURE_HEIGHT : 0;
            }
            const bool stressInViewport = stress.m_ToViewport && stress.m_Texture != 0;
            if (stressInViewport)
            {
                slot.m_Texture = stress.m_Texture;
                slot.m_Width = stress.m_TextureWidth;
                slot.m_Height = stress.m_TextureHeight;
                std::memcpy(slot.m_OverlayText, stress.m_OverlayText, sizeof(slot.m_OverlayText));
            }
            else if (const editor::MaterialResult* m = workspace.m_Doc->Material(); m != nullptr && m->m_Version != 0)
            {
                slot.m_OverlayText[0] = '\0';
                if (slot.m_Input.m_Down[0])
                {
                    previewYaw += slot.m_Input.m_Delta.x * PREVIEW_YAW_PER_PIXEL;  // drag the preview to turn the shape
                }
                render::EditorPreviewInput input;
                input.m_Version = m->m_Version;
                input.m_Hlsl = &m->m_Hlsl;
                input.m_Params = &m->m_Params;
                input.m_Yaw = previewYaw;
                SDL_Texture* texture = render::UpdateEditorPreview(editorPreview, renderer, input);
                slot.m_Texture = static_cast<u64>(reinterpret_cast<std::uintptr_t>(texture));
                slot.m_Width = texture ? render::EDITOR_PREVIEW_SIZE : 0;
                slot.m_Height = slot.m_Width;
                if (editorPreview.m_Ready && frames % FRAME_GRAPH_REFRESH_FRAMES == 0)
                {
                    // the renderer's own plan of its last frame replaces the demo graph in the Frame Graph panel
                    const render::FgDebugView live =
                        render::FgBuildDebugView(editorPreview.m_Preview.m_Renderer.m_Graph);
                    if (!live.m_Passes.empty() &&
                        render::FgDescribe(editorPreview.m_Preview.m_Renderer.m_Graph) != lastFrameGraphText)
                    {
                        lastFrameGraphText = render::FgDescribe(editorPreview.m_Preview.m_Renderer.m_Graph);
                        editor::SetFrameGraph(workspace.m_FrameGraph, live, true);
                    }
                }
            }
        }
        if (options.selftest)
        {
            editor::SelfTestAfterFrame(selftest, workspace);
        }
        ImGui::Render();
        const f32 cpuMillis = static_cast<f32>(profile::CurrentTimeMicroseconds() - startMicros) * 0.001f;
        const ImVec4 canvas = ImGui::GetStyle().Colors[ImGuiCol_DockingEmptyBg];
        SDL_SetRenderDrawColorFloat(renderer, canvas.x, canvas.y, canvas.z, 1.0f);
        SDL_RenderClear(renderer);
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);
        ++frames;
        {
            // Log view changes (touch pan and pinch included) so a headless device run can prove them from logcat.
            const ui::View& view = workspace.m_Canvas.m_View;
            if (std::fabs(view.m_Zoom - loggedView.m_Zoom) > 0.005f ||
                std::fabs(view.m_Pan.x - loggedView.m_Pan.x) > 1.0f ||
                std::fabs(view.m_Pan.y - loggedView.m_Pan.y) > 1.0f)
            {
                CORE_LOG_INFO
                (
                    "canvas view: zoom %.3f pan %.1f %.1f",
                    static_cast<double>(view.m_Zoom),
                    static_cast<double>(view.m_Pan.x),
                    static_cast<double>(view.m_Pan.y)
                );
                loggedView = view;
            }
        }
        if (frames > TIMING_WARMUP_FRAMES)
        {
            canvasMillis.push_back(workspace.m_Canvas.m_Stats.m_CpuMilliseconds);
            frameMillis.push_back(cpuMillis);
            visibleNodes = workspace.m_Canvas.m_Stats.m_VisibleNodeCount;
        }
        if (options.screenshotPath && frames == target)
        {
            if (editor::SaveScreenshot(renderer, options.screenshotPath))
            {
                std::printf
                (
                    "screenshot written: %s (frame %d, %dx%d)\n",
                    options.screenshotPath,
                    frames,
                    width,
                    height
                );
            }
            else
            {
                std::printf("screenshot FAILED: %s\n", options.screenshotPath);
            }
        }
        SDL_RenderPresent(renderer);
        PROFILE_FRAME();
        if (frames == SMOKE_FRAME_COUNT)
        {
            CORE_LOG_INFO
            (
                "rendered %d frames: video driver %s, renderer %s",
                frames,
                SDL_GetCurrentVideoDriver(),
                SDL_GetRendererName(renderer)
            );
        }
        if (workspace.m_QuitRequested || (target > 0 && frames >= target) || (options.selftest && selftest.m_Done))
        {
            running = false;
        }
    }

    if (options.reportTiming)
    {
        std::printf
        (
            "timing scene=%s zoom=%.2f frames=%zu visible_nodes=%u\n",
            options.workspace.m_Scene,
            static_cast<double>(workspace.m_Canvas.m_View.m_Zoom),
            canvasMillis.size(),
            visibleNodes
        );
        std::printf
        (
            "  canvas cpu ms: median %.3f  p95 %.3f  max %.3f\n",
            static_cast<double>(Percentile(canvasMillis, 0.5f)),
            static_cast<double>(Percentile(canvasMillis, 0.95f)),
            static_cast<double>(Percentile(canvasMillis, 1.0f))
        );
        std::printf
        (
            "  whole ImGui frame cpu ms (no SDL render): median %.3f  p95 %.3f\n",
            static_cast<double>(Percentile(frameMillis, 0.5f)),
            static_cast<double>(Percentile(frameMillis, 0.95f))
        );
    }
    editor::DestroyModelViewerGpu(modelViewerGpu);
    editor::DestroyStressGpu(stressGpu);
    editor::DestroyStressPanel(workspace.m_Stress);
    render::DestroyEditorPreview(editorPreview);
    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    if (options.tracePath)
    {
        profile::EndCapture();
    }
    if (options.selftest)
    {
        return selftest.m_Done && selftest.m_Failed == 0 ? 0 : 1;
    }
    if (options.smoke)
    {
        std::printf("smoke ok: %d frames, driver %s, scene %s\n", frames, "dummy", options.workspace.m_Scene);
    }
    return 0;
}
