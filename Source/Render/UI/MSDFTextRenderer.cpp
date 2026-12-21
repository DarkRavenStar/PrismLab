// Source/Render/UI/MSDFTextRenderer.cpp
// GPU side of the MSDF text on the Device command API (both backends): see MSDFTextRenderer.h and Shaders/MSDFText.hlsl.

#include "Render/UI/MSDFTextRenderer.h"

#include <cstdio>

#include "SDL3/SDL.h"

#include "Core/Log.h"
#include "Render/ShaderBlobs.h"

namespace
{

	// The most glyphs one text draw holds: 1024 times the initial capacity. The buffer sizes (capacity times 4
	// vertices times the vertex stride, in u32 bytes) and the doubling of the capacity stay far from wrapping below it.
	constexpr u32 MAX_GLYPH_CAPACITY = 1u << 20;

	constexpr u32 VERTEX_UNIFORM_SLOT = 0;
	constexpr u32 FRAGMENT_UNIFORM_SLOT = 0;
	constexpr u32 VERTEX_LOCATION_POSITION = 0;
	constexpr u32 VERTEX_LOCATION_UV = 1;
	constexpr u32 VERTEX_LOCATION_COLOR = 2;

	render::ShaderHandle LoadShader(
		render::Device& device,
		const char* directory,
		const char* entry,
		render::ShaderStage stage,
		u32 uniforms,
		u32 samplers
	)
	{
		std::vector<u8> spirv;
		std::vector<u8> dxil;

		if (!render::ReadShaderBlobForBackend(directory, "MSDFText", entry, UsesSPIRVShaders(device), spirv, dxil))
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

	// Writes the quad indices (0 1 2, 0 2 3 per glyph) of `glyphCapacity` glyphs into the index buffer. They never change: a draw
	// of N glyphs uses the first N * 6, so this runs once per growth instead of once per draw.
	bool FillQuadIndices(render::MSDFTextRenderer& renderer, u32 glyphCapacity)
	{
		std::vector<u32> indices(static_cast<size_t>(glyphCapacity) * ui::INDICES_PER_GLYPH);

		for (u32 glyph = 0; glyph < glyphCapacity; ++glyph)
		{
			const u32 base = glyph * ui::VERTICES_PER_GLYPH;
			const u32 quad[ui::INDICES_PER_GLYPH] = { base, base + 1, base + 2, base, base + 2, base + 3 };

			for (u32 i = 0; i < ui::INDICES_PER_GLYPH; ++i)
			{
				indices[static_cast<size_t>(glyph) * ui::INDICES_PER_GLYPH + i] = quad[i];
			}
		}

		std::vector<u8> indexBytes;

		if (!render::TryPackIndices(indices, renderer.m_IndexType, indexBytes))
		{
			return false;
		}

		const u32 byteCount = static_cast<u32>(indexBytes.size());

		return render::UploadToBuffer(*renderer.m_Device, renderer.m_Indices, 0, indexBytes.data(), byteCount);
	}

	bool EnsureCapacity(render::MSDFTextRenderer& renderer, u32 glyphCount)
	{
		const bool hasVertexBuffer = !core::IsNullHandle(renderer.m_Vertices);
		const bool hasIndexBuffer = !core::IsNullHandle(renderer.m_Indices);

		if (glyphCount <= renderer.m_GlyphCapacity && hasVertexBuffer && hasIndexBuffer)
		{
			return true;
		}

		// a draw past the cap is refused, not wrapped into a small buffer
		if (glyphCount > MAX_GLYPH_CAPACITY)
		{
			CORE_LOG_ERROR("render: %u glyphs in one text draw, the most is %u", glyphCount, MAX_GLYPH_CAPACITY);

			return false;
		}

		render::Device& device = *renderer.m_Device;
		u32 capacity = renderer.m_GlyphCapacity > 0 ? renderer.m_GlyphCapacity : render::INITIAL_GLYPH_CAPACITY;

		while (capacity < glyphCount)
		{
			capacity *= 2;
		}

		// A pass already recorded in this frame may still read the old buffers: both backends defer the release
		// (native Vulkan: DestroyOrDefer, SDL GPU: SDL_ReleaseGPUBuffer frees "as soon as it is safe").
		// Keep to one DrawMSDFText per frame all the same: a second call writes its quads over the first one's.
		render::DestroyBuffer(device, renderer.m_Vertices);
		render::DestroyBuffer(device, renderer.m_Indices);
		// By capacity, not by the glyphs of one call: the type stays with the buffer.
		renderer.m_IndexType = render::ChooseIndexType(static_cast<size_t>(capacity) * ui::VERTICES_PER_GLYPH);

		renderer.m_Vertices = render::CreateBuffer
		(
			device,
			{
				.m_DebugName = "MSDFTextVertices",
				.m_Size = capacity * ui::VERTICES_PER_GLYPH * render::TEXT_VERTEX_STRIDE,
				.m_Usage = render::BUFFER_USAGE_VERTEX,
			}
		);

		renderer.m_Indices = render::CreateBuffer
		(
			device,
			{
				.m_DebugName = "MSDFTextIndices",
				.m_Size = capacity * ui::INDICES_PER_GLYPH * IndexBytes(renderer.m_IndexType),
				.m_Usage = render::BUFFER_USAGE_INDEX,
			}
		);

		const bool hasCreatedVertices = !core::IsNullHandle(renderer.m_Vertices);
		const bool hasCreatedIndices = !core::IsNullHandle(renderer.m_Indices);
		const bool areBuffersCreated = hasCreatedVertices && hasCreatedIndices;
		bool areIndicesFilled = false;

		if (areBuffersCreated)
		{
			areIndicesFilled = FillQuadIndices(renderer, capacity);
		}

		if (!areIndicesFilled)
		{
			// no half-initialised buffers: the next call starts again from the initial capacity
			render::DestroyBuffer(device, renderer.m_Vertices);
			render::DestroyBuffer(device, renderer.m_Indices);
			renderer.m_GlyphCapacity = 0;

			return false;
		}

		renderer.m_GlyphCapacity = capacity;

		return true;
	}

	render::GraphicsPipelineDesc MakeMSDFTextPipelineDesc(
		const render::MSDFTextRenderer& renderer,
		render::TextureFormat targetFormat
	)
	{
		render::GraphicsPipelineDesc pipeline;
		pipeline.m_DebugName = "MSDFText";
		pipeline.m_VertexShader = renderer.m_VertexShader;
		pipeline.m_FragmentShader = renderer.m_FragmentShader;
		pipeline.m_SlotCount = 1;
		pipeline.m_Slots[0] = { .m_Stride = render::TEXT_VERTEX_STRIDE, .m_IsPerInstance = false };
		pipeline.m_AttributeCount = 3;
		pipeline.m_Attributes[0] =
		{
			.m_Location = VERTEX_LOCATION_POSITION,
			.m_Slot = 0,
			.m_Format = render::VertexFormat::FLOAT2,
			.m_Offset = offsetof(ui::TextVertex, x),
		};

		pipeline.m_Attributes[1] =
		{
			.m_Location = VERTEX_LOCATION_UV,
			.m_Slot = 0,
			.m_Format = render::VertexFormat::FLOAT2,
			.m_Offset = offsetof(ui::TextVertex, m_U),
		};

		pipeline.m_Attributes[2] =
		{
			.m_Location = VERTEX_LOCATION_COLOR,
			.m_Slot = 0,
			.m_Format = render::VertexFormat::UBYTE4_NORM,
			.m_Offset = offsetof(ui::TextVertex, m_Color),
		};

		pipeline.m_ColorFormat = targetFormat;
		pipeline.m_DepthFormat = render::TextureFormat::NONE;
		pipeline.m_IsDepthTestEnabled = false;
		pipeline.m_IsDepthWriteEnabled = false;
		pipeline.m_IsBackFaceCullingEnabled = false;
		pipeline.m_IsBlendEnabled = true;

		return pipeline;
	}
} // namespace

namespace render
{
	bool CreateMSDFTextRenderer(
		render::Device& device,
		const char* shaderDirectory,
		const ui::MSDFAtlas& atlas,
		TextureFormat targetFormat,
		render::MSDFTextRenderer& renderer
	)
	{
		renderer = render::MSDFTextRenderer{};
		renderer.m_Device = &device;
		renderer.m_Atlas = &atlas;
		renderer.m_VertexShader = LoadShader(device, shaderDirectory, "VSMSDFText", render::ShaderStage::VERTEX, 1, 0);
		renderer.m_FragmentShader = LoadShader(device, shaderDirectory, "PSMSDFText", render::ShaderStage::FRAGMENT, 1, 1);

		const bool hasVertexShader = !core::IsNullHandle(renderer.m_VertexShader);
		const bool hasFragmentShader = !core::IsNullHandle(renderer.m_FragmentShader);

		if (!hasVertexShader || !hasFragmentShader)
		{
			CORE_LOG_ERROR("render: MSDF text shaders not found in '%s'", shaderDirectory);
			DestroyMSDFTextRenderer(renderer);

			return false;
		}

		const GraphicsPipelineDesc pipeline = MakeMSDFTextPipelineDesc(renderer, targetFormat);
		renderer.m_Pipeline = CreateGraphicsPipeline(device, pipeline);
		renderer.m_AtlasTexture = CreateTexture
		(
			device,
			{
				.m_DebugName = "MSDFAtlas",
				.m_Width = atlas.m_Width,
				.m_Height = atlas.m_Height,
				.m_Format = TextureFormat::RGBA8,
				.m_IsSampledOnly = true,
			}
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
		const bool uploaded =
			UploadToTexture(device, renderer.m_AtlasTexture, atlas.m_Pixels.data(), atlas.m_Width, atlas.m_Height);

		const bool ended = EndFrame(device, {}, nullptr);

		if (!uploaded || !ended)
		{
			DestroyMSDFTextRenderer(renderer);

			return false;
		}

		return true;
	}

	void DestroyMSDFTextRenderer(render::MSDFTextRenderer& renderer)
	{
		if (renderer.m_Device != nullptr)
		{
			render::Device& device = *renderer.m_Device;
			render::DestroyBuffer(device, renderer.m_Vertices);
			render::DestroyBuffer(device, renderer.m_Indices);
			DestroyTexture(device, renderer.m_AtlasTexture);
			DestroyGraphicsPipeline(device, renderer.m_Pipeline);
			DestroyShader(device, renderer.m_VertexShader);
			DestroyShader(device, renderer.m_FragmentShader);
		}

		renderer = render::MSDFTextRenderer{};
	}

	bool DrawMSDFText(
		render::MSDFTextRenderer& renderer,
		TextureHandle target,
		const f32 clearColor[4],
		const std::vector<ui::TextVertex>& vertices,
		const ui::TextStyle& style,
		u32 width,
		u32 height
	)
	{
		if (renderer.m_Device == nullptr)
		{
			return false;
		}

		render::Device& device = *renderer.m_Device;
		const u32 glyphCount = static_cast<u32>(vertices.size() / ui::VERTICES_PER_GLYPH);

		if (glyphCount > 0)
		{
			if (!EnsureCapacity(renderer, glyphCount))
			{
				return false;
			}

			if (!UploadToBuffer
				(
					device,
					renderer.m_Vertices,
					0,
					vertices.data(),
					glyphCount * ui::VERTICES_PER_GLYPH * render::TEXT_VERTEX_STRIDE
				))
			{
				return false;
			}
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
			const f32 viewport[4] = { static_cast<f32>(width),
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
