// source/render/tools/render_tool.cpp
// prismlab_render: command-line front end of the renderer. No window, no input: everything is offscreen.
//   --caps                                  print the capabilities of the GPU backend
//   --preview out.png [--shape S] [--size N] [--color r,g,b] [--metallic M] [--roughness R]
//   --golden-check golden.png [--write]     render the golden preview and compare it (exit 77 = skipped: no GPU / shaders)
//   --viewer grid|model.gltf|model.glb [--env sky|file.hdr] [--yaw R] [--pitch R] [--size N] --screenshot out.png
//                                           PBR model viewer: a model lit by an environment (image based lighting)
//   --viewer-golden golden.png [--write]    the viewer's golden image: the built-in material grid in the procedural sky
//   --scene stress [--instances N] [--frames F] [--screenshot out.png] [--bench] [--workers W] [--animate P]
// --backend direct3d12|vulkan picks the GPU backend; --shaders DIR points at the compiled shaders.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <SDL3/SDL.h>
#include <core/log.h>
#include <jobs/jobs.h>
#include <profile/profile.h>
#include <render/cull.h>
#include <render/device.h>
#include <render/framegraph/framegraph.h>
#include <render/gltf_import.h>
#include <render/gpu_cull.h>
#include <render/ibl.h>
#include <render/image_decode.h>
#include <render/instances_entities.h>
#include <render/model_viewer.h>
#include <render/particles.h>
#include <render/preview.h>
#include <render/renderer.h>
#include <render/showcase.h>
#include <render/stress.h>

using namespace render;

