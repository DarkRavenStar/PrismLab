// Source/Render/UI/MsdfTextRenderer.h
// Draws text laid out by ui::AppendTextQuads with the MSDF shader (Shaders/MsdfText.hlsl) on a render::Device: the atlas texture, one
// pipeline, a vertex and an index buffer that grow on demand. Works on every backend the device supports (Direct3D 12 and Vulkan).
//
// Usage (inside BeginFrame / EndFrame of the device):
//   MsdfTextRenderer text;
//   CreateMsdfTextRenderer(device, shaderDirectory, atlas, TextureFormat::RGBA8, text);
//   BeginFrame(device);
//   DrawMsdfText(text, target, clearColor, vertices, style, width, height);   // one pass: clear, then the glyph quads
//   EndFrame(device, target, &pixels);
//   DestroyMsdfTextRenderer(text);

#pragma once

#include <vector>

#include "Render/Device.h"
#include "UI/MsdfText.h"

namespace render
{
	inline constexpr u32 TEXT_VERTEX_STRIDE = sizeof(ui::TextVertex);
	inline constexpr u32 INITIAL_GLYPH_CAPACITY = 1024;

	struct MsdfTextRenderer
	{
		Device* m_Device = nullptr;
		const ui::MsdfAtlas* m_Atlas = nullptr;
		ShaderHandle m_VertexShader;
		ShaderHandle m_FragmentShader;
		GraphicsPipelineHandle m_Pipeline;
		TextureHandle m_AtlasTexture;
		BufferHandle m_Vertices;
		BufferHandle m_Indices;
		IndexType m_IndexType = IndexType::UINT32; // of m_Indices, chosen from the glyph capacity
		u32 m_GlyphCapacity = 0;
	};

	// Loads MsdfText.*.spv / .dxil from `shaderDirectory` and uploads the atlas (call between BeginFrame and EndFrame is not needed:
	// the upload is flushed here). `targetFormat` is the colour format of the pass. Returns false (and logs) on failure.
	bool CreateMsdfTextRenderer
	(
		Device& device,
		const char* shaderDirectory,
		const ui::MsdfAtlas& atlas,
		TextureFormat targetFormat,
		MsdfTextRenderer& renderer
	);

	void DestroyMsdfTextRenderer(MsdfTextRenderer& renderer);

	// Records one render pass into the device's current frame: clears `target` to `clearColor` (straight RGBA, 0..1), then draws
	// every quad in `vertices` with `style`. `vertices` are screen pixels of a `width` x `height` target.
	bool DrawMsdfText
	(
		MsdfTextRenderer& renderer,
		TextureHandle target,
		const f32 clearColor[4],
		const std::vector<ui::TextVertex>& vertices,
		const ui::TextStyle& style,
		u32 width,
		u32 height
	);
} // namespace render
