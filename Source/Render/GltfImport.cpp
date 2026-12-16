// Source/Render/GltfImport.cpp
// glTF 2.0 importer on cgltf and stb_image; see GltfImport.h for what is and is not imported.
#include "GltfImport.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "Core/LibraryAllocators.h"
#include "Platform/FileRead.h"

#define CGLTF_IMPLEMENTATION
#include "cgltf/cgltf.h"

#include "GltfMeshopt.h"
#include "ImageDecode.h"

namespace
{
	using render::AlphaMode;
	using render::ComputeBoundingSphere;
	using render::DecodeLdrImage;
	using render::DecomposeAffine;
	using render::GltfImportOptions;
	using render::GltfReport;
	using render::LightRecord;
	using render::LightType;
	using render::MAX_DECODED_IMAGE_PIXELS;
	using render::MeshGeometry;
	using render::MESHOPT_EXTENSION_NAME;
	using render::ModelAsset;
	using render::ModelImage;
	using render::ModelInstance;
	using render::ModelMaterial;
	using render::ModelNode;
	using render::ModelPrimitive;
	using render::ModelSampler;
	using render::ModelTextureSlot;
	using render::NO_ATTENUATION_DISTANCE;
	using render::NO_INDEX;
	using render::ReadImageSize;
	using render::SamplerFilter;
	using render::SamplerWrap;
	using render::Vertex;

	// The extensions this importer implements. glTF 2.0 (section 3.12) says a loader must refuse a file that lists an extension
	// in extensionsRequired which it does not implement: without it the file's data cannot be read correctly (for example
	// KHR_draco_mesh_compression keeps the vertices in a compressed stream).
	// KHR_mesh_quantization is implemented because cgltf_accessor_unpack_floats reads normalized and integer components.
	// EXT_meshopt_compression is not in the list: GltfImportOptions::m_AreMeshoptViewsDecoded decides (GltfMeshopt.h).
	const char* const IMPLEMENTED_EXTENSIONS[] =
	{
		"KHR_texture_transform",   "KHR_materials_emissive_strength",
		"KHR_materials_ior",
		"KHR_materials_specular",
		"KHR_materials_clearcoat", "KHR_lights_punctual",
		"KHR_mesh_quantization",   "KHR_materials_sheen",
	};

	// A generated vertex normal shorter than this (squared) is treated as zero: the faces around the vertex have no area, or
	// cancel out.
	constexpr f32 MIN_NORMAL_LENGTH_SQUARED = 1e-24f;

	constexpr u32 NO_PENDING_SLOT = ~0u;
	constexpr u32 RGBA_CHANNELS = 4;
	constexpr u32 GREEN_CHANNEL = 1; // KHR_materials_volume thickness
	constexpr u32 ALPHA_CHANNEL = 3; // KHR_materials_sheen roughness

	// An image the importer makes from the file's decoded images: a copy of m_Source, with channel m_Channel taken from
	// m_ChannelSource instead when that is not NO_INDEX (two textures that the shader reads through one slot).
	struct DerivedImage
	{
		u32 m_Source = NO_INDEX;
		u32 m_ChannelSource = NO_INDEX;
		u32 m_Channel = 0;
	};

	struct ImportContext
	{
		const cgltf_data* m_Gltf = nullptr;
		std::string m_BaseDirectory;
		GltfReport* m_Report = nullptr;
		ModelAsset* m_Model = nullptr;
		// decodes images and optimises meshes in parallel when set
		jobs::JobSystem* m_Jobs = nullptr;
		const GltfImportOptions* m_Options = nullptr;
		core::Allocator m_Allocator = core::HeapAllocator(); // GltfImportOptions::m_Allocator
		// Slot in m_PendingPrimitives of each primitive, NO_PENDING_SLOT until first used; mesh i owns the run starting at
		// m_FirstPrimitiveOfMesh[i].
		std::vector<u32> m_PrimitiveSlots;
		std::vector<u32> m_FirstPrimitiveOfMesh;
		// unique primitives in first-use order, converted after the walk
		std::vector<const cgltf_primitive*> m_PendingPrimitives;
		// For each image appended to ModelAsset::m_Images after the file's own images, in order: what fills it once the
		// file's images are decoded (a linear copy, or two images packed into one).
		std::vector<DerivedImage> m_DerivedImages;
	};

	void Warn(ImportContext& context, const std::string& text)
	{
		context.m_Report->m_Warnings.push_back(text);
	}

	u32 IndexOfImage(const ImportContext& context, const cgltf_image* image)
	{
		return image == nullptr ? NO_INDEX : static_cast<u32>(image - context.m_Gltf->images);
	}

	u32 SamplerIndexOf(const ImportContext& context, const cgltf_texture* texture)
	{
		return (texture == nullptr || texture->sampler == nullptr)
			? NO_INDEX
			: static_cast<u32>(texture->sampler - context.m_Gltf->samplers);
	}

	// One texture reference of a material: image, sampler, UV set and the KHR_texture_transform (whose texCoord, when present,
	// replaces the material's own UV set).
	ModelTextureSlot ImportTextureSlot(
		ImportContext& context,
		const cgltf_texture_view& view,
		bool isColor
	)
	{
		ModelTextureSlot slot;

		if (view.texture == nullptr)
		{
			return slot;
		}

		slot.m_Image = IndexOfImage(context, view.texture->image);
		slot.m_Sampler = SamplerIndexOf(context, view.texture);
		slot.m_TexCoord = static_cast<u32>(view.texcoord);

		if (view.has_transform)
		{
			slot.m_Offset[0] = view.transform.offset[0];
			slot.m_Offset[1] = view.transform.offset[1];
			slot.m_Rotation = view.transform.rotation;
			slot.m_Scale[0] = view.transform.scale[0];
			slot.m_Scale[1] = view.transform.scale[1];

			if (view.transform.has_texcoord)
			{
				slot.m_TexCoord = static_cast<u32>(view.transform.texcoord);
			}
		}

		if (slot.m_TexCoord > 1)
		{
			Warn
			(
				context,
				"a texture reads UV set " + std::to_string(slot.m_TexCoord) +
					" (only sets 0 and 1 are imported); set 0 is used"
			);

			slot.m_TexCoord = 0;
		}

		// Colour use (base colour, emissive, specular colour) marks the image sRGB.
		if (isColor && slot.m_Image != NO_INDEX)
		{
			context.m_Model->m_Images[slot.m_Image].m_IsSrgb = true;
		}

		return slot;
	}

	SamplerFilter FilterOf(cgltf_filter_type type)
	{
		return (type == cgltf_filter_type_nearest ||
				type == cgltf_filter_type_nearest_mipmap_nearest ||
				type == cgltf_filter_type_nearest_mipmap_linear)
			? SamplerFilter::NEAREST
			: SamplerFilter::LINEAR;
	}

	SamplerWrap WrapOf(cgltf_wrap_mode mode)
	{
		switch (mode)
		{
		case cgltf_wrap_mode_clamp_to_edge: return SamplerWrap::CLAMP_TO_EDGE;
		case cgltf_wrap_mode_mirrored_repeat: return SamplerWrap::MIRRORED_REPEAT;
		default: return SamplerWrap::REPEAT;
		}
	}

	void ImportSamplers(ImportContext& context)
	{
		const cgltf_data& data = *context.m_Gltf;

		for (cgltf_size i = 0; i < data.samplers_count; ++i)
		{
			const cgltf_sampler& source = data.samplers[i];
			ModelSampler sampler;
			sampler.m_WrapU = WrapOf(source.wrap_s);
			sampler.m_WrapV = WrapOf(source.wrap_t);
			sampler.m_MagFilter = FilterOf(source.mag_filter);
			sampler.m_MinFilter = FilterOf(source.min_filter);

			switch (source.min_filter)
			{
			case cgltf_filter_type_nearest:
			case cgltf_filter_type_linear: sampler.m_UsesMips = false; break;
			case cgltf_filter_type_nearest_mipmap_nearest:
			case cgltf_filter_type_linear_mipmap_nearest:
				sampler.m_MipFilter = SamplerFilter::NEAREST;
				break;
			default: break;
			}

			context.m_Model->m_Samplers.push_back(sampler);
		}
	}