namespace
{
constexpr int EXIT_SKIPPED = 77;  // CTest SKIP_RETURN_CODE
constexpr u32 GOLDEN_SIZE = 256;
constexpr f32 GOLDEN_YAW = 0.6f;
// Golden comparison tolerance: D3D12 and Vulkan rasterize and round differently at triangle edges and in the pow() of the
// shader, so the image is compared statistically, not bit for bit.
constexpr f64 GOLDEN_MAX_MEAN_ERROR = 1.0;  // mean absolute channel difference (0..255)
constexpr f64 GOLDEN_BAD_PIXEL_DIFFERENCE = 12;  // a pixel is "off" when any channel differs by more than this
constexpr f64 GOLDEN_MAX_BAD_FRACTION = 0.005;  // at most 0.5 % of the pixels may be off
constexpr u32 BENCH_WARMUP_FRAMES = 3;
constexpr f32 BENCH_ORBIT_PER_FRAME = 0.01f;  // radians; the visible set changes a little every frame

struct Options
{
    const char* m_Caps = nullptr;
    bool m_PrintCaps = false;
    const char* m_PreviewPath = nullptr;
    const char* m_GoldenPath = nullptr;
    const char* m_Viewer = nullptr;  // grid or a glTF path
    u32 m_Particles = 0;  // --particles N: a GPU particle fountain in the stress scene
    const char* m_Models = nullptr;  // --models a.glb,b.glb: the stress scene made of these models (showcase)
    const char* m_Environment = "sky";
    const char* m_ViewerGoldenPath = nullptr;
    f32 m_Yaw = 0.6f;
    f32 m_Pitch = 0.25f;
    bool m_WriteGolden = false;
    const char* m_Scene = nullptr;
    const char* m_ScreenshotPath = nullptr;
    const char* m_Backend = nullptr;
    const char* m_ShaderDir = nullptr;
    std::string m_Shape = "sphere";
    u32 m_Size = 256;
    u32 m_Instances = 10000;
    u32 m_Frames = 60;
    u32 m_Width = 1280;
    u32 m_Height = 720;
    int m_Workers = -1;  // -1 = the default set 0, 4 and 8
    f32 m_AnimatePercent = 0.0f;
    bool m_Bench = false;
    std::string m_Cull = "cpu";  // --cull cpu|gpu|auto
    bool m_PrintGraph = false;  // --frame-graph: print the frame graph plan of the last frame
    MaterialRec m_Material;
};

MeshShape ParseShape(const std::string& name)
{
    for (u32 i = 0; i < MESH_SHAPE_COUNT; ++i)
    {
        if (name == MeshShapeName(static_cast<MeshShape>(i)))
        {
            return static_cast<MeshShape>(i);
        }
    }
    return MeshShape::SPHERE;
}

Options ParseOptions(int argc, char** argv)
{
    Options o;
    for (int i = 1; i < argc; ++i)
    {
        const std::string arg = argv[i];
        const bool hasValue = i + 1 < argc;
        if (arg == "--caps")
        {
            o.m_PrintCaps = true;
        }
        else if (arg == "--preview" && hasValue)
        {
            o.m_PreviewPath = argv[++i];
        }
        else if (arg == "--golden-check" && hasValue)
        {
            o.m_GoldenPath = argv[++i];
        }
        else if (arg == "--particles" && hasValue)
        {
            o.m_Particles = static_cast<u32>(std::atoi(argv[++i]));
        }
        else if (arg == "--models" && hasValue)
        {
            o.m_Models = argv[++i];
        }
        else if (arg == "--viewer" && hasValue)
        {
            o.m_Viewer = argv[++i];
        }
        else if (arg == "--viewer-golden" && hasValue)
        {
            o.m_ViewerGoldenPath = argv[++i];
        }
        else if (arg == "--env" && hasValue)
        {
            o.m_Environment = argv[++i];
        }
        else if (arg == "--yaw" && hasValue)
        {
            o.m_Yaw = static_cast<f32>(std::atof(argv[++i]));
        }
        else if (arg == "--pitch" && hasValue)
        {
            o.m_Pitch = static_cast<f32>(std::atof(argv[++i]));
        }
        else if (arg == "--write")
        {
            o.m_WriteGolden = true;
        }
        else if (arg == "--scene" && hasValue)
        {
            o.m_Scene = argv[++i];
        }
        else if (arg == "--screenshot" && hasValue)
        {
            o.m_ScreenshotPath = argv[++i];
        }
        else if (arg == "--backend" && hasValue)
        {
            o.m_Backend = argv[++i];
        }
        else if (arg == "--shaders" && hasValue)
        {
            o.m_ShaderDir = argv[++i];
        }
        else if (arg == "--shape" && hasValue)
        {
            o.m_Shape = argv[++i];
        }
        else if (arg == "--size" && hasValue)
        {
            std::sscanf(argv[++i], "%ux%u", &o.m_Width, &o.m_Height);
            o.m_Size = o.m_Width;
        }
        else if (arg == "--instances" && hasValue)
        {
            o.m_Instances = static_cast<u32>(std::atoi(argv[++i]));
        }
        else if (arg == "--frames" && hasValue)
        {
            o.m_Frames = static_cast<u32>(std::max(std::atoi(argv[++i]), 1));
        }
        else if (arg == "--workers" && hasValue)
        {
            o.m_Workers = std::atoi(argv[++i]);
        }
        else if (arg == "--animate" && hasValue)
        {
            o.m_AnimatePercent = static_cast<f32>(std::atof(argv[++i]));
        }
        else if (arg == "--cull" && hasValue)
        {
            o.m_Cull = argv[++i];
        }
        else if (arg == "--frame-graph")
        {
            o.m_PrintGraph = true;
        }
        else if (arg == "--bench")
        {
            o.m_Bench = true;
        }
        else if (arg == "--color" && hasValue)
        {
            std::sscanf
            (
                argv[++i],
                "%f,%f,%f",
                &o.m_Material.m_BaseColor[0],
                &o.m_Material.m_BaseColor[1],
                &o.m_Material.m_BaseColor[2]
            );
        }
        else if (arg == "--metallic" && hasValue)
        {
            o.m_Material.m_Metallic = static_cast<f32>(std::atof(argv[++i]));
        }
        else if (arg == "--roughness" && hasValue)
        {
            o.m_Material.m_Roughness = static_cast<f32>(std::atof(argv[++i]));
        }
        else
        {
            std::fprintf(stderr, "prismlab_render: unknown or incomplete option %s\n", arg.c_str());
        }
    }
    return o;
}

bool SavePng(const char* path, const std::vector<u8>& rgba, u32 width, u32 height)
{
    SDL_Surface* surface = SDL_CreateSurfaceFrom
    (
        static_cast<int>(width),
        static_cast<int>(height),
        SDL_PIXELFORMAT_RGBA32,
        const_cast<u8*>(rgba.data()),
        static_cast<int>(width * 4)
    );
    if (surface == nullptr)
    {
        return false;
    }
    const bool ok = SDL_SavePNG(surface, path);
    SDL_DestroySurface(surface);
    if (!ok)
    {
        std::fprintf(stderr, "prismlab_render: cannot write %s: %s\n", path, SDL_GetError());
    }
    return ok;
}

bool LoadPng(const char* path, std::vector<u8>& rgba, u32& width, u32& height)
{
    SDL_Surface* loaded = SDL_LoadPNG(path);
    if (loaded == nullptr)
    {
        return false;
    }
    SDL_Surface* converted = SDL_ConvertSurface(loaded, SDL_PIXELFORMAT_RGBA32);
    SDL_DestroySurface(loaded);
    if (converted == nullptr)
    {
        return false;
    }
    width = static_cast<u32>(converted->w);
    height = static_cast<u32>(converted->h);
    rgba.resize(static_cast<size_t>(width) * height * 4);
    for (u32 y = 0; y < height; ++y)
    {
        std::memcpy
        (
            rgba.data() + static_cast<size_t>(y) * width * 4,
            static_cast<const u8*>(converted->pixels) + static_cast<size_t>(y) * converted->pitch,
            static_cast<size_t>(width) * 4
        );
    }
    SDL_DestroySurface(converted);
    return true;
}

// Opens the device and loads the shaders; returns EXIT_SKIPPED-compatible failure codes.
int OpenGpu(const Options& o, Device& device, ShaderBlobs& blobs)
{
    if (!CreateDevice(device, { .m_PreferredDriver = o.m_Backend, .m_Debug = false }))
    {
        std::printf("SKIP: no GPU device%s%s\n", o.m_Backend ? " for backend " : "", o.m_Backend ? o.m_Backend : "");
        return EXIT_SKIPPED;
    }
    char defaultDir[512];
    DefaultShaderDirectory(defaultDir, sizeof defaultDir);
    if (!LoadShaderBlobs(o.m_ShaderDir ? o.m_ShaderDir : defaultDir, blobs))
    {
        DestroyDevice(device);
        std::printf("SKIP: shaders not compiled (DXC missing?)\n");
        return EXIT_SKIPPED;
    }
    return 0;
}

void PrintCaps(const Capabilities& caps)
{
    std::printf
    (
        "driver %s | spirv %d dxil %d | rgba8 %d d32f %d rgba16f %d | indirect draw %d (no count buffer)\n",
        caps.m_Driver,
        caps.m_ShaderSpirv,
        caps.m_ShaderDxil,
        caps.m_ColorRgba8,
        caps.m_DepthD32F,
        caps.m_ColorRgba16F,
        caps.m_IndirectDraw
    );
}

int RunPreview(const Options& o, const char* outputPath)
{
    Device device;
    ShaderBlobs blobs;
    if (const int code = OpenGpu(o, device, blobs))
    {
        return code;
    }
    MaterialPreview preview;
    if (!CreateMaterialPreview(preview, device, blobs, o.m_Size))
    {
        DestroyDevice(device);
        return 1;
    }
    SetPreviewShape(preview, ParseShape(o.m_Shape));
    SetPreviewMaterial(preview, o.m_Material);
    SetPreviewYaw(preview, GOLDEN_YAW);
    std::vector<u8> rgba;
    const bool ok = RenderPreview(preview, rgba) && SavePng(outputPath, rgba, o.m_Size, o.m_Size);
    if (o.m_PrintGraph)
    {
        std::printf("%s", FgDescribe(preview.m_Renderer.m_Graph).c_str());
    }
    std::printf("preview %s on %s: %s\n", outputPath, device.m_Caps.m_Driver, ok ? "ok" : "FAILED");
    DestroyMaterialPreview(preview);
    DestroyDevice(device);
    return ok ? 0 : 1;
}

// The image the golden test renders: a fixed material on a sphere.
bool RenderGolden(Device& device, const ShaderBlobs& blobs, std::vector<u8>& rgba, FrameStats& stats)
{
    MaterialPreview preview;
    if (!CreateMaterialPreview(preview, device, blobs, GOLDEN_SIZE))
    {
        return false;
    }
    MaterialRec material;
    material.m_BaseColor[0] = 0.85f;
    material.m_BaseColor[1] = 0.35f;
    material.m_BaseColor[2] = 0.2f;
    material.m_Metallic = 0.2f;
    material.m_Roughness = 0.35f;
    SetPreviewShape(preview, MeshShape::SPHERE);
    SetPreviewMaterial(preview, material);
    SetPreviewYaw(preview, GOLDEN_YAW);
    const bool ok = RenderPreview(preview, rgba);
    stats = preview.m_Stats;
    DestroyMaterialPreview(preview);
    return ok;
}

// Compares `image` (size x size RGBA8) with the stored golden, or writes it when `write`. Prints the verdict; 0 = pass.
int CompareWithGolden(
    const std::vector<u8>& image,
    u32 size,
    const char* goldenPath,
    bool write,
    const std::string& backend
)
{
    if (write)
    {
        const bool ok = SavePng(goldenPath, image, size, size);
        std::printf("golden written to %s from %s\n", goldenPath, backend.c_str());
        return ok ? 0 : 1;
    }
    std::vector<u8> golden;
    u32 width = 0;
    u32 height = 0;
    if (!LoadPng(goldenPath, golden, width, height) || width != size || height != size)
    {
        std::printf("FAIL: golden image %s missing or not %ux%u\n", goldenPath, size, size);
        return 1;
    }
    f64 sum = 0.0;
    u32 bad = 0;
    u32 maxDifference = 0;
    for (size_t p = 0; p < static_cast<size_t>(size) * size; ++p)
    {
        u32 worst = 0;
        for (u32 c = 0; c < 3; ++c)  // alpha is always 255
        {
            const u32 d =
                static_cast<u32>(std::abs(static_cast<int>(image[p * 4 + c]) - static_cast<int>(golden[p * 4 + c])));
            sum += d;
            worst = std::max(worst, d);
        }
        maxDifference = std::max(maxDifference, worst);
        bad += worst > GOLDEN_BAD_PIXEL_DIFFERENCE ? 1u : 0u;
    }
    const f64 pixels = static_cast<f64>(size) * size;
    const f64 mean = sum / (pixels * 3.0);
    const f64 badFraction = bad / pixels;
    const bool ok = mean <= GOLDEN_MAX_MEAN_ERROR && badFraction <= GOLDEN_MAX_BAD_FRACTION;
    std::printf
    (
        "golden %s on %s: mean error %.3f (max %.1f), off pixels %.3f %% (max %.1f %%), worst channel difference %u -> "
        "%s\n",
        goldenPath,
        backend.c_str(),
        mean,
        GOLDEN_MAX_MEAN_ERROR,
        badFraction * 100.0,
        GOLDEN_MAX_BAD_FRACTION * 100.0,
        maxDifference,
        ok ? "PASS" : "FAIL"
    );
    if (!ok)
    {
        char diffPath[600];
        std::snprintf(diffPath, sizeof diffPath, "%s.actual-%s.png", goldenPath, backend.c_str());
        SavePng(diffPath, image, size, size);
        std::printf("actual image written to %s\n", diffPath);
    }
    return ok ? 0 : 1;
}

int RunGoldenCheck(const Options& o)
{
    Device device;
    ShaderBlobs blobs;
    if (const int code = OpenGpu(o, device, blobs))
    {
        return code;
    }
    std::vector<u8> image;
    FrameStats planStats;
    if (!RenderGolden(device, blobs, image, planStats))
    {
        DestroyDevice(device);
        return 1;
    }
    // The frame graph's plan for this frame (stage R2): the preview is one render pass, and the only attachment traffic is
    // storing the colour target; the depth stays in tile memory.
    constexpr u32 EXPECTED_RENDER_PASSES = 1;
    constexpr u64 EXPECTED_ATTACHMENT_BYTES = static_cast<u64>(GOLDEN_SIZE) * GOLDEN_SIZE * 4;
    const bool planOk =
        planStats.m_RenderPasses == EXPECTED_RENDER_PASSES && planStats.m_AttachmentBytes == EXPECTED_ATTACHMENT_BYTES;
    std::printf
    (
        "frame graph: %u render pass(es), %llu attachment bytes (expected %u, %llu) -> %s\n",
        planStats.m_RenderPasses,
        static_cast<unsigned long long>(planStats.m_AttachmentBytes),
        EXPECTED_RENDER_PASSES,
        static_cast<unsigned long long>(EXPECTED_ATTACHMENT_BYTES),
        planOk ? "ok" : "FAIL"
    );
    if (!planOk)
    {
        DestroyDevice(device);
        return 1;
    }
    const std::string backend = device.m_Caps.m_Driver;
    DestroyDevice(device);
    return CompareWithGolden(image, GOLDEN_SIZE, o.m_GoldenPath, o.m_WriteGolden, backend);
}

// ------------------------------------------------------------------------------------------------ PBR model viewer
constexpr u32 VIEWER_GOLDEN_SIZE = 256;
constexpr u32 VIEWER_GRID_COLUMNS = 7;
constexpr u32 VIEWER_GRID_ROWS = 5;
const IblDesc VIEWER_IBL = { .m_SpecularSize = 128,
                             .m_SpecularMips = 6,
                             .m_Samples = 96,
                             .m_LutSize = 64,
                             .m_LutSamples = 128 };

bool ReadWholeFile(const char* path, std::vector<u8>& bytes)
{
    size_t size = 0;
    void* data = SDL_LoadFile(path, &size);
    if (data == nullptr)
    {
        return false;
    }
    bytes.assign(static_cast<const u8*>(data), static_cast<const u8*>(data) + size);
    SDL_free(data);
    return true;
}

// The environment named on the command line as lighting data: "sky" or a Radiance .hdr file.
bool BuildEnvironment(const char* name, IblData& ibl)
{
    EnvironmentCube cube;
    if (std::strcmp(name, "sky") == 0)
    {
        RenderSkyToCube({}, 256, cube);
    }
    else
    {
        std::vector<u8> bytes;
        std::vector<f32> rgb;
        u32 width = 0;
        u32 height = 0;
        if (!ReadWholeFile(name, bytes) || !(DecodeHdrImage(bytes.data(), bytes.size(), width, height, rgb) ||
                                             DecodeExrImage(bytes.data(), bytes.size(), width, height, rgb)))
        {
            std::fprintf(stderr, "prismlab_render: cannot read the environment %s (Radiance .hdr or OpenEXR)\n", name);
            return false;
        }
        EquirectangularToCube(rgb.data(), width, height, 0.0f, 128, cube);
    }
    BuildIbl(cube, VIEWER_IBL, ibl);
    return true;
}

// Renders `modelName` ("grid" or a glTF file) in `environment` into `rgba` (size x size).
int RenderViewer(
    const Options& o,
    const char* modelName,
    const char* environment,
    u32 size,
    std::vector<u8>& rgba,
    std::string& backend
)
{
    Device device;
    if (!CreateDevice(device, { .m_PreferredDriver = o.m_Backend, .m_Debug = false }))
    {
        std::printf("SKIP: no GPU device%s%s\n", o.m_Backend ? " for backend " : "", o.m_Backend ? o.m_Backend : "");
        return EXIT_SKIPPED;
    }
    char defaultDir[512];
    DefaultShaderDirectory(defaultDir, sizeof defaultDir);
    ModelViewer viewer;
    if (!CreateModelViewer(viewer, device, size, size, o.m_ShaderDir ? o.m_ShaderDir : defaultDir))
    {
        std::printf("SKIP: viewer shaders not compiled (DXC missing?)\n");
        DestroyDevice(device);
        return EXIT_SKIPPED;
    }
    ModelAsset model;
    if (std::strcmp(modelName, "grid") == 0)
    {
        model = MakeMaterialGridModel(VIEWER_GRID_COLUMNS, VIEWER_GRID_ROWS);
    }
    else
    {
        GltfReport report;
        if (!ImportGltfFile(modelName, model, report))
        {
            std::fprintf(stderr, "prismlab_render: %s\n", report.m_Error.c_str());
            DestroyModelViewer(viewer);
            DestroyDevice(device);
            return 1;
        }
        for (const std::string& warning : report.m_Warnings)
        {
            std::printf("warning: %s\n", warning.c_str());
        }
    }
    IblData ibl;
    const bool ready =
        BuildEnvironment(environment, ibl) && ViewerSetModel(viewer, model) && ViewerSetEnvironment(viewer, ibl);
    ViewerView view;
    view.m_Yaw = o.m_Yaw;
    view.m_Pitch = o.m_Pitch;
    const bool ok = ready && ViewerRender(viewer, view, &rgba);
    backend = device.m_Caps.m_Driver;
    DestroyModelViewer(viewer);
    DestroyDevice(device);
    return ok ? 0 : 1;
}

int RunViewer(const Options& o)
{
    std::vector<u8> rgba;
    std::string backend;
    if (const int code = RenderViewer(o, o.m_Viewer, o.m_Environment, o.m_Size, rgba, backend))
    {
        return code;
    }
    if (o.m_ScreenshotPath == nullptr)
    {
        std::printf("rendered %s on %s (no --screenshot: nothing saved)\n", o.m_Viewer, backend.c_str());
        return 0;
    }
    std::printf("viewer %s in %s on %s -> %s\n", o.m_Viewer, o.m_Environment, backend.c_str(), o.m_ScreenshotPath);
    return SavePng(o.m_ScreenshotPath, rgba, o.m_Size, o.m_Size) ? 0 : 1;
}

int RunViewerGolden(const Options& o)
{
    std::vector<u8> rgba;
    std::string backend;
    Options golden = o;
    golden.m_Yaw = 0.0f;
    golden.m_Pitch = 0.0f;
    if (const int code = RenderViewer(golden, "grid", "sky", VIEWER_GOLDEN_SIZE, rgba, backend))
    {
        return code;
    }
    return CompareWithGolden(rgba, VIEWER_GOLDEN_SIZE, o.m_ViewerGoldenPath, o.m_WriteGolden, backend);
}

// ------------------------------------------------------------------------------------------------ stress scene
f32 Median(std::vector<f32> values)
{
    if (values.empty())
    {
        return 0.0f;
    }
    std::sort(values.begin(), values.end());
    return values[values.size() / 2];
}

struct BenchResult
{
    const char* m_Label = "";
    f32 m_BuildMs = 0.0f;  // adding all instances
    f32 m_CullMs = 0.0f;
    f32 m_SortMs = 0.0f;
    f32 m_StreamMs = 0.0f;
    f32 m_CpuMs = 0.0f;
    u32 m_Visible = 0;
    u32 m_Draws = 0;
    u32 m_StreamBytes = 0;  // draw stream words + instance row list, what the CPU hands to the GPU path each frame
};

// The stress camera, orbited around the lattice centre so the visible set changes from frame to frame.
StressCameraState MakeOrbitCamera(u32 count, f32 spacing, f32 aspect, u32 frame)
{
    return MakeStressCamera(count, spacing, aspect, BENCH_ORBIT_PER_FRAME * static_cast<f32>(frame));
}

CullView OrbitView(u32 count, f32 spacing, f32 aspect, u32 frame)
{
    const StressCameraState camera = MakeOrbitCamera(count, spacing, aspect, frame);
    return MakeCullView(camera.m_ViewProj, camera.m_Position, camera.m_FarDistance, PassKind::FORWARD);
}

BenchResult BenchDod(StressScene& scene, const StressDesc& desc, u32 frames, f32 aspect, f32 animatePercent)
{
    BenchResult r;
    r.m_Label = "DOD";
    FrameScratch scratch;
    DrawStream stream;
    std::vector<f32> cull, sort, streamMs, total;
    for (u32 frame = 0; frame < frames + BENCH_WARMUP_FRAMES; ++frame)
    {
        FrameStats stats;
        if (animatePercent > 0.0f)
        {
            AnimateStressScene(scene, frame, animatePercent);
            ClearDirty(scene.m_Instances.m_Dirty);
        }
        PrepareDrawStream
        (
            scene.m_Instances,
            scene.m_Materials,
            OrbitView(desc.m_Count, desc.m_Spacing, aspect, frame),
            scratch,
            stream,
            stats
        );
        if (frame >= BENCH_WARMUP_FRAMES)
        {
            cull.push_back(stats.m_CullMs);
            sort.push_back(stats.m_SortMs);
            streamMs.push_back(stats.m_StreamMs);
            total.push_back(stats.m_CpuMs);
            r.m_Visible = stats.m_InstancesVisible;
            r.m_Draws = stats.m_DrawCalls;
            r.m_StreamBytes = (stats.m_StreamWords + stats.m_InstancesVisible) * 4;
        }
    }
    r.m_CullMs = Median(cull);
    r.m_SortMs = Median(sort);
    r.m_StreamMs = Median(streamMs);
    r.m_CpuMs = Median(total);
    return r;
}

BenchResult BenchEntity(
    const StressScene& scene,
    const StressDesc& desc,
    u32 frames,
    f32 aspect,
    u32 workers,
    const char* label
)
{
    BenchResult r;
    r.m_Label = label;
    jobs::JobSystem jobs(workers);
    const f64 buildStart = NowSeconds();
    EntityRendererPtr entities = CreateEntityRenderer(jobs, scene.m_Materials);
    for (const StressInstance& source : scene.m_Source)
    {
        EntityAddInstance
        (
            *entities,
            scene.m_Meshes,
            { .m_Mesh = scene.m_Shapes[source.m_Shape],
              .m_Material = scene.m_MaterialHandles[source.m_Material],
              .m_WorldFromLocal = source.m_WorldFromLocal }
        );
    }
    EntityFlush(*entities);
    r.m_BuildMs = static_cast<f32>((NowSeconds() - buildStart) * 1000.0);
    FrameScratch scratch;
    DrawStream stream;
    std::vector<f32> cull, sort, streamMs, total;
    for (u32 frame = 0; frame < frames + BENCH_WARMUP_FRAMES; ++frame)
    {
        FrameStats stats;
        EntityPrepareDrawStream(*entities, OrbitView(desc.m_Count, desc.m_Spacing, aspect, frame), scratch, stream, stats);
        if (frame >= BENCH_WARMUP_FRAMES)
        {
            cull.push_back(stats.m_CullMs);
            sort.push_back(stats.m_SortMs);
            streamMs.push_back(stats.m_StreamMs);
            total.push_back(stats.m_CpuMs);
            r.m_Visible = stats.m_InstancesVisible;
            r.m_Draws = stats.m_DrawCalls;
            r.m_StreamBytes = (stats.m_StreamWords + stats.m_InstancesVisible) * 4;
        }
    }
    r.m_CullMs = Median(cull);
    r.m_SortMs = Median(sort);
    r.m_StreamMs = Median(streamMs);
    r.m_CpuMs = Median(total);
    return r;
}

int RunStressBench(const Options& o)
{
    const StressDesc desc = { .m_Count = o.m_Instances };
    const f32 aspect = static_cast<f32>(o.m_Width) / static_cast<f32>(o.m_Height);
    StressScene scene;
    const f64 buildStart = NowSeconds();
    CreateStressScene(scene, desc, aspect);
    const f32 dodBuildMs = static_cast<f32>((NowSeconds() - buildStart) * 1000.0);
    std::vector<BenchResult> results;
    results.push_back(BenchDod(scene, desc, o.m_Frames, aspect, o.m_AnimatePercent));
    results.back().m_BuildMs = dodBuildMs;
    if (o.m_Workers >= 0)
    {
        results.push_back(BenchEntity(scene, desc, o.m_Frames, aspect, static_cast<u32>(o.m_Workers), "entity store"));
    }
    else
    {
        results.push_back(BenchEntity(scene, desc, o.m_Frames, aspect, 0, "entity store 0 workers"));
        results.push_back(BenchEntity(scene, desc, o.m_Frames, aspect, 4, "entity store 4 workers"));
        results.push_back(BenchEntity(scene, desc, o.m_Frames, aspect, 8, "entity store 8 workers"));
    }
    std::printf("| instances | version | build ms | cull ms | keys+sort ms | stream ms | CPU ms | visible | draws | "
                "bytes/frame |\n");
    std::printf("|---:|---|---:|---:|---:|---:|---:|---:|---:|---:|\n");
    for (const BenchResult& r : results)
    {
        std::printf
        (
            "| %u | %s | %.2f | %.3f | %.3f | %.3f | %.3f | %u | %u | %u |\n",
            o.m_Instances,
            r.m_Label,
            r.m_BuildMs,
            r.m_CullMs,
            r.m_SortMs,
            r.m_StreamMs,
            r.m_CpuMs,
            r.m_Visible,
            r.m_Draws,
            r.m_StreamBytes
        );
    }
    DestroyStressScene(scene);
    return 0;
}

// The scene of the GPU stress run: the stress lattice, or with --models copies of those models (showcase). 0 = ok.
int MakeSceneForRun(const Options& o, StressScene& scene, const StressDesc& desc, f32 aspect)
{
    std::vector<ModelAsset> showcaseModels;  // kept alive until the pointers are used
    if (o.m_Models != nullptr)
    {
        // --models a.glb,b.glb: copies of these models instead of the five primitives (grid = the built-in material grid).
        std::string list = o.m_Models;
        for (size_t start = 0; start <= list.size();)
        {
            const size_t comma = std::min(list.find(',', start), list.size());
            const std::string path = list.substr(start, comma - start);
            start = comma + 1;
            ModelAsset model;
            GltfReport report;
            if (path == "grid")
            {
                model = MakeMaterialGridModel(3, 3);
            }
            else if (!ImportGltfFile(path.c_str(), model, report))
            {
                std::fprintf(stderr, "prismlab_render: %s: %s\n", path.c_str(), report.m_Error.c_str());
                return 1;
            }
            showcaseModels.push_back(std::move(model));
        }
        std::vector<const ModelAsset*> pointers;
        for (const ModelAsset& model : showcaseModels)
        {
            pointers.push_back(&model);
        }
        if (!CreateModelShowcase(scene, pointers, desc, aspect))
        {
            std::fprintf(stderr, "prismlab_render: the showcase could not be built\n");
            return 1;
        }
    }
    else
    {
        CreateStressScene(scene, desc, aspect);
    }
    return 0;
}

int RunStressGpu(const Options& o)
{
    Device device;
    ShaderBlobs blobs;
    if (const int code = OpenGpu(o, device, blobs))
    {
        return code;
    }
    const StressDesc desc = { .m_Count = o.m_Instances };
    const f32 aspect = static_cast<f32>(o.m_Width) / static_cast<f32>(o.m_Height);
    StressScene scene;
    if (const int code = MakeSceneForRun(o, scene, desc, aspect))
    {
        return code;
    }
    Renderer renderer;
    if (!CreateRenderer(renderer, device, o.m_Width, o.m_Height, blobs))
    {
        DestroyStressScene(scene);
        DestroyDevice(device);
        return 1;
    }
    {
        char defaultDir[512];
        DefaultShaderDirectory(defaultDir, sizeof defaultDir);
        const char* shaderDir = o.m_ShaderDir ? o.m_ShaderDir : defaultDir;
        const GpuDrivenProbe probe = ProbeGpuDriven(device, shaderDir);
        std::printf
        (
            "GPU-driven probe: supported %d, recommended %d (%s)\n",
            probe.m_Supported,
            probe.m_Recommended,
            probe.m_Reason
        );
        if (o.m_Cull != "cpu" && !EnableGpuCulling(renderer, shaderDir))
        {
            std::printf("GPU culling not available, using the CPU path\n");
        }
        renderer.m_CullMode = o.m_Cull == "gpu" ? CullMode::GPU : (o.m_Cull == "auto" ? CullMode::AUTO : CullMode::CPU);
    }
    // --particles N: a fountain of N GPU particles in the middle of the lattice, scaled to its size.
    ParticleSystem particles;
    if (o.m_Particles > 0)
    {
        char defaultDir[512];
        DefaultShaderDirectory(defaultDir, sizeof defaultDir);
        const f32 extent = std::ceil(std::cbrt(static_cast<f32>(std::max(desc.m_Count, 1u)))) * desc.m_Spacing;
        const ParticleDesc particleDesc = { .m_Capacity = o.m_Particles,
                                            .m_Emitter = { 0.0f, -extent * 0.15f, 0.0f },
                                            .m_SpawnRadius = extent * 0.06f,
                                            .m_Gravity = { 0.0f, -extent * 0.06f, 0.0f },
                                            .m_Lifetime = 4.0f,
                                            .m_Speed = extent * 0.11f,
                                            .m_RespawnProbability = 0.05f,
                                            .m_Size = extent * 0.0025f };
        if (!CreateParticles(particles, device, particleDesc, o.m_ShaderDir ? o.m_ShaderDir : defaultDir))
        {
            std::fprintf(stderr, "prismlab_render: particle shaders not found\n");
        }
        else
        {
            renderer.m_Particles = &particles;
        }
    }
    std::vector<u8> rgba;
    FrameStats stats;
    std::vector<f32> cpu, upload, total;
    bool ok = true;
    for (u32 frame = 0; frame < o.m_Frames && ok; ++frame)
    {
        if (o.m_AnimatePercent > 0.0f && frame > 0)
        {
            AnimateStressScene(scene, frame, o.m_AnimatePercent);
        }
        const StressCameraState camera = MakeOrbitCamera(desc.m_Count, desc.m_Spacing, aspect, frame);
        const CullView cull =
            MakeCullView(camera.m_ViewProj, camera.m_Position, camera.m_FarDistance, PassKind::FORWARD);
        ViewParams view;
        view.m_ViewProj = camera.m_ViewProj;
        view.m_CameraPosition = camera.m_Position;
        CameraAxes(camera.m_Position, { 0.0f, 0.0f, 0.0f }, view.m_CameraRight, view.m_CameraUp);
        ok = RenderScene
        (
            renderer,
            scene.m_Meshes,
            scene.m_Materials,
            scene.m_Instances,
            cull,
            view,
            stats,
            frame + 1 == o.m_Frames ? &rgba : nullptr
        );
        if (frame >= BENCH_WARMUP_FRAMES)
        {
            cpu.push_back(stats.m_CpuMs);
            upload.push_back(stats.m_UploadMs);
            total.push_back(stats.m_GpuMs);
        }
    }
    if (ok && o.m_PrintGraph)
    {
        std::printf("%s", FgDescribe(renderer.m_Graph).c_str());
    }
    if (ok)
    {
        std::printf
        (
            "stress %u instances on %s: visible %u, draws %u, triangles %llu, uploaded %u rows (%u KiB) in the last "
            "frame\n",
            o.m_Instances,
            device.m_Caps.m_Driver,
            stats.m_InstancesVisible,
            stats.m_DrawCalls,
            static_cast<unsigned long long>(stats.m_TrianglesSubmitted),
            stats.m_DirtyRowsUploaded,
            stats.m_BytesUploaded / 1024
        );
        std::printf
        (
            "frame graph: %u render pass(es), %llu attachment bytes per frame\n",
            stats.m_RenderPasses,
            static_cast<unsigned long long>(stats.m_AttachmentBytes)
        );
        std::printf
        (
            "median CPU %.3f ms (cull %.3f, sort %.3f, stream %.3f in the last frame), sync+upload %.3f ms, frame wall "
            "time %.3f ms\n",
            Median(cpu),
            stats.m_CullMs,
            stats.m_SortMs,
            stats.m_StreamMs,
            Median(upload),
            Median(total)
        );
        if (o.m_ScreenshotPath != nullptr)
        {
            ok = SavePng(o.m_ScreenshotPath, rgba, o.m_Width, o.m_Height);
            std::printf("screenshot %s\n", o.m_ScreenshotPath);
        }
    }
    if (renderer.m_Particles != nullptr)
    {
        std::printf("particles: %u of %u alive in the last frame\n", ParticleLiveCount(particles), o.m_Particles);
        DestroyParticles(particles);
        renderer.m_Particles = nullptr;
    }
    DestroyRenderer(renderer);
    DestroyStressScene(scene);
    DestroyDevice(device);
    return ok ? 0 : 1;
}
}  // namespace

