// Source/Render/ModelImages.cpp

#include "ModelImages.h"

#include "TextureUpload.h"

#include "Core/Log.h"

namespace render
{
	TextureHandle CreateModelImageTexture(
		Device& device,
		const ModelImage& image,
		TextureRole role,
		const std::string& cacheDirectory,
		const TextureCodecSupport& support,
		const CompressOptions& options,
		const PreparedModelImage* ready
	)
	{
		const bool isReady = ready != nullptr &&
			(!ready->m_Compressed.m_Levels.empty() || !ready->m_MipChain.m_Levels.empty());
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
		const TextureHandle texture = CreateTexture
		(
			device,
			{ .m_DebugName = "ModelImage",
			  .m_Width = image.m_Width,
			  .m_Height = image.m_Height,
			  .m_Format = image.m_IsSrgb ? TextureFormat::RGBA8_SRGB : TextureFormat::RGBA8,
			  .m_MipLevels = static_cast<u32>(chain.m_Levels.size()),
			  .m_IsSampledOnly = true }
		);

		if (core::IsNullHandle(texture))
		{
			return texture;
		}

		for (u32 level = 0; level < chain.m_Levels.size(); ++level)
		{
			const u32 width = chain.m_Widths[level];
			const u32 height = chain.m_Heights[level];
			const u32 bytes = static_cast<u32>(chain.m_Levels[level].size());
			const bool isUploaded =
				UploadToTextureLevel(device, texture, chain.m_Levels[level].data(), bytes, width, height, level, 0);

			if (!isUploaded)
			{
				CORE_LOG_ERROR("render: upload of level %u (%ux%u) of a model image failed", level, width, height);
				DestroyTexture(device, texture);

				return {};
			}
		}

		return texture;
	}

	bool UploadShowcaseTextures(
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
			const ModelImage& image = models[showcase.m_Images[n].m_Model]->m_Images[showcase.m_Images[n].m_Image];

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
			for (const TextureHandle texture : textures)
			{
				if (!core::IsNullHandle(texture))
				{
					DestroyTexture(device, texture);
				}
			}

			textures.clear();

			return false;
		}

		// Image numbers to heap indices in every material in use; the GPU copy is packed again from the new version.
		auto mapNumber = [&heapIndex](u32 number)
		{
			return number < heapIndex.size() ? heapIndex[number] : NO_MATERIAL_TEXTURE;
		};

		for (u32 slot = 0; slot < scene.m_Materials.m_Pool.m_Slots.m_Capacity; ++slot)
		{
			if (!core::IsSlotInUse(scene.m_Materials.m_Pool.m_Slots, slot))
			{
				continue;
			}

			MaterialRecord& record = scene.m_Materials.m_Pool.m_Items[slot];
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
