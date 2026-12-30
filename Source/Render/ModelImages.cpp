// Source/Render/ModelImages.cpp

#include "ModelImages.h"

#include "TextureUpload.h"

#include "Core/Assert.h"
#include "Core/Log.h"

namespace render
{
	TextureHandle CreateModelImageTexture
	(
		Device& device,
		const ModelImage& image,
		TextureRole role,
		const std::string& cacheDirectory,
		const TextureCodecSupport& support,
		const CompressOptions& options,
		const PreparedModelImage* ready
	)
	{
		bool isReady = false;

		if (ready != nullptr)
		{
			const bool hasCompressedLevels = !ready->m_Compressed.m_Levels.empty();
			const bool hasMipLevels = !ready->m_MipChain.m_Levels.empty();
			isReady = hasCompressedLevels || hasMipLevels;
		}

		PreparedModelImage made;

		if (!isReady)
		{
			made = PrepareModelImage(cacheDirectory, image, role, support, options);
		}

		const PreparedModelImage& prepared = isReady ? *ready : made;

		if (!prepared.m_Compressed.m_Levels.empty())
		{
			return CreateTextureFromCompressed(device, prepared.m_Compressed, "ModelImage");
		}

		const ImageMipChain& chain = prepared.m_MipChain;
		// The levels above the device's texture size limit are left out (see TopLevelsToDrop).
		const u32 dropped = TopLevelsToDrop
		(
			image.m_Width,
			image.m_Height,
			static_cast<u32>(chain.m_Levels.size()),
			device.m_Capabilities.m_MaxTextureSide
		);

		const TextureHandle texture = CreateTexture
		(
			device,
			{
				.m_DebugName = "ModelImage",
				.m_Width = chain.m_Levels.empty() ? image.m_Width : chain.m_Widths[dropped],
				.m_Height = chain.m_Levels.empty() ? image.m_Height : chain.m_Heights[dropped],
				.m_Format = image.m_IsSrgb ? TextureFormat::RGBA8_SRGB : TextureFormat::RGBA8,
				.m_MipLevels = static_cast<u32>(chain.m_Levels.size()) - dropped,
				.m_IsSampledOnly = true,
			}
		);

		if (core::IsNullHandle(texture))
		{
			return texture;
		}

		for (u32 level = dropped; level < chain.m_Levels.size(); ++level)
		{
			const u32 width = chain.m_Widths[level];
			const u32 height = chain.m_Heights[level];
			// a chain of PrepareGraphImage leaves level 0 in the image
			const std::vector<u8>& pixels = chain.m_Levels[level].empty() ? image.m_Rgba : chain.m_Levels[level];
			const u32 bytes = static_cast<u32>(pixels.size());
			const bool isUploaded =
				UploadToTextureLevel(device, texture, pixels.data(), bytes, width, height, level - dropped, 0);

			if (!isUploaded)
			{
				CORE_LOG_ERROR("render: upload of level %u (%ux%u) of a model image failed", level, width, height);
				DestroyTexture(device, texture);

				return {};
			}
		}

		return texture;
	}

	// The image a showcase entry names; the list is built from these models, so a bad index is a bug in the builder.
	static const ModelImage& ShowcaseSourceImage(const std::vector<const ModelAsset*>& models, const ShowcaseImage& entry)
	{
		CORE_ASSERT(entry.m_Model < models.size());
		CORE_ASSERT(entry.m_Image < models[entry.m_Model]->m_Images.size());

		return models[entry.m_Model]->m_Images[entry.m_Image];
	}

	// Destroys every live texture of the list and empties it.
	static void DestroyShowcaseTextures(Device& device, std::vector<TextureHandle>& textures)
	{
		for (const TextureHandle texture : textures)
		{
			if (!core::IsNullHandle(texture))
			{
				DestroyTexture(device, texture);
			}
		}

		textures.clear();
	}

