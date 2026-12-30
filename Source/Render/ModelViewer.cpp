// Source/Render/ModelViewer.cpp
// The PBR model viewer (ModelViewer.h): creation, size and destruction, environment, lights, shadow and bloom
// settings, camera limits, and ViewerRender, which runs the passes of one frame graph.

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#include "Cull.h" // GetTimeInSeconds
#include "EnvironmentLighting.h"

#include "Core/Hash.h"
#include "Core/Log.h"
#include "Profile/Profile.h"
#include "Render/ModelViewerParts.h"

namespace
{
	// texels on the short side of the smallest bloom level
	constexpr u32 BLOOM_MIN_LEVEL_EDGE = 8;
	constexpr f32 BLOOM_MAX_INTENSITY = 4.0f;
	constexpr f32 BLOOM_MAX_THRESHOLD = 64.0f;
	constexpr f32 BLOOM_MIN_KNEE = 0.01f; // the soft threshold divides by the knee
	constexpr f32 BLOOM_MAX_KNEE = 16.0f;

	// Without its environment the viewer draws nothing (ViewerRender), rather than light the model from textures that
	// hold no data.
	void ReleaseEnvironment(render::ModelViewer& viewer)
	{
		DestroyTexture(*viewer.m_Device, viewer.m_SpecularCube);
		DestroyTexture(*viewer.m_Device, viewer.m_BackgroundCube);
		DestroyTexture(*viewer.m_Device, viewer.m_BrdfLut);
		viewer.m_SpecularCube = {};
		viewer.m_BackgroundCube = {};
		viewer.m_BrdfLut = {};
	}

	// Compiles and runs the frame graph, then submits the frame; fills the timings of the cost from graphStart on.
	bool FinishFrame(render::ViewerFrame& frame, f64 setupStart, f64 graphStart, std::vector<u8>* pixels)
	{
		render::Device& device = frame.m_Device;
		render::ViewerFrameCost& cost = frame.m_Cost;
		render::ModelViewer& viewer = frame.m_Viewer;
		render::FrameGraph& graph = frame.m_Graph;
		render::FrameGraphExecuteResult executed;
		const bool isGraphValid = CompileFrameGraph(graph, viewer.m_FrameGraphPool);
		const f64 recordStart = render::GetTimeInSeconds();
		cost.m_GraphMs = render::GetMilliseconds(graphStart, recordStart) - cost.m_DrawListMs;

		if (isGraphValid)
		{
			// the instance rows and indices must be on the GPU before the passes read them
			FlushUploads(device);
			cost.m_BytesUploaded = device.m_BytesUploadedThisFrame;

			// The viewer's passes have no prepare step and it holds no job system.
			executed = render::ExecuteFrameGraph
			(
				graph,
				viewer.m_FrameGraphPool,
				viewer.m_FrameGraphGpuPool,
				device,
				render::RenderContext{}
			);

			TrimGPUPool(viewer.m_FrameGraphPool, viewer.m_FrameGraphGpuPool, device);
		}
		else
		{
			CORE_LOG_ERROR("render: viewer frame graph invalid: %s", DescribeFrameGraph(graph).c_str());
		}

		const f64 submitStart = render::GetTimeInSeconds();
		cost.m_RecordMs = render::GetMilliseconds(recordStart, submitStart);
		const bool isSubmitted = render::FinishFrameGraph(device, executed, pixels);

		if (!isSubmitted)
		{
			viewer.m_IsInstanceBufferDirty = true; // the copy of the rows may not have run
		}

		const f64 frameEnd = render::GetTimeInSeconds();
		cost.m_SubmitMs = render::GetMilliseconds(submitStart, frameEnd);
		cost.m_TotalMs = render::GetMilliseconds(setupStart, frameEnd);

		return isSubmitted && executed.m_Ok;
	}
} // namespace

namespace render
{
	render::TextureHandle CreateViewerColorTarget(render::Device& device, u32 width, u32 height)
	{
		return CreateTexture
		(
			device,
			{
				.m_DebugName = "ViewerColor",
				.m_Width = width,
				.m_Height = height,
				.m_Format = render::TextureFormat::RGBA8,
			}
		);
	}

