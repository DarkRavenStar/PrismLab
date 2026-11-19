// source/render/tests/DeviceLimitsGpuTest.cpp
// Resource caps and lifetimes on a real device, per backend:
//   - caps: 200 sampled textures and 200 storage buffers live at once (the caps were 64 each, below one glTF scene's images);
//   - bindless slots: textures destroyed inside a frame give their heap slots back only after the frame's wait, so the
//     textures created right after them in the same frame get other slots (native Vulkan; the validation layer, when
//     installed, checks the descriptors);
//   - the validation layer reported nothing (GetValidationMessageCount; the layer loads with PRISMLAB_VULKAN_VALIDATION=1).
//   prismlab_render_device_limits_test [--backend direct3d12|sdlgpu-vulkan|vulkan]     exit 0 = pass, 1 = fail, 77 = skipped
#include <cstdio>
#include <cstring>
#include <vector>

#include <render/Device.h>
#include <render/vulkan/VulkanDevice.h>

using namespace render;

namespace
{
constexpr int EXIT_SKIPPED = 77;
constexpr u32 RESOURCE_COUNT = 200;  // above the old caps of 64, well below the new ones
constexpr u32 TEXTURE_SIZE = 4;
constexpr u32 BUFFER_BYTES = 256;
constexpr u32 REUSE_COUNT = 8;  // textures destroyed and created again inside one frame
u32 g_FailureCount = 0;

void Check(bool ok, const char* what)
{
    std::printf("  %s: %s\n", what, ok ? "ok" : "FAIL");
    g_FailureCount += ok ? 0u : 1u;
}

TextureHandle CreateSmallTexture(Device& device)
{
    return CreateTexture
    (
        device,
        { .m_DebugName = "LimitsTexture", .m_Width = TEXTURE_SIZE, .m_Height = TEXTURE_SIZE, .m_Format = TextureFormat::RGBA8 }
    );
}

void CheckCaps(Device& device)
{
    std::printf("Caps\n");
    std::vector<TextureHandle> textures;
    std::vector<BufferHandle> buffers;
    bool areTexturesValid = true;
    bool areBuffersValid = true;
    for (u32 i = 0; i < RESOURCE_COUNT; ++i)
    {
        textures.push_back(CreateSmallTexture(device));
        areTexturesValid = areTexturesValid && !core::IsNullHandle(textures.back());
        buffers.push_back
        (
            CreateBuffer(device, { .m_DebugName = "LimitsBuffer", .m_Size = BUFFER_BYTES, .m_Usage = BUFFER_USAGE_STORAGE_READ })
        );
        areBuffersValid = areBuffersValid && !core::IsNullHandle(buffers.back());
    }
    Check(areTexturesValid, "200 textures at once");
    Check(areBuffersValid, "200 storage buffers at once");
    for (const TextureHandle texture : textures)
    {
        DestroyTexture(device, texture);
    }
    for (const BufferHandle buffer : buffers)
    {
        DestroyBuffer(device, buffer);
    }
}

// Native Vulkan only: inside a frame, a destroyed texture's heap slot is not handed to a texture created later in the frame.
void CheckBindlessSlotsWaitForTheFrame(Device& device)
{
    if (device.m_Backend != DeviceBackend::VULKAN)
    {
        return;
    }
    std::printf("Bindless slots\n");
    const vulkan::VulkanDevice& vk = *device.m_Vulkan;
    TextureHandle old[REUSE_COUNT] = {};
    std::vector<u32> oldSlots;
    for (TextureHandle& texture : old)
    {
        texture = CreateSmallTexture(device);
        oldSlots.push_back(vk.m_Textures[texture.m_Index].m_BindlessIndex);
    }
    bool isReused = false;
    TextureHandle fresh[REUSE_COUNT] = {};
    if (BeginFrame(device))
    {
        for (const TextureHandle texture : old)
        {
            DestroyTexture(device, texture);
        }
        for (TextureHandle& texture : fresh)
        {
            texture = CreateSmallTexture(device);
            const u32 slot = vk.m_Textures[texture.m_Index].m_BindlessIndex;
            for (const u32 oldSlot : oldSlots)
            {
                isReused = isReused || (slot != INVALID_BINDLESS_INDEX && slot == oldSlot);
            }
        }
        Check(EndFrame(device, {}, nullptr), "frame submitted");
    }
    else
    {
        Check(false, "BeginFrame");
    }
    Check(!isReused, "no heap slot is reused inside the frame that freed it");
    for (const TextureHandle texture : fresh)
    {
        DestroyTexture(device, texture);
    }
}
}  // namespace

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const char* backend = nullptr;
    for (int i = 1; i < argc; ++i)
    {
        if (std::strcmp(argv[i], "--backend") == 0 && i + 1 < argc)
        {
            backend = argv[++i];
        }
    }
    Device device;
    if (!CreateDevice(device, { .m_Backend = backend, .m_IsDebugMode = false }))
    {
        std::printf("SKIP: no GPU device\n");
        return EXIT_SKIPPED;
    }
    std::printf("Device limits on %s\n", GetBackendName(device));
    CheckCaps(device);
    CheckBindlessSlotsWaitForTheFrame(device);
    const u32 validationMessages = GetValidationMessageCount(device);
    std::printf("  validation messages: %u\n", validationMessages);
    Check(validationMessages == 0, "no validation messages");
    DestroyDevice(device);
    std::printf("%s (%u failed checks)\n", g_FailureCount == 0 ? "PASS" : "FAIL", g_FailureCount);
    return g_FailureCount == 0 ? 0 : 1;
}