	// Whether two texture slots read their image the same way (UV set, transform, sampler).
	bool HaveSameMapping(const ModelTextureSlot& a, const ModelTextureSlot& b)
	{
		return a.m_Sampler == b.m_Sampler && a.m_TexCoord == b.m_TexCoord &&
			a.m_Offset[0] == b.m_Offset[0] && a.m_Offset[1] == b.m_Offset[1] &&
			a.m_Rotation == b.m_Rotation && a.m_Scale[0] == b.m_Scale[0] &&
			a.m_Scale[1] == b.m_Scale[1];
	}

	// One shader slot for two glTF textures: `primary` supplies every channel but `channel`, which `secondary` supplies.
	struct PackedSlot
	{
		ModelTextureSlot m_Slot;
		bool m_HasPrimary = false; // the slot's image holds the primary texture's channels
		bool m_HasSecondary = false; // the slot's image holds the secondary texture's `channel`
	};

	// Imports two texture views that the shader reads through one slot. One image for both (the usual file) is used as it
	// is; two different images get a packed image appended to ModelAsset::m_Images (filled once the images are decoded:
	// FillDerivedImages), read through the primary texture's UV set, transform and sampler. `isPrimaryColor` marks the
	// slot's image sRGB when it holds the primary texture (sRGB leaves alpha alone). `what` names the pair in warnings.
	PackedSlot ImportPackedSlot(
		ImportContext& context,
		const ModelMaterial& material,
		const cgltf_texture_view& primary,
		const cgltf_texture_view& secondary,
		u32 channel,
		bool isPrimaryColor,
		const char* what
	)
	{
		const ModelTextureSlot primarySlot = ImportTextureSlot(context, primary, false);
		const ModelTextureSlot secondarySlot = ImportTextureSlot(context, secondary, false);
		PackedSlot packed;
		packed.m_HasPrimary = primarySlot.m_Image != NO_INDEX;
		packed.m_HasSecondary = secondarySlot.m_Image != NO_INDEX;
		packed.m_Slot = packed.m_HasPrimary ? primarySlot : secondarySlot;

		if (packed.m_HasPrimary && packed.m_HasSecondary)
		{
			if (!HaveSameMapping(primarySlot, secondarySlot))
			{
				Warn
				(
					context,
					"material '" + material.m_Name + "': " + what +
						" use different UV sets, transforms or samplers; both are read with the first one's"
				);
			}

			if (primarySlot.m_Image != secondarySlot.m_Image)
			{
				ModelAsset& model = *context.m_Model;
				packed.m_Slot.m_Image = static_cast<u32>(model.m_Images.size());
				model.m_Images.emplace_back();
				context.m_DerivedImages.push_back({ .m_Source = primarySlot.m_Image,
													.m_ChannelSource = secondarySlot.m_Image,
													.m_Channel = channel });
			}
		}

		if (isPrimaryColor && packed.m_HasPrimary)
		{
			context.m_Model->m_Images[packed.m_Slot.m_Image].m_IsSrgb = true;
		}

		return packed;
	}

	// KHR_materials_sheen: colour (rgb of sheenColorTexture) and roughness (alpha of sheenRoughnessTexture) in the material's
	// one sheen slot (PBRConstants.h), packed into one image when the file names two.
	void ImportSheen(ImportContext& context, const cgltf_material& source, ModelMaterial& material)
	{
		if (!source.has_sheen)
		{
			return;
		}

		const cgltf_sheen& sheen = source.sheen;
		std::memcpy(material.m_SheenColor, sheen.sheen_color_factor, sizeof material.m_SheenColor);

		material.m_SheenRoughness = std::fmin(std::fmax(sheen.sheen_roughness_factor, 0.0f), 1.0f);

		const PackedSlot packed = ImportPackedSlot
		(
			context,
			material,
			sheen.sheen_color_texture,
			sheen.sheen_roughness_texture,
			ALPHA_CHANNEL,
			true,
			"KHR_materials_sheen colour and roughness textures"
		);

		material.m_SheenTexture = packed.m_Slot;
		material.m_IsSheenColorInTexture = packed.m_HasPrimary;
		material.m_IsSheenRoughnessInTexture = packed.m_HasSecondary;
	}

	// KHR_materials_transmission (red of transmissionTexture) and KHR_materials_volume thickness (green of thicknessTexture) in
	// the material's one transmission slot, packed into one image when the file names two.
	void ImportTransmissionTextures(
		ImportContext& context,
		const cgltf_material& source,
		ModelMaterial& material
	)
	{
		const cgltf_texture_view none = {};
		const PackedSlot packed = ImportPackedSlot
		(
			context,
			material,
			source.has_transmission ? source.transmission.transmission_texture : none,
			source.has_volume ? source.volume.thickness_texture : none,
			GREEN_CHANNEL,
			false,
			"KHR_materials_transmission and KHR_materials_volume thickness textures"
		);

		material.m_TransmissionTexture = packed.m_Slot;
		material.m_IsTransmissionInTexture = packed.m_HasPrimary;
		material.m_IsThicknessInTexture = packed.m_HasSecondary;
	}

	// Colour, emissive, normal, occlusion and alpha settings of the core metallic-roughness model.
	void ImportBaseMaterial(
		ImportContext& context,
		const cgltf_material& source,
		ModelMaterial& material
	)
	{
		if (source.has_pbr_metallic_roughness)
		{
			const cgltf_pbr_metallic_roughness& pbr = source.pbr_metallic_roughness;
			std::memcpy(material.m_BaseColor, pbr.base_color_factor, sizeof material.m_BaseColor);

			material.m_Metallic = pbr.metallic_factor;
			material.m_Roughness = pbr.roughness_factor;
			material.m_BaseColorTexture = ImportTextureSlot(context, pbr.base_color_texture, true);

			material.m_MetallicRoughnessTexture =
				ImportTextureSlot(context, pbr.metallic_roughness_texture, false);
		}
		else
		{
			// The specification's default when the block is absent: white, fully metallic and rough (factors above).
			Warn
			(
				context,
				"material '" + material.m_Name +
					"' has no metallic-roughness block (specular-glossiness is not imported)"
			);
		}

		std::memcpy(material.m_Emissive, source.emissive_factor, sizeof material.m_Emissive);

		material.m_NormalTexture = ImportTextureSlot(context, source.normal_texture, false);
		material.m_NormalScale = source.normal_texture.scale;
		material.m_OcclusionTexture = ImportTextureSlot(context, source.occlusion_texture, false);

		material.m_OcclusionStrength = source.occlusion_texture.scale;
		material.m_EmissiveTexture = ImportTextureSlot(context, source.emissive_texture, true);

		material.m_AlphaCutoff = source.alpha_cutoff;
		material.m_IsDoubleSided = source.double_sided != 0;

		switch (source.alpha_mode)
		{
		case cgltf_alpha_mode_mask: material.m_AlphaMode = AlphaMode::MASK; break;
		case cgltf_alpha_mode_blend: material.m_AlphaMode = AlphaMode::BLEND; break;
		default: material.m_AlphaMode = AlphaMode::OPAQUE_SURFACE; break;
		}
	}