	static bool HasAllViewerResources(const render::ModelViewer& viewer)
	{
		const bool hasModelVertexShader = !core::IsNullHandle(viewer.m_ModelVertexShader);
		const bool hasModelFragment = !core::IsNullHandle(viewer.m_ModelFragment);
		const bool hasBackgroundVertex = !core::IsNullHandle(viewer.m_BackgroundVertex);
		const bool hasBackgroundFragment = !core::IsNullHandle(viewer.m_BackgroundFragment);
		const bool hasMaskedFragment = !core::IsNullHandle(viewer.m_MaskedFragment);
		const bool hasModelShaders = hasModelVertexShader && hasModelFragment && hasMaskedFragment;
		const bool hasBackgroundShaders = hasBackgroundVertex && hasBackgroundFragment;
		const bool hasShaders = hasModelShaders && hasBackgroundShaders;

		const bool hasModelPipeline = !core::IsNullHandle(viewer.m_ModelPipeline);
		const bool hasModelPipelineDoubleSided = !core::IsNullHandle(viewer.m_ModelPipelineDoubleSided);
		const bool hasModelPipelineMirrored = !core::IsNullHandle(viewer.m_ModelPipelineMirrored);
		const bool hasModelPipelines = hasModelPipeline && hasModelPipelineDoubleSided && hasModelPipelineMirrored;

		const bool hasMaskedPipeline = !core::IsNullHandle(viewer.m_MaskedPipeline);
		const bool hasMaskedPipelineDoubleSided = !core::IsNullHandle(viewer.m_MaskedPipelineDoubleSided);
		const bool hasMaskedPipelineMirrored = !core::IsNullHandle(viewer.m_MaskedPipelineMirrored);
		const bool hasMaskedPipelines = hasMaskedPipeline && hasMaskedPipelineDoubleSided && hasMaskedPipelineMirrored;

		const bool hasBlendPipeline = !core::IsNullHandle(viewer.m_BlendPipeline);
		const bool hasBlendPipelineDoubleSided = !core::IsNullHandle(viewer.m_BlendPipelineDoubleSided);
		const bool hasBlendPipelineMirrored = !core::IsNullHandle(viewer.m_BlendPipelineMirrored);
		const bool hasBlendPipelines = hasBlendPipeline && hasBlendPipelineDoubleSided && hasBlendPipelineMirrored;

		const bool hasShadowPipeline = !core::IsNullHandle(viewer.m_ShadowPipeline);
		const bool hasShadowMap = !core::IsNullHandle(viewer.m_ShadowMap);
		const bool hasShadowSampler = !core::IsNullHandle(viewer.m_ShadowSampler);
		const bool hasShadowMaskPipeline = !core::IsNullHandle(viewer.m_ShadowMaskPipeline);
		const bool hasShadowResources = hasShadowPipeline && hasShadowMap && hasShadowSampler && hasShadowMaskPipeline;

		const bool hasBackgroundPipeline = !core::IsNullHandle(viewer.m_BackgroundPipeline);
		const bool hasColorTarget = !core::IsNullHandle(viewer.m_ColorTarget);
		const bool hasDefaultWhite = !core::IsNullHandle(viewer.m_DefaultWhite);
		const bool hasDefaultNormal = !core::IsNullHandle(viewer.m_DefaultNormal);
		const bool hasBaseResources = hasBackgroundPipeline && hasColorTarget && hasDefaultWhite && hasDefaultNormal;

		const bool hasBloomBrightPipeline = !core::IsNullHandle(viewer.m_BloomBrightPipeline);
		const bool hasBloomDownPipeline = !core::IsNullHandle(viewer.m_BloomDownPipeline);
		const bool hasBloomUpPipeline = !core::IsNullHandle(viewer.m_BloomUpPipeline);
		const bool hasCompositePipeline = !core::IsNullHandle(viewer.m_CompositePipeline);
		const bool hasPostSampler = !core::IsNullHandle(viewer.m_PostSampler);
		const bool hasBloomPipelines = hasBloomBrightPipeline && hasBloomDownPipeline && hasBloomUpPipeline;
		const bool hasPostResources = hasBloomPipelines && hasCompositePipeline && hasPostSampler;

		const bool hasTransmissionPipeline = !core::IsNullHandle(viewer.m_TransmissionPipeline);
		const bool hasTransmissionPipelineDoubleSided = !core::IsNullHandle(viewer.m_TransmissionPipelineDoubleSided);
		const bool hasTransmissionPipelineMirrored = !core::IsNullHandle(viewer.m_TransmissionPipelineMirrored);
		const bool hasSceneDownPipeline = !core::IsNullHandle(viewer.m_SceneDownPipeline);
		const bool hasSceneAtlasPipeline = !core::IsNullHandle(viewer.m_SceneAtlasPipeline);
		const bool hasTransmissionCore = hasTransmissionPipeline && hasTransmissionPipelineMirrored;
		const bool hasSceneAtlas = hasSceneDownPipeline && hasSceneAtlasPipeline;
		const bool hasTransmission = hasTransmissionCore && hasTransmissionPipelineDoubleSided && hasSceneAtlas;

		const bool hasForwardPipelines = hasModelPipelines && hasMaskedPipelines && hasBlendPipelines;
		const bool hasExtraResources = hasShadowResources && hasPostResources && hasTransmission;

		return hasShaders && hasBaseResources && hasForwardPipelines && hasExtraResources;
	}

