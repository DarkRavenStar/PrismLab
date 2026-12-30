// Source/Render/RendererEnvironment.cpp
// The optional image based lighting of the forward renderer (Renderer.h): its pipelines, textures and the two things a
// frame records with them, the backdrop and the bindings of the lit pipeline. Shaders: ForwardEnvironment.hlsl.

#include <cstring>

#include "Renderer.h"
#include "ShaderBlobs.h"

#include "Core/Log.h"
#include "Profile/Profile.h"

namespace
{
	constexpr u32 ENVIRONMENT_SAMPLER_COUNT = 2; // specular cube, BRDF table

	[[nodiscard]] render::ShaderHandle LoadEnvironmentShader
	(
		render::Device& device,
		core::Allocator allocator,
		const char* directory,
		const char* entry,
		render::ShaderStage stage,
		u32 storageBufferCount,
		u32 samplerCount
	)
	{
		render::ShaderBlobBuffers blobs;

		if (!render::ReadShaderBlobForBackend
		(
			directory,
			"ForwardEnvironment",
			entry,
			render::UsesSPIRVShaders(device),
			allocator,
			blobs
		))
		{
			CORE_LOG_WARNING("render: ForwardEnvironment.%s not found in %s", entry, directory);

			return {};
		}

		const render::ShaderHandle shader = render::CreateShader
		(
			device,
			{
				.m_DebugName = entry,
				.m_Stage = stage,
				.m_EntryPoint = entry,
				.m_Spirv = blobs.m_Spirv.data(),
				.m_SpirvSize = static_cast<u32>(blobs.m_Spirv.size()),
				.m_Dxil = blobs.m_Dxil.data(),
				.m_DxilSize = static_cast<u32>(blobs.m_Dxil.size()),
				.m_StorageBufferCount = storageBufferCount,
				.m_UniformBufferCount = 1,
				.m_SamplerCount = samplerCount,
			}
		);

		render::DestroyShaderBlobBuffers(allocator, blobs);

		return shader;
	}

	// The bindless surface pipeline of ForwardEnvironmentBindless.hlsl, when the device runs the forward renderer bindless and
	// the blobs exist. Optional: without it the environment draws the material factors only.
	void CreateBindlessSurfacePipeline(render::Renderer& renderer, const char* directory, core::Allocator allocator)
	{
		render::Device& device = *renderer.m_Device;

		if (core::IsNullHandle(renderer.m_BindlessPipeline))
		{
			return;
		}

		const bool usesAddresses = renderer.m_UsesBufferAddresses;
		const char* entry = usesAddresses ? "PSEnvironmentBindlessAddress" : "PSEnvironmentBindlessHeap";
		render::ShaderBlobBuffers blobs;

		if (!render::ReadShaderBlobForBackend(directory, "ForwardEnvironmentBindless", entry, true, allocator, blobs))
		{
			const char* const message = "render: ForwardEnvironmentBindless.%s not in %s; the environment shows factors only";
			CORE_LOG_WARNING(message, entry, directory);

			return;
		}

		render::RendererEnvironment& environment = renderer.m_Environment;
		environment.m_BindlessSurfaceShader = render::CreateShader
		(
			device,
			{
				.m_DebugName = entry,
				.m_Stage = render::ShaderStage::FRAGMENT,
				.m_EntryPoint = entry,
				.m_Spirv = blobs.m_Spirv.data(),
				.m_SpirvSize = static_cast<u32>(blobs.m_Spirv.size()),
			}
		);

		render::DestroyShaderBlobBuffers(allocator, blobs);

		render::GraphicsPipelineDesc surface =
			render::MakeBindlessForwardPipelineDesc(renderer.m_BindlessVertexShader, environment.m_BindlessSurfaceShader);

		surface.m_DebugName = usesAddresses ? "forwardEnvironmentBindlessAddress" : "forwardEnvironmentBindlessHeap";
		surface.m_DepthFormat = render::ChooseSceneDepthFormat(device.m_Capabilities);
		surface.m_SampleCount = renderer.m_SampleCount;
		environment.m_BindlessSurfacePipeline = render::CreateGraphicsPipeline(device, surface);
	}