	// Emissive strength, IOR, specular and clearcoat extensions.
	void ImportShadingExtensions(
		ImportContext& context,
		const cgltf_material& source,
		ModelMaterial& material
	)
	{
		if (source.has_emissive_strength)
		{
			material.m_EmissiveStrength = source.emissive_strength.emissive_strength;
		}

		if (source.has_ior)
		{
			material.m_Ior = std::fmax(source.ior.ior, 1.0f);
		}

		if (source.has_specular)
		{
			material.m_SpecularFactor = source.specular.specular_factor;
			std::memcpy
			(
				material.m_SpecularColor,
				source.specular.specular_color_factor,
				sizeof material.m_SpecularColor
			);

			material.m_SpecularTexture =
				ImportTextureSlot(context, source.specular.specular_texture, false);

			material.m_SpecularColorTexture =
				ImportTextureSlot(context, source.specular.specular_color_texture, true);
		}

		if (source.has_clearcoat)
		{
			material.m_ClearcoatFactor = source.clearcoat.clearcoat_factor;
			material.m_ClearcoatRoughness = source.clearcoat.clearcoat_roughness_factor;
			material.m_ClearcoatNormalScale = source.clearcoat.clearcoat_normal_texture.scale;
			material.m_ClearcoatTexture =
				ImportTextureSlot(context, source.clearcoat.clearcoat_texture, false);

			material.m_ClearcoatRoughnessTexture =
				ImportTextureSlot(context, source.clearcoat.clearcoat_roughness_texture, false);

			material.m_ClearcoatNormalTexture =
				ImportTextureSlot(context, source.clearcoat.clearcoat_normal_texture, false);
		}
	}

	// Transmission and volume extensions.
	void ImportTransmissionAndVolume(
		ImportContext& context,
		const cgltf_material& source,
		ModelMaterial& material
	)
	{
		if (source.has_transmission)
		{
			material.m_TransmissionFactor = source.transmission.transmission_factor;
		}

		if (source.has_volume)
		{
			material.m_ThicknessFactor = source.volume.thickness_factor;
			material.m_AttenuationDistance = source.volume.attenuation_distance > 0.0f
				? std::fmin(source.volume.attenuation_distance, NO_ATTENUATION_DISTANCE)
				: NO_ATTENUATION_DISTANCE;
			std::memcpy
			(
				material.m_AttenuationColor,
				source.volume.attenuation_color,
				sizeof material.m_AttenuationColor
			);
		}

		ImportTransmissionTextures(context, source, material);
	}

	// Imports sheen and warns about the extensions that are recognised but not imported.
	void WarnUnsupportedExtensions(
		ImportContext& context,
		const cgltf_material& source,
		ModelMaterial& material
	)
	{
		const auto warnNotImported = [&](bool isPresent, const char* extension)
		{
			if (isPresent)
			{
				Warn
				(
					context,
					"material '" + material.m_Name + "' uses " + extension +
						", which is not imported"
				);
			}
		};

		ImportSheen(context, source, material);
		warnNotImported(source.has_iridescence, "KHR_materials_iridescence");
		warnNotImported(source.has_anisotropy, "KHR_materials_anisotropy");
		warnNotImported(source.has_diffuse_transmission, "KHR_materials_diffuse_transmission");

		warnNotImported(source.unlit != 0, "KHR_materials_unlit");
	}

	void ImportMaterials(ImportContext& context)
	{
		const cgltf_data& data = *context.m_Gltf;

		for (cgltf_size i = 0; i < data.materials_count; ++i)
		{
			const cgltf_material& source = data.materials[i];
			ModelMaterial material;
			material.m_Name = source.name != nullptr ? source.name : "";
			ImportBaseMaterial(context, source, material);
			ImportShadingExtensions(context, source, material);
			ImportTransmissionAndVolume(context, source, material);
			WarnUnsupportedExtensions(context, source, material);
			context.m_Model->m_Materials.push_back(material);
		}
	}

	// A ModelImage has one colour space (m_IsSrgb), and its mip chain and GPU format follow it. So an image that one slot
	// reads as sRGB colour and another reads as linear data (for example emissive and occlusion) gets a second ModelImage:
	// the data slots point at a linear copy appended to ModelAsset::m_Images. m_SpecularTexture is not in the list: the
	// shader reads only its alpha, which sRGB does not convert, so it can share the colour image. Runs after
	// ImportMaterials (every colour use is marked by then); the pixels are copied once the images are decoded.
	void GiveDataSlotsLinearImages(ImportContext& context)
	{
		ModelAsset& model = *context.m_Model;
		std::vector<u32> linearCopyOfImage(model.m_Images.size(), NO_INDEX);

		for (ModelMaterial& material : model.m_Materials)
		{
			ModelTextureSlot* const linearSlots[] =
			{
				&material.m_MetallicRoughnessTexture,
				&material.m_NormalTexture,
				&material.m_OcclusionTexture,
				&material.m_ClearcoatTexture,
				&material.m_ClearcoatRoughnessTexture,
				&material.m_ClearcoatNormalTexture,
				&material.m_TransmissionTexture,
			};

			for (ModelTextureSlot* const slot : linearSlots)
			{
				const u32 source = slot->m_Image;

				if (source == NO_INDEX || !model.m_Images[source].m_IsSrgb)
				{
					continue;
				}

				if (linearCopyOfImage[source] == NO_INDEX)
				{
					linearCopyOfImage[source] = static_cast<u32>(model.m_Images.size());
					model.m_Images.emplace_back();
					context.m_DerivedImages.push_back({ .m_Source = source });
				}

				slot->m_Image = linearCopyOfImage[source];
			}
		}
	}

	// Whether `uri` (already percent-decoded) names a file inside the model's folder: a relative path whose ".." steps never
	// climb above the folder. Absolute paths ("/x", "C:/x"), UNC paths ("//host/share", "\\host\share"), any other scheme
	// ("file:", "http:") and drive-relative names are refused. The check is on the text alone: a symbolic link inside the
	// folder that points outside it is followed (the user put it there).
	// `normalized` receives the path with "." and ".." steps resolved and '/' separators ("sub/../a.png" -> "a.png"), which is
	// the path to open: Windows resolves ".." on the text, but POSIX walks through each folder, so "sub/.." fails there when
	// "sub" does not exist.
	bool NormalizeUriInsideModelFolder(const std::string& uri, std::string& normalized)
	{
		normalized.clear();

		if (uri.empty() || uri[0] == '/' || uri[0] == '\\' || uri.find(':') != std::string::npos)
		{
			return false;
		}

		std::vector<std::string_view> parts;
		size_t begin = 0;

		while (begin <= uri.size())
		{
			size_t end = uri.find_first_of("/\\", begin);

			if (end == std::string::npos)
			{
				end = uri.size();
			}

			const std::string_view part(uri.data() + begin, end - begin);

			if (part == "..")
			{
				if (parts.empty())
				{
					return false;
				}

				parts.pop_back();
			}
			else if (!part.empty() && part != ".")
			{
				parts.push_back(part);
			}

			begin = end + 1;
		}

		for (const std::string_view part : parts)
		{
			if (!normalized.empty())
			{
				normalized += '/';
			}

			normalized += part;
		}

		return !normalized.empty();
	}

	// The model's folder for cgltf_load_buffers' file reads (cgltf_file_options::user_data), and the first URI it refused.
	struct BufferFileScope
	{
		const std::string* m_BaseDirectory = nullptr;
		std::string m_RefusedUri;
	};

	// cgltf's file reader for external buffers, refusing a path that leaves the model's folder. cgltf hands over the joined
	// path (base directory + percent-decoded URI), so the URI is the part after the base directory.
	cgltf_result ReadBufferFileInsideModelFolder(
		const cgltf_memory_options* memoryOptions,
		const cgltf_file_options* fileOptions,
		const char* path,
		cgltf_size* size,
		void** data
	)
	{
		BufferFileScope& scope = *static_cast<BufferFileScope*>(fileOptions->user_data);
		const std::string& base = *scope.m_BaseDirectory;
		const std::string fullPath = path;
		const std::string uri =
			fullPath.compare(0, base.size(), base) == 0
			? fullPath.substr(base.size())
			: fullPath;
		std::string normalized;

		if (!NormalizeUriInsideModelFolder(uri, normalized))
		{
			if (scope.m_RefusedUri.empty())
			{
				scope.m_RefusedUri = uri;
			}

			return cgltf_result_file_not_found;
		}

		const std::string normalizedPath = base + normalized;

		return cgltf_default_file_read
		(
			memoryOptions,
			fileOptions,
			normalizedPath.c_str(),
			size,
			data
		);
	}