	TextureFormat ChooseViewerHDRFormat(const Capabilities& capabilities, ViewerHDRFormat request)
	{
		const bool canUsePacked = capabilities.m_SupportsRg11b10fColor;

		switch (request)
		{
			case ViewerHDRFormat::RGBA16F: return VIEWER_HDR_FORMAT;
			case ViewerHDRFormat::RG11B10F: return canUsePacked ? VIEWER_PACKED_HDR_FORMAT : VIEWER_HDR_FORMAT;
			case ViewerHDRFormat::AUTO: break;
		}

		const bool isTileGpu = HasTier(capabilities, DEVICE_TIER_TRANSIENT);

		return isTileGpu && canUsePacked ? VIEWER_PACKED_HDR_FORMAT : VIEWER_HDR_FORMAT;
	}

	bool CreateModelViewer
	(
		render::ModelViewer& viewer,
		render::Device& device,
		u32 width,
		u32 height,
		const char* shaderDirectory,
		core::Allocator allocator,
		ViewerHDRFormat hdrFormat
	)
	{
		viewer = render::ModelViewer(allocator);
		viewer.m_Device = &device;
		// before any pipeline: every HDR pipeline and frame-graph texture uses it
		viewer.m_HdrFormat = ChooseViewerHDRFormat(device.m_Capabilities, hdrFormat);
		viewer.m_Width = width;
		viewer.m_ShaderDirectory = shaderDirectory;
		viewer.m_Height = height;
		LoadViewerModelShaders(viewer, device, shaderDirectory, allocator);
		LoadViewerPostShaders(viewer, device, shaderDirectory, width, height);
		CreateViewerPostPipelines(viewer, device);
		CreateViewerModelPipelines(viewer, device);
		CreateViewerBackgroundAndDefaults(viewer, device);
		// The pixels of the default textures are uploaded by ViewerSetModel.
		const bool ok = HasAllViewerResources(viewer);

		if (!ok)
		{
			DestroyModelViewer(viewer);
		}

		return ok;
	}

	bool ResizeModelViewer(render::ModelViewer& viewer, u32 width, u32 height)
	{
		if (width == viewer.m_Width && height == viewer.m_Height)
		{
			return true;
		}

		if (viewer.m_Device == nullptr || width == 0 || height == 0)
		{
			return false;
		}

		// The colour target is the only kept resource of the picture's size: depth is a transient of the frame graph.
		const render::TextureHandle resized = CreateViewerColorTarget(*viewer.m_Device, width, height);

		if (core::IsNullHandle(resized))
		{
			return false;
		}

		DestroyTexture(*viewer.m_Device, viewer.m_ColorTarget);
		viewer.m_ColorTarget = resized;
		viewer.m_Width = width;
		viewer.m_Height = height;
		++viewer.m_ContentRevision;

		return true;
	}

