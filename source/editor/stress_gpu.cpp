// source/editor/stress_gpu.cpp
// GPU picture of the stress scene: device + renderer created on first use, one RenderScene per call, readback into an SDL texture.
#include <SDL3/SDL.h>
#include <core/Log.h>
#include <editor/stress_gpu.h>
#include <render/cull.h>
#include <render/ui/sdl_texture.h>

namespace
{
using namespace editor;

constexpr f32 STRESS_SPACING = 2.0f;  // lattice spacing the panel builds its scene with

bool CreateStressGpu(StressGpu& gpu)
{
    gpu.m_Tried = true;
    if (!render::CreateDevice(gpu.m_Device, {}))
    {
        CORE_LOG_INFO("stress picture: no GPU device, the panel keeps the top-down map");
        return false;
    }
    char shaderDirectory[512];
    render::DefaultShaderDirectory(shaderDirectory, sizeof shaderDirectory);
    if (!render::LoadShaderBlobs(shaderDirectory, gpu.m_Blobs))
    {
        CORE_LOG_INFO("stress picture: shaders not found in %s", shaderDirectory);
        render::DestroyDevice(gpu.m_Device);
        return false;
    }
    gpu.m_Ready = true;
    return true;
}

// The renderer keeps GPU copies of the mesh, material and instance tables; a new scene needs a new renderer.
bool RecreateRenderer(StressGpu& gpu, u32 instanceCount)
{
    if (gpu.m_RendererForCount != 0)
    {
        render::DestroyRenderer(gpu.m_Renderer);
        gpu.m_Renderer = render::Renderer{};
        gpu.m_RendererForCount = 0;
    }
    if (!render::CreateRenderer(gpu.m_Renderer, gpu.m_Device, STRESS_PICTURE_WIDTH, STRESS_PICTURE_HEIGHT, gpu.m_Blobs))
    {
        return false;
    }
    gpu.m_RendererForCount = instanceCount;
    return true;
}
}  // namespace

namespace editor
{
SDL_Texture* UpdateStressGpu(StressGpu& gpu, SDL_Renderer* renderer, StressPanel& panel)
{
    if (!gpu.m_Tried)
    {
        CreateStressGpu(gpu);
    }
    if (!gpu.m_Ready || panel.m_BuiltCount == 0)
    {
        return gpu.m_Texture;
    }
    if (gpu.m_RendererForCount != panel.m_BuiltCount && !RecreateRenderer(gpu, panel.m_BuiltCount))
    {
        gpu.m_Ready = false;  // creation failed once, do not retry every frame
        return gpu.m_Texture;
    }
    const f32 aspect = static_cast<f32>(STRESS_PICTURE_WIDTH) / static_cast<f32>(STRESS_PICTURE_HEIGHT);
    const render::StressCameraState camera =
        render::MakeStressCamera(panel.m_BuiltCount, STRESS_SPACING, aspect, panel.m_Orbit);
    const render::CullView cullView =
        render::MakeCullView(camera.m_ViewProj, camera.m_Position, camera.m_FarDistance, render::PassKind::FORWARD);
    render::ViewParams view;
    view.m_ViewProj = camera.m_ViewProj;
    view.m_CameraPosition = camera.m_Position;
    const bool drawn = render::RenderScene
    (
        gpu.m_Renderer,
        panel.m_Scene.m_Meshes,
        panel.m_Scene.m_Materials,
        panel.m_Scene.m_Instances,
        cullView,
        view,
        gpu.m_Stats,
        &gpu.m_Pixels
    );
    if (drawn)
    {
        render::UploadRgbaToSdlTexture
        (
            renderer,
            gpu.m_Texture,
            gpu.m_Pixels.data(),
            STRESS_PICTURE_WIDTH,
            STRESS_PICTURE_HEIGHT
        );
        ++gpu.m_Pictures;
    }
    return gpu.m_Texture;
}

void DestroyStressGpu(StressGpu& gpu)
{
    if (gpu.m_Texture != nullptr)
    {
        SDL_DestroyTexture(gpu.m_Texture);
    }
    if (gpu.m_Ready)
    {
        if (gpu.m_RendererForCount != 0)
        {
            render::DestroyRenderer(gpu.m_Renderer);
        }
        render::DestroyDevice(gpu.m_Device);
    }
    gpu = StressGpu{};
}
}  // namespace editor