	// The byte count of a base64 text of `length` characters (RFC 4648, padding optional); false when no byte count fits
	// (one character left over after the last whole group).
	bool DecodedBase64Size(const char* text, size_t length, size_t& size)
	{
		while (length > 0 && text[length - 1] == '=')
		{
			--length;
		}

		constexpr size_t CHARACTERS_PER_GROUP = 4; // 4 characters carry 3 bytes
		constexpr size_t BYTES_PER_GROUP = 3;
		const size_t tail = length % CHARACTERS_PER_GROUP;

		if (tail == 1)
		{
			return false;
		}

		// 2 characters: 1 byte, 3: 2 bytes
		size = length / CHARACTERS_PER_GROUP * BYTES_PER_GROUP + (tail == 0 ? 0 : tail - 1);

		return true;
	}

	// Decodes the base64 payload of the data URI `uri` with the context's allocator. On success `encoded` points into
	// `allocated` (the caller frees it); otherwise `refusal` says why not.
	void ReadDataURIImage(
		const ImportContext& context,
		const char* uri,
		void*& allocated,
		const u8*& encoded,
		size_t& encodedSize,
		std::string& refusal
	)
	{
		// glTF writers embed images as "data:<media type>;base64,<text>"; a data URI without ";base64" holds percent-encoded
		// text, which glTF does not use.
		const char* comma = std::strchr(uri, ',');
		constexpr std::string_view BASE64_MARK = ";base64";
		const std::string_view header(uri, comma != nullptr ? static_cast<size_t>(comma - uri) : 0);

		size_t decodedSize = 0;

		if (comma == nullptr || header.size() < BASE64_MARK.size() ||
			header.substr(header.size() - BASE64_MARK.size()) != BASE64_MARK)
		{
			refusal = " is a data URI without base64 data";
		}
		else if (!DecodedBase64Size(comma + 1, std::strlen(comma + 1), decodedSize) ||
				 decodedSize == 0)
		{
			refusal = " is a data URI whose base64 text has an impossible length";
		}
		else
		{
			core::LibraryAllocator adaptor{ .m_Allocator = context.m_Allocator };
			cgltf_options options = {};
			options.memory =
			{ .alloc_func = core::CgltfAllocate,
							   .free_func = core::CgltfFree,
							   .user_data = &adaptor };

			if (cgltf_load_buffer_base64(&options, decodedSize, comma + 1, &allocated) ==
				cgltf_result_success)
			{
				encoded = static_cast<const u8*>(allocated);
				encodedSize = decodedSize;
			}
		}
	}

	// Reads the file `uri` names (relative to the model's folder) into `bytes`; `encoded` then points at them.
	void ReadFileImage(
		const ImportContext& context,
		const char* uri,
		std::vector<u8>& bytes,
		const u8*& encoded,
		size_t& encodedSize,
		std::string& refusal
	)
	{
		std::string relative = uri;
		cgltf_decode_uri(relative.data());
		relative.resize(std::strlen(relative.c_str()));
		std::string normalized;

		if (!NormalizeUriInsideModelFolder(relative, normalized))
		{
			refusal = " ('" + relative + "') is outside the model's folder and was not read";
		}
		else if (platform::TryReadWholeFile((context.m_BaseDirectory + normalized).c_str(), bytes))
		{
			encoded = bytes.data();
			encodedSize = bytes.size();
		}
	}

	// Decodes the bytes of image `index` (embedded in a buffer view, a data URI or a file next to the model) into RGBA8. Safe to
	// run for different images at the same time: it writes only its own ModelImage and returns its warning (empty = none).
	std::string ImportImage(const ImportContext& context, cgltf_size index)
	{
		const cgltf_image& source = context.m_Gltf->images[index];
		ModelImage& image = context.m_Model->m_Images[index];
		const std::string name = std::string("image ") + std::to_string(index);
		std::vector<u8> bytes;
		void* allocated = nullptr;
		const u8* encoded = nullptr;
		size_t encodedSize = 0;
		std::string refusal; // why the bytes were not even read, when that is the case

		if (source.buffer_view != nullptr)
		{
			// NULL when the buffer has no data (no URI, or a second .glb buffer)
			encoded = cgltf_buffer_view_data(source.buffer_view);
			encodedSize = encoded != nullptr ? source.buffer_view->size : 0;
		}
		else if (source.uri != nullptr && std::strncmp(source.uri, "data:", 5) == 0)
		{
			ReadDataURIImage(context, source.uri, allocated, encoded, encodedSize, refusal);
		}
		else if (source.uri != nullptr)
		{
			ReadFileImage(context, source.uri, bytes, encoded, encodedSize, refusal);
		}

		u32 width = 0;
		u32 height = 0;

		if (encoded != nullptr && encodedSize != 0 &&
			ReadImageSize(encoded, encodedSize, width, height) &&
			u64{ width } * height > MAX_DECODED_IMAGE_PIXELS)
		{
			refusal = " is " + std::to_string(width) + " x " + std::to_string(height) +
				" pixels, larger than the " + std::to_string(MAX_DECODED_IMAGE_PIXELS) +
				" pixels an image may have, and was not decoded";
		}
		else if (encoded != nullptr && encodedSize != 0)
		{
			DecodeLdrImage
			(
				encoded,
				encodedSize,
				image.m_Width,
				image.m_Height,
				image.m_Rgba,
				context.m_Allocator
			);
		}

		// cgltf made it with CgltfAllocate; nullptr is ignored
		core::FreeUnsized(context.m_Allocator, allocated);

		if (!refusal.empty())
		{
			return name + refusal;
		}

		if (image.m_Rgba.empty())
		{
			return name + " (" + (source.uri != nullptr ? "uri" : "embedded") +
				") could not be decoded (only PNG and JPEG are supported)";
		}

		return {};
	}

	// Adds the vertex normals of a mesh that came without them: the area-weighted average of the faces around each vertex.
	// A vertex whose faces have no area, or cancel out (two faces back to back), would get (0, 0, 0), which the shader normalises
	// into NaN; it takes the normal of the first face around it that has an area, and +Y when there is none.
	void ComputeNormals(MeshGeometry& mesh)
	{
		const size_t vertexCount = mesh.m_Vertices.size();
		std::vector<core::Vec3> sums(vertexCount, core::Vec3{});
		std::vector<core::Vec3> firstFaceNormals(vertexCount, core::Vec3{});

		for (size_t i = 0; i + 2 < mesh.m_Indices.size(); i += 3)
		{
			const u32 corners[3] =
			{ mesh.m_Indices[i],
									 mesh.m_Indices[i + 1],
									 mesh.m_Indices[i + 2] };

			const f32* a = mesh.m_Vertices[corners[0]].m_Position;
			const f32* b = mesh.m_Vertices[corners[1]].m_Position;
			const f32* c = mesh.m_Vertices[corners[2]].m_Position;
			const core::Vec3 pa =
			{
				.x = a[0],
				.y = a[1],
				.z = a[2],
			};

			const core::Vec3 pb =
			{
				.x = b[0],
				.y = b[1],
				.z = b[2],
			};

			const core::Vec3 pc =
			{
				.x = c[0],
				.y = c[1],
				.z = c[2],
			};

			// its length is twice the triangle area: the weight
			const core::Vec3 faceNormal = Cross(pb - pa, pc - pa);
			const bool hasArea = Dot(faceNormal, faceNormal) > MIN_NORMAL_LENGTH_SQUARED;

			for (const u32 corner : corners)
			{
				sums[corner] = sums[corner] + faceNormal;

				if (hasArea && Dot(firstFaceNormals[corner], firstFaceNormals[corner]) == 0.0f)
				{
					firstFaceNormals[corner] = faceNormal;
				}
			}
		}

		const core::Vec3 UP =
		{
			.x = 0.0f,
			.y = 1.0f,
			.z = 0.0f,
		};

		for (size_t v = 0; v < vertexCount; ++v)
		{
			core::Vec3 normal = UP;

			if (Dot(sums[v], sums[v]) > MIN_NORMAL_LENGTH_SQUARED)
			{
				normal = core::Normalize(sums[v]);
			}
			else if (Dot(firstFaceNormals[v], firstFaceNormals[v]) > 0.0f)
			{
				normal = core::Normalize(firstFaceNormals[v]);
			}

			Vertex& vertex = mesh.m_Vertices[v];
			vertex.m_Normal[0] = normal.x;
			vertex.m_Normal[1] = normal.y;
			vertex.m_Normal[2] = normal.z;
		}
	}

