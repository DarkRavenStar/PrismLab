// source/render/tests/MsdfTextGpuTest.cpp
// Golden test of the MSDF text path at three zoom levels (0.25x, 1x, 8x) on the Direct3D 12 and the Vulkan backend.
// Three checks per scene: the CPU reference (ui::RasterizeTextQuads) against the stored golden PNG, the GPU image against the
// same golden, and the GPU image against the CPU reference. The goldens are written from the CPU reference, so they do not depend on a
// backend; the GPU is compared with a tolerance (rasterisation, filtering and derivatives round differently).
//   prismlab_render_text_test [--backend vulkan|sdlgpu|direct3d12|sdlgpu-vulkan] [--golden-dir DIR] [--write] [--out DIR] [--font FILE]
//   exit 0 = pass, 1 = fail, 77 = skipped (no GPU or no shaders)
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <SDL3/SDL.h>
#include <jobs/JobSystem.h>
#include <render/Device.h>
#include <render/Renderer.h>
#include <render/ui/MsdfTextRenderer.h>
#include <ui/MsdfText.h>

using namespace render;

namespace
{
constexpr int EXIT_SKIPPED = 77;
constexpr u32 ATLAS_WORKERS = 3;
constexpr f32 UI_FONT_SIZE = 16.0f;  // world size of node text; the zoom scales it
// GPU against golden / CPU: D3D12 and Vulkan filter the atlas with 8-bit weights and derive fwidth from 2x2 quads, so statistics.
constexpr f64 GPU_MAX_MEAN_ERROR = 0.3;
constexpr u32 GPU_BAD_PIXEL_DIFFERENCE = 16;
constexpr f64 GPU_MAX_BAD_FRACTION = 0.002;
// CPU reference against golden: only compiler differences in float rounding.
constexpr f64 CPU_MAX_MEAN_ERROR = 0.2;
constexpr u32 CPU_BAD_PIXEL_DIFFERENCE = 12;
constexpr f64 CPU_MAX_BAD_FRACTION = 0.002;

struct Scene
{
    const char* m_Name;
    f32 m_Zoom;
    u32 m_Width;
    u32 m_Height;
    const char* m_Text;
    bool m_HasEffects;  // outline and shadow (the large scene shows them)
};

constexpr Scene SCENES[] = {
    { "msdf_text_zoom_0_25x", 0.25f, 192, 40, "Base Color  Roughness  Metallic", false },
    { "msdf_text_zoom_1x", 1.0f, 320, 56, "Base Color 0.50  Roughness", false },
    { "msdf_text_zoom_8x", 8.0f, 256, 192, "Ag", true },
};

const f32 BACKGROUND[4] = { 0.12f, 0.13f, 0.16f, 1.0f };
constexpr u32 TEXT_COLOR = 0xfff2f2f2u;  // ABGR

struct Options
{
    const char* m_Backend = nullptr;
    std::string m_GoldenDir;
    std::string m_OutDirectory;
    std::string m_FontPath;
    bool m_ShouldWrite = false;
};

bool SavePng(const std::string& path, const std::vector<u8>& rgba, u32 width, u32 height)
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
    const bool ok = SDL_SavePNG(surface, path.c_str());
    SDL_DestroySurface(surface);
    return ok;
}

