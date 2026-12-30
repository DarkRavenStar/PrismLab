// Source/Render/GLTFImport.cpp
// glTF 2.0 importer on cgltf and stb_image; see GLTFImport.h for what is and is not imported.

#include "GLTFImport.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "Core/LibraryAllocators.h"
#include "Platform/FileRead.h"

#define CGLTF_IMPLEMENTATION
#include "cgltf/cgltf.h"

#include "GLTFMeshopt.h"
#include "ImageDecode.h"

namespace
{

	// The extensions this importer implements. glTF 2.0 (section 3.12) says a loader must refuse a file that lists an extension
	// in extensionsRequired which it does not implement: without it the file's data cannot be read correctly (for example
	// KHR_draco_mesh_compression keeps the vertices in a compressed stream).
	// KHR_mesh_quantization is implemented because cgltf_accessor_unpack_floats reads normalized and integer components.
	// EXT_meshopt_compression is not in the list: GLTFImportOptions::m_AreMeshoptViewsDecoded decides (GLTFMeshopt.h).
	const char* const IMPLEMENTED_EXTENSIONS[] =
	{
		"KHR_texture_transform",
		"KHR_materials_emissive_strength",
		"KHR_materials_ior",
		"KHR_materials_specular",
		"KHR_materials_clearcoat",
		"KHR_lights_punctual",
		"KHR_mesh_quantization",
		"KHR_materials_sheen",
		"KHR_materials_transmission",
		"KHR_materials_volume",
	};

	// Extensions that get no general "is not imported" warning: another warning names what is lost, per material or image, or
	// the extension does not change the picture.
	const char* const SEPARATELY_REPORTED_EXTENSIONS[] =
	{
		"KHR_materials_iridescence",
		"KHR_materials_anisotropy",
		"KHR_materials_diffuse_transmission",
		"KHR_materials_dispersion",
		"KHR_materials_unlit",
		"KHR_materials_pbrSpecularGlossiness",
		"KHR_materials_variants",
		"EXT_mesh_gpu_instancing",
		"EXT_texture_webp",
		"KHR_texture_basisu",
		"KHR_xmp_json_ld",
	};

	// A face normal shorter than this (squared) is treated as zero: the face has no area. The smallest normal f32, so that a
	// small model (a file in kilometres) keeps its normals.
	constexpr f32 MIN_NORMAL_LENGTH_SQUARED = std::numeric_limits<f32>::min();
	constexpr f32 MIN_SAME_NORMAL_COSINE = 1.0f - 1e-6f; // faces within about 0.08 degrees share their vertices
	constexpr u32 NO_VERTEX_COPY = ~0u; // ends the list of a vertex's copies
	// Copies of one vertex a new face is compared with. The tip of a cone may have one per face; comparing all of them would
	// take the square of their number.
	constexpr u32 MAX_COMPARED_VERTEX_COPIES = 16;

	constexpr u32 NO_PENDING_SLOT = ~0u;
	constexpr u32 RGBA_CHANNELS = 4;
	constexpr u32 GREEN_CHANNEL = 1; // KHR_materials_volume thickness
	constexpr u32 ALPHA_CHANNEL = 3; // KHR_materials_sheen roughness
	constexpr cgltf_size MAX_IMPORTED_VERTICES = cgltf_size{ 1 }
		<< 26; // Bound total vertex allocations across used primitives.
	constexpr cgltf_size MAX_IMPORTED_INDICES = cgltf_size{ 1 } << 28; // Bound total index allocations across used primitives.

	// An image the importer makes from the file's decoded images: a copy of m_Source, with channel m_Channel taken from
	// m_ChannelSource instead when that is not NO_MODEL_INDEX (two textures that the shader reads through one slot).
	struct DerivedImage
	{
		u32 m_Source = render::NO_MODEL_INDEX;
		u32 m_ChannelSource = render::NO_MODEL_INDEX;
		u32 m_Channel = 0;
	};

	struct ImportContext
	{
		const cgltf_data* m_GLTF = nullptr;
		std::string m_BaseDirectory;
		render::GLTFReport* m_Report = nullptr;
		render::ModelAsset* m_Model = nullptr;
		// decodes images and optimises meshes in parallel when set
		jobs::JobSystem* m_Jobs = nullptr;
		const render::GLTFImportOptions* m_Options = nullptr;
		core::Allocator m_Allocator = core::HeapAllocator(); // GLTFImportOptions::m_Allocator
		u64 m_MaxImageBytes = render::MAX_IMPORTED_IMAGE_BYTES; // GLTFImportOptions::m_MaxImageBytes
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

	bool IsImportCanceled(const ImportContext& context)
	{
		if (context.m_Options == nullptr)
		{
			return false;
		}

		return render::IsImportCancelRequested(context.m_Options->m_Cancel);
	}

	// Asked after each stage: a canceled stage has left out a part of its work, so nothing may be built on it.
	bool StopsAsCanceled(ImportContext& context)
	{
		const bool isCanceled = IsImportCanceled(context);

		if (isCanceled)
		{
			context.m_Report->m_Error = "the import was canceled";
		}

		return isCanceled;
	}

	u32 IndexOfImage(const ImportContext& context, const cgltf_image* image)
	{
		return image == nullptr ? render::NO_MODEL_INDEX : static_cast<u32>(image - context.m_GLTF->images);
	}

	u32 SamplerIndexOf(const ImportContext& context, const cgltf_texture* texture)
	{
		return (texture == nullptr || texture->sampler == nullptr)
			? render::NO_MODEL_INDEX
			: static_cast<u32>(texture->sampler - context.m_GLTF->samplers);
	}

	// One texture reference of a material: image, sampler, UV set and the KHR_texture_transform (whose texCoord, when present,
	// replaces the material's own UV set).
	render::ModelTextureSlot ImportTextureSlot(ImportContext& context, const cgltf_texture_view& view, bool isColor)
	{
		render::ModelTextureSlot slot;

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
				"a texture reads UV set " + std::to_string(slot.m_TexCoord) + " (only sets 0 and 1 are imported); set 0 is used"
			);

			slot.m_TexCoord = 0;
		}

		// Colour use (base colour, emissive, specular colour) marks the image sRGB.
		if (isColor && slot.m_Image != render::NO_MODEL_INDEX)
		{
			context.m_Model->m_Images[slot.m_Image].m_IsSrgb = true;
		}