	// Elements an accessor without a buffer view may have: its values are zeros (plus the sparse substitutes), so the
	// file's size does not bound its count.
	constexpr cgltf_size MAX_ELEMENTS_WITHOUT_BUFFER_VIEW = cgltf_size{ 1 } << 24;

	// True when memory for the accessor's elements may be reserved: its bytes are there (then IsEveryRangeInside and
	// cgltf_validate have bounded the count by the file), or it has no buffer view and a modest count.
	bool IsAccessorCountBacked(const cgltf_accessor& accessor)
	{
		return accessor.buffer_view != nullptr
			? cgltf_buffer_view_data(accessor.buffer_view) != nullptr
			: accessor.count <= MAX_ELEMENTS_WITHOUT_BUFFER_VIEW;
	}

	// True when `count` elements of `elementBytes`, `stride` apart from `offset` on, end inside `totalBytes`. Written
	// without sums or products of the file's numbers, which can wrap.
	bool IsRangeInside(
		cgltf_size offset,
		cgltf_size count,
		cgltf_size stride,
		cgltf_size elementBytes,
		cgltf_size totalBytes
	)
	{
		if (count == 0)
		{
			return offset <= totalBytes;
		}

		return stride != 0 && offset <= totalBytes && elementBytes <= totalBytes - offset &&
			count - 1 <= (totalBytes - offset - elementBytes) / stride;
	}

	// cgltf_validate adds and multiplies offsets, strides and counts without overflow checks, then reads index data by
	// them: huge values wrap around and pass. This runs before it and refuses them.
	bool IsEveryRangeInside(const cgltf_data& gltf)
	{
		for (cgltf_size i = 0; i < gltf.buffer_views_count; ++i)
		{
			const cgltf_buffer_view& view = gltf.buffer_views[i];

			if (view.buffer == nullptr ||
				!IsRangeInside(view.offset, view.size, 1, 1, view.buffer->size))
			{
				return false;
			}
		}

		for (cgltf_size i = 0; i < gltf.accessors_count; ++i)
		{
			const cgltf_accessor& accessor = gltf.accessors[i];
			const cgltf_size elementBytes = cgltf_calc_size(accessor.type, accessor.component_type);

			if (accessor.buffer_view != nullptr &&
				!IsRangeInside
				(
					accessor.offset,
					accessor.count,
					accessor.stride,
					elementBytes,
					accessor.buffer_view->size
				))
			{
				return false;
			}

			if (!accessor.is_sparse)
			{
				continue;
			}

			const cgltf_accessor_sparse& sparse = accessor.sparse;
			const cgltf_size indexBytes = cgltf_component_size(sparse.indices_component_type);

			if (sparse.indices_buffer_view == nullptr || sparse.values_buffer_view == nullptr)
			{
				return false;
			}

			const bool isIndicesInside = IsRangeInside
			(
				sparse.indices_byte_offset,
				sparse.count,
				indexBytes,
				indexBytes,
				sparse.indices_buffer_view->size
			);

			if (!isIndicesInside)
			{
				return false;
			}

			const bool isValuesInside = IsRangeInside
			(
				sparse.values_byte_offset,
				sparse.count,
				elementBytes,
				elementBytes,
				sparse.values_buffer_view->size
			);

			if (!isValuesInside)
			{
				return false;
			}
		}

		return true;
	}

	// Reads `components` floats per element of `accessor` into `values`; false when cgltf could not read all of them (the buffer
	// has no data, for example a compressed view nothing decoded, or a component type it cannot convert). cgltf returns 0
	// then without writing, so an unchecked call would leave the previous attribute's numbers in a reused buffer.
	bool UnpackFloats(
		const cgltf_accessor& accessor,
		cgltf_size components,
		std::vector<f32>& values
	)
	{
		const cgltf_size wanted = accessor.count * components;
		values.resize(wanted);

		const bool hasExpectedComponents = cgltf_num_components(accessor.type) == components;

		if (!hasExpectedComponents)
		{
			return false;
		}

		const cgltf_size unpackedCount =
			cgltf_accessor_unpack_floats(&accessor, values.data(), wanted);

		return unpackedCount == wanted;
	}

	// The accessors of one primitive's vertex attributes (nullptr when absent).
	struct PrimitiveAttributes
	{
		const cgltf_accessor* m_Positions = nullptr;
		const cgltf_accessor* m_Normals = nullptr;
		const cgltf_accessor* m_Uvs = nullptr;
		const cgltf_accessor* m_SecondUvs = nullptr;
		const cgltf_accessor* m_Tangents = nullptr;
	};

	PrimitiveAttributes FindPrimitiveAttributes(const cgltf_primitive& source)
	{
		PrimitiveAttributes found;

		for (cgltf_size a = 0; a < source.attributes_count; ++a)
		{
			const cgltf_attribute& attribute = source.attributes[a];

			if (attribute.type == cgltf_attribute_type_position)
			{
				found.m_Positions = attribute.data;
			}
			else if (attribute.type == cgltf_attribute_type_normal)
			{
				found.m_Normals = attribute.data;
			}
			else if (attribute.type == cgltf_attribute_type_texcoord && attribute.index == 0)
			{
				found.m_Uvs = attribute.data;
			}
			else if (attribute.type == cgltf_attribute_type_texcoord && attribute.index == 1)
			{
				found.m_SecondUvs = attribute.data;
			}
			else if (attribute.type == cgltf_attribute_type_tangent)
			{
				found.m_Tangents = attribute.data;
			}
		}

		return found;
	}

	// Reads the vertex attributes into `primitive`; returns the name of the first attribute that could not be read, or nullptr.
	// `hasNormals` tells whether the file supplied the normals.
	const char* ReadVertexAttributes(
		const PrimitiveAttributes& attributes,
		ModelPrimitive& primitive,
		bool& hasNormals
	)
	{
		const cgltf_size vertexCount = attributes.m_Positions->count;
		std::vector<f32> values;
		MeshGeometry& mesh = primitive.m_Mesh;
		mesh.m_Vertices.resize(vertexCount);

		if (!UnpackFloats(*attributes.m_Positions, 3, values))
		{
			return "POSITION";
		}

		for (cgltf_size v = 0; v < vertexCount; ++v)
		{
			std::memcpy(mesh.m_Vertices[v].m_Position, &values[v * 3], 3 * sizeof(f32));
		}

		hasNormals = attributes.m_Normals != nullptr && attributes.m_Normals->count == vertexCount;

		if (hasNormals)
		{
			if (!UnpackFloats(*attributes.m_Normals, 3, values))
			{
				return "NORMAL";
			}

			for (cgltf_size v = 0; v < vertexCount; ++v)
			{
				std::memcpy(mesh.m_Vertices[v].m_Normal, &values[v * 3], 3 * sizeof(f32));
			}
		}

		if (attributes.m_Uvs != nullptr && attributes.m_Uvs->count == vertexCount)
		{
			if (!UnpackFloats(*attributes.m_Uvs, 2, values))
			{
				return "TEXCOORD_0";
			}

			for (cgltf_size v = 0; v < vertexCount; ++v)
			{
				std::memcpy(mesh.m_Vertices[v].m_Uv, &values[v * 2], 2 * sizeof(f32));
			}
		}

		if (attributes.m_SecondUvs != nullptr && attributes.m_SecondUvs->count == vertexCount &&
			!UnpackFloats(*attributes.m_SecondUvs, 2, primitive.m_SecondUv))
		{
			return "TEXCOORD_1";
		}

		if (attributes.m_Tangents != nullptr && attributes.m_Tangents->count == vertexCount &&
			attributes.m_Tangents->type == cgltf_type_vec4 &&
			!UnpackFloats(*attributes.m_Tangents, 4, primitive.m_Tangents))
		{
			return "TANGENT";
		}

		return nullptr;
	}

