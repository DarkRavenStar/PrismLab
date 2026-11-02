// designated_initializers.cpp - fixture for the extension host tests: descriptor structs and calls that take a
// designated initializer as an anonymous braced argument. Not compiled by the build.
#include <cstdint>

using u8 = std::uint8_t;
using u32 = std::uint32_t;

namespace ex
{
    enum class Filter : u8
    {
        Nearest,
        Linear,
    };

    struct TextureDesc
    {
        const char* debugName = "";
        u32 width = 1;
        u32 height = 1;
        u32 mipCount = 1;
        Filter filter = Filter::Linear;
        bool renderTarget = false;
    };

    struct BufferDesc
    {
        const char* debugName = "";
        u32 size = 0;
    };

    struct Texture
    {
        u32 id = 0;
    };

    struct Buffer
    {
        u32 id = 0;
    };

    struct Device
    {
    };

    inline Texture createTexture(Device&, const TextureDesc&)
    {
        return {};
    }

    inline Buffer createBuffer(Device&, const BufferDesc&)
    {
        return {};
    }
}  // namespace ex

using namespace ex;

void createShadowMap(Device& device)
{
    Texture shadowMap = createTexture
    (
        device,
        {
            .debugName = "ShadowMap",
            .width = 2048,
            .height = 2048,
            .filter = Filter::Nearest,
            .renderTarget = true,
        }
    );
    Buffer vertices = createBuffer
    (
        device,
        {
            .debugName = "Vertices",
            .size = 1024,
        }
    );
    (void)shadowMap;
    (void)vertices;
}