	void DestroyModelViewer(render::ModelViewer& viewer)
	{
		if (viewer.m_Device != nullptr)
		{
			render::Device& device = *viewer.m_Device;
			ReleaseModel(viewer);
			DestroyTexture(device, viewer.m_SpecularCube);
			DestroyTexture(device, viewer.m_BackgroundCube);
			DestroyTexture(device, viewer.m_BrdfLut);
			DestroyTexture(device, viewer.m_DefaultWhite);
			DestroyTexture(device, viewer.m_DefaultNormal);
			DestroyTexture(device, viewer.m_ColorTarget);
			DestroyTexture(device, viewer.m_ShadowMap);
			DestroySampler(device, viewer.m_ShadowSampler);
			DestroyGraphicsPipeline(device, viewer.m_ShadowPipeline);
			DestroyShader(device, viewer.m_ShadowVertexShader);
			DestroyShader(device, viewer.m_ShadowFragmentShader);
			DestroyGraphicsPipeline(device, viewer.m_ShadowMaskPipeline);
			DestroyShader(device, viewer.m_ShadowMaskVertexShader);
			DestroyShader(device, viewer.m_ShadowMaskFragmentShader);
			DestroyGraphicsPipeline(device, viewer.m_BlendPipeline);
			DestroyGraphicsPipeline(device, viewer.m_BlendPipelineDoubleSided);
			DestroyGraphicsPipeline(device, viewer.m_BlendPipelineMirrored);
			DestroyLightTable(viewer.m_Lights);
			DestroyGraphicsPipeline(device, viewer.m_ModelPipeline);
			DestroyGraphicsPipeline(device, viewer.m_ModelPipelineDoubleSided);
			DestroyGraphicsPipeline(device, viewer.m_ModelPipelineMirrored);
			DestroyGraphicsPipeline(device, viewer.m_MaskedPipeline);
			DestroyGraphicsPipeline(device, viewer.m_MaskedPipelineDoubleSided);
			DestroyGraphicsPipeline(device, viewer.m_MaskedPipelineMirrored);
			// before the set's fragment shader
			DestroyGraphicsPipeline(device, viewer.m_GraphPipelineMirrored);
			DestroyGraphicsPipeline(device, viewer.m_GraphPipelineDoubleSided);

			DestroyGraphMaterialPipelines(device, viewer.m_GraphPipelines);

			for (const render::TextureHandle texture : viewer.m_GraphTextures)
			{
				DestroyTexture(device, texture);
			}

			DestroyGraphicsPipeline(device, viewer.m_BackgroundPipeline);
			DestroyShader(device, viewer.m_ModelVertexShader);
			DestroyShader(device, viewer.m_ModelFragment);
			DestroyShader(device, viewer.m_MaskedFragment);
			DestroyShader(device, viewer.m_BackgroundVertex);
			DestroyShader(device, viewer.m_BackgroundFragment);
			DestroyGraphicsPipeline(device, viewer.m_BloomBrightPipeline);
			DestroyGraphicsPipeline(device, viewer.m_BloomDownPipeline);
			DestroyGraphicsPipeline(device, viewer.m_BloomUpPipeline);
			DestroyGraphicsPipeline(device, viewer.m_CompositePipeline);
			DestroyGraphicsPipeline(device, viewer.m_TransmissionPipeline);
			DestroyGraphicsPipeline(device, viewer.m_TransmissionPipelineDoubleSided);
			DestroyGraphicsPipeline(device, viewer.m_TransmissionPipelineMirrored);
			DestroyGraphicsPipeline(device, viewer.m_SceneDownPipeline);
			DestroyGraphicsPipeline(device, viewer.m_SceneAtlasPipeline);
			DestroyBehindGlassResources(viewer, device);
			DestroyShader(device, viewer.m_TransmissionFragment);
			DestroyShader(device, viewer.m_SceneDownFragment);
			DestroyShader(device, viewer.m_SceneAtlasFragment);
			DestroySampler(device, viewer.m_PostSampler);
			DestroyShader(device, viewer.m_PostVertexShader);
			DestroyShader(device, viewer.m_BloomBrightFragment);
			DestroyShader(device, viewer.m_BloomDownFragment);
			DestroyShader(device, viewer.m_BloomUpFragment);
			DestroyShader(device, viewer.m_CompositeFragment);
			DestroyGPUPool(viewer.m_FrameGraphGpuPool, device);
		}

		// the allocator stays: the viewer can be created again
		viewer = render::ModelViewer(viewer.m_Allocator);
	}

