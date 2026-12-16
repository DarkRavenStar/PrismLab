// Source/Render/UI/MSDFTextRenderer.cpp
// GPU side of the MSDF text on the Device command API (both backends): see MSDFTextRenderer.h and Shaders/MSDFText.hlsl.
#include "Render/UI/MSDFTextRenderer.h"

#include <cstdio>

#include "SDL3/SDL.h"

#include "Core/Log.h"
#include "Render/ShaderBlobs.h"

namespace
{
	using render::BUFFER_USAGE_INDEX;
	using render::BUFFER_USAGE_VERTEX;
	using render::ChooseIndexType;
	using render::CreateBuffer;
	using render::DestroyBuffer;
	using render::Device;
	using render::INITIAL_GLYPH_CAPACITY;
	using render::MSDFTextRenderer;
	using render::ReadShaderBlobForBackend;
	using render::ShaderHandle;
	using render::ShaderStage;
	using render::TEXT_VERTEX_STRIDE;

	constexpr u32 VERTEX_UNIFORM_SLOT = 0;
	constexpr u32 FRAGMENT_UNIFORM_SLOT = 0;
	constexpr u32 VERTEX_LOCATION_POSITION = 0;
	constexpr u32 VERTEX_LOCATION_UV = 1;
	constexpr u32 VERTEX_LOCATION_COLOR = 2;

	ShaderHandle LoadShader(
		Device& device,
		const char* directory,
		const char* entry,
		ShaderStage stage,
		u32 uniforms,
		u32 samplers
	)
	{
		std::vector<u8> spirv;
		std::vector<u8> dxil;

		if (!ReadShaderBlobForBackend
			(
				directory,
				"MSDFText",
				entry,
				UsesSpirvShaders(device),
				spirv,
				dxil
			))
		{
			return {};
		}

		return CreateShader
		(
			device,
			{ .m_DebugName = entry,
			  .m_Stage = stage,
			  .m_EntryPoint = entry,
			  .m_Spirv = spirv.data(),
			  .m_SpirvSize = static_cast<u32>(spirv.size()),
			  .m_Dxil = dxil.data(),
			  .m_DxilSize = static_cast<u32>(dxil.size()),
			  .m_UniformBufferCount = uniforms,
			  .m_SamplerCount = samplers }
		);
	}

	bool EnsureCapacity(MSDFTextRenderer& renderer, u32 glyphCount)
	{
		if (glyphCount <= renderer.m_GlyphCapacity && !core::IsNullHandle(renderer.m_Vertices) &&
			!core::IsNullHandle(renderer.m_Indices))
		{
			return true;
		}

		Device& device = *renderer.m_Device;
		u32 capacity =
			renderer.m_GlyphCapacity > 0 ? renderer.m_GlyphCapacity : INITIAL_GLYPH_CAPACITY;

		while (capacity < glyphCount)
		{
			capacity *= 2;
		}

		DestroyBuffer(device, renderer.m_Vertices);
		DestroyBuffer(device, renderer.m_Indices);
		// By capacity, not by the glyphs of one call: the type stays with the buffer.
		renderer.m_IndexType =
			ChooseIndexType(static_cast<size_t>(capacity) * ui::VERTICES_PER_GLYPH);

		renderer.m_Vertices = CreateBuffer
		(
			device,
			{ .m_DebugName = "MsdfTextVertices",
			  .m_Size = capacity * ui::VERTICES_PER_GLYPH * TEXT_VERTEX_STRIDE,
			  .m_Usage = BUFFER_USAGE_VERTEX }
		);

		renderer.m_Indices = CreateBuffer
		(
			device,
			{ .m_DebugName = "MsdfTextIndices",
			  .m_Size = capacity * ui::INDICES_PER_GLYPH * IndexBytes(renderer.m_IndexType),
			  .m_Usage = BUFFER_USAGE_INDEX }
		);

		renderer.m_GlyphCapacity = capacity;

		return !core::IsNullHandle(renderer.m_Vertices) &&
			!core::IsNullHandle(renderer.m_Indices);
	}
} // namespace