bool LoadPng(const std::string& path, std::vector<u8>& rgba, u32& width, u32& height)
{
    SDL_Surface* loaded = SDL_LoadPNG(path.c_str());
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

bool LoadFile(const std::string& path, std::vector<u8>& bytes)
{
    size_t size = 0;
    void* data = SDL_LoadFile(path.c_str(), &size);
    if (data == nullptr)
    {
        return false;
    }
    bytes.assign(static_cast<const u8*>(data), static_cast<const u8*>(data) + size);
    SDL_free(data);
    return true;
}

ui::TextStyle StyleOf(const Scene& scene)
{
    ui::TextStyle style;
    if (scene.m_HasEffects)
    {
        style.m_OutlineWidth = 0.03f;
        style.m_OutlineColor[0] = 0.10f;
        style.m_OutlineColor[1] = 0.45f;
        style.m_OutlineColor[2] = 0.90f;
        style.m_ShadowOffsetX = 0.04f;
        style.m_ShadowOffsetY = 0.05f;
        style.m_ShadowSoftness = 0.02f;
    }
    return style;
}

std::vector<ui::TextVertex> LayoutScene(const ui::MsdfAtlas& atlas, const Scene& scene, const ui::TextStyle& style)
{
    std::vector<ui::TextVertex> vertices;
    const f32 pixelsPerEm = UI_FONT_SIZE * scene.m_Zoom;
    const f32 baseline = static_cast<f32>(scene.m_Height) * 0.62f;
    ui::AppendTextQuads
    (
        atlas,
        scene.m_Text,
        pixelsPerEm,
        6.0f,
        baseline,
        TEXT_COLOR,
        ui::StyleReachEm(ui::ClampTextStyle(atlas, style)),
        vertices
    );
    return vertices;
}

std::vector<u8> RenderOnCpu(const ui::MsdfAtlas& atlas, const Scene& scene)
{
    const ui::TextStyle style = StyleOf(scene);
    std::vector<u8> image(static_cast<size_t>(scene.m_Width) * scene.m_Height * 4);
    for (size_t p = 0; p < static_cast<size_t>(scene.m_Width) * scene.m_Height; ++p)
    {
        for (u32 c = 0; c < 4; ++c)
        {
            image[p * 4 + c] = static_cast<u8>(std::lround(BACKGROUND[c] * 255.0f));
        }
    }
    ui::RasterizeTextQuads(atlas, style, LayoutScene(atlas, scene, style), scene.m_Width, scene.m_Height, image.data());
    return image;
}

bool RenderOnGpu(
    Device& device,
    MsdfTextRenderer& renderer,
    const ui::MsdfAtlas& atlas,
    const Scene& scene,
    std::vector<u8>& pixels
)
{
    const TextureHandle target = CreateTexture
    (
        device,
        { .m_DebugName = "TextTarget",
          .m_Width = scene.m_Width,
          .m_Height = scene.m_Height,
          .m_Format = TextureFormat::RGBA8 }
    );
    if (core::IsNullHandle(target) || !BeginFrame(device))
    {
        return false;
    }
    const ui::TextStyle style = StyleOf(scene);
    const bool drawn = DrawMsdfText
    (
        renderer,
        target,
        BACKGROUND,
        LayoutScene(atlas, scene, style),
        style,
        scene.m_Width,
        scene.m_Height
    );
    const bool ended = EndFrame(device, target, &pixels);
    DestroyTexture(device, target);
    return drawn && ended && pixels.size() == static_cast<size_t>(scene.m_Width) * scene.m_Height * 4;
}

struct Difference
{
    f64 m_Mean = 0.0;
    f64 m_BadFraction = 0.0;
    u32 m_Max = 0;
};

Difference Compare(const std::vector<u8>& a, const std::vector<u8>& b, u32 badThreshold)
{
    Difference result;
    const size_t pixels = a.size() / 4;
    f64 sum = 0.0;
    u32 bad = 0;
    for (size_t p = 0; p < pixels; ++p)
    {
        u32 worst = 0;
        for (u32 c = 0; c < 3; ++c)
        {
            const u32 d = static_cast<u32>(std::abs(static_cast<int>(a[p * 4 + c]) - static_cast<int>(b[p * 4 + c])));
            sum += d;
            worst = std::max(worst, d);
        }
        result.m_Max = std::max(result.m_Max, worst);
        bad += worst > badThreshold ? 1u : 0u;
    }
    result.m_Mean = sum / (static_cast<f64>(pixels) * 3.0);
    result.m_BadFraction = static_cast<f64>(bad) / static_cast<f64>(pixels);
    return result;
}

bool Check(const char* what, const Scene& scene, const Difference& difference, f64 maxMean, f64 maxBad)
{
    const bool ok = difference.m_Mean <= maxMean && difference.m_BadFraction <= maxBad;
    std::printf
    (
        "  %-26s %-24s mean %.3f (max %.2f), off %.3f %% (max %.2f %%), worst %u -> %s\n",
        scene.m_Name,
        what,
        difference.m_Mean,
        maxMean,
        difference.m_BadFraction * 100.0,
        maxBad * 100.0,
        difference.m_Max,
        ok ? "PASS" : "FAIL"
    );
    return ok;
}
}  // namespace

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    Options options;
#ifdef PRISMLAB_TEST_FONT
    options.m_FontPath = PRISMLAB_TEST_FONT;
#endif
#ifdef PRISMLAB_TEXT_GOLDEN_DIR
    options.m_GoldenDir = PRISMLAB_TEXT_GOLDEN_DIR;