	// Fills the index list of `mesh` (the file's, or 0..n-1 for a primitive without one); returns "index list" when the file's
	// indices could not be read, else nullptr.
	const char* ReadPrimitiveIndices(
		const cgltf_primitive& source,
		MeshGeometry& mesh,
		cgltf_size vertexCount
	)
	{
		if (source.indices == nullptr)
		{
			mesh.m_Indices.resize(vertexCount);

			for (cgltf_size i = 0; i < vertexCount; ++i)
			{
				mesh.m_Indices[i] = static_cast<u32>(i);
			}

			return nullptr;
		}

		// Widened to u32; 0 read means the index buffer has no data (or is sparse, which glTF forbids for indices).
		constexpr cgltf_size INDEX_BYTES = sizeof(u32);

		if (source.indices->buffer_view == nullptr || !IsAccessorCountBacked(*source.indices))
		{
			return "index list";
		}

		mesh.m_Indices.resize(source.indices->count);

		if (source.indices->count != 0 &&
			cgltf_accessor_unpack_indices
			(
				source.indices,
				mesh.m_Indices.data(),
				INDEX_BYTES,
				source.indices->count
			) != source.indices->count)
		{
			return "index list";
		}

		return nullptr;
	}

	// Converts one primitive. Reads only the (already loaded) glTF data and writes only its two outputs, so any number of calls
	// run at once; the reason a primitive is skipped goes to `warning`. False when it is not an indexed or plain triangle list,
	// or an accessor could not be read.
	bool ImportPrimitive(
		const cgltf_data& gltf,
		const cgltf_primitive& source,
		ModelPrimitive& primitive,
		std::string& warning
	)
	{
		if (source.type != cgltf_primitive_type_triangles)
		{
			warning = "a primitive that is not a triangle list was skipped";

			return false;
		}

		const PrimitiveAttributes attributes = FindPrimitiveAttributes(source);

		if (attributes.m_Positions == nullptr || attributes.m_Positions->count == 0)
		{
			warning = "a primitive without positions was skipped";

			return false;
		}

		const cgltf_size vertexCount = attributes.m_Positions->count;
		// Every accessor read is checked: a short read skips the primitive (its numbers would be zeros or the previous
		// attribute's), with the attribute named in the warning.
		const auto unreadable = [&](const char* attribute)
		{
			warning = std::string("a primitive whose ") + attribute +
				" could not be read (a buffer without data, for example a compressed stream) was skipped";

			return false;
		};

		// Before any array is sized by the positions' count. Every other attribute is used only with the same count.
		if (!IsAccessorCountBacked(*attributes.m_Positions))
		{
			return unreadable("POSITION");
		}

		MeshGeometry& mesh = primitive.m_Mesh;
		bool hasNormals = false;

		if (const char* failed = ReadVertexAttributes(attributes, primitive, hasNormals))
		{
			return unreadable(failed);
		}

		if (const char* failed = ReadPrimitiveIndices(source, mesh, vertexCount))
		{
			return unreadable(failed);
		}

		mesh.m_Indices.resize(mesh.m_Indices.size() / 3 * 3);

		for (const u32 index : mesh.m_Indices)
		{
			if (index >= vertexCount)
			{
				warning = "a primitive with an out-of-range index was skipped";

				return false;
			}
		}

		if (!hasNormals)
		{
			ComputeNormals(mesh);
		}

		ComputeBoundingSphere(mesh);
		primitive.m_Material = source.material != nullptr
			? static_cast<u32>(source.material - gltf.materials)
			: NO_INDEX;

		return true;
	}

	// Row-major Affine from the column-major 4x4 matrix cgltf returns.
	core::Affine AffineFromColumnMajor(const f32 (&columnMajor)[16])
	{
		core::Affine affine;

		for (u32 row = 0; row < 3; ++row)
		{
			for (u32 column = 0; column < 4; ++column)
			{
				affine.m_Values[row * 4 + column] = columnMajor[column * 4 + row];
			}
		}

		return affine;
	}

	// KHR_lights_punctual: the light sits at the node's origin and shines along the node's local -Z.
	void ImportNodeLight(ImportContext& context, const cgltf_node& node)
	{
		if (node.light->type == cgltf_light_type_invalid)
		{
			Warn(context, "a light of unknown type was ignored");

			return;
		}

		f32 world[16];
		cgltf_node_transform_world(&node, world);
		const core::Affine worldFromLocal = AffineFromColumnMajor(world);
		LightRecord light;
		light.m_Type = node.light->type == cgltf_light_type_directional ? LightType::DIRECTIONAL
			: node.light->type == cgltf_light_type_point                ? LightType::POINT
																		: LightType::SPOT;
		light.m_Color[0] = node.light->color[0];
		light.m_Color[1] = node.light->color[1];
		light.m_Color[2] = node.light->color[2];
		light.m_Intensity = node.light->intensity;
		light.m_Range = node.light->range;
		light.m_InnerConeAngle = node.light->spot_inner_cone_angle;
		light.m_OuterConeAngle = node.light->spot_outer_cone_angle;
		light.m_Position = core::TransformPoint
		(
			worldFromLocal,
			{
				.x = 0.0f,
				.y = 0.0f,
				.z = 0.0f,
			}
		);

		const core::Vec3 along =
		{ .x = -worldFromLocal.m_Values[2],
								   .y = -worldFromLocal.m_Values[6],
								   .z = -worldFromLocal.m_Values[10] };

		light.m_Direction = core::Normalize(along);
		light.m_CastsShadow = light.m_Type == LightType::DIRECTIONAL;
		context.m_Model->m_Lights.push_back(light);
	}

	// One node without its children; returns its index in ModelAsset::m_Nodes.
	u32 ImportOneNode(ImportContext& context, const cgltf_node& node, u32 parentIndex)
	{
		const u32 nodeIndex = static_cast<u32>(context.m_Model->m_Nodes.size());
		{
			ModelNode modelNode;
			modelNode.m_Name = node.name != nullptr ? node.name : "";
			modelNode.m_Parent = parentIndex;

			if (node.has_matrix)
			{
				f32 matrix[16];
				cgltf_node_transform_local(&node, matrix);
				DecomposeAffine
				(
					AffineFromColumnMajor(matrix),
					modelNode.m_Translation,
					modelNode.m_Rotation,
					modelNode.m_Scale
				);
			}
			else
			{
				for (u32 i = 0; i < 3; ++i)
				{
					modelNode.m_Translation[i] = node.has_translation ? node.translation[i] : 0.0f;
					modelNode.m_Scale[i] = node.has_scale ? node.scale[i] : 1.0f;
				}

				for (u32 i = 0; i < 4 && node.has_rotation; ++i)
				{
					modelNode.m_Rotation[i] = node.rotation[i];
				}
			}

			context.m_Model->m_Nodes.push_back(std::move(modelNode));
		}
		if (node.light != nullptr)
		{
			ImportNodeLight(context, node);
		}

		if (node.mesh != nullptr)
		{
			f32 world[16];
			cgltf_node_transform_world(&node, world);
			const core::Affine worldFromLocal = AffineFromColumnMajor(world);

			for (cgltf_size p = 0; p < node.mesh->primitives_count; ++p)
			{
				u32& slot = context.m_PrimitiveSlots
								[context.m_FirstPrimitiveOfMesh
									 [static_cast<size_t>(node.mesh - context.m_Gltf->meshes)] +
								 p];

				if (slot == NO_PENDING_SLOT)
				{
					slot = static_cast<u32>(context.m_PendingPrimitives.size());
					context.m_PendingPrimitives.push_back(&node.mesh->primitives[p]);
				}

				// Until the pending primitives are converted, m_Primitive holds the slot (ConvertPendingPrimitives remaps it).
				context.m_Model->m_Instances.push_back
				(
					{ .m_Primitive = slot,
					  .m_Node = nodeIndex,
					  .m_WorldFromLocal = worldFromLocal,
					  .m_IsMirrored =
					core::LinearDeterminant(worldFromLocal) < 0.0f }
				);
			}
		}

		if (node.skin != nullptr)
		{
			Warn(context, "a skin was ignored (the mesh is drawn in its bind pose)");
		}

		return nodeIndex;
	}

