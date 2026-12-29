// Source/Render/UI/MSDFTextRenderer.h
// Draws text laid out by ui::AppendTextQuads with the MSDF shader (Shaders/MSDFText.hlsl) on a render::Device.
//
// What it holds:
//   - The atlas texture, one pipeline, and a vertex and an index buffer that grow on demand.
//   - Works on every backend the device supports (Direct3D 12 and Vulkan).
//
// Who uses it:
//   - Tests/MSDFTextGPUTest.cpp (GPU) and Tests/ParticleSystemTests.cpp (no device).
//   - The editor draws its text through Editor/MSDFTextHost.h and Editor/MSDFTextVulkan.h.
//   - So this renderer is the one the tests compare against the CPU reference.
//
// Usage (inside BeginFrame / EndFrame of the device):
//   MSDFTextRenderer text;
//   CreateMSDFTextRenderer(device, shaderDirectory, atlas, TextureFormat::RGBA8, text);
//   BeginFrame(device);
//   DrawMSDFText(text, target, clearColor, vertices, style, width, height);   // one pass: clear, then the glyph quads
//   EndFrame(device, target, &pixels);
//   DestroyMSDFTextRenderer(text);

#pragma once

#include <vector>

#include "Render/Device.h"
#include "UI/MSDFText.h"

namespace render
{
	inline constexpr u32 TEXT_VERTEX_STRIDE = sizeof(ui::TextVertex);
	inline constexpr u32 INITIAL_GLYPH_CAPACITY = 1024;

	struct MSDFTextRenderer
	{
		Device* m_Device = nullptr;
		const ui::MSDFAtlas* m_Atlas = nullptr;
		ShaderHandle m_VertexShader;
		ShaderHandle m_FragmentShader;
		GraphicsPipelineHandle m_Pipeline;
		TextureHandle m_AtlasTexture;
		BufferHandle m_Vertices;
		BufferHandle m_Indices;
		IndexType m_IndexType = IndexType::UINT32; // of m_Indices, chosen from the glyph capacity
		u32 m_GlyphCapacity = 0;
	};

	// Loads MSDFText.*.spv / .dxil from `shaderDirectory` and uploads the atlas in its own frame; call outside a device frame.
	// `targetFormat` is the colour format of the pass. Returns false (and logs) on failure.
	bool CreateMSDFTextRenderer
	(
		Device& device,
		const char* shaderDirectory,
		const ui::MSDFAtlas& atlas,
		TextureFormat targetFormat,
		MSDFTextRenderer& renderer
	);

	// Releases GPU resources; the device must remain alive until this call, and the atlas through the last draw.
	void DestroyMSDFTextRenderer(MSDFTextRenderer& renderer);

	// Records one render pass into the device's current frame: clears `target` to `clearColor` (straight RGBA, 0..1), then draws
	// every quad in `vertices` with `style`. `vertices` are screen pixels of a `width` x `height` target.
	bool DrawMSDFText
	(
		MSDFTextRenderer& renderer,
		TextureHandle target,
		const f32 clearColor[4],
		const std::vector<ui::TextVertex>& vertices,
		const ui::TextStyle& style,
		u32 width,
		u32 height
	);
} // namespace render