	bool ViewerSetEnvironment(render::ModelViewer& viewer, const BakedIBL& ibl)
	{
		PROFILE_ZONE("render::ViewerSetEnvironment");

		// a viewer that was destroyed has no device
		if (viewer.m_Device == nullptr)
		{
			return false;
		}

		++viewer.m_ContentRevision;
		ReleaseEnvironment(viewer);
		EnvironmentTextures textures;

		if (!CreateEnvironmentTextures(*viewer.m_Device, ibl, textures))
		{
			return false;
		}

		viewer.m_SpecularCube = textures.m_SpecularCube;
		viewer.m_BackgroundCube = textures.m_BackgroundCube;
		viewer.m_BrdfLut = textures.m_BrdfLut;
		std::memcpy(viewer.m_ShIrradiance, ibl.m_ShIrradiance, sizeof viewer.m_ShIrradiance);
		viewer.m_SpecularMipCount = ibl.m_SpecularMipCount;

		return true;
	}

	render::LightHandle ViewerAddLight(render::ModelViewer& viewer, const render::LightRecord& light)
	{
		return AddLight(viewer.m_Lights, light);
	}

	// Removes every entry equal to `handle` from the array, keeping the order of the others.
	static void EraseLightHandle(core::Array<render::LightHandle>& handles, render::LightHandle handle)
	{
		u64 keptCount = 0;

		for (u64 i = 0; i < handles.m_Count; ++i)
		{
			if (handles[i] == handle)
			{
				continue;
			}

			handles[keptCount] = handles[i];
			++keptCount;
		}

		handles.m_Count = keptCount;
	}

	bool ViewerRemoveLight(render::ModelViewer& viewer, render::LightHandle handle)
	{
		EraseLightHandle(viewer.m_ModelLights, handle);

		return RemoveLight(viewer.m_Lights, handle);
	}

	void ViewerClearLights(render::ModelViewer& viewer)
	{
		ClearLights(viewer.m_Lights);
		core::Clear(viewer.m_ModelLights);
	}

	void ViewerSetModelLightsEnabled(render::ModelViewer& viewer, bool isEnabled)
	{
		for (const render::LightHandle handle : viewer.m_ModelLights)
		{
			if (render::LightRecord* light = render::FindLight(viewer.m_Lights, handle))
			{
				light->m_IsEnabled = isEnabled;
			}
		}
	}

	bool ViewerSetShadowSettings(render::ModelViewer& viewer, const ShadowSettings& settings)
	{
		ShadowSettings clamped = settings;
		clamped.m_PcfRadius = std::min(clamped.m_PcfRadius, MAX_SHADOW_PCF_RADIUS);
		clamped.m_Resolution = std::clamp(clamped.m_Resolution, MIN_VIEWER_SHADOW_RESOLUTION, MAX_VIEWER_SHADOW_RESOLUTION);

		if (clamped.m_Resolution != viewer.m_Shadow.m_Resolution)
		{
			// a viewer that was destroyed has no device to make the new shadow map on
			if (viewer.m_Device == nullptr)
			{
				return false;
			}

			render::Device& device = *viewer.m_Device;
			const render::TextureHandle resized = CreateTexture
			(
				device,
				{
					.m_DebugName = "ViewerShadowMap",
					.m_Width = clamped.m_Resolution,
					.m_Height = clamped.m_Resolution,
					.m_Format = render::TextureFormat::D16,
					.m_IsSampledDepth = true,
				}
			);

			if (core::IsNullHandle(resized))
			{
				return false;
			}

			DestroyTexture(device, viewer.m_ShadowMap);
			viewer.m_ShadowMap = resized;
		}

		viewer.m_Shadow = clamped;

		return true;
	}