#endif
    for (int i = 1; i < argc; ++i)
    {
        const bool hasValue = i + 1 < argc;
        if (std::strcmp(argv[i], "--backend") == 0 && hasValue)
        {
            options.m_Backend = argv[++i];
        }
        else if (std::strcmp(argv[i], "--golden-dir") == 0 && hasValue)
        {
            options.m_GoldenDir = argv[++i];
        }
        else if (std::strcmp(argv[i], "--out") == 0 && hasValue)
        {
            options.m_OutDirectory = argv[++i];
        }
        else if (std::strcmp(argv[i], "--font") == 0 && hasValue)
        {
            options.m_FontPath = argv[++i];
        }
        else if (std::strcmp(argv[i], "--write") == 0)
        {
            options.m_ShouldWrite = true;
        }
    }
    std::vector<u8> fontBytes;
    if (!LoadFile(options.m_FontPath, fontBytes))
    {
        std::printf("FAIL: font %s not readable\n", options.m_FontPath.c_str());
        return 1;
    }
    ui::MsdfAtlas atlas;
    {
        jobs::JobSystem jobSystem(ATLAS_WORKERS);
        if (!ui::BuildMsdfAtlas(fontBytes.data(), fontBytes.size(), ui::FontSettings{}, &jobSystem, atlas, core::HeapAllocator()))
        {
            std::printf("FAIL: atlas generation\n");
            return 1;
        }
    }
    std::printf("atlas %ux%u, %zu glyphs\n", atlas.m_Width, atlas.m_Height, atlas.m_Glyphs.size());

    bool ok = true;
    std::vector<std::vector<u8>> cpuImages;
    for (const Scene& scene : SCENES)
    {
        cpuImages.push_back(RenderOnCpu(atlas, scene));
        const std::string goldenPath = options.m_GoldenDir + "/" + scene.m_Name + ".png";
        if (options.m_ShouldWrite)
        {
            ok &= SavePng(goldenPath, cpuImages.back(), scene.m_Width, scene.m_Height);
            std::printf("golden written to %s\n", goldenPath.c_str());
            continue;
        }
        std::vector<u8> golden;
        u32 width = 0;
        u32 height = 0;
        if (!LoadPng(goldenPath, golden, width, height) || width != scene.m_Width || height != scene.m_Height)
        {
            std::printf("FAIL: golden %s missing or not %ux%u\n", goldenPath.c_str(), scene.m_Width, scene.m_Height);
            ok = false;
            continue;
        }
        ok &= Check
        (
            "CPU reference vs golden",
            scene,
            Compare(cpuImages.back(), golden, CPU_BAD_PIXEL_DIFFERENCE),
            CPU_MAX_MEAN_ERROR,
            CPU_MAX_BAD_FRACTION
        );
    }
    if (options.m_ShouldWrite)
    {
        return ok ? 0 : 1;
    }

    Device device;
    if (!CreateDevice(device, { .m_Backend = options.m_Backend, .m_IsDebugMode = false }))
    {
        std::printf("SKIP: no GPU device\n");
        return EXIT_SKIPPED;
    }
    char shaderDirectory[512];
    DefaultShaderDirectory(shaderDirectory, sizeof shaderDirectory);
    MsdfTextRenderer renderer;
    if (!CreateMsdfTextRenderer(device, shaderDirectory, atlas, TextureFormat::RGBA8, renderer))
    {
        std::printf("SKIP: MSDF text shaders missing (no DXC) or pipeline not available\n");
        DestroyDevice(device);
        return EXIT_SKIPPED;
    }
    std::printf("MSDF text on %s\n", GetBackendName(device));
    for (size_t s = 0; s < std::size(SCENES); ++s)
    {
        const Scene& scene = SCENES[s];
        std::vector<u8> gpu;
        if (!RenderOnGpu(device, renderer, atlas, scene, gpu))
        {
            std::printf("FAIL: %s did not render\n", scene.m_Name);
            ok = false;
            continue;
        }
        if (!options.m_OutDirectory.empty())
        {
            SavePng
            (
                options.m_OutDirectory + "/" + scene.m_Name + "." + GetBackendName(device) + ".png",
                gpu,
                scene.m_Width,
                scene.m_Height
            );
        }
        std::vector<u8> golden;
        u32 width = 0;
        u32 height = 0;
        const std::string goldenPath = options.m_GoldenDir + "/" + scene.m_Name + ".png";
        if (LoadPng(goldenPath, golden, width, height) && width == scene.m_Width && height == scene.m_Height)
        {
            ok &= Check
            (
                "GPU vs golden",
                scene,
                Compare(gpu, golden, GPU_BAD_PIXEL_DIFFERENCE),
                GPU_MAX_MEAN_ERROR,
                GPU_MAX_BAD_FRACTION
            );
        }
        ok &= Check
        (
            "GPU vs CPU reference",
            scene,
            Compare(gpu, cpuImages[s], GPU_BAD_PIXEL_DIFFERENCE),
            GPU_MAX_MEAN_ERROR,
            GPU_MAX_BAD_FRACTION
        );
    }
    DestroyMsdfTextRenderer(renderer);
    DestroyDevice(device);
    std::printf("%s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