namespace render
{
	bool CreateMSDFTextRenderer(
		Device& device,
		const char* shaderDirectory,
		const ui::MSDFAtlas& atlas,
		TextureFormat targetFormat,
		MSDFTextRenderer& renderer
	)
	{
		renderer = MSDFTextRenderer{};
		renderer.m_Device = &device;
		renderer.m_Atlas = &atlas;
		renderer.m_VertexShader =
			LoadShader(device, shaderDirectory, "VSMsdfText", ShaderStage::VERTEX, 1, 0);

		renderer.m_FragmentShader =
			LoadShader(device, shaderDirectory, "PSMsdfText", ShaderStage::FRAGMENT, 1, 1);

		if (core::IsNullHandle(renderer.m_VertexShader) ||
			core::IsNullHandle(renderer.m_FragmentShader))
		{
			CORE_LOG_ERROR("render: MSDF text shaders not found in '%s'", shaderDirectory);
			DestroyMSDFTextRenderer(renderer);

			return false;
		}

		GraphicsPipelineDesc pipeline;
		pipeline.m_DebugName = "MSDFText";
		pipeline.m_VertexShader = renderer.m_VertexShader;
		pipeline.m_FragmentShader = renderer.m_FragmentShader;
		pipeline.m_SlotCount = 1;
		pipeline.m_Slots[0] = { .m_Stride = TEXT_VERTEX_STRIDE, .m_IsPerInstance = false };
		pipeline.m_AttributeCount = 3;
		pipeline.m_Attributes[0] =
		{ .m_Location = VERTEX_LOCATION_POSITION,
									 .m_Slot = 0,
									 .m_Format = VertexFormat::FLOAT2,
									 .m_Offset = offsetof(ui::TextVertex, x) };

		pipeline.m_Attributes[1] =
		{ .m_Location = VERTEX_LOCATION_UV,
									 .m_Slot = 0,
									 .m_Format = VertexFormat::FLOAT2,
									 .m_Offset = offsetof(ui::TextVertex, m_U) };

		pipeline.m_Attributes[2] =
		{ .m_Location = VERTEX_LOCATION_COLOR,
									 .m_Slot = 0,
									 .m_Format = VertexFormat::UBYTE4_NORM,
									 .m_Offset = offsetof(ui::TextVertex, m_Color) };

		pipeline.m_ColorFormat = targetFormat;
		pipeline.m_DepthFormat = TextureFormat::NONE;
		pipeline.m_IsDepthTestEnabled = false;
		pipeline.m_IsDepthWriteEnabled = false;
		pipeline.m_IsBackFaceCullingEnabled = false;
		pipeline.m_IsBlendEnabled = true;
		renderer.m_Pipeline = CreateGraphicsPipeline(device, pipeline);
		renderer.m_AtlasTexture = CreateTexture
		(
			device,
			{ .m_DebugName = "MSDFAtlas",
			  .m_Width = atlas.m_Width,
			  .m_Height = atlas.m_Height,
			  .m_Format = TextureFormat::RGBA8,
			  .m_IsSampledOnly = true }
		);

		const bool isPipelineNull = core::IsNullHandle(renderer.m_Pipeline);
		const bool isAtlasNull = core::IsNullHandle(renderer.m_AtlasTexture);

		if (isPipelineNull || isAtlasNull)
		{
			DestroyMSDFTextRenderer(renderer);

			return false;
		}

		const bool isFrameStarted = BeginFrame(device);

		if (!isFrameStarted)
		{
			DestroyMSDFTextRenderer(renderer);

			return false;
		}

		// The atlas holds distances, not colours: RGBA8 UNORM (not sRGB) so the values reach the shader unchanged.
		UploadToTexture
		(
			device,
			renderer.m_AtlasTexture,
			atlas.m_Pixels.data(),
			atlas.m_Width,
			atlas.m_Height
		);

		return EndFrame(device, {}, nullptr);
	}