	void ViewerSetBloom(render::ModelViewer& viewer, const render::ViewerBloomSettings& settings)
	{
		render::ViewerBloomSettings clamped = settings;
		clamped.m_Threshold = std::clamp(clamped.m_Threshold, 0.0f, BLOOM_MAX_THRESHOLD);
		clamped.m_Knee = std::clamp(clamped.m_Knee, BLOOM_MIN_KNEE, BLOOM_MAX_KNEE);
		clamped.m_Intensity = std::clamp(clamped.m_Intensity, 0.0f, BLOOM_MAX_INTENSITY);
		clamped.m_Scatter = std::clamp(clamped.m_Scatter, 0.0f, 1.0f);
		clamped.m_LevelCount = std::clamp(clamped.m_LevelCount, 1u, render::VIEWER_MAX_BLOOM_LEVELS);
		viewer.m_Bloom = clamped;
	}

	u32 ViewerBloomLevelCount(u32 width, u32 height, u32 requested)
	{
		const u32 shortEdge = std::min(width, height);
		const u32 maxLevelCount = std::min(requested, render::VIEWER_MAX_BLOOM_LEVELS);
		u32 count = 0;

		// Level i has a short side of shortEdge >> (i + 1) texels.
		while (count < maxLevelCount && (shortEdge >> (count + 1)) >= BLOOM_MIN_LEVEL_EDGE)
		{
			++count;
		}

		return count;
	}

	ViewerCamera ClampViewerCamera(const ViewerCamera& view)
	{
		// a value that is not a number fails every comparison, so std::clamp would hand it back unchanged
		const auto clampOrDefault = [](f32 value, f32 lowest, f32 highest, f32 fallback)
		{
			return std::isnan(value) ? fallback : std::clamp(value, lowest, highest);
		};

		const ViewerCamera defaults;
		ViewerCamera clamped = view;
		clamped.m_Yaw = std::isfinite(view.m_Yaw) ? view.m_Yaw : defaults.m_Yaw;
		clamped.m_Pitch = clampOrDefault(view.m_Pitch, -CAMERA_ELEVATION_LIMIT, CAMERA_ELEVATION_LIMIT, defaults.m_Pitch);

		clamped.m_DistanceScale = clampOrDefault
		(
			view.m_DistanceScale,
			VIEWER_ACCEPTED_MIN_DISTANCE_SCALE,
			VIEWER_ACCEPTED_MAX_DISTANCE_SCALE,
			defaults.m_DistanceScale
		);

		clamped.m_FieldOfView = clampOrDefault
		(
			view.m_FieldOfView,
			VIEWER_ACCEPTED_MIN_FIELD_OF_VIEW,
			VIEWER_ACCEPTED_MAX_FIELD_OF_VIEW,
			defaults.m_FieldOfView
		);

		return clamped;
	}