	struct PendingNode
	{
		const cgltf_node* m_Node = nullptr;
		u32 m_Parent = NO_INDEX;
	};

	// `root` and everything below it, each node before its children and the children in file order, so parents precede
	// children in ModelAsset::m_Nodes. On its own stack: a file may chain more nodes than the call stack has room for.
	void ImportNodeTree(ImportContext& context, const cgltf_node& root)
	{
		std::vector<PendingNode> pending{
			{ .m_Node = &root, .m_Parent = NO_INDEX },
		};

		while (!pending.empty())
		{
			const PendingNode next = pending.back();
			pending.pop_back();
			const u32 nodeIndex = ImportOneNode(context, *next.m_Node, next.m_Parent);

			for (cgltf_size c = next.m_Node->children_count; c-- > 0;)
			{
				pending.push_back({ .m_Node = next.m_Node->children[c], .m_Parent = nodeIndex });
			}
		}
	}

	// Converts every pending primitive (bounds, normals, index widening: the second expensive part of an import after image
	// decoding), one job each on the caller's job system, inline without one. Each job writes only its own slot; the survivors
	// are numbered in slot order and the instances that point at a skipped primitive are dropped, so the model is identical for
	// every worker count.
	void ConvertPendingPrimitives(ImportContext& context)
	{
		const u32 count = static_cast<u32>(context.m_PendingPrimitives.size());
		std::vector<ModelPrimitive> converted(count);
		std::vector<std::string> warnings(count);
		std::vector<u8> isConverted(count, 0);
		const cgltf_data& gltf = *context.m_Gltf;
		const auto convertRange = [&](u32 begin, u32 end, u32)
		{
			for (u32 i = begin; i < end; ++i)
			{
				isConverted[i] = ImportPrimitive
								 (
									 gltf,
									 *context.m_PendingPrimitives[i],
									 converted[i],
									 warnings[i]
								 )
					? 1
					: 0;
			}
		};

		jobs::ParallelFor(context.m_Jobs, "gltf primitive convert", count, 1, convertRange);
		std::vector<u32> finalIndex(count, NO_INDEX);

		for (u32 i = 0; i < count; ++i)
		{
			if (isConverted[i] != 0)
			{
				finalIndex[i] = static_cast<u32>(context.m_Model->m_Primitives.size());
				context.m_Model->m_Primitives.push_back(std::move(converted[i]));
			}
			else if (!warnings[i].empty())
			{
				Warn(context, warnings[i]);
			}
		}

		std::vector<ModelInstance>& instances = context.m_Model->m_Instances;
		size_t kept = 0;

		for (const ModelInstance& instance : instances)
		{
			const u32 index = finalIndex[instance.m_Primitive];

			if (index != NO_INDEX)
			{
				instances[kept] = instance;
				instances[kept].m_Primitive = index;
				++kept;
			}
		}

		instances.resize(kept);
	}

	std::string DirectoryOf(const char* path)
	{
		std::string directory = path;
		const size_t slash = directory.find_last_of("/\\");

		return slash == std::string::npos ? std::string() : directory.substr(0, slash + 1);
	}

	// The texel of `image` nearest to the centre of texel (x, y) of a width x height picture covering the same UV square.
	const u8* NearestTexel(const ModelImage& image, u32 x, u32 y, u32 width, u32 height)
	{
		// (x + 0.5) * image width / width, in integers
		const u64 sourceX =
			(2 * static_cast<u64>(x) + 1) * image.m_Width / (2 * static_cast<u64>(width));

		const u64 sourceY =
			(2 * static_cast<u64>(y) + 1) * image.m_Height / (2 * static_cast<u64>(height));

		const u64 index = std::min<u64>(sourceY, image.m_Height - 1) * image.m_Width +
			std::min<u64>(sourceX, image.m_Width - 1);

		return image.m_Rgba.data() + index * RGBA_CHANNELS;
	}

	// Fills the images appended after the file's `fileImageCount` (DerivedImage), in order, once the file's are decoded. A
	// packed image takes the larger width and height of its two sources, each read at the nearest texel; when either could
	// not be decoded it is a copy of m_Source.
	void FillDerivedImages(ImportContext& context, u32 fileImageCount)
	{
		std::vector<ModelImage>& images = context.m_Model->m_Images;

		for (size_t i = 0; i < context.m_DerivedImages.size(); ++i)
		{
			const DerivedImage& derived = context.m_DerivedImages[i];
			const ModelImage& source = images[derived.m_Source];
			ModelImage& target = images[fileImageCount + i];
			const bool isPacked = derived.m_ChannelSource != NO_INDEX && !source.m_Rgba.empty() &&
				!images[derived.m_ChannelSource].m_Rgba.empty();

			if (!isPacked)
			{
				target.m_Width = source.m_Width;
				target.m_Height = source.m_Height;
				target.m_Rgba = source.m_Rgba;
				continue;
			}

			const ModelImage& channelSource = images[derived.m_ChannelSource];
			target.m_Width = std::max(source.m_Width, channelSource.m_Width);
			target.m_Height = std::max(source.m_Height, channelSource.m_Height);
			target.m_Rgba.resize
			(
				static_cast<size_t>(target.m_Width) * target.m_Height * RGBA_CHANNELS
			);

			for (u32 y = 0; y < target.m_Height; ++y)
			{
				for (u32 x = 0; x < target.m_Width; ++x)
				{
					u8* texel = target.m_Rgba.data() +
						(static_cast<size_t>(y) * target.m_Width + x) * RGBA_CHANNELS;
					std::memcpy
					(
						texel,
						NearestTexel(source, x, y, target.m_Width, target.m_Height),
						RGBA_CHANNELS
					);

					texel[derived.m_Channel] = NearestTexel
					(
						channelSource,
						x,
						y,
						target.m_Width,
						target.m_Height
					)[derived.m_Channel];
				}
			}
		}
	}

	// Fills m_FirstPrimitiveOfMesh and sets `primitiveTotal`; false (with the error set) when the file has more primitives than a
	// u32 index can count.
	bool CountPrimitives(ImportContext& context, const cgltf_data& data, u32& primitiveTotal)
	{
		u64 primitiveSum = 0;

		for (cgltf_size i = 0; i < data.meshes_count; ++i)
		{
			if (primitiveSum > std::numeric_limits<u32>::max())
			{
				break;
			}

			context.m_FirstPrimitiveOfMesh[i] = static_cast<u32>(primitiveSum);
			primitiveSum += static_cast<u64>(data.meshes[i].primitives_count);
		}

		if (primitiveSum > std::numeric_limits<u32>::max())
		{
			context.m_Report->m_Error = "the glTF file has too many primitives";

			return false;
		}

		primitiveTotal = static_cast<u32>(primitiveSum);

		return true;
	}

	// Decodes every image of the file, then appends the warnings in image order.
	void DecodeImages(ImportContext& context, const cgltf_data& data)
	{
		// Image decoding is the expensive part of an import: one task per image on the caller's job system (inline without one).
		// Each task writes only its own ModelImage and its own warning slot; the warnings are appended afterwards in image order.
		std::vector<std::string> imageWarnings(data.images_count);
		const auto decodeRange = [&](u32 begin, u32 end, u32)
		{
			for (u32 i = begin; i < end; ++i)
			{
				imageWarnings[i] = ImportImage(context, i);
			}
		};

		jobs::ParallelFor
		(
			context.m_Jobs,
			"gltf image decode",
			static_cast<u32>(data.images_count),
			1,
			decodeRange
		);

		FillDerivedImages(context, static_cast<u32>(data.images_count));

		for (const std::string& warning : imageWarnings)
		{
			if (!warning.empty())
			{
				Warn(context, warning);
			}
		}
	}