	bool UploadShowcaseTextures
	(
		Device& device,
		StressScene& scene,
		const std::vector<const ModelAsset*>& models,
		const ShowcaseTextures& showcase,
		jobs::JobSystem* jobs,
		std::vector<TextureHandle>& textures
	)
	{
		textures.clear();

		if (showcase.m_Images.empty())
		{
			return true;
		}

		if (!HasTier(device.m_Capabilities, DEVICE_TIER_BINDLESS))
		{
			CORE_LOG_ERROR("render: the showcase needs the native Vulkan bindless tier to sample model textures");

			return false;
		}

		std::vector<std::vector<TextureRole>> roles(models.size());

		for (size_t m = 0; m < models.size(); ++m)
		{
			roles[m] = ClassifyModelImages(*models[m]);
		}

		const TextureCodecSupport support = QueryTextureCodecSupport(device.m_Capabilities);
		std::vector<u32> heapIndex(showcase.m_Images.size(), NO_MATERIAL_TEXTURE);
		textures.assign(showcase.m_Images.size(), TextureHandle{});

		// The copies are recorded in a frame of their own (as ModelViewer does): BeginFrame drops the copies queued outside a
		// frame, and the images would stay unwritten (sampled as zero) while their heap descriptors already point at them.
		if (!BeginFrame(device))
		{
			CORE_LOG_ERROR("render: no frame for the showcase texture uploads");
			textures.clear();

			return false;
		}

		bool isUploaded = true;

		for (size_t n = 0; n < showcase.m_Images.size() && isUploaded; ++n)
		{
			const ModelImage& image = ShowcaseSourceImage(models, showcase.m_Images[n]);

			if (image.m_Rgba.empty())
			{
				continue;
			}

			// The bindless forward shaders read the normal map's blue channel (glTF 2.0). The two-channel format of the NORMAL
			// role (BC5) drops it, so a normal map is stored as data, with all channels (BC7 takes the same space as BC5).
			TextureRole role = roles[showcase.m_Images[n].m_Model][showcase.m_Images[n].m_Image];
			role = role == TextureRole::NORMAL ? TextureRole::DATA : role;
			textures[n] = CreateModelImageTexture(device, image, role, std::string(), support, { .m_Jobs = jobs });
			heapIndex[n] = core::IsNullHandle(textures[n]) ? NO_MATERIAL_TEXTURE : GetBindlessIndex(device, textures[n]);
			isUploaded = !core::IsNullHandle(textures[n]);
		}

		// Submitted even after a failed upload, so the frame is closed; the textures are then destroyed below.
		const bool isSubmitted = EndFrame(device, {}, nullptr);
		isUploaded = isSubmitted && isUploaded;

		if (!isUploaded)
		{
			DestroyShowcaseTextures(device, textures);

			return false;
		}

		// Image numbers to heap indices in every material in use; the GPU copy is packed again from the new version.
		auto mapNumber = [&heapIndex](u32 number)
		{
			return number < heapIndex.size() ? heapIndex[number] : NO_MATERIAL_TEXTURE;
		};

		core::HandlePool<MaterialRecord>& pool = scene.m_Materials.m_Pool;

		for (u32 slot = 0; slot < pool.m_Slots.m_Capacity; ++slot)
		{
			if (!core::IsSlotInUse(pool.m_Slots, slot))
			{
				continue;
			}

			MaterialRecord& record = pool.m_Items[slot];
			record.m_BaseColorTexture = mapNumber(record.m_BaseColorTexture);
			record.m_MetallicRoughnessTexture = mapNumber(record.m_MetallicRoughnessTexture);
			record.m_NormalTexture = mapNumber(record.m_NormalTexture);
			record.m_OcclusionTexture = mapNumber(record.m_OcclusionTexture);
			record.m_EmissiveTexture = mapNumber(record.m_EmissiveTexture);
		}

		++scene.m_Materials.m_Version;

		return true;
	}
} // namespace render