int main(int argc, char** argv)
{
    const Options o = ParseOptions(argc, argv);
    if (o.m_PrintCaps)
    {
        Device device;
        if (!CreateDevice(device, { .m_PreferredDriver = o.m_Backend, .m_Debug = false }))
        {
            std::printf("SKIP: no GPU device\n");
            return EXIT_SKIPPED;
        }
        PrintCaps(device.m_Caps);
        DestroyDevice(device);
        return 0;
    }
    if (o.m_GoldenPath != nullptr)
    {
        return RunGoldenCheck(o);
    }
    if (o.m_ViewerGoldenPath != nullptr)
    {
        return RunViewerGolden(o);
    }
    if (o.m_Viewer != nullptr)
    {
        return RunViewer(o);
    }
    if (o.m_PreviewPath != nullptr)
    {
        return RunPreview(o, o.m_PreviewPath);
    }
    if (o.m_Scene != nullptr && std::strcmp(o.m_Scene, "stress") == 0)
    {
        return (o.m_Bench && o.m_ScreenshotPath == nullptr) ? RunStressBench(o) : RunStressGpu(o);
    }
    std::fprintf
    (
        stderr,
        "usage: prismlab_render --caps | --preview out.png | --golden-check g.png [--write] | --scene stress "
        "[--bench|--screenshot out.png]\n"
    );
    return 2;
}