	void DestroyMSDFTextRenderer(MSDFTextRenderer& renderer)
	{
		if (renderer.m_Device != nullptr)
		{
			Device& device = *renderer.m_Device;
			DestroyBuffer(device, renderer.m_Vertices);
			DestroyBuffer(device, renderer.m_Indices);
			DestroyTexture(device, renderer.m_AtlasTexture);
			DestroyGraphicsPipeline(device, renderer.m_Pipeline);
			DestroyShader(device, renderer.m_VertexShader);
			DestroyShader(device, renderer.m_FragmentShader);
		}

		renderer = MSDFTextRenderer{};
	}

	bool DrawMSDFText(
		MSDFTextRenderer& renderer,
		TextureHandle target,
		const f32 clearColor[4],
		const std::vector<ui::TextVertex>& vertices,
		const ui::TextStyle& style,
		u32 width,
		u32 height
	)
	{
		Device& device = *renderer.m_Device;
		const u32 glyphCount = static_cast<u32>(vertices.size() / ui::VERTICES_PER_GLYPH);

		if (glyphCount > 0)
		{
			if (!EnsureCapacity(renderer, glyphCount))
			{
				return false;
			}

			std::vector<u32> indices(static_cast<size_t>(glyphCount) * ui::INDICES_PER_GLYPH);

			for (u32 glyph = 0; glyph < glyphCount; ++glyph)
			{
				const u32 base = glyph * ui::VERTICES_PER_GLYPH;
				const u32 quad[ui::INDICES_PER_GLYPH] =
				{ base, base + 1, base + 2,
														  base, base + 2, base + 3 };

				for (u32 i = 0; i < ui::INDICES_PER_GLYPH; ++i)
				{
					indices[static_cast<size_t>(glyph) * ui::INDICES_PER_GLYPH + i] = quad[i];
				}
			}

			UploadToBuffer
			(
				device,
				renderer.m_Vertices,
				0,
				vertices.data(),
				static_cast<u32>(vertices.size() * TEXT_VERTEX_STRIDE)
			);

			const std::vector<u8> indexBytes = PackIndices(indices, renderer.m_IndexType);
			UploadToBuffer
			(
				device,
				renderer.m_Indices,
				0,
				indexBytes.data(),
				static_cast<u32>(indexBytes.size())
			);
		}

		FlushUploads(device); // the buffers must be on the GPU before the pass reads them
		RenderPassDesc pass;
		pass.m_DebugName = "MSDFText";
		pass.m_ColorCount = 1;
		pass.m_Colors[0].m_Texture = target;
		pass.m_Colors[0].m_LoadOp = LoadOp::CLEAR;
		pass.m_Colors[0].m_StoreOp = StoreOp::STORE;

		for (u32 channel = 0; channel < 4; ++channel)
		{
			pass.m_Colors[0].m_ClearColor[channel] = clearColor[channel];
		}

		if (!BeginRenderPass(device, pass))
		{
			return false;
		}

		if (glyphCount > 0)
		{
			const f32 viewport[4] =
			{ static_cast<f32>(width),
									  static_cast<f32>(height),
									  0.0f,
									  0.0f };

			const ui::TextUniforms uniforms = ui::BuildTextUniforms(*renderer.m_Atlas, style);
			BindGraphicsPipeline(device, renderer.m_Pipeline);
			BindVertexBuffers(device, 0, &renderer.m_Vertices, 1);
			BindIndexBuffer(device, renderer.m_Indices, renderer.m_IndexType);
			BindFragmentTextures(device, 0, &renderer.m_AtlasTexture, 1);
			PushVertexUniforms(device, VERTEX_UNIFORM_SLOT, viewport, sizeof viewport);
			PushFragmentUniforms(device, FRAGMENT_UNIFORM_SLOT, &uniforms, sizeof uniforms);
			DrawIndexed(device, glyphCount * ui::INDICES_PER_GLYPH, 1, 0, 0, 0);
		}

		EndRenderPass(device);

		return true;
	}
} // namespace render