	u64 HashViewerPicture(const render::ModelViewer& viewer, const render::ViewerCamera& requestedView)
	{
		const ViewerCamera view = ClampViewerCamera(requestedView); // the picture is rendered from the clamped camera

		// ModelViewer.h lists the inputs; an input added to ViewerRender is added there and here.
		const auto handleNumber = [](auto handle)
		{
			return (static_cast<u64>(handle.m_Index) << 32) | handle.m_Generation;
		};

		const bool hasGraphPipelines = IsComplete(viewer.m_GraphPipelines);
		const bool usesGraphMaterial = viewer.m_UsesGraphMaterial && hasGraphPipelines;

		const u64 numbers[] =
		{
			viewer.m_Width,
			viewer.m_Height,
			viewer.m_ContentRevision,
			viewer.m_Draws.m_Count,
			viewer.m_UsesLods,
			std::bit_cast<u32>(viewer.m_LodMaxErrorPixels),
			usesGraphMaterial,
			viewer.m_GraphPipelines.m_BlobHash,
			handleNumber(viewer.m_GraphPipelines.m_Pipeline),
			handleNumber(viewer.m_GraphPipelineMirrored),
			handleNumber(viewer.m_GraphPipelineDoubleSided),
			viewer.m_Shadow.m_IsEnabled,
			viewer.m_Shadow.m_Resolution,
			viewer.m_Shadow.m_PcfRadius,
			handleNumber(viewer.m_ColorTarget),
			handleNumber(viewer.m_ShadowMap),
			handleNumber(viewer.m_SpecularCube),
			handleNumber(viewer.m_BackgroundCube),
			handleNumber(viewer.m_BrdfLut),
			handleNumber(viewer.m_DefaultWhite),
			handleNumber(viewer.m_DefaultNormal),
			viewer.m_SpecularMipCount,
			viewer.m_Bloom.m_IsEnabled,
			viewer.m_Bloom.m_LevelCount,
			handleNumber(viewer.m_PostSampler),
		};

		u64 hash = core::HashBytes64(numbers, sizeof numbers);

		for (const render::TextureHandle texture : viewer.m_GraphTextures)
		{
			const u64 number[] = { handleNumber(texture) };
			hash = core::HashBytes64(number, sizeof number, hash);
		}

		const f32 values[] =
		{
			view.m_Yaw,
			view.m_Pitch,
			view.m_DistanceScale,
			view.m_FieldOfView,
			view.m_Exposure,
			view.m_EnvironmentRotation,
			view.m_BackgroundPeak,
			viewer.m_Shadow.m_DepthBiasTexels,
			viewer.m_Shadow.m_NormalBiasTexels,
			viewer.m_Bloom.m_Threshold,
			viewer.m_Bloom.m_Knee,
			viewer.m_Bloom.m_Intensity,
			viewer.m_Bloom.m_Scatter,
			viewer.m_BoundingSphere.m_Center.x,
			viewer.m_BoundingSphere.m_Center.y,
			viewer.m_BoundingSphere.m_Center.z,
			viewer.m_BoundingSphere.m_Radius,
		};

		hash = core::HashBytes64(values, sizeof values, hash);
		const std::vector<f32>& graphParameters = viewer.m_GraphCompile.m_Parameters;
		hash = core::HashBytes64(graphParameters.data(), graphParameters.size() * sizeof(f32), hash);

		// The rows are rows of floats without padding, and PackLights zeroes the unused ones.
		render::ShaderLights lights;
		render::PackLights(viewer.m_Lights, lights);
		const u64 lightCount[] = { lights.m_Count };
		hash = core::HashBytes64(lightCount, sizeof lightCount, hash);

		return core::HashBytes64(lights.m_Lights, sizeof lights.m_Lights, hash);
	}

	bool ViewerRender(render::ModelViewer& viewer, const render::ViewerCamera& requestedView, std::vector<u8>* pixels)
	{
		PROFILE_ZONE("render::ViewerRender");

		// a viewer that was destroyed has no device
		if (viewer.m_Device == nullptr)
		{
			return false;
		}

		// documented ranges, never NaN matrices
		const render::ViewerCamera view = render::ClampViewerCamera(requestedView);

		render::Device& device = *viewer.m_Device;

		const bool isSpecularNull = core::IsNullHandle(viewer.m_SpecularCube);

		if (viewer.m_Draws.m_Count == 0 || isSpecularNull)
		{
			return false;
		}

		ViewerFrame frame(device, viewer);
		render::ViewerFrameCost& cost = frame.m_Cost;
		cost = {};
		const f64 setupStart = render::GetTimeInSeconds();
		SetUpCamera(frame, view);
		FillFrameConstants(frame, view);
		ViewerPollGraphMaterial(viewer);
		frame.m_UsesGraphMaterial = viewer.m_UsesGraphMaterial && IsComplete(viewer.m_GraphPipelines);

		const f64 beginFrameStart = render::GetTimeInSeconds();
		cost.m_SetupMs = GetMilliseconds(setupStart, beginFrameStart);

		if (!BeginFrame(device))
		{
			return false;
		}

		const f64 graphStart = render::GetTimeInSeconds();
		cost.m_BeginFrameMs = GetMilliseconds(beginFrameStart, graphStart);
		BeginFrameGraph(frame);
		BuildFrameDrawLists(frame, view);
		UploadFrameInstances(frame);
		FillTransmissionConstants(frame);
		AddViewerPass(frame);

		if (!frame.m_DrawLists.m_TransmissionBatches.empty())
		{
			AddTransmissionPasses(frame);
		}

		if (!frame.m_DrawLists.m_BlendBatches.empty())
		{
			AddTransparentPass(frame);
		}

		// Post-processing: bloom levels, then the composite.
		FillPostConstants(frame, view);
		AddBloomPasses(frame);
		AddCompositePasses(frame, pixels != nullptr);

		return FinishFrame(frame, setupStart, graphStart, pixels);
	}
} // namespace render
