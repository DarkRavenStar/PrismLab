// source/editor/main.cpp
// PrismLab editor host: SDL3 window, Dear ImGui docking, the editor workspace (editor/Workspace.h).
// `--smoke` renders 3 frames headless and exits. `--screenshot out.png --after N` renders N frames headless (dummy video
// driver, software renderer: no window, no input) and writes the last one as a PNG. `--scene` picks a demo scene.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <app/Version.h>
#include <core/Log.h>
#include <editor/MaterialXFile.h>
#include <editor/ModelViewerGpu.h>
#include <editor/MsdfTextHost.h>
#include <editor/Screenshot.h>
#include <editor/SelfTest.h>
#include <editor/StressGpu.h>
#include <editor/Theme.h>
#include <editor/TouchGestures.h>
#include <editor/Workspace.h>
#include <jobs/JobSystem.h>
#include <platform/Assets.h>
#include <platform/PlatformContext.h>
#include <profile/Profile.h>
#include <render/EditorPreview.h>
#include <ui/Theme.h>

#include "imgui.h"
#include "imgui_impl_sdl3.h"
#include "imgui_impl_sdlrenderer3.h"

namespace
{
constexpr int SMOKE_FRAME_COUNT = 3;
constexpr int WINDOW_WIDTH = 1280;
constexpr int WINDOW_HEIGHT = 720;
constexpr int SCREENSHOT_WIDTH = 1920;
constexpr int SCREENSHOT_HEIGHT = 1080;
constexpr int SCREENSHOT_DEFAULT_AFTER_FRAMES = 8;
constexpr f32 PREVIEW_YAW_PER_PIXEL = 0.01f;  // radians of turn per pixel of drag in the Viewport panel
constexpr int FRAME_GRAPH_REFRESH_FRAMES = 30;  // how often the live frame graph is compared with the shown one
constexpr int EXIT_SKIPPED = 77;  // CTest SKIP_RETURN_CODE
constexpr u32 MSDF_ATLAS_WORKERS = 3;  // job system workers for the start-up atlas build
constexpr int TIMING_WARMUP_FRAMES = 4;  // font bakes and the dock layout make the first frames slow

struct FormatOptions
{
    bool m_IsSmokeRun = false;
    const char* m_TracePath = nullptr;
    const char* m_ScreenshotPath = nullptr;
    int m_ScreenshotAfterFrames = SCREENSHOT_DEFAULT_AFTER_FRAMES;
    int m_Width = 0;
    int m_Height = 0;
    bool m_ShouldReportTiming = false;
    bool m_IsSelfTest = false;
    bool m_HasScene = false;
    const char* m_DemoName = "";
    const char* m_RendererName =
        nullptr;  // --renderer: an SDL renderer driver name; "gpu" turns on the crisp MSDF canvas text
    editor::WorkspaceOptions m_Workspace;
};

FormatOptions ParseOptions(int argc, char** argv)
{
    FormatOptions options;
    for (int i = 1; i < argc; ++i)
    {
        const bool hasValue = i + 1 < argc;
        if (std::strcmp(argv[i], "--smoke") == 0)
        {
            options.m_IsSmokeRun = true;
        }
        else if (std::strcmp(argv[i], "--trace") == 0 && hasValue)
        {
            options.m_TracePath = argv[++i];
        }
        else if (std::strcmp(argv[i], "--screenshot") == 0 && hasValue)
        {
            options.m_ScreenshotPath = argv[++i];
        }
        else if (std::strcmp(argv[i], "--after") == 0 && hasValue)
        {
            options.m_ScreenshotAfterFrames = std::max(std::atoi(argv[++i]), 1);
        }
        else if (std::strcmp(argv[i], "--size") == 0 && hasValue)
        {
            std::sscanf(argv[++i], "%dx%d", &options.m_Width, &options.m_Height);
        }
        else if (std::strcmp(argv[i], "--renderer") == 0 && hasValue)
        {
            options.m_RendererName = argv[++i];
        }
        else if (std::strcmp(argv[i], "--scene") == 0 && hasValue)
        {
            options.m_Workspace.m_Scene = argv[++i];
            options.m_HasScene = true;
        }
        else if (std::strcmp(argv[i], "--select") == 0 && hasValue)
        {
            options.m_Workspace.m_SelectNodes = argv[++i];
        }
        else if (std::strcmp(argv[i], "--open") == 0 && hasValue)
        {
            options.m_Workspace.m_OpenPanel = argv[++i];
        }
        else if (std::strcmp(argv[i], "--zoom") == 0 && hasValue)
        {
            options.m_Workspace.m_HasZoom = true;
            options.m_Workspace.m_Zoom = static_cast<f32>(std::atof(argv[++i]));
        }
        else if (std::strcmp(argv[i], "--focus") == 0 && hasValue)
        {
            options.m_Workspace.m_FocusNode = std::atoi(argv[++i]);
        }
        else if (std::strcmp(argv[i], "--reset-layout") == 0)
        {
            options.m_Workspace.m_ShouldResetLayout = true;
        }
        else if (std::strcmp(argv[i], "--demo") == 0 && hasValue)
        {
            options.m_DemoName = argv[++i];
        }
        else if (std::strcmp(argv[i], "--selftest") == 0)
        {
            options.m_IsSelfTest = true;
        }
        else if (std::strcmp(argv[i], "--report-timing") == 0)
        {
            options.m_ShouldReportTiming = true;
        }
    }
    return options;
}

// Bundled fonts (thirdparty/fonts, copied next to the executable or into the APK assets). They are read through
// platform::ReadWholeAsset (plain files, AAssetManager or the HarmonyOS rawfile manager, whichever the context was given);
// when that cannot open the file (for example an Android build whose context has no asset manager yet) SDL_LoadFile is the fallback.
struct BundledFonts
{
    std::vector<u8> m_UiBytes;
    std::vector<u8> m_BoldBytes;
    std::vector<u8> m_MonoBytes;
    void* m_UiData = nullptr;
    size_t m_UiSize = 0;
    void* m_BoldData = nullptr;
    size_t m_BoldSize = 0;
    void* m_MonoData = nullptr;
    size_t m_MonoSize = 0;
};

// Fills `bytes` and returns its data pointer (null when the font is missing); `size` receives the byte count.
void* LoadFontFile(const platform::PlatformContext& platformContext, const char* name, std::vector<u8>& bytes, size_t& size)
{
    char assetPath[256];
    std::snprintf(assetPath, sizeof(assetPath), "fonts/%s", name);
    const platform::PlatformStatus status = platform::ReadWholeAsset(platformContext, assetPath, bytes);
    if (status != platform::PlatformStatus::OK)
    {
        char path[512];
        const char* base = SDL_GetBasePath();
        std::snprintf(path, sizeof(path), "%s%s", base ? base : "", assetPath);
        void* loaded = SDL_LoadFile(path, &size);
        if (!loaded)
        {
            CORE_LOG_WARNING(
                "bundled font %s not found (asset: %s, file: %s), using the fallback", assetPath,
                platform::GetPlatformStatusName(status), SDL_GetError()
            );
            size = 0;
            return nullptr;
        }
        bytes.assign(static_cast<const u8*>(loaded), static_cast<const u8*>(loaded) + size);
        SDL_free(loaded);
    }
    size = bytes.size();
    return bytes.data();
}

// Two-finger gestures: SDL's pinch event zooms (wheel notches) and the finger centre pans (middle button held), see editor/TouchGestures.h.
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
            if (touch.m_IsGestureActive)
            {
                io.AddMouseWheelEvent(0.0f, editor::PinchNotches(event.pinch.scale));
            }
            return false;
        case SDL_EVENT_MOUSE_MOTION:
            return touch.m_IsGestureActive && event.motion.which == SDL_TOUCH_MOUSEID;
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
        case SDL_EVENT_MOUSE_BUTTON_UP:
            return touch.m_IsGestureActive && event.button.which == SDL_TOUCH_MOUSEID;
        default:
            return false;
    }
    const editor::TouchResult result = editor::UpdateTouch
    (
        touch,
        static_cast<u64>(event.tfinger.fingerID),
        phase,
        event.tfinger.x * io.DisplaySize.x,
        event.tfinger.y * io.DisplaySize.y
    );
    if (result.m_HasGestureStarted)
    {
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);  // drop the first finger's left drag
        io.AddMousePosEvent(result.m_CenterX, result.m_CenterY);
        io.AddMouseButtonEvent(ImGuiMouseButton_Middle, true);
    }
    else if (result.m_IsGestureActive)
    {
        io.AddMousePosEvent(result.m_CenterX, result.m_CenterY);
    }
    else if (result.m_HasGestureEnded)
    {
        io.AddMouseButtonEvent(ImGuiMouseButton_Middle, false);
    }
    return false;  // finger events themselves are harmless to ImGui; SDL's mouse mapping continues for one finger
}

