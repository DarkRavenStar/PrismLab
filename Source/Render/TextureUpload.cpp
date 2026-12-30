// Source/Render/TextureUpload.cpp
// See TextureUpload.h.

#include "TextureUpload.h"

#include "Core/Log.h"

namespace render
{
	TextureCodecSupport QueryTextureCodecSupport(const Capabilities& capabilities)
	{
		return
		{
			.m_HasBC7 = capabilities.m_SupportsBC7,
			.m_HasBC5 = capabilities.m_SupportsBC5,
			.m_HasBC4 = capabilities.m_SupportsBC4,
			.m_HasASTC4x4 = capabilities.m_SupportsAstc4x4,
		};
	}

	TextureHandle CreateTextureFromCompressed(Device& device, const CompressedTexture& texture, const char* debugName)
	{
		if (texture.m_Levels.empty())
		{
			return {};
		}

		// The levels above the device's texture size limit are left out: the image loads smaller instead of not at all.
		const u32 dropped = TopLevelsToDrop
		(
			texture.m_Width,
			texture.m_Height,
			static_cast<u32>(texture.m_Levels.size()),
			device.m_Capabilities.m_MaxTextureSide
		);

		const CompressedLevel& base = texture.m_Levels[dropped];
		const TextureHandle handle = CreateTexture
		(
			device,
			{
				.m_DebugName = debugName,
				.m_Width = base.m_Width,
				.m_Height = base.m_Height,
				.m_Format = texture.m_Format,
				.m_MipLevels = static_cast<u32>(texture.m_Levels.size()) - dropped,
				.m_IsSampledOnly = true,
			}
		);

		if (core::IsNullHandle(handle))
		{
			return handle;
		}

		for (size_t level = dropped; level < texture.m_Levels.size(); ++level)
		{
			const CompressedLevel& info = texture.m_Levels[level];
			// The level's own width and height (not rounded up to blocks): SDL derives the block rows from them.
			const bool uploaded = UploadToTextureLevel
			(
				device,
				handle,
				texture.m_Data.data() + info.m_Offset,
				static_cast<u32>(info.m_Size),
				info.m_Width,
				info.m_Height,
				static_cast<u32>(level) - dropped,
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
} // namespace render