	bool CreateEnvironmentPipelines(render::Renderer& renderer, const char* directory, core::Allocator allocator)
	{
		render::Device& device = *renderer.m_Device;
		render::RendererEnvironment& environment = renderer.m_Environment;
		environment.m_SurfaceShader = LoadEnvironmentShader
		(
			device,
			allocator,
			directory,
			"PSEnvironment",
			render::ShaderStage::FRAGMENT,
			1,
			ENVIRONMENT_SAMPLER_COUNT
		);

		environment.m_SkyVertexShader =
			LoadEnvironmentShader(device, allocator, directory, "VSSky", render::ShaderStage::VERTEX, 0, 0);

		environment.m_SkyFragmentShader = LoadEnvironmentShader
		(
			device,
			allocator,
			directory,
			"PSSky",
			render::ShaderStage::FRAGMENT,
			0,
			ENVIRONMENT_SAMPLER_COUNT
		);

		const bool hasSurfaceShader = !core::IsNullHandle(environment.m_SurfaceShader);
		const bool hasSkyVertexShader = !core::IsNullHandle(environment.m_SkyVertexShader);
		const bool hasSkyFragmentShader = !core::IsNullHandle(environment.m_SkyFragmentShader);

		if (!hasSurfaceShader || !hasSkyVertexShader || !hasSkyFragmentShader)
		{
			return false;
		}

		render::GraphicsPipelineDesc surface =
			render::MakeForwardPipelineDesc(renderer.m_VertexShader, environment.m_SurfaceShader);

		surface.m_DebugName = "forwardEnvironment";
		surface.m_DepthFormat = render::ChooseSceneDepthFormat(device.m_Capabilities);
		surface.m_SampleCount = renderer.m_SampleCount; // drawn in the forward passes, like the sky below
		environment.m_SurfacePipeline = render::CreateGraphicsPipeline(device, surface);

		// Drawn first in the forward pass, so the geometry covers it: it neither tests nor writes the pass's depth.
		render::GraphicsPipelineDesc sky;
		sky.m_DebugName = "forwardSky";
		sky.m_DepthFormat = render::ChooseSceneDepthFormat(device.m_Capabilities);
		sky.m_VertexShader = environment.m_SkyVertexShader;
		sky.m_FragmentShader = environment.m_SkyFragmentShader;
		sky.m_IsDepthTestEnabled = false;
		sky.m_IsDepthWriteEnabled = false;
		sky.m_IsBackFaceCullingEnabled = false;
		sky.m_SampleCount = renderer.m_SampleCount;
		environment.m_SkyPipeline = render::CreateGraphicsPipeline(device, sky);
		CreateBindlessSurfacePipeline(renderer, directory, allocator);

		const bool hasSurfacePipeline = !core::IsNullHandle(environment.m_SurfacePipeline);
		const bool hasSkyPipeline = !core::IsNullHandle(environment.m_SkyPipeline);

		return hasSurfacePipeline && hasSkyPipeline;
	}

	// Highest valid mip index for the specular cube; 0 when the count is 0 so u32 subtraction never wraps.
	f32 HighestSpecularMip(u32 mipCount)
	{
		return mipCount > 0 ? static_cast<f32>(mipCount - 1) : 0.0f;
	}

	render::FrameConstantsFragment MakeEnvironmentConstants
	(
		const render::Renderer& renderer,
		const render::ViewParameters& view
	)
	{
		const render::RendererEnvironment& environment = renderer.m_Environment;
		const render::RendererEnvironmentSettings& settings = renderer.m_EnvironmentSettings;
		render::FrameConstantsFragment constants = {};
		constants.m_CameraPosition[0] = view.m_CameraPosition.x;
		constants.m_CameraPosition[1] = view.m_CameraPosition.y;
		constants.m_CameraPosition[2] = view.m_CameraPosition.z;
		std::memcpy(constants.m_Sh, environment.m_ShIrradiance, sizeof constants.m_Sh);
		constants.m_ExposureAndSpecularMip[0] = settings.m_Exposure;
		constants.m_ExposureAndSpecularMip[1] = HighestSpecularMip(environment.m_SpecularMipCount);

		constants.m_ExposureAndSpecularMip[2] = settings.m_Yaw;
		constants.m_ExposureAndSpecularMip[3] = settings.m_BackgroundPeak;

		return constants;
	}
} // namespace

namespace render
{
	bool HasRendererEnvironment(const Renderer& renderer)
	{
		return !core::IsNullHandle(renderer.m_Environment.m_Textures.m_SpecularCube);
	}

	bool HasBindlessEnvironment(const Renderer& renderer)
	{
		const bool hasEnvironment = HasRendererEnvironment(renderer);
		const bool hasPipeline = !core::IsNullHandle(renderer.m_Environment.m_BindlessSurfacePipeline);

		return hasEnvironment && hasPipeline;
	}