float Percentile(std::vector<float> values, float fraction)
{
    if (values.empty())
    {
        return 0.0f;
    }
    std::sort(values.begin(), values.end());
    const std::size_t index = static_cast<std::size_t>(fraction * static_cast<float>(values.size() - 1) + 0.5f);
    return values[index];
}
}  // namespace

int main(int argc, char** argv)
{
    FormatOptions options = ParseOptions(argc, argv);
    if (options.m_IsSelfTest && !options.m_HasScene)
    {
        options.m_Workspace.m_Scene =
            "material";  // the scripted checks address the nodes of the material scene by index
    }
    const bool isHeadless = options.m_IsSmokeRun || options.m_IsSelfTest || options.m_ScreenshotPath != nullptr;
    if (isHeadless && options.m_RendererName == nullptr)
    {
        SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");  // no display needed (an explicit --renderer needs a real window)
    }
    if (options.m_TracePath)
    {
        profile::BeginCapture(options.m_TracePath);
    }
    if (!SDL_Init(SDL_INIT_VIDEO))
    {
        CORE_LOG_ERROR("SDL_Init failed: %s", SDL_GetError());
        return 1;
    }
    const int width =
        options.m_Width > 0 ? options.m_Width : (options.m_ScreenshotPath ? SCREENSHOT_WIDTH : WINDOW_WIDTH);
    const int height =
        options.m_Height > 0 ? options.m_Height : (options.m_ScreenshotPath ? SCREENSHOT_HEIGHT : WINDOW_HEIGHT);
    SDL_Window* window = SDL_CreateWindow
    (
        "PrismLab",
        width,
        height,
        isHeadless ? SDL_WINDOW_HIDDEN : SDL_WINDOW_RESIZABLE
    );  // headless runs never show a window (an explicit --renderer needs a real video driver, hence hidden)
    SDL_Renderer* renderer =
        window ? SDL_CreateRenderer(
                     window,
                     options.m_RendererName ? options.m_RendererName : (isHeadless ? "software" : nullptr)
                 )
               : nullptr;
    if (!window || !renderer)
    {
        CORE_LOG_ERROR("window or renderer creation failed: %s", SDL_GetError());
        SDL_Quit();
        if (isHeadless && options.m_RendererName != nullptr)
        {
            return EXIT_SKIPPED;  // the requested renderer is not available here (CTest SKIP_RETURN_CODE)
        }
        return 1;
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable | ImGuiConfigFlags_NavEnableKeyboard;
    if (isHeadless)
    {
        io.IniFilename = nullptr;  // headless runs must not write imgui.ini
    }
#ifdef __ANDROID__
    io.IniFilename = nullptr;  // the working directory of an Android app is read-only
#endif
    editor::ApplyTheme(ImGui::GetStyle());
    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer3_Init(renderer);
    // The platform layer: bundled-data access now, thread roles, thermal state and tracing for the systems that need them.
    // Desktop reads assets next to the executable; the Android AAssetManager / HarmonyOS resource manager would be passed in
    // PlatformDesc::m_NativeAssetManager (until then those builds use the SDL_LoadFile fallback in LoadFontFile).
    platform::PlatformContext platformContext;
    platform::PlatformDesc platformDesc;
    const char* basePath = SDL_GetBasePath();
    platformDesc.m_AssetRootDirectory = basePath ? basePath : "";
    if (platform::CreatePlatformContext(platformDesc, platformContext) != platform::PlatformStatus::OK)
    {
        CORE_LOG_WARNING("platform context not created (asset root too long?): bundled data falls back to SDL_LoadFile");
    }
    BundledFonts fonts;
    fonts.m_UiData = LoadFontFile(platformContext, "NotoSans-Regular.ttf", fonts.m_UiBytes, fonts.m_UiSize);
    fonts.m_BoldData = LoadFontFile(platformContext, "NotoSans-Bold.ttf", fonts.m_BoldBytes, fonts.m_BoldSize);
    fonts.m_MonoData = LoadFontFile(platformContext, "CascadiaCode.ttf", fonts.m_MonoBytes, fonts.m_MonoSize);
    ui::FontSources sources;
    sources.m_RegularData = fonts.m_UiData;
    sources.m_RegularSize = static_cast<i32>(fonts.m_UiSize);
    sources.m_BoldData = fonts.m_BoldData;
    sources.m_BoldSize = static_cast<i32>(fonts.m_BoldSize);
    sources.m_MonospaceData = fonts.m_MonoData;
    sources.m_MonospaceSize = static_cast<i32>(fonts.m_MonoSize);
    ui::LoadFonts(sources);
    // Crisp canvas text at any zoom: only with SDL's GPU renderer (`--renderer gpu`); other renderers keep the bitmap glyphs.
    static editor::MsdfTextHost msdfText;
    {
        jobs::JobSystem atlasJobs(MSDF_ATLAS_WORKERS
        );  // builds the glyph atlases at start-up; gone before the first frame
        const editor::MsdfFontBytes msdfFonts[editor::MSDF_FONT_COUNT] = { { fonts.m_UiData, fonts.m_UiSize },
                                                                           { fonts.m_BoldData, fonts.m_BoldSize },
                                                                           { fonts.m_MonoData, fonts.m_MonoSize } };
        if (editor::InitMsdfTextHost(msdfText, renderer, msdfFonts, ui::TextStyle{}, &atlasJobs))
        {
            ui::SetMsdfText
            (
                editor::MsdfBackend(msdfText, 0),
                editor::MsdfBackend(msdfText, 1),
                editor::MsdfBackend(msdfText, 2)
            );
            CORE_LOG_INFO("canvas text: MSDF on the GPU renderer");
        }
    }

    static editor::Workspace workspace;  // large (text buffers): not on the stack
    editor::InitializeWorkspace(workspace, options.m_Workspace);

    editor::SelfTest selftest;
    int frameCount = 0;
    int targetFrameCount =
        options.m_ScreenshotPath ? options.m_ScreenshotAfterFrames : (options.m_IsSmokeRun ? SMOKE_FRAME_COUNT : 0);
    bool isRunning = true;
    std::vector<float> canvasMillis;
    std::vector<float> frameMillis;
    u32 visibleNodeCount = 0;
    u64 previousMicros = profile::CurrentTimeMicroseconds();
    f32 smoothedFramesPerSecond = 60.0f;
    editor::TouchState touch;
    // MaterialX file dialogs (File menu): SDL calls the callback when the user chooses or cancels, possibly on another thread.
    struct FileDialogResult
    {
        std::mutex m_Mutex;
        bool m_IsOpen = false;  // a dialog is showing
        bool m_IsReady = false;  // a path was chosen
        editor::FileRequest m_Request = editor::FileRequest::NONE;
        std::string m_Path;
    } fileDialog;
    auto onFileChosen = [](void* userdata, const char* const* fileList, int)
    {
        FileDialogResult& result = *static_cast<FileDialogResult*>(userdata);
        const std::lock_guard<std::mutex> lock(result.m_Mutex);
        result.m_IsOpen = false;
        if (fileList && fileList[0])  // null = error, empty list = cancelled
        {
            result.m_Path = fileList[0];
            result.m_IsReady = true;
        }
    };
    static render::EditorPreview editorPreview;  // creates its GPU device on first use
    static editor::StressGpu stressGpu;  // the stress scene's 3D picture, same idea
    static editor::ModelViewerGpu modelViewerGpu;  // the Model Viewer panel's picture
    f32 previewYaw = 0.0f;
    std::string lastFrameGraphText;
    ui::View loggedView = workspace.m_Canvas.m_View;
    while (isRunning)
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
                isRunning = false;
            }
        }
        const u64 startMicros = profile::CurrentTimeMicroseconds();
        const f32 deltaSeconds = static_cast<f32>(startMicros - previousMicros) * 1.0e-6f;
        previousMicros = startMicros;
        if (deltaSeconds > 0.0f)
        {
            smoothedFramesPerSecond += (1.0f / deltaSeconds - smoothedFramesPerSecond) * 0.1f;
        }
        if (options.m_IsSelfTest)
        {
            editor::SelfTestBeforeFrame(selftest, workspace);
        }
        else if (options.m_DemoName[0] != '\0')
        {
            editor::DemoBeforeFrame(options.m_DemoName, frameCount, workspace);
        }
        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();
        editor::DrawWorkspace(workspace, smoothedFramesPerSecond);
        if (workspace.m_FileRequest != editor::FileRequest::NONE)
        {
            const std::lock_guard<std::mutex> lock(fileDialog.m_Mutex);
            if (!fileDialog.m_IsOpen)
            {
                static const SDL_DialogFileFilter MATERIALX_FILTERS[] = { { "MaterialX (*.mtlx)", "mtlx" } };
                fileDialog.m_IsOpen = true;
                fileDialog.m_Request = workspace.m_FileRequest;
                if (workspace.m_FileRequest == editor::FileRequest::IMPORT_MATERIALX)
                {
                    SDL_ShowOpenFileDialog(onFileChosen, &fileDialog, window, MATERIALX_FILTERS, 1, nullptr, false);
                }
                else
                {
                    SDL_ShowSaveFileDialog(onFileChosen, &fileDialog, window, MATERIALX_FILTERS, 1, "material.mtlx");
                }
            }
            workspace.m_FileRequest = editor::FileRequest::NONE;
        }
        {
            std::string chosenPath;
            editor::FileRequest chosenRequest = editor::FileRequest::NONE;
            {
                const std::lock_guard<std::mutex> lock(fileDialog.m_Mutex);
                if (fileDialog.m_IsReady)
                {
                    chosenPath = fileDialog.m_Path;
                    chosenRequest = fileDialog.m_Request;
                    fileDialog.m_IsReady = false;
                }
            }
            if (chosenRequest == editor::FileRequest::IMPORT_MATERIALX)
            {
                editor::ImportMaterialXFile(workspace, chosenPath.c_str());
            }
            else if (chosenRequest == editor::FileRequest::EXPORT_MATERIALX)
            {
                editor::ExportMaterialXFile(workspace, chosenPath.c_str());
            }
        }
        if (!options.m_IsSmokeRun)
        {
            // The renderer's live picture of the material (source/render/EditorPreview.h): a new HLSL version recompiles in the
            // background, value edits rewrite the parameter block, no GPU or DXC keeps the CPU placeholder in the panel.
            editor::ViewportSlot& slot = editor::GetViewport(workspace);
            editor::ModelViewerPanel& modelViewer = workspace.m_ModelViewerPanel;
            if (modelViewer.m_WantsPicture)
            {
                SDL_Texture* modelPicture = editor::UpdateModelViewerGpu
                (
                    modelViewerGpu,
                    renderer,
                    modelViewer,
                    workspace.m_Document->Material(),
                    &workspace.m_OutlinerPanel
                );
                modelViewer.m_Texture = static_cast<u64>(reinterpret_cast<std::uintptr_t>(modelPicture));
                modelViewer.m_IsRendererAvailable = modelViewerGpu.m_IsReady;
                modelViewer.m_TextureWidth = modelPicture ? editor::MODEL_VIEWER_PICTURE_SIZE : 0;
                modelViewer.m_TextureHeight = modelViewer.m_TextureWidth;
            }
            editor::StressPanel& stress = workspace.m_StressPanel;
            if (stress.m_WantsPicture)
            {
                // The renderer's 3D picture of the stress scene (StressGpu.h), shown in the panel and/or the Viewport.
                SDL_Texture* picture = editor::UpdateStressGpu(stressGpu, renderer, stress);
                stress.m_TextureId = static_cast<u64>(reinterpret_cast<std::uintptr_t>(picture));
                stress.m_TextureWidth = picture ? editor::STRESS_PICTURE_WIDTH : 0;
                stress.m_TextureHeight = picture ? editor::STRESS_PICTURE_HEIGHT : 0;
            }
            const bool stressInViewport = stress.m_ShowsInViewport && stress.m_TextureId != 0;
            if (stressInViewport)
            {
                slot.m_TextureId = stress.m_TextureId;
                slot.m_Width = stress.m_TextureWidth;
                slot.m_Height = stress.m_TextureHeight;
                std::memcpy(slot.m_OverlayText, stress.m_OverlayText, sizeof(slot.m_OverlayText));
            }
            else if (const editor::MaterialResult* material = workspace.m_Document->Material();
                     material != nullptr && material->m_Version != 0)
            {
                slot.m_OverlayText[0] = '\0';
                if (slot.m_Input.m_IsButtonDown[0])
                {
                    previewYaw +=
                        slot.m_Input.m_MouseDelta.x * PREVIEW_YAW_PER_PIXEL;  // drag the preview to turn the shape
                }
                render::EditorPreviewInput input;
                input.m_Version = material->m_Version;
                input.m_Hlsl = &material->m_Hlsl;
                input.m_Parameters = &material->m_Parameters;
                input.m_Yaw = previewYaw;
                SDL_Texture* texture = render::UpdateEditorPreview(editorPreview, renderer, input);
                slot.m_TextureId = static_cast<u64>(reinterpret_cast<std::uintptr_t>(texture));
                slot.m_Width = texture ? render::EDITOR_PREVIEW_SIZE : 0;
                slot.m_Height = slot.m_Width;
                if (editorPreview.m_IsReady && frameCount % FRAME_GRAPH_REFRESH_FRAMES == 0)
                {
                    // the renderer's own plan of its last frame replaces the demo graph in the Frame Graph panel
                    const render::FrameGraphDebugView liveView =
                        render::BuildDebugView(editorPreview.m_Preview.m_Renderer.m_FrameGraph);
                    if (!liveView.m_Passes.empty() &&
                        render::DescribeFrameGraph(editorPreview.m_Preview.m_Renderer.m_FrameGraph) !=
                            lastFrameGraphText)
                    {
                        lastFrameGraphText =
                            render::DescribeFrameGraph(editorPreview.m_Preview.m_Renderer.m_FrameGraph);
                        editor::SetFrameGraph(workspace.m_FrameGraphPanel, liveView, true);
                    }
                }
            }
        }
        if (options.m_IsSelfTest)
        {
            editor::SelfTestAfterFrame(selftest, workspace);
        }
        ImGui::Render();
        const f32 cpuMillis = static_cast<f32>(profile::CurrentTimeMicroseconds() - startMicros) * 0.001f;
        const ImVec4 clearColor = ImGui::GetStyle().Colors[ImGuiCol_DockingEmptyBg];
        SDL_SetRenderDrawColorFloat(renderer, clearColor.x, clearColor.y, clearColor.z, 1.0f);
        SDL_RenderClear(renderer);
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);
        ++frameCount;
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
        if (frameCount > TIMING_WARMUP_FRAMES)
        {
            canvasMillis.push_back(workspace.m_Canvas.m_Stats.m_CpuMilliseconds);
            frameMillis.push_back(cpuMillis);
            visibleNodeCount = workspace.m_Canvas.m_Stats.m_VisibleNodeCount;
        }
        if (options.m_ScreenshotPath && frameCount == targetFrameCount)
        {
            if (editor::SaveScreenshot(renderer, options.m_ScreenshotPath))
            {
                std::printf
                (
                    "screenshot written: %s (frame %d, %dx%d)\n",
                    options.m_ScreenshotPath,
                    frameCount,
                    width,
                    height
                );
            }
            else
            {
                std::printf("screenshot FAILED: %s\n", options.m_ScreenshotPath);
            }
        }
        SDL_RenderPresent(renderer);
        PROFILE_FRAME();
        if (frameCount == SMOKE_FRAME_COUNT)
        {
            CORE_LOG_INFO
            (
                "rendered %d frames: video driver %s, renderer %s",
                frameCount,
                SDL_GetCurrentVideoDriver(),
                SDL_GetRendererName(renderer)
            );
        }
        if (workspace.m_IsQuitRequested || (targetFrameCount > 0 && frameCount >= targetFrameCount) ||
            (options.m_IsSelfTest && selftest.m_IsDone))
        {
            isRunning = false;
        }
    }

    if (options.m_ShouldReportTiming)
    {
        std::printf
        (
            "timing scene=%s zoom=%.2f frames=%zu visible_nodes=%u\n",
            options.m_Workspace.m_Scene,
            static_cast<double>(workspace.m_Canvas.m_View.m_Zoom),
            canvasMillis.size(),
            visibleNodeCount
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
    editor::DestroyStressPanel(workspace.m_StressPanel);
    render::DestroyEditorPreview(editorPreview);
    ui::SetMsdfText(nullptr, nullptr, nullptr);
    editor::ShutdownMsdfTextHost(msdfText);
    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    platform::DestroyPlatformContext(platformContext);
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    if (options.m_TracePath)
    {
        profile::EndCapture();
    }
    if (options.m_IsSelfTest)
    {
        return selftest.m_IsDone && selftest.m_FailedCount == 0 ? 0 : 1;
    }
    if (options.m_IsSmokeRun)
    {
        std::printf("smoke ok: %d frames, driver %s, scene %s\n", frameCount, "dummy", options.m_Workspace.m_Scene);
    }
    return 0;
}
