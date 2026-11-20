// source/render/TextureUpload.cpp
// See TextureUpload.h.
#include "TextureUpload.h"

#include <core/Log.h>

namespace render
{
    TextureCodecSupport QueryTextureCodecSupport(const Capabilities& capabilities)
    {
        return { .m_Bc7 = capabilities.m_SupportsBc7,
                 .m_Bc5 = capabilities.m_SupportsBc5,
                 .m_Bc4 = capabilities.m_SupportsBc4,
                 .m_Astc4x4 = capabilities.m_SupportsAstc4x4 };
    }

    TextureHandle CreateTextureFromCompressed(Device& device, const CompressedTexture& texture, const char* debugName)
    {
        if (texture.m_Levels.empty())
        {
            return {};
        }
        const TextureHandle handle = CreateTexture(
            device,
            { .m_DebugName = debugName,
              .m_Width = texture.m_Width,
              .m_Height = texture.m_Height,
              .m_Format = texture.m_Format,
              .m_MipLevels = static_cast<u32>(texture.m_Levels.size()),
              .m_IsSampledOnly = true }
        );
        if (core::IsNullHandle(handle))
        {
            return handle;
        }
        for (size_t level = 0; level < texture.m_Levels.size(); ++level)
        {
            const CompressedLevel& info = texture.m_Levels[level];
            // The level's own width and height (not rounded up to blocks): SDL derives the block rows from them.
            const bool uploaded = UploadToTextureLevel(
                device,
                handle,
                texture.m_Data.data() + info.m_Offset,
                static_cast<u32>(info.m_Size),
                info.m_Width,
                info.m_Height,
                static_cast<u32>(level),
                0
            );
            if (!uploaded)
            {
                CORE_LOG_ERROR("render: upload of level %u of '%s' failed", static_cast<u32>(level), debugName);
                DestroyTexture(device, handle);
                return {};
            }
        }
        return handle;
    }
}  // namespace render