	BindlessEnvironmentConstants MakeBindlessEnvironmentConstants(const Renderer& renderer)
	{
		const RendererEnvironment& environment = renderer.m_Environment;
		const RendererEnvironmentSettings& settings = renderer.m_EnvironmentSettings;
		BindlessEnvironmentConstants constants = {};
		std::memcpy(constants.m_Sh, environment.m_ShIrradiance, sizeof constants.m_Sh);
		constants.m_ExposureAndSpecularMip[0] = settings.m_Exposure;
		constants.m_ExposureAndSpecularMip[1] = HighestSpecularMip(environment.m_SpecularMipCount);
		constants.m_ExposureAndSpecularMip[2] = settings.m_Yaw;

		return constants;
	}

	void ClearRendererEnvironment(Renderer& renderer)
	{
		if (renderer.m_Device == nullptr)
		{
			return;
		}

		Device& device = *renderer.m_Device;
		RendererEnvironment& environment = renderer.m_Environment;
		DestroyEnvironmentTextures(device, environment.m_Textures);
		DestroyGraphicsPipeline(device, environment.m_SurfacePipeline);
		DestroyGraphicsPipeline(device, environment.m_SkyPipeline);
		DestroyGraphicsPipeline(device, environment.m_BindlessSurfacePipeline);
		DestroyShader(device, environment.m_BindlessSurfaceShader);
		DestroyShader(device, environment.m_SurfaceShader);
		DestroyShader(device, environment.m_SkyVertexShader);
		DestroyShader(device, environment.m_SkyFragmentShader);
		environment = RendererEnvironment{};
	}

	bool SetRendererEnvironment(Renderer& renderer, const BakedIBL& ibl, const char* shaderDirectory)
	{
		PROFILE_ZONE("render::SetRendererEnvironment");
		ClearRendererEnvironment(renderer);

		if (renderer.m_Device == nullptr)
		{
			ClearRendererEnvironment(renderer);

			return false;
		}

		const bool hasPipelines = CreateEnvironmentPipelines(renderer, shaderDirectory, core::HeapAllocator());

		if (!hasPipelines)
		{
			ClearRendererEnvironment(renderer);

			return false;
		}

		const bool hasTextures = CreateEnvironmentTextures(*renderer.m_Device, ibl, renderer.m_Environment.m_Textures);

		if (!hasTextures)
		{
			ClearRendererEnvironment(renderer);

			return false;
		}

		std::memcpy(renderer.m_Environment.m_ShIrradiance, ibl.m_ShIrradiance, sizeof ibl.m_ShIrradiance);

		// never 0: the frame constants take m_SpecularMipCount - 1 (a baked IBL has at least one mip)
		renderer.m_Environment.m_SpecularMipCount = ibl.m_SpecularMipCount > 0 ? ibl.m_SpecularMipCount : 1;

		return true;
	}

	void RecordEnvironmentSky(Renderer& renderer, const ViewParameters& view)
	{
		Device& device = *renderer.m_Device;
		const EnvironmentTextures& textures = renderer.m_Environment.m_Textures;
		const core::Mat4 inverseViewProjection = InvertMatrix(view.m_ViewProjection);
		const FrameConstantsFragment constants = MakeEnvironmentConstants(renderer, view);
		// The backdrop's own, larger cube when the bake has one.
		const TextureHandle bindings[ENVIRONMENT_SAMPLER_COUNT] =
		{
			core::IsNullHandle(textures.m_BackgroundCube)
				? textures.m_SpecularCube
				: textures.m_BackgroundCube,
			textures.m_BrdfLut,
		};

		BindGraphicsPipeline(device, renderer.m_Environment.m_SkyPipeline);
		PushVertexUniforms(device, 0, &inverseViewProjection, sizeof inverseViewProjection);
		PushFragmentUniforms(device, 0, &constants, sizeof constants);
		BindFragmentTextures(device, 0, bindings, ENVIRONMENT_SAMPLER_COUNT);
		Draw(device, 3, 1, 0, 0);
	}

	void BindEnvironmentSurface(Renderer& renderer, const ViewParameters& view)
	{
		Device& device = *renderer.m_Device;
		const EnvironmentTextures& textures = renderer.m_Environment.m_Textures;
		const FrameConstantsFragment constants = MakeEnvironmentConstants(renderer, view);
		const TextureHandle bindings[ENVIRONMENT_SAMPLER_COUNT] =
		{
			textures.m_SpecularCube,
			textures.m_BrdfLut,
		};

		PushFragmentUniforms(device, 0, &constants, sizeof constants);
		BindFragmentTextures(device, 0, bindings, ENVIRONMENT_SAMPLER_COUNT);
		BindFragmentStorageBuffers(device, 0, &renderer.m_Materials, 1);
	}
} // namespace render