		return slot;
	}

	// cgltf stores a sampler's numbers without checking them, so a field may hold no enumerator, and loading such a value as
	// the enum is undefined. The number is copied out instead.
	template <typename Mode>
	i32 StoredNumber(const Mode& mode)
	{
		static_assert(sizeof(Mode) == sizeof(i32));
		i32 number = 0;
		std::memcpy(&number, &mode, sizeof(number));

		return number;
	}

	render::SamplerFilter FilterOf(i32 type)
	{
		return (type == cgltf_filter_type_nearest ||
			type == cgltf_filter_type_nearest_mipmap_nearest ||
			type == cgltf_filter_type_nearest_mipmap_linear)
			? render::SamplerFilter::NEAREST
			: render::SamplerFilter::LINEAR;
	}

	render::SamplerWrap WrapOf(i32 mode)
	{
		switch (mode)
		{
			case cgltf_wrap_mode_clamp_to_edge: return render::SamplerWrap::CLAMP_TO_EDGE;
			case cgltf_wrap_mode_mirrored_repeat: return render::SamplerWrap::MIRRORED_REPEAT;
			default: return render::SamplerWrap::REPEAT;
		}
	}

	void ImportSamplers(ImportContext& context)
	{
		const cgltf_data& data = *context.m_GLTF;

		for (cgltf_size i = 0; i < data.samplers_count; ++i)
		{
			const cgltf_sampler& source = data.samplers[i];
			render::ModelSampler sampler;
			const i32 minFilter = StoredNumber(source.min_filter);
			sampler.m_WrapU = WrapOf(StoredNumber(source.wrap_s));
			sampler.m_WrapV = WrapOf(StoredNumber(source.wrap_t));
			sampler.m_MagFilter = FilterOf(StoredNumber(source.mag_filter));
			sampler.m_MinFilter = FilterOf(minFilter);

			switch (minFilter)
			{
				case cgltf_filter_type_nearest:
				case cgltf_filter_type_linear: sampler.m_UsesMips = false; break;
				case cgltf_filter_type_nearest_mipmap_nearest:
				case cgltf_filter_type_linear_mipmap_nearest: sampler.m_MipFilter = render::SamplerFilter::NEAREST; break;
				default: break;
			}

			context.m_Model->m_Samplers.push_back(sampler);
		}
	}

	// Whether two texture slots read their image the same way (UV set, transform, sampler).
	bool HaveSameMapping(const render::ModelTextureSlot& a, const render::ModelTextureSlot& b)
	{
		return a.m_Sampler == b.m_Sampler &&
			a.m_TexCoord == b.m_TexCoord &&
			a.m_Offset[0] == b.m_Offset[0] &&
			a.m_Offset[1] == b.m_Offset[1] &&
			a.m_Rotation == b.m_Rotation &&
			a.m_Scale[0] == b.m_Scale[0] &&
			a.m_Scale[1] == b.m_Scale[1];
	}

	// One shader slot for two glTF textures: `primary` supplies every channel but `channel`, which `secondary` supplies.
	struct PackedSlot
	{
		render::ModelTextureSlot m_Slot;
		bool m_HasPrimary = false; // the slot's image holds the primary texture's channels
		bool m_HasSecondary = false; // the slot's image holds the secondary texture's `channel`
	};

	// The image holding `derived`: the one an earlier material asked for, else a new one (the derived images follow the
	// file's own in the same order, so the two lists end together).
	u32 PackedImageIndex(ImportContext& context, const DerivedImage& derived)
	{
		render::ModelAsset& model = *context.m_Model;
		const size_t first = model.m_Images.size() - context.m_DerivedImages.size();

		for (size_t i = 0; i < context.m_DerivedImages.size(); ++i)
		{
			const DerivedImage& other = context.m_DerivedImages[i];
			const bool isSamePair = other.m_Source == derived.m_Source && other.m_ChannelSource == derived.m_ChannelSource;

			if (isSamePair && other.m_Channel == derived.m_Channel)
			{
				return static_cast<u32>(first + i);
			}
		}

		model.m_Images.emplace_back();
		context.m_DerivedImages.push_back(derived);

		return static_cast<u32>(model.m_Images.size() - 1);
	}

	// Imports two texture views that the shader reads through one slot. One image for both (the usual file) is used as it
	// is; two different images get a packed image appended to ModelAsset::m_Images (filled once the images are decoded:
	// FillDerivedImages), read through the primary texture's UV set, transform and sampler. `isPrimaryColor` marks the
	// slot's image sRGB when it holds the primary texture (sRGB leaves alpha alone). `what` names the pair in warnings.
	PackedSlot ImportPackedSlot
	(
		ImportContext& context,
		const render::ModelMaterial& material,
		const cgltf_texture_view& primary,
		const cgltf_texture_view& secondary,
		u32 channel,
		bool isPrimaryColor,
		const char* what
	)
	{
		const render::ModelTextureSlot primarySlot = ImportTextureSlot(context, primary, false);
		const render::ModelTextureSlot secondarySlot = ImportTextureSlot(context, secondary, false);
		PackedSlot packed;
		packed.m_HasPrimary = primarySlot.m_Image != render::NO_MODEL_INDEX;
		packed.m_HasSecondary = secondarySlot.m_Image != render::NO_MODEL_INDEX;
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
				const DerivedImage derived =
				{
					.m_Source = primarySlot.m_Image,
					.m_ChannelSource = secondarySlot.m_Image,
					.m_Channel = channel,
				};

				packed.m_Slot.m_Image = PackedImageIndex(context, derived);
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
	void ImportSheen(ImportContext& context, const cgltf_material& source, render::ModelMaterial& material)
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
	void ImportTransmissionTextures(ImportContext& context, const cgltf_material& source, render::ModelMaterial& material)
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
	void ImportBaseMaterial(ImportContext& context, const cgltf_material& source, render::ModelMaterial& material)
	{
		if (source.has_pbr_metallic_roughness)
		{
			const cgltf_pbr_metallic_roughness& pbr = source.pbr_metallic_roughness;
			std::memcpy(material.m_BaseColor, pbr.base_color_factor, sizeof material.m_BaseColor);

			material.m_Metallic = pbr.metallic_factor;
			material.m_Roughness = pbr.roughness_factor;
			material.m_BaseColorTexture = ImportTextureSlot(context, pbr.base_color_texture, true);

			material.m_MetallicRoughnessTexture = ImportTextureSlot(context, pbr.metallic_roughness_texture, false);

			if (source.has_pbr_specular_glossiness)
			{
				Warn
				(
					context,
					"material '" + material.m_Name +
						"' uses KHR_materials_pbrSpecularGlossiness, which is not imported: "
						"its metallic-roughness block is shown"
				);
			}
		}
		else if (source.has_pbr_specular_glossiness)
		{
			// Without the block the specification's defaults hold: white, fully metallic and rough (ModelMaterial).
			Warn
			(
				context,
				"material '" + material.m_Name +
					"' uses KHR_materials_pbrSpecularGlossiness, which is not imported: it is shown white, metallic and rough"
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
			case cgltf_alpha_mode_mask: material.m_AlphaMode = render::AlphaMode::MASK; break;
			case cgltf_alpha_mode_blend: material.m_AlphaMode = render::AlphaMode::BLEND; break;
			default: material.m_AlphaMode = render::AlphaMode::OPAQUE_SURFACE; break;
		}
	}

	// Emissive strength, IOR, specular and clearcoat extensions.
	void ImportShadingExtensions(ImportContext& context, const cgltf_material& source, render::ModelMaterial& material)
	{
		if (source.has_emissive_strength)
		{
			material.m_EmissiveStrength = source.emissive_strength.emissive_strength;
		}

		if (source.has_ior)
		{
			// 0 is a mode of its own: everything is reflected (SPECULAR_GLOSSINESS_IOR).
			const bool isSpecularGlossiness = source.ior.ior == render::SPECULAR_GLOSSINESS_IOR;
			material.m_Ior = isSpecularGlossiness ? render::SPECULAR_GLOSSINESS_IOR : std::fmax(source.ior.ior, 1.0f);
		}

		if (source.has_specular)
		{
			material.m_SpecularFactor = source.specular.specular_factor;
			std::memcpy(material.m_SpecularColor, source.specular.specular_color_factor, sizeof material.m_SpecularColor);

			material.m_SpecularTexture = ImportTextureSlot(context, source.specular.specular_texture, false);

			material.m_SpecularColorTexture = ImportTextureSlot(context, source.specular.specular_color_texture, true);
		}

		if (source.has_clearcoat)
		{
			material.m_ClearcoatFactor = source.clearcoat.clearcoat_factor;
			material.m_ClearcoatRoughness = source.clearcoat.clearcoat_roughness_factor;
			material.m_ClearcoatNormalScale = source.clearcoat.clearcoat_normal_texture.scale;
			material.m_ClearcoatTexture = ImportTextureSlot(context, source.clearcoat.clearcoat_texture, false);

			material.m_ClearcoatRoughnessTexture =
				ImportTextureSlot(context, source.clearcoat.clearcoat_roughness_texture, false);

			material.m_ClearcoatNormalTexture = ImportTextureSlot(context, source.clearcoat.clearcoat_normal_texture, false);
		}
	}

	// Transmission and volume extensions.
	void ImportTransmissionAndVolume(ImportContext& context, const cgltf_material& source, render::ModelMaterial& material)
	{
		if (source.has_transmission)
		{
			material.m_TransmissionFactor = source.transmission.transmission_factor;
		}

		if (source.has_volume)
		{
			material.m_ThicknessFactor = source.volume.thickness_factor;
			material.m_AttenuationDistance = source.volume.attenuation_distance > 0.0f
				? std::fmin(source.volume.attenuation_distance, render::NO_ATTENUATION_DISTANCE)
				: render::NO_ATTENUATION_DISTANCE;
			std::memcpy(material.m_AttenuationColor, source.volume.attenuation_color, sizeof material.m_AttenuationColor);
		}

		ImportTransmissionTextures(context, source, material);
	}

	// Imports sheen and warns about the extensions that are recognised but not imported.
	void WarnUnsupportedExtensions(ImportContext& context, const cgltf_material& source, render::ModelMaterial& material)
	{
		const auto warnNotImported = [&](bool isPresent, const char* extension)
		{
			if (isPresent)
			{
				Warn(context, "material '" + material.m_Name + "' uses " + extension + ", which is not imported");
			}
		};

		ImportSheen(context, source, material);
		warnNotImported(source.has_iridescence, "KHR_materials_iridescence");
		warnNotImported(source.has_anisotropy, "KHR_materials_anisotropy");
		warnNotImported(source.has_diffuse_transmission, "KHR_materials_diffuse_transmission");
		warnNotImported(source.has_dispersion, "KHR_materials_dispersion");

		warnNotImported(source.unlit != 0, "KHR_materials_unlit");
	}

	void ImportMaterials(ImportContext& context)
	{
		const cgltf_data& data = *context.m_GLTF;

		for (cgltf_size i = 0; i < data.materials_count; ++i)
		{
			const cgltf_material& source = data.materials[i];
			render::ModelMaterial material;
			material.m_Name = source.name != nullptr ? source.name : "";
			ImportBaseMaterial(context, source, material);
			ImportShadingExtensions(context, source, material);
			ImportTransmissionAndVolume(context, source, material);
			WarnUnsupportedExtensions(context, source, material);
			context.m_Model->m_Materials.push_back(material);
		}
	}

	// Points the data slot at a linear copy of its sRGB image, appending the copy the first time the image is met.
	void GiveSlotLinearImage(ImportContext& context, render::ModelTextureSlot& slot, std::vector<u32>& linearCopyOfImage)
	{
		render::ModelAsset& model = *context.m_Model;
		const u32 source = slot.m_Image;

		if (source == render::NO_MODEL_INDEX || !model.m_Images[source].m_IsSrgb)
		{
			return;
		}

		if (linearCopyOfImage[source] == render::NO_MODEL_INDEX)
		{
			linearCopyOfImage[source] = static_cast<u32>(model.m_Images.size());
			model.m_Images.emplace_back();
			context.m_DerivedImages.push_back({ .m_Source = source });
		}

		slot.m_Image = linearCopyOfImage[source];
	}

	// A ModelImage has one colour space (m_IsSrgb), and its mip chain and GPU format follow it.
	//
	// Second copy:
	//   - An image that one slot reads as sRGB colour and another as linear data gets a second ModelImage.
	//     An example is emissive and occlusion.
	//   - The data slots point at a linear copy appended to ModelAsset::m_Images.
	//   - m_SpecularTexture is not in the list: the shader reads only its alpha, which sRGB does not convert.
	//     So it can share the colour image.
	//
	// When:
	//   - Runs after ImportMaterials (every colour use is marked by then).
	//   - The pixels are copied once the images are decoded.
	void GiveDataSlotsLinearImages(ImportContext& context)
	{
		render::ModelAsset& model = *context.m_Model;
		std::vector<u32> linearCopyOfImage(model.m_Images.size(), render::NO_MODEL_INDEX);

		for (render::ModelMaterial& material : model.m_Materials)
		{
			render::ModelTextureSlot* const linearSlots[] =
			{
				&material.m_MetallicRoughnessTexture,
				&material.m_NormalTexture,
				&material.m_OcclusionTexture,
				&material.m_ClearcoatTexture,
				&material.m_ClearcoatRoughnessTexture,
				&material.m_ClearcoatNormalTexture,
				&material.m_TransmissionTexture,
			};

			for (render::ModelTextureSlot* const slot : linearSlots)
			{
				GiveSlotLinearImage(context, *slot, linearCopyOfImage);
			}
		}
	}

	// Whether `uri` (already percent-decoded) names a file inside the model's folder.
	//
	// Accepted:
	//   - A relative path whose ".." steps never climb above the folder.
	//
	// Refused:
	//   - Absolute paths ("/x", "C:/x").
	//   - UNC paths ("//host/share", "\\host\share").
	//   - Any other scheme ("file:", "http:") and drive-relative names.
	//
	// Limits:
	//   - The check is on the text alone.
	//   - A symbolic link inside the folder that points outside it is followed (whoever made the folder put it there).
	//
	// Output:
	//   - `normalized` receives the path with "." and ".." steps resolved and '/' separators ("sub/../a.png" -> "a.png").
	//   - That is the path to open.
	//   - Why: Windows resolves ".." on the text, but POSIX walks through each folder.
	//   - So "sub/.." fails there when "sub" does not exist.
	bool NormalizeURIInsideModelFolder(const std::string& uri, std::string& normalized)
	{
		normalized.clear();

		if (uri.empty())
		{
			return false;
		}

		const bool hasScheme = uri.find(':') != std::string::npos;

		if (uri[0] == '/' || uri[0] == '\\' || hasScheme)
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
			const bool isParentStep = part == "..";
			const bool isCurrentStep = part == ".";
			const bool isEmptyPart = part.empty();
			const bool isPathEmpty = parts.empty();

			if (isParentStep && isPathEmpty)
			{
				return false;
			}

			if (isParentStep)
			{
				parts.pop_back();
			}
			else if (!isEmptyPart && !isCurrentStep)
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

	void DecodeJSONString(char* text)
	{
		if (text != nullptr)
		{
			cgltf_decode_string(text);
		}
	}

	// cgltf hands back strings as the file spells them: the JSON escapes (\u00fc, \/) are the caller's to decode. Only the
	// strings this importer reads; decoding shortens them in place.
	void DecodeImportedStrings(cgltf_data& data)
	{
		DecodeJSONString(data.asset.copyright);

		for (cgltf_size i = 0; i < data.buffers_count; ++i)
		{
			DecodeJSONString(data.buffers[i].uri);
		}

		for (cgltf_size i = 0; i < data.images_count; ++i)
		{
			DecodeJSONString(data.images[i].uri);
		}

		for (cgltf_size i = 0; i < data.materials_count; ++i)
		{
			DecodeJSONString(data.materials[i].name);
		}

		for (cgltf_size i = 0; i < data.nodes_count; ++i)
		{
			DecodeJSONString(data.nodes[i].name);
		}
	}

	// The model's folder for cgltf_load_buffers' file reads (cgltf_file_options::user_data), and why a read failed (cgltf stops
	// at the first one).
	struct BufferFileScope
	{
		const std::string* m_BaseDirectory = nullptr;
		std::string m_Error;
		core::Allocator m_Allocator = core::HeapAllocator(); // the file's bytes before cgltf's copy
	};

	// cgltf's file reader for external buffers, refusing a path that leaves the model's folder. cgltf hands over the joined
	// path (base directory + percent-decoded URI), so the URI is the part after the base directory.
	cgltf_result ReadBufferFileInsideModelFolder
	(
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
		const std::string uri = fullPath.compare(0, base.size(), base) == 0
			? fullPath.substr(base.size())
			: fullPath;
		std::string normalized;

		if (!NormalizeURIInsideModelFolder(uri, normalized))
		{
			scope.m_Error = "a buffer URI ('" + uri + "') is outside the model's folder and was not read";

			return cgltf_result_file_not_found;
		}

		// Not cgltf's own reader: its fopen reads the UTF-8 path in the ANSI code page on Windows.
		const std::string normalizedPath = base + normalized;
		core::Array<u8> bytes(scope.m_Allocator);

		if (!platform::TryReadWholeFile(normalizedPath.c_str(), bytes, render::MAX_MODEL_FILE_BYTES))
		{
			scope.m_Error = "a buffer file ('" + normalized + "') was not found or could not be read";

			return cgltf_result_file_not_found;
		}

		// As cgltf's reader: a nonzero *size is the byte count asked for.
		const size_t fileSize = static_cast<size_t>(bytes.m_Count);
		const size_t wanted = *size != 0 ? static_cast<size_t>(*size) : fileSize;

		if (fileSize < wanted)
		{
			scope.m_Error = "a buffer file ('" + normalized + "') is shorter than the glTF file says";

			return cgltf_result_io_error;
		}

		// An empty file with no length asked for: there is no buffer to hand over (a glTF buffer has at least 1 byte).
		if (wanted == 0)
		{
			return cgltf_result_data_too_short;
		}

		void* const copy = memoryOptions->alloc_func(memoryOptions->user_data, wanted);

		if (copy == nullptr)
		{
			return cgltf_result_out_of_memory;
		}

		std::memcpy(copy, bytes.m_Items, wanted);
		*size = wanted;
		*data = copy;

		return cgltf_result_success;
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

	// True when the header of a data URI ("data:<media type>;base64") ends with ";base64".
	bool EndsWithBase64Mark(std::string_view header)
	{
		constexpr std::string_view BASE64_MARK = ";base64";

		if (header.size() < BASE64_MARK.size())
		{
			return false;
		}

		const std::string_view ending = header.substr(header.size() - BASE64_MARK.size());

		return ending == BASE64_MARK;
	}

	// True when a buffer states more bytes than the base64 text of its data URI can hold. cgltf takes memory for the stated
	// length before it reads the text, so such a buffer is refused first.
	bool IsAnyDataURIBufferTooShort(const cgltf_data& gltf)
	{
		for (cgltf_size i = 0; i < gltf.buffers_count; ++i)
		{
			const cgltf_buffer& buffer = gltf.buffers[i];
			const bool isDataURI = buffer.uri != nullptr && std::strncmp(buffer.uri, "data:", 5) == 0;
			const char* const comma = isDataURI ? std::strchr(buffer.uri, ',') : nullptr;

			if (comma == nullptr)
			{
				continue; // cgltf reads the others, and refuses a data URI without data
			}

			constexpr size_t CHARACTERS_PER_GROUP = 4; // 4 characters carry 3 bytes
			constexpr size_t BYTES_PER_GROUP = 3;
			const size_t largestBytes = (std::strlen(comma + 1) / CHARACTERS_PER_GROUP + 1) * BYTES_PER_GROUP;

			if (buffer.size > largestBytes)
			{
				return true;
			}
		}

		return false;
	}

	bool LoadBuffers(const cgltf_options& options, cgltf_data& gltf, const char* path)
	{
		if (IsAnyDataURIBufferTooShort(gltf))
		{
			return false;
		}

		return cgltf_load_buffers(&options, &gltf, path) == cgltf_result_success;
	}

	// Decodes the base64 payload of the data URI `uri` with the context's allocator. On success `encoded` points into
	// `allocated` (the caller frees it); otherwise `refusal` says why not.
	void ReadDataURIImage
	(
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
		// without a comma the header is empty, so it never ends with the mark
		const std::string_view header(uri, comma != nullptr ? static_cast<size_t>(comma - uri) : 0);
		const bool isBase64 = EndsWithBase64Mark(header);

		if (!isBase64)
		{
			refusal = " is a data URI without base64 data";

			return;
		}

		size_t decodedSize = 0;
		const bool isSizeKnown = DecodedBase64Size(comma + 1, std::strlen(comma + 1), decodedSize);

		if (!isSizeKnown || decodedSize == 0)
		{
			refusal = " is a data URI whose base64 text has an impossible length";

			return;
		}

		core::LibraryAllocator adaptor{ .m_Allocator = context.m_Allocator };
		cgltf_options options = {};
		options.memory =
		{
			.alloc_func = core::CgltfAllocate,
			.free_func = core::CgltfFree,
			.user_data = &adaptor,
		};

		if (cgltf_load_buffer_base64(&options, decodedSize, comma + 1, &allocated) == cgltf_result_success)
		{
			encoded = static_cast<const u8*>(allocated);
			encodedSize = decodedSize;
		}
	}

	// Reads the file `uri` names (relative to the model's folder) into `bytes`; `encoded` then points at them.
	void ReadFileImage
	(
		const ImportContext& context,
		const char* uri,
		core::Array<u8>& bytes,
		const u8*& encoded,
		size_t& encodedSize,
		std::string& refusal
	)
	{
		std::string relative = uri;
		cgltf_decode_uri(relative.data());
		relative.resize(std::strlen(relative.c_str()));
		std::string normalized;

		if (!NormalizeURIInsideModelFolder(relative, normalized))
		{
			refusal = " ('" + relative + "') is outside the model's folder and was not read";
		}
		else if (platform::TryReadWholeFile
		(
			(context.m_BaseDirectory + normalized).c_str(),
			bytes,
			render::MAX_IMAGE_FILE_BYTES
		))
		{
			encoded = bytes.m_Items;
			encodedSize = static_cast<size_t>(bytes.m_Count);
		}
		else
		{
			refusal = " ('" + relative + "') was not found or could not be read";
		}
	}

	// Adds the RGBA8 pixels of an image of `width` x `height` to `neededBytes`; false when the import's budget does not hold
	// them. Every image is counted, so whether the total passes the budget does not depend on the order of the decodes.
	bool TakeImageBytes(std::atomic<u64>& neededBytes, u64 maxBytes, u32 width, u32 height)
	{
		const u64 bytes = u64{ width } * height * RGBA_CHANNELS;

		return neededBytes.fetch_add(bytes) + bytes <= maxBytes;
	}

	// True for an image that only an extension names (WebP, KTX2) beside a PNG or JPEG in the same texture: the other one is
	// shown, so nothing is lost when this one is left out.
	bool IsAlternativeImage(const cgltf_data& data, const cgltf_image& image)
	{
		bool isAlternative = false;

		for (cgltf_size i = 0; i < data.textures_count; ++i)
		{
			const cgltf_texture& texture = data.textures[i];

			if (texture.image == &image)
			{
				return false;
			}

			if (texture.webp_image != &image && texture.basisu_image != &image)
			{
				continue;
			}

			if (texture.image == nullptr)
			{
				return false;
			}

			isAlternative = true;
		}

		return isAlternative;
	}

	// Decodes the bytes of image `index` (embedded in a buffer view, a data URI or a file next to the model) into RGBA8. Safe to
	// run for different images at the same time: it writes only its own ModelImage and returns its warning (empty = none).
	std::string ImportImage(const ImportContext& context, cgltf_size index, std::atomic<u64>& neededBytes)
	{
		const cgltf_image& source = context.m_GLTF->images[index];

		if (IsAlternativeImage(*context.m_GLTF, source))
		{
			return {};
		}

		render::ModelImage& image = context.m_Model->m_Images[index];
		const std::string name = std::string("image ") + std::to_string(index);
		core::Array<u8> bytes(context.m_Allocator);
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
		else if (source.uri != nullptr)
		{
			const bool isDataURI = std::strncmp(source.uri, "data:", 5) == 0;

			if (isDataURI)
			{
				ReadDataURIImage(context, source.uri, allocated, encoded, encodedSize, refusal);
			}
			else
			{
				ReadFileImage(context, source.uri, bytes, encoded, encodedSize, refusal);
			}
		}

		u32 width = 0;
		u32 height = 0;
		const bool hasEncodedBytes = encoded != nullptr && encodedSize != 0;
		bool isTooLarge = false;
		bool isOverBudget = false;

		if (hasEncodedBytes)
		{
			const bool isSizeRead = render::ReadImageSize(encoded, encodedSize, width, height);

			isTooLarge = isSizeRead && u64{ width } * height > render::MAX_DECODED_IMAGE_PIXELS;

			if (isSizeRead && !isTooLarge)
			{
				isOverBudget = !TakeImageBytes(neededBytes, context.m_MaxImageBytes, width, height);
			}
		}

		if (isTooLarge)
		{
			refusal = " is " + std::to_string(width) + " x " + std::to_string(height) + " pixels, larger than the " +
				std::to_string(render::MAX_DECODED_IMAGE_PIXELS) + " pixels an image may have, and was not decoded";
		}
		else if (hasEncodedBytes && !isOverBudget) // over it, the whole import is refused
		{
			render::DecodeLdrImage(encoded, encodedSize, image.m_Width, image.m_Height, image.m_Rgba, context.m_Allocator);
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
				") could not be decoded (only PNG and JPEG with sides of at most " +
				std::to_string(render::MAX_DECODED_IMAGE_SIDE) + " pixels are supported)";
		}

		return {};
	}

	// The vertex a corner of a flat face uses: `vertex` itself while it has no normal yet, or it or a copy of it with the same
	// normal, or else a new copy with the face's normal. The copies of one vertex form a list through `nextCopy`.
	u32 VertexWithFlatNormal
	(
		render::ModelPrimitive& primitive,
		std::span<u32> nextCopy,
		u32 vertex,
		const core::Vec3& faceNormal
	)
	{
		std::vector<render::Vertex>& vertices = primitive.m_Mesh.m_Vertices;
		u32 candidate = vertex;

		for (u32 i = 0; i < MAX_COMPARED_VERTEX_COPIES && candidate != NO_VERTEX_COPY; ++i)
		{
			f32(&stored)[3] = vertices[candidate].m_Normal;
			const core::Vec3 normal =
			{
				.x = stored[0],
				.y = stored[1],
				.z = stored[2],
			};

			if (Dot(normal, normal) == 0.0f)
			{
				stored[0] = faceNormal.x;
				stored[1] = faceNormal.y;
				stored[2] = faceNormal.z;

				return candidate;
			}

			if (Dot(normal, faceNormal) >= MIN_SAME_NORMAL_COSINE)
			{
				return candidate;
			}

			candidate = nextCopy[candidate];
		}

		const u32 copy = static_cast<u32>(vertices.size());
		render::Vertex copiedVertex = vertices[vertex];
		copiedVertex.m_Normal[0] = faceNormal.x;
		copiedVertex.m_Normal[1] = faceNormal.y;
		copiedVertex.m_Normal[2] = faceNormal.z;
		vertices.push_back(copiedVertex);

		if (!primitive.m_SecondUv.empty())
		{
			const size_t first = static_cast<size_t>(vertex) * render::MODEL_SECOND_UV_FLOATS;
			const f32 u = primitive.m_SecondUv[first];
			const f32 v = primitive.m_SecondUv[first + 1];
			primitive.m_SecondUv.push_back(u);
			primitive.m_SecondUv.push_back(v);
		}

		// Right behind the vertex itself, so the next face finds the newest copies first.
		nextCopy[copy] = nextCopy[vertex];
		nextCopy[vertex] = copy;

		return copy;
	}

	// The normal of a face as long as twice its area; (0, 0, 0) for one without an area.
	core::Vec3 FaceNormalOf(const render::MeshGeometry& mesh, size_t firstIndex)
	{
		core::Vec3 corners[3];

		for (size_t corner = 0; corner < 3; ++corner)
		{
			const f32* position = mesh.m_Vertices[mesh.m_Indices[firstIndex + corner]].m_Position;
			corners[corner] =
			{
				.x = position[0],
				.y = position[1],
				.z = position[2],
			};
		}

		return Cross(corners[1] - corners[0], corners[2] - corners[0]);
	}

	// Gives a primitive that came without normals the flat ones the glTF specification asks for (3.7.2.1): every corner has the
	// normal of its own face, so a vertex between faces of different directions is copied. The file's tangents belong to normals
	// it does not have and are dropped, as the specification says. A vertex that only faces without an area use would keep
	// (0, 0, 0), which the shader normalises into NaN; it gets +Y.
	bool ComputeFlatNormals(render::ModelPrimitive& primitive, core::Allocator allocator)
	{
		render::MeshGeometry& mesh = primitive.m_Mesh;
		primitive.m_Tangents.clear();
		core::Array<u32> nextCopy(allocator);
		// At most one copy per corner.
		const u64 maxVertexCount = static_cast<u64>(mesh.m_Vertices.size()) + mesh.m_Indices.size();
		const bool isCountRepresentable = maxVertexCount < NO_VERTEX_COPY;

		if (!isCountRepresentable)
		{
			return false;
		}

		if (!core::SetCount(nextCopy, maxVertexCount, NO_VERTEX_COPY))
		{
			return false;
		}

		for (size_t i = 0; i + 2 < mesh.m_Indices.size(); i += 3)
		{
			const core::Vec3 areaNormal = FaceNormalOf(mesh, i);
			const bool hasArea = Dot(areaNormal, areaNormal) > MIN_NORMAL_LENGTH_SQUARED;

			if (!hasArea)
			{
				continue;
			}

			const core::Vec3 faceNormal = core::Normalize(areaNormal);

			for (size_t corner = i; corner < i + 3; ++corner)
			{
				mesh.m_Indices[corner] =
					VertexWithFlatNormal(primitive, core::AsSpan(nextCopy), mesh.m_Indices[corner], faceNormal);
			}
		}

		for (render::Vertex& vertex : mesh.m_Vertices)
		{
			const bool hasNormal = vertex.m_Normal[0] != 0.0f || vertex.m_Normal[1] != 0.0f || vertex.m_Normal[2] != 0.0f;

			if (!hasNormal)
			{
				vertex.m_Normal[1] = 1.0f;
			}
		}

		return true;
	}

	// Elements an accessor without a buffer view may have: its values are zeros (plus the sparse substitutes), so the
	// file's size does not bound its count.
	constexpr cgltf_size MAX_ELEMENTS_WITHOUT_BUFFER_VIEW = cgltf_size{ 1 } << 20;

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
	bool IsRangeInside(cgltf_size offset, cgltf_size count, cgltf_size stride, cgltf_size elementBytes, cgltf_size totalBytes)
	{
		if (count == 0)
		{
			return offset <= totalBytes;
		}

		return stride != 0 &&
			offset <= totalBytes &&
			elementBytes <= totalBytes - offset &&
			count - 1 <= (totalBytes - offset - elementBytes) / stride;
	}

	// True when the accessor's elements lie inside its buffer view; an accessor without a view has nothing to check.
	bool IsAccessorRangeInside(const cgltf_accessor& accessor, cgltf_size elementBytes)
	{
		if (accessor.buffer_view == nullptr)
		{
			return true;
		}

		return IsRangeInside(accessor.offset, accessor.count, accessor.stride, elementBytes, accessor.buffer_view->size);
	}

	// cgltf_validate adds and multiplies offsets, strides and counts without overflow checks, then reads index data by
	// them: huge values wrap around and pass. This runs before it and refuses them.
	bool IsEveryRangeInside(const cgltf_data& gltf)
	{
		for (cgltf_size i = 0; i < gltf.buffer_views_count; ++i)
		{
			const cgltf_buffer_view& view = gltf.buffer_views[i];

			if (view.buffer == nullptr)
			{
				return false;
			}

			const bool isViewInside = IsRangeInside(view.offset, view.size, 1, 1, view.buffer->size);

			if (!isViewInside)
			{
				return false;
			}
		}

		for (cgltf_size i = 0; i < gltf.accessors_count; ++i)
		{
			const cgltf_accessor& accessor = gltf.accessors[i];
			const cgltf_size elementBytes = cgltf_calc_size(accessor.type, accessor.component_type);

			const bool isAccessorInside = IsAccessorRangeInside(accessor, elementBytes);

			if (!isAccessorInside)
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
	bool UnpackFloats(const cgltf_accessor& accessor, cgltf_size components, std::vector<f32>& values)
	{
		const cgltf_size wanted = accessor.count * components;
		values.resize(wanted);

		const bool hasExpectedComponents = cgltf_num_components(accessor.type) == components;

		if (!hasExpectedComponents)
		{
			return false;
		}

		const cgltf_size unpackedCount = cgltf_accessor_unpack_floats(&accessor, values.data(), wanted);

		return unpackedCount == wanted;
	}

	bool UnpackFloats(const cgltf_accessor& accessor, cgltf_size components, core::Array<f32>& values)
	{
		const cgltf_size wanted = accessor.count * components;

		if (!core::SetCount(values, wanted))
		{
			return false;
		}

		const bool hasExpectedComponents = cgltf_num_components(accessor.type) == components;

		if (!hasExpectedComponents)
		{
			return false;
		}

		const cgltf_size unpackedCount = cgltf_accessor_unpack_floats(&accessor, values.m_Items, wanted);

		return unpackedCount == wanted;
	}

	bool HasColorAttribute(const cgltf_primitive& primitive)
	{
		for (cgltf_size a = 0; a < primitive.attributes_count; ++a)
		{
			if (primitive.attributes[a].type == cgltf_attribute_type_color)
			{
				return true;
			}
		}

		return false;
	}

	// One warning each for the geometry data the importer has no place for.
	void WarnIgnoredGeometry(ImportContext& context, const cgltf_data& data)
	{
		bool hasColors = false;
		bool hasMorphTargets = false;

		for (cgltf_size m = 0; m < data.meshes_count; ++m)
		{
			for (cgltf_size p = 0; p < data.meshes[m].primitives_count; ++p)
			{
				const cgltf_primitive& primitive = data.meshes[m].primitives[p];
				hasMorphTargets |= primitive.targets_count > 0;
				hasColors |= HasColorAttribute(primitive);
			}
		}

		if (hasColors)
		{
			Warn(context, "vertex colours were ignored");
		}

		if (hasMorphTargets)
		{
			Warn(context, "morph targets were ignored");
		}

		if (data.cameras_count > 0)
		{
			Warn(context, "cameras were ignored");
		}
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
	const char* ReadVertexAttributes
	(
		const PrimitiveAttributes& attributes,
		render::ModelPrimitive& primitive,
		bool& hasNormals,
		core::Allocator allocator
	)
	{
		const cgltf_size vertexCount = attributes.m_Positions->count;
		core::Array<f32> values(allocator);
		render::MeshGeometry& mesh = primitive.m_Mesh;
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

		if (attributes.m_SecondUvs != nullptr && attributes.m_SecondUvs->count == vertexCount)
		{
			const bool areSecondUvsRead = UnpackFloats(*attributes.m_SecondUvs, 2, primitive.m_SecondUv);

			if (!areSecondUvsRead)
			{
				return "TEXCOORD_1";
			}
		}

		const bool hasTangents = attributes.m_Tangents != nullptr &&
			attributes.m_Tangents->count == vertexCount &&
			attributes.m_Tangents->type == cgltf_type_vec4;

		if (hasTangents)
		{
			const bool areTangentsRead = UnpackFloats(*attributes.m_Tangents, 4, primitive.m_Tangents);

			if (!areTangentsRead)
			{
				return "TANGENT";
			}
		}

		return nullptr;
	}

	// Fills the index list of `mesh` (the file's, or 0..n-1 for a primitive without one); returns "index list" when the file's
	// indices could not be read, else nullptr.
	const char* ReadPrimitiveIndices(const cgltf_primitive& source, render::MeshGeometry& mesh, cgltf_size vertexCount)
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

		const bool isCountBacked = IsAccessorCountBacked(*source.indices);

		if (source.indices->buffer_view == nullptr || !isCountBacked)
		{
			return "index list";
		}

		mesh.m_Indices.resize(source.indices->count);

		if (source.indices->count == 0)
		{
			return nullptr;
		}

		const cgltf_size unpackedCount =
			cgltf_accessor_unpack_indices(source.indices, mesh.m_Indices.data(), INDEX_BYTES, source.indices->count);

		if (unpackedCount != source.indices->count)
		{
			return "index list";
		}

		return nullptr;
	}

	// Converts one primitive. Reads only the (already loaded) glTF data and writes only its two outputs, so any number of calls
	// run at once; the reason a primitive is skipped goes to `warning`. False when it is not an indexed or plain triangle list,
	// or an accessor could not be read.
	bool ImportPrimitive
	(
		const cgltf_data& gltf,
		const cgltf_primitive& source,
		render::ModelPrimitive& primitive,
		std::string& warning,
		core::Allocator allocator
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

		render::MeshGeometry& mesh = primitive.m_Mesh;
		bool hasNormals = false;

		if (const char* failed = ReadVertexAttributes(attributes, primitive, hasNormals, allocator))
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
			if (!ComputeFlatNormals(primitive, allocator))
			{
				return unreadable("normals (out of memory)");
			}
		}

		render::ComputeBoundingSphere(mesh);
		primitive.m_Material =
			source.material != nullptr
				? static_cast<u32>(source.material - gltf.materials)
				: render::NO_MODEL_INDEX;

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
		render::LightRecord light;
		light.m_Type = node.light->type == cgltf_light_type_directional ? render::LightType::DIRECTIONAL
			: node.light->type == cgltf_light_type_point                ? render::LightType::POINT
			: render::LightType::SPOT;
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
		{
			.x = -worldFromLocal.m_Values[2],
			.y = -worldFromLocal.m_Values[6],
			.z = -worldFromLocal.m_Values[10],
		};

		light.m_Direction = core::Normalize(along);
		light.m_CastsShadow = light.m_Type == render::LightType::DIRECTIONAL;
		context.m_Model->m_Lights.push_back(light);
	}

	// One instance per primitive of the node's mesh, and a pending slot for each primitive not yet seen.
	void AddMeshInstances(ImportContext& context, const cgltf_node& node, u32 nodeIndex)
	{
		f32 world[16];
		cgltf_node_transform_world(&node, world);
		const core::Affine worldFromLocal = AffineFromColumnMajor(world);
		const size_t meshIndex = static_cast<size_t>(node.mesh - context.m_GLTF->meshes);

		for (cgltf_size p = 0; p < node.mesh->primitives_count; ++p)
		{
			u32& slot = context.m_PrimitiveSlots[context.m_FirstPrimitiveOfMesh[meshIndex] + p];

			if (slot == NO_PENDING_SLOT)
			{
				slot = static_cast<u32>(context.m_PendingPrimitives.size());
				context.m_PendingPrimitives.push_back(&node.mesh->primitives[p]);
			}

			// Until the pending primitives are converted, m_Primitive holds the slot (ConvertPendingPrimitives remaps it).
			const bool isMirrored = core::LinearDeterminant(worldFromLocal) < 0.0f;
			context.m_Model->m_Instances.push_back
			(
				{
					.m_Primitive = slot,
					.m_Node = nodeIndex,
					.m_WorldFromLocal = worldFromLocal,
					.m_IsMirrored = isMirrored,
				}
			);
		}
	}

	// One node without its children; returns its index in ModelAsset::m_Nodes.
	u32 ImportOneNode(ImportContext& context, const cgltf_node& node, u32 parentIndex)
	{
		const u32 nodeIndex = static_cast<u32>(context.m_Model->m_Nodes.size());
		{
			render::ModelNode modelNode;
			modelNode.m_Name = node.name != nullptr ? node.name : "";
			modelNode.m_Parent = parentIndex;

			if (node.has_matrix)
			{
				f32 matrix[16];
				cgltf_node_transform_local(&node, matrix);
				render::DecomposeAffine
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
			AddMeshInstances(context, node, nodeIndex);
		}

		if (node.skin != nullptr)
		{
			Warn
			(
				context,
				"a skin was ignored (the mesh is drawn as it is stored, without its joints: its size or place may be wrong)"
			);
		}

		return nodeIndex;
	}

	// Says once per file that nodes with EXT_mesh_gpu_instancing draw their mesh once and not once per copy.
	void WarnIgnoredInstances(ImportContext& context, const cgltf_data& data)
	{
		cgltf_size nodeCount = 0;
		cgltf_size copyCount = 0;

		for (cgltf_size i = 0; i < data.nodes_count; ++i)
		{
			const cgltf_node& node = data.nodes[i];

			if (node.mesh != nullptr && node.has_mesh_gpu_instancing && node.mesh_gpu_instancing.attributes_count > 0)
			{
				++nodeCount;
				copyCount += node.mesh_gpu_instancing.attributes[0].data->count;
			}
		}

		if (nodeCount > 0)
		{
			Warn
			(
				context,
				"EXT_mesh_gpu_instancing is not imported: " + std::to_string(nodeCount) +
					" mesh(es) drawn once each instead of " +
					std::to_string(copyCount) + " copies"
			);
		}
	}

	struct PendingNode
	{
		const cgltf_node* m_Node = nullptr;
		u32 m_Parent = render::NO_MODEL_INDEX;
	};

	// `root` and everything below it, each node before its children and the children in file order, so parents precede
	// children in ModelAsset::m_Nodes. On its own stack: a file may chain more nodes than the call stack has room for.
	void ImportNodeTree(ImportContext& context, const cgltf_node& root)
	{
		std::vector<PendingNode> pending
		{
			{ .m_Node = &root, .m_Parent = render::NO_MODEL_INDEX },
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

	// Adds up what ImportPrimitive would allocate for every used primitive, before any of it is allocated: many primitives
	// may read one accessor, so the file's size does not bound the total. False, with the error set, over a budget.
	bool IsWithinImportBudget(ImportContext& context)
	{
		cgltf_size totalVertices = 0;
		cgltf_size totalIndices = 0;

		for (const cgltf_primitive* const source : context.m_PendingPrimitives)
		{
			if (source->type != cgltf_primitive_type_triangles)
			{
				continue;
			}

			const PrimitiveAttributes attributes = FindPrimitiveAttributes(*source);

			const bool hasPositions = attributes.m_Positions != nullptr;

			if (!hasPositions)
			{
				continue;
			}

			const bool isPositionCountBacked = IsAccessorCountBacked(*attributes.m_Positions);

			if (!isPositionCountBacked)
			{
				continue;
			}

			const cgltf_size positionCount = attributes.m_Positions->count;
			const bool hasIndicesWithBufferView = source->indices != nullptr && source->indices->buffer_view != nullptr;
			const cgltf_size indexCount = hasIndicesWithBufferView ? source->indices->count : positionCount;
			// without normals ComputeFlatNormals may copy a vertex for every corner that uses it
			const bool hasNormals = attributes.m_Normals != nullptr && attributes.m_Normals->count == positionCount;
			const cgltf_size vertexCount = hasNormals ? positionCount : std::max(positionCount, indexCount);

			if (vertexCount > MAX_IMPORTED_VERTICES - totalVertices)
			{
				context.m_Report->m_Error = "the glTF file has too many vertices";

				return false;
			}

			totalVertices += vertexCount;

			if (indexCount > MAX_IMPORTED_INDICES - totalIndices)
			{
				context.m_Report->m_Error = "the glTF file has too many indices";

				return false;
			}

			totalIndices += indexCount;
		}

		return true;
	}

	// Converts every pending primitive (bounds, normals, index widening: the second expensive part of an import after image
	// decoding), one job each on the caller's job system, inline without one. Each job writes only its own slot; the survivors
	// are numbered in slot order and the instances that point at a skipped primitive are dropped, so the model is identical for
	// every worker count.
	bool ConvertPendingPrimitives(ImportContext& context)
	{
		const u32 count = static_cast<u32>(context.m_PendingPrimitives.size());

		if (!IsWithinImportBudget(context))
		{
			return false;
		}

		std::vector<render::ModelPrimitive> converted(count);
		std::vector<std::string> warnings(count);
		core::Array<u8> isConverted(context.m_Allocator);
		core::Array<u32> finalIndex(context.m_Allocator);
		const bool hasFlags = core::SetCount(isConverted, count);
		const bool hasIndices = core::SetCount(finalIndex, count, render::NO_MODEL_INDEX);
		const bool hasStorage = hasFlags && hasIndices;

		if (!hasStorage)
		{
			context.m_Report->m_Error = "out of memory converting glTF primitives";

			return false;
		}

		const cgltf_data& gltf = *context.m_GLTF;
		const auto convertRange = [&](u32 begin, u32 end, u32)
		{
			for (u32 i = begin; i < end && !IsImportCanceled(context); ++i)
			{
				const bool isPrimitiveConverted =
					ImportPrimitive(gltf, *context.m_PendingPrimitives[i], converted[i], warnings[i], context.m_Allocator);

				isConverted[i] = isPrimitiveConverted ? 1 : 0;
			}
		};

		jobs::ParallelFor(context.m_Jobs, "gltf primitive convert", count, 1, convertRange);

		if (StopsAsCanceled(context))
		{
			return false;
		}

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

		std::vector<render::ModelInstance>& instances = context.m_Model->m_Instances;
		size_t kept = 0;

		for (const render::ModelInstance& instance : instances)
		{
			const u32 index = finalIndex[instance.m_Primitive];

			if (index != render::NO_MODEL_INDEX)
			{
				instances[kept] = instance;
				instances[kept].m_Primitive = index;
				++kept;
			}
		}

		instances.resize(kept);

		return true;
	}

	std::string DirectoryOf(const char* path)
	{
		std::string directory = path;
		const size_t slash = directory.find_last_of("/\\");

		return slash == std::string::npos ? std::string() : directory.substr(0, slash + 1);
	}

	// The texel of `image` nearest to the centre of texel (x, y) of a width x height picture covering the same UV square.
	const u8* NearestTexel(const render::ModelImage& image, u32 x, u32 y, u32 width, u32 height)
	{
		// (x + 0.5) * image width / width, in integers
		const u64 sourceX = (2 * static_cast<u64>(x) + 1) * image.m_Width / (2 * static_cast<u64>(width));

		const u64 sourceY = (2 * static_cast<u64>(y) + 1) * image.m_Height / (2 * static_cast<u64>(height));

		const u64 index =
			std::min<u64>(sourceY, image.m_Height - 1) * image.m_Width +
			std::min<u64>(sourceX, image.m_Width - 1);

		return image.m_Rgba.data() + index * RGBA_CHANNELS;
	}

	// A packed image: the texels of `source`, with `channel` taken from `channelSource`; the larger width and height of both,
	// the longer side halved until the image has at most MAX_DECODED_IMAGE_PIXELS pixels. True when a side was halved.
	bool FillPackedImage
	(
		const render::ModelImage& source,
		const render::ModelImage& channelSource,
		u32 channel,
		render::ModelImage& target
	)
	{
		target.m_Width = std::max(source.m_Width, channelSource.m_Width);
		target.m_Height = std::max(source.m_Height, channelSource.m_Height);
		bool isScaledDown = false;

		while (u64{ target.m_Width } * target.m_Height > render::MAX_DECODED_IMAGE_PIXELS)
		{
			u32& longerSide = target.m_Width >= target.m_Height ? target.m_Width : target.m_Height;
			longerSide = (longerSide + 1) / 2;
			isScaledDown = true;
		}

		target.m_Rgba.resize(static_cast<size_t>(target.m_Width) * target.m_Height * RGBA_CHANNELS);

		for (u32 y = 0; y < target.m_Height; ++y)
		{
			for (u32 x = 0; x < target.m_Width; ++x)
			{
				u8* texel = target.m_Rgba.data() +
					(static_cast<size_t>(y) * target.m_Width + x) * RGBA_CHANNELS;
				std::memcpy(texel, NearestTexel(source, x, y, target.m_Width, target.m_Height), RGBA_CHANNELS);

				texel[channel] = NearestTexel(channelSource, x, y, target.m_Width, target.m_Height)[channel];
			}
		}

		return isScaledDown;
	}

	// Fills one derived image once the file's images are decoded. A packed image takes the larger width and height of its
	// two sources (scaled down when that is more than an image may have), each read at the nearest texel; when either could
	// not be decoded it is a copy of m_Source.
	void FillDerivedImage(ImportContext& context, const DerivedImage& derived, render::ModelImage& target)
	{
		const std::vector<render::ModelImage>& images = context.m_Model->m_Images;
		const render::ModelImage& source = images[derived.m_Source];
		bool isPacked = false;

		if (derived.m_ChannelSource != render::NO_MODEL_INDEX)
		{
			const bool hasSourcePixels = !source.m_Rgba.empty();
			const bool hasChannelPixels = !images[derived.m_ChannelSource].m_Rgba.empty();

			isPacked = hasSourcePixels && hasChannelPixels;
		}

		if (!isPacked)
		{
			target.m_Width = source.m_Width;
			target.m_Height = source.m_Height;
			target.m_Rgba = source.m_Rgba;

			return;
		}

		const bool isScaledDown = FillPackedImage(source, images[derived.m_ChannelSource], derived.m_Channel, target);

		if (isScaledDown)
		{
			Warn
			(
				context,
				"two textures packed into one image were scaled down to " + std::to_string(target.m_Width) + " x " +
					std::to_string(target.m_Height) + " pixels, at most " +
					std::to_string(render::MAX_DECODED_IMAGE_PIXELS) +
					" pixels an image may have"
			);
		}
	}

	// Fills the images appended after the file's `fileImageCount` (DerivedImage), in order. `takenBytes` is what the file's
	// images need; false when those and the derived ones pass the import's budget.
	bool FillDerivedImages(ImportContext& context, u32 fileImageCount, u64 takenBytes)
	{
		for (size_t i = 0; i < context.m_DerivedImages.size() && takenBytes <= context.m_MaxImageBytes; ++i)
		{
			render::ModelImage& target = context.m_Model->m_Images[fileImageCount + i];
			FillDerivedImage(context, context.m_DerivedImages[i], target);
			takenBytes += target.m_Rgba.size();
		}

		return takenBytes <= context.m_MaxImageBytes;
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

	// Decodes every image of the file, then appends the warnings in image order; false (with the error set) when the images
	// need more memory than the import's budget.
	bool DecodeImages(ImportContext& context, const cgltf_data& data)
	{
		// Image decoding is the expensive part of an import: one task per image on the caller's job system (inline without one).
		// Each task writes only its own ModelImage and its own warning slot; the warnings are appended afterwards in image order.
		std::vector<std::string> imageWarnings(data.images_count);
		std::atomic<u64> neededBytes = 0;
		const auto decodeRange = [&](u32 begin, u32 end, u32)
		{
			for (u32 i = begin; i < end && !IsImportCanceled(context); ++i)
			{
				imageWarnings[i] = ImportImage(context, i, neededBytes);
			}
		};

		jobs::ParallelFor(context.m_Jobs, "gltf image decode", static_cast<u32>(data.images_count), 1, decodeRange);

		if (StopsAsCanceled(context))
		{
			return false;
		}

		if (!FillDerivedImages(context, static_cast<u32>(data.images_count), neededBytes.load()))
		{
			context.m_Report->m_Error = "the images of this file need more than " +
				std::to_string(context.m_MaxImageBytes >> 20) + " MiB of memory, so it was not imported";

			return false;
		}

		for (const std::string& warning : imageWarnings)
		{
			if (!warning.empty())
			{
				Warn(context, warning);
			}
		}

		return true;
	}

	// Imports the tree of every node that has no parent.
	void ImportRootNodes(ImportContext& context, const cgltf_data& data)
	{
		for (cgltf_size n = 0; n < data.nodes_count; ++n)
		{
			if (data.nodes[n].parent == nullptr)
			{
				ImportNodeTree(context, data.nodes[n]);
			}
		}
	}

	// The scene that is shown: the file's choice, else its first; null when the file has none (then every root node counts).
	const cgltf_scene* FindShownScene(const cgltf_data& data)
	{
		return data.scene == nullptr && data.scenes_count > 0 ? &data.scenes[0] : data.scene;
	}

	// Imports the node trees of the file's scene (the first one when none is marked), or of every root node without scenes.
	void ImportScene(ImportContext& context, const cgltf_data& data)
	{
		const cgltf_scene* const scene = FindShownScene(data);

		if (scene == nullptr)
		{
			ImportRootNodes(context, data);

			return;
		}

		for (cgltf_size n = 0; n < scene->nodes_count; ++n)
		{
			ImportNodeTree(context, *scene->nodes[n]);
		}
	}

	// Why the import has no instance. A file whose meshes are outside the shown scene gets a message that says so.
	const char* NoInstanceReason(const cgltf_data& data)
	{
		const cgltf_scene* const scene = FindShownScene(data);
		bool isMeshOutside = false;

		for (cgltf_size i = 0; i < data.nodes_count && scene != nullptr; ++i)
		{
			const cgltf_node* root = &data.nodes[i];

			while (root->parent != nullptr)
			{
				root = root->parent;
			}

			cgltf_node** const end = scene->nodes + scene->nodes_count;
			const bool isShown = std::find(scene->nodes, end, root) != end;
			isMeshOutside |= data.nodes[i].mesh != nullptr && !isShown;
		}

		return isMeshOutside
			? "the scene the file shows has no triangle mesh; the file has meshes outside it"
			: "the file contains no triangle mesh";
	}

	bool IsNamed(std::span<const char* const> names, const char* name)
	{
		return std::any_of
		(
			names.begin(),
			names.end(),
			[&](const char* candidate)
			{
				return std::strcmp(candidate, name) == 0;
			}
		);
	}

	// An extension the file only uses is no error, but what it adds to the picture is missing.
	void WarnUnknownExtensions(ImportContext& context, const cgltf_data& data)
	{
		for (cgltf_size i = 0; i < data.extensions_used_count; ++i)
		{
			const char* const used = data.extensions_used[i];
			const bool isMeshopt = std::strcmp(used, render::MESHOPT_EXTENSION_NAME) == 0;
			const bool isImplemented = IsNamed(IMPLEMENTED_EXTENSIONS, used);
			const bool isReported = IsNamed(SEPARATELY_REPORTED_EXTENSIONS, used);

			if (!isMeshopt && !isImplemented && !isReported)
			{
				Warn(context, std::string("the file uses the extension ") + used + ", which is not imported");
			}
		}
	}

	// The error text when cgltf cannot parse the file. An old version and too little memory have their own texts, because the
	// user can act on them.
	const char* ParseFailureText(cgltf_result result)
	{
		switch (result)
		{
			case cgltf_result_legacy_gltf: return "the file is glTF 1.0: only glTF 2.0 is imported, so convert it first";
			case cgltf_result_out_of_memory: return "there is not enough memory to read the glTF file";
			default: return "not a valid glTF file";
		}
	}

	// Reads the JSON and the binary container; false with the reason in `report`.
	bool ParseGLTF
	(
		const cgltf_options& options,
		const void* bytes,
		size_t size,
		cgltf_data*& parsed,
		render::GLTFReport& report
	)
	{
		const cgltf_result result = cgltf_parse(&options, bytes, static_cast<cgltf_size>(size), &parsed);

		if (result != cgltf_result_success)
		{
			report.m_Error = ParseFailureText(result);
		}

		return result == cgltf_result_success;
	}

	bool ImportParsed(ImportContext& context, const cgltf_data& data)
	{
		context.m_GLTF = &data;
		context.m_FirstPrimitiveOfMesh.assign(data.meshes_count, 0);
		u32 primitiveTotal = 0;

		if (!CountPrimitives(context, data, primitiveTotal))
		{
			return false;
		}

		context.m_PrimitiveSlots.assign(primitiveTotal, NO_PENDING_SLOT);
		render::ModelAsset& model = *context.m_Model;

		if (data.asset.copyright != nullptr)
		{
			model.m_Copyright = data.asset.copyright;
		}

		model.m_Images.resize(data.images_count);
		ImportSamplers(context);
		ImportMaterials(context);
		GiveDataSlotsLinearImages(context);

		if (!DecodeImages(context, data))
		{
			return false;
		}

		ImportScene(context, data);

		if (!ConvertPendingPrimitives(context))
		{
			return false;
		}

		if (data.animations_count > 0)
		{
			Warn(context, "animations were ignored");
		}

		if (data.scenes_count > 1)
		{
			Warn(context, "only one of the file's " + std::to_string(data.scenes_count) + " scenes is shown");
		}

		if (data.variants_count > 0)
		{
			Warn(context, "KHR_materials_variants is not imported: the parts have their default materials");
		}

		WarnUnknownExtensions(context, data);

		if (model.m_Lights.size() > render::MAX_SHADER_LIGHTS)
		{
			Warn
			(
				context,
				"the file has " + std::to_string(model.m_Lights.size()) + " lights: only " +
					std::to_string(render::MAX_SHADER_LIGHTS) +
					" lights shine at a time, the panel's own included"
			);
		}

		WarnIgnoredGeometry(context, data);
		WarnIgnoredInstances(context, data);

		if (model.m_Instances.empty())
		{
			context.m_Report->m_Error = NoInstanceReason(data);

			return false;
		}

		if (context.m_Options != nullptr && context.m_Options->m_AreTangentsGenerated)
		{
			// Normal-mapped primitives without tangents in the file get MikkTSpace tangents, as the glTF specification asks.
			context.m_Report->m_Tangents = GenerateModelTangents(model, context.m_Jobs, context.m_Options->m_Cancel);
		}

		if (context.m_Options != nullptr && context.m_Options->m_IsMeshOptimized)
		{
			context.m_Report->m_MeshOptimization =
				OptimizeModel(model, context.m_Options->m_MeshOptions, context.m_Jobs, context.m_Options->m_Cancel);
		}

		if (StopsAsCanceled(context))
		{
			return false;
		}

		ComputeModelBounds(model);

		return true;
	}

	bool IsExtensionImplemented(const char* name, const render::GLTFImportOptions& options)
	{
		const bool isMeshopt = std::strcmp(name, render::MESHOPT_EXTENSION_NAME) == 0;
		const bool isImplemented = IsNamed(IMPLEMENTED_EXTENSIONS, name);

		return isImplemented || (isMeshopt && options.m_AreMeshoptViewsDecoded);
	}

	// The first extension the file requires that this importer does not implement, or nullptr when it implements them all.
	const char* FindUnimplementedExtension(const cgltf_data& parsed, const render::GLTFImportOptions& options)
	{
		for (cgltf_size i = 0; i < parsed.extensions_required_count; ++i)
		{
			const char* required = parsed.extensions_required[i];

			if (!IsExtensionImplemented(required, options))
			{
				return required;
			}
		}

		return nullptr;
	}

	// True when `offset` bytes into the buffer is at an address that is a multiple of the component size. A buffer without
	// data (a meshopt fallback) is judged by the file's offsets alone.
	bool IsAligned(const cgltf_buffer& buffer, cgltf_size offset, cgltf_size componentBytes)
	{
		return componentBytes <= 1 || (reinterpret_cast<std::uintptr_t>(buffer.data) + offset) % componentBytes == 0;
	}

	// The accessor's own elements, their stride and, when sparse, its index and value arrays.
	bool IsAccessorAligned(const cgltf_accessor& accessor)
	{
		const cgltf_size componentBytes = cgltf_component_size(accessor.component_type);
		const cgltf_buffer_view* view = accessor.buffer_view;

		if (view != nullptr)
		{
			const bool isStartAligned = IsAligned(*view->buffer, view->offset + accessor.offset, componentBytes);
			const bool isStrideAligned = componentBytes <= 1 || accessor.stride % componentBytes == 0;

			if (!isStartAligned || !isStrideAligned)
			{
				return false;
			}
		}

		if (!accessor.is_sparse)
		{
			return true;
		}

		const cgltf_accessor_sparse& sparse = accessor.sparse;
		const cgltf_buffer_view& indices = *sparse.indices_buffer_view;
		const cgltf_buffer_view& values = *sparse.values_buffer_view;
		const cgltf_size indexBytes = cgltf_component_size(sparse.indices_component_type);
		const bool areIndicesAligned = IsAligned(*indices.buffer, indices.offset + sparse.indices_byte_offset, indexBytes);
		const bool areValuesAligned = IsAligned(*values.buffer, values.offset + sparse.values_byte_offset, componentBytes);

		return areIndicesAligned && areValuesAligned;
	}

	// glTF requires accessor data to be aligned to its component size, and cgltf reads it through typed pointers: data that
	// is not (a wrong offset or stride, a GLB chunk without its padding) is refused before cgltf_validate reads the indices.
	// Call after IsEveryRangeInside.
	bool IsEveryAccessorAligned(const cgltf_data& gltf)
	{
		for (cgltf_size i = 0; i < gltf.accessors_count; ++i)
		{
			const bool isAligned = IsAccessorAligned(gltf.accessors[i]);

			if (!isAligned)
			{
				return false;
			}
		}

		return true;
	}

	bool ValidateParsedGLTF(cgltf_data& parsed)
	{
		const bool areRangesValid = IsEveryRangeInside(parsed);

		if (!areRangesValid)
		{
			return false;
		}

		const bool areAccessorsAligned = IsEveryAccessorAligned(parsed);

		if (!areAccessorsAligned)
		{
			return false;
		}

		// The names of morph targets are a convention in `extras`, which must not refuse a file: cgltf compares their number with
		// that of the targets. The importer reads neither.
		std::vector<char**> targetNames(parsed.meshes_count);

		for (cgltf_size i = 0; i < parsed.meshes_count; ++i)
		{
			targetNames[i] = std::exchange(parsed.meshes[i].target_names, nullptr);
		}

		const bool isCgltfValid = cgltf_validate(&parsed) == cgltf_result_success;

		for (cgltf_size i = 0; i < parsed.meshes_count; ++i)
		{
			parsed.meshes[i].target_names = targetNames[i]; // cgltf_free releases them
		}

		return isCgltfValid;
	}
} // namespace

namespace render
{
	bool ImportGLTFMemory
	(
		const u8* data,
		u64 size,
		const char* baseDirectory,
		render::ModelAsset& model,
		render::GLTFReport& report,
		const render::GLTFImportOptions& options
	)
	{
		model = render::ModelAsset{};
		report = render::GLTFReport{};
		core::LibraryAllocator adaptor
		{
			.m_Allocator = options.m_Allocator,
		}; // outlives `parsed`: cgltf_free runs below

		cgltf_options parseOptions = {};
		parseOptions.memory =
		{
			.alloc_func = core::CgltfAllocate,
			.free_func = core::CgltfFree,
			.user_data = &adaptor,
		};

		cgltf_data* parsedData = nullptr;

		if (!ParseGLTF(parseOptions, data, size, parsedData, report))
		{
			return false;
		}

		std::unique_ptr<cgltf_data, decltype(&cgltf_free)> parsed(parsedData, &cgltf_free);

		if (const char* required = FindUnimplementedExtension(*parsed, options); required != nullptr)
		{
			report.m_Error =
				std::string("the file requires the extension ") + required + ", which this importer does not implement";

			return false;
		}

		DecodeImportedStrings(*parsed);

		ImportContext context;
		context.m_BaseDirectory = baseDirectory != nullptr ? baseDirectory : "";

		const bool hasBaseDirectory = !context.m_BaseDirectory.empty();
		const char lastCharacter = hasBaseDirectory ? context.m_BaseDirectory.back() : '/';
		const bool hasSeparator = lastCharacter == '/' || lastCharacter == '\\';

		if (hasBaseDirectory && !hasSeparator)
		{
			context.m_BaseDirectory += '/';
		}

		context.m_Report = &report;
		context.m_Model = &model;
		context.m_Jobs = options.m_Jobs;
		context.m_Options = &options;
		context.m_Allocator = options.m_Allocator;
		context.m_MaxImageBytes = options.m_MaxImageBytes;
		// cgltf wants a file path to resolve relative buffer URIs; a placeholder name in the directory does the job.
		const std::string fakePath = context.m_BaseDirectory + "model.gltf";
		// External buffer files are read through a reader that refuses URIs leaving the model's folder, as images are.
		BufferFileScope bufferScope
		{
			.m_BaseDirectory = &context.m_BaseDirectory,
			.m_Error = {},
			.m_Allocator = options.m_Allocator,
		};

		parseOptions.file.read = ReadBufferFileInsideModelFolder;
		parseOptions.file.user_data = &bufferScope;
		bool ok = false;

		if (!LoadBuffers(parseOptions, *parsed, fakePath.c_str()))
		{
			report.m_Error =
				bufferScope.m_Error.empty()
					? "a buffer of the glTF file could not be loaded"
					: bufferScope.m_Error;
		}
		else if (!ValidateParsedGLTF(*parsed))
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

		return ok;
	}

	bool ImportGLTFFile
	(
		const char* path,
		render::ModelAsset& model,
		render::GLTFReport& report,
		const render::GLTFImportOptions& options
	)
	{
		core::Array<u8> bytes(options.m_Allocator);

		bool isRead = false;

		if (path != nullptr)
		{
			isRead = platform::TryReadWholeFile(path, bytes, MAX_MODEL_FILE_BYTES);
		}

		if (!isRead)
		{
			report = render::GLTFReport{};
			report.m_Error = std::string("cannot read ") + (path != nullptr ? path : "(null)");

			return false;
		}

		const bool ok = ImportGLTFMemory(bytes.m_Items, bytes.m_Count, DirectoryOf(path).c_str(), model, report, options);

		if (ok)
		{
			const std::string name = path;
			const size_t slash = name.find_last_of("/\\");
			model.m_Name = slash == std::string::npos ? name : name.substr(slash + 1);
		}

		return ok;
	}
} // namespace render