	// Imports the node trees of the file's scene (the first one when none is marked), or of every root node without scenes.
	void ImportScene(ImportContext& context, const cgltf_data& data)
	{
		const cgltf_scene* scene = data.scene;

		if (scene == nullptr && data.scenes_count > 0)
		{
			scene = &data.scenes[0];
		}

		if (scene != nullptr)
		{
			for (cgltf_size n = 0; n < scene->nodes_count; ++n)
			{
				ImportNodeTree(context, *scene->nodes[n]);
			}
		}
		else
		{
			for (cgltf_size n = 0; n < data.nodes_count; ++n)
			{
				if (data.nodes[n].parent == nullptr)
				{
					ImportNodeTree(context, data.nodes[n]);
				}
			}
		}
	}

	bool ImportParsed(ImportContext& context, const cgltf_data& data)
	{
		context.m_Gltf = &data;
		context.m_FirstPrimitiveOfMesh.assign(data.meshes_count, 0);
		u32 primitiveTotal = 0;

		if (!CountPrimitives(context, data, primitiveTotal))
		{
			return false;
		}

		context.m_PrimitiveSlots.assign(primitiveTotal, NO_PENDING_SLOT);
		ModelAsset& model = *context.m_Model;

		if (data.asset.copyright != nullptr)
		{
			model.m_Copyright = data.asset.copyright;
		}

		model.m_Images.resize(data.images_count);
		ImportSamplers(context);
		ImportMaterials(context);
		GiveDataSlotsLinearImages(context);
		DecodeImages(context, data);
		ImportScene(context, data);

		ConvertPendingPrimitives(context);

		if (data.animations_count > 0)
		{
			Warn(context, "animations were ignored");
		}

		if (model.m_Instances.empty())
		{
			context.m_Report->m_Error = "the file contains no triangle mesh";

			return false;
		}

		if (context.m_Options != nullptr && context.m_Options->m_AreTangentsGenerated)
		{
			// Normal-mapped primitives without tangents in the file get MikkTSpace tangents, as the glTF specification asks.
			context.m_Report->m_Tangents = GenerateModelTangents(model, context.m_Jobs);
		}

		if (context.m_Options != nullptr && context.m_Options->m_IsMeshOptimized)
		{
			context.m_Report->m_MeshOptimization =
				OptimizeModel(model, context.m_Options->m_MeshOptions, context.m_Jobs);
		}

		ComputeModelBounds(model);

		return true;
	}

	// The first extension the file requires that this importer does not implement, or nullptr when it implements them all.
	const char* FindUnimplementedExtension(
		const cgltf_data& parsed,
		const GltfImportOptions& options
	)
	{
		for (cgltf_size i = 0; i < parsed.extensions_required_count; ++i)
		{
			const char* required = parsed.extensions_required[i];
			const bool isImplemented = std::any_of
									   (
										   std::begin(IMPLEMENTED_EXTENSIONS),
										   std::end(IMPLEMENTED_EXTENSIONS),
										   [&](const char* implemented)
										   {
											   return std::strcmp(required, implemented) == 0;
										   }
									   ) ||
				(options.m_AreMeshoptViewsDecoded &&
				 std::strcmp(required, MESHOPT_EXTENSION_NAME) == 0);

			if (!isImplemented)
			{
				return required;
			}
		}

		return nullptr;
	}

	bool ValidateParsedGltf(cgltf_data& parsed)
	{
		const bool areRangesValid = IsEveryRangeInside(parsed);

		if (!areRangesValid)
		{
			return false;
		}

		const bool isCgltfValid = cgltf_validate(&parsed) == cgltf_result_success;

		return isCgltfValid;
	}
} // namespace

namespace render
{
	bool ImportGltfMemory(
		const u8* data,
		u64 size,
		const char* baseDirectory,
		ModelAsset& model,
		GltfReport& report,
		const GltfImportOptions& options
	)
	{
		model = ModelAsset{};
		report = GltfReport{};
		core::LibraryAllocator adaptor{
			.m_Allocator = options.m_Allocator,
		}; // outlives `parsed`: cgltf_free runs below

		cgltf_options parseOptions = {};
		parseOptions.memory =
		{ .alloc_func = core::CgltfAllocate,
								.free_func = core::CgltfFree,
								.user_data = &adaptor };

		cgltf_data* parsed = nullptr;

		if (cgltf_parse(&parseOptions, data, static_cast<cgltf_size>(size), &parsed) !=
			cgltf_result_success)
		{
			report.m_Error = "not a valid glTF file";

			return false;
		}

		if (const char* required = FindUnimplementedExtension(*parsed, options);
			required != nullptr)
		{
			report.m_Error = std::string("the file requires the extension ") + required +
				", which this importer does not implement";
			cgltf_free(parsed);

			return false;
		}

		ImportContext context;
		context.m_BaseDirectory = baseDirectory != nullptr ? baseDirectory : "";
		context.m_Report = &report;
		context.m_Model = &model;
		context.m_Jobs = options.m_Jobs;
		context.m_Options = &options;
		context.m_Allocator = options.m_Allocator;
		// cgltf wants a file path to resolve relative buffer URIs; a placeholder name in the directory does the job.
		const std::string fakePath = context.m_BaseDirectory + "model.gltf";
		// External buffer files are read through a reader that refuses URIs leaving the model's folder, as images are.
		BufferFileScope bufferScope{
			.m_BaseDirectory = &context.m_BaseDirectory,
			.m_RefusedUri = {},
		};

		parseOptions.file.read = ReadBufferFileInsideModelFolder;
		parseOptions.file.user_data = &bufferScope;
		bool ok = false;

		if (cgltf_load_buffers(&parseOptions, parsed, fakePath.c_str()) != cgltf_result_success)
		{
			report.m_Error = bufferScope.m_RefusedUri.empty()
				? "a buffer of the glTF file could not be loaded"
				: "a buffer URI ('" + bufferScope.m_RefusedUri +
					"') is outside the model's folder and was not read";
		}
		else if (!ValidateParsedGltf(*parsed))
		{
			report.m_Error = "the glTF file failed validation";
		}
		else
		{
			// After the validation, which checks each compressed view's mode, filter and stride.
			const MeshoptDecodeStatus decoded = options.m_AreMeshoptViewsDecoded
				? DecodeMeshoptViews(*parsed, options.m_Allocator, options.m_Jobs)
				: MeshoptDecodeStatus::OK;

			if (decoded != MeshoptDecodeStatus::OK)
			{
				report.m_Error =
					std::string("the file's meshopt-compressed data could not be decoded: ") +
					MeshoptDecodeStatusText(decoded);
			}
			else
			{
				ok = ImportParsed(context, *parsed);
			}
		}

		cgltf_free(parsed);

		return ok;
	}

	bool ImportGltfFile(
		const char* path,
		ModelAsset& model,
		GltfReport& report,
		const GltfImportOptions& options
	)
	{
		std::vector<u8> bytes;

		if (path == nullptr || !platform::TryReadWholeFile(path, bytes))
		{
			report = GltfReport{};
			report.m_Error = std::string("cannot read ") + (path != nullptr ? path : "(null)");

			return false;
		}

		const bool ok = ImportGltfMemory
		(
			bytes.data(),
			bytes.size(),
			DirectoryOf(path).c_str(),
			model,
			report,
			options
		);

		if (ok)
		{
			const std::string name = path;
			const size_t slash = name.find_last_of("/\\");
			model.m_Name = slash == std::string::npos ? name : name.substr(slash + 1);
		}

		return ok;
	}
} // namespace render
