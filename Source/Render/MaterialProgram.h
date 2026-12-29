// Source/Render/MaterialProgram.h
// Compiled materials on the GPU. A material graph is lowered to IR (Source/Material), the IR becomes HLSL, this file wraps
//
// How it works:
//   - A material graph is lowered to IR (Source/Material) and the IR becomes HLSL.
//   - This file wraps the HLSL with the renderer's vertex shader and lighting.
//   - DXC compiles it through material::ShaderService (asynchronously, cached, last known good kept).
//   - The result becomes a pipeline the forward renderer draws with (Renderer::m_MaterialBinding).
//
// Binding contract with the generated HLSL (Docs/Modules/Material.md, "Shader API"), checked against SDL 3 (SDL_gpu):
//   - fragment uniform slot 0: cbuffer MaterialParams : register(b0, space3)
//   - It holds float4 g_MaterialParams[N]. To edit it, rewrite it.
//   - fragment uniform slot 1: frame constants of the renderer, register(b1, space3)
//   - vertex uniform slot 0: frame constants (view-projection, camera, light), register(b0, space1)
//   - vertex storage slot 0: instance records, register(t0, space0)
//
// Texture slots:
//   - Fragment set 2, sampled textures first: Texture2D g_Texture0..3 : register(t0..t3, space2).
//   - They come with SamplerState g_Sampler0..3 : register(s0..s3, space2).
//   - Both are declared as combined image samplers for SPIR-V.
//   - Generated HLSL samples with prism_texture(slot, uv), declared ahead of it.
//   - ImageTexture compiles to the IR's texture op, which samples these slots.
//
// USAGE:
//   material::ShaderService* service = material::ShaderServiceCreate({ .m_CacheDirectory = cacheDir }, &jobSystem);
//   render::MaterialProgram program;
//   render::SubmitMaterial(program, device, *service, materialId, ir, false);   // returns at once
//   while (render::PollMaterial(program) == render::MaterialProgramState::COMPILING) { /* draw with the last good one */ }
//   renderer.m_MaterialBinding = render::MakeMaterialBinding(program);             // draws with it
//   render::SetMaterialParameter(program, slot, { 0.5f });                  // a value edit: no recompile

#pragma once

#include <span>
#include <string>
#include <vector>

#include "Device.h"
#include "MaterialCompile.h" // MaterialProgramState
#include "ModelMaterial.h" // AlphaMode
#include "Renderer.h"

#include "Core/BasicTypes.h"
#include "Material/IR.h"
#include "Material/ShaderService.h"

namespace render
{
	// Texture slots per material (set 2, Texture2D + sampler pairs per material; no bindless
	// table).
	inline constexpr u32 TEXTURE_SLOT_COUNT = MATERIAL_TEXTURE_SLOT_COUNT;
	// four RGBA32F renders carry the 13 surface fields
	inline constexpr u32 SURFACE_DUMP_MODE_COUNT = 4;

	// The device objects a material draws with: built beside the set in use, which they replace when all of them exist.
	struct MaterialPipelines
	{
		ShaderHandle m_LitVertexShader;
		ShaderHandle m_LitFragmentShader;
		ShaderHandle m_DumpVertexShader;
		ShaderHandle m_DumpFragmentShader;
		GraphicsPipelineHandle m_LitPipeline;
		GraphicsPipelineHandle m_DumpPipeline; // with a surface dump only
		AlphaMode m_AlphaMode = AlphaMode::OPAQUE_SURFACE; // BLEND: m_LitPipeline blends
		// the samples per pixel m_LitPipeline was built for; it draws only into a pass with the same count
		u32 m_LitSampleCount = SINGLE_SAMPLE;
	};

	struct MaterialProgram
	{
		Device* m_Device = nullptr;
		// The submits of this material: state, compiler or pipeline error, and the parameter block (MaterialCompile.h).
		MaterialCompile m_Compile;
		// the last good set; a failed compile or build leaves it in place
		MaterialPipelines m_Pipelines;
		// bound to the material's texture slots; empty ones read white
		TextureHandle m_Textures[TEXTURE_SLOT_COUNT];
		TextureHandle m_WhiteTexture; // 1 x 1 white, made by SubmitMaterial
		// of the newest submit; the pipelines built from it keep it
		AlphaMode m_SubmitAlphaMode = AlphaMode::OPAQUE_SURFACE;
		// samples per pixel of the pass the lit pipeline draws into (Renderer::m_SampleCount); read at the next build
		u32 m_SampleCount = SINGLE_SAMPLE;
	};

	// The texture slot declarations that precede generated material HLSL (g_Texture0..3, prism_texture); exposed so other
	// pipelines (the model viewer's PBR shader) can compile the same material text.
	const char* MaterialTextureDeclarations();

	// The shader target for the device's backend (SPIR-V for Vulkan, DXIL otherwise; a device that takes neither is refused by
	// TakesGeneratedShaders before this is asked).
	material::ShaderTarget MaterialShaderTarget(const Device& device);

	// The line ahead of a material text that makes its shader write the surface's opacity as alpha; empty for an opaque
	// material, whose text stays as it is.
	const char* SurfaceAlphaDefine(AlphaMode alphaMode);

	// Wrap already generated material HLSL exactly as the preview does.
	std::string WrapMaterialHLSL(const std::string& materialHlsl, AlphaMode alphaMode);

	// SubmitMaterial with the material HLSL given as text (EmitHLSL without the swatch entry, or hand-written against the
	// contract) and the initial parameter values, one per slot, with the places the text reads them from
	// (material::PlaceParameters).
	void SubmitMaterialHLSL
	(
		MaterialProgram& program,
		Device& device,
		material::ShaderService& service,
		u64 key,
		const std::string& materialHlsl,
		const std::vector<material::Vec4>& parameters,
		std::span<const material::ParameterPlace> parameterPlaces,
		AlphaMode alphaMode,
		bool wantsSurfaceDump,
		core::Allocator allocator = core::HeapAllocator()
	);

	// Queues the four compiles (lit vertex, lit pixel, and with `wantsSurfaceDump` the surface-dump pair). Keeps the previous pipelines.
	// `allocator` supplies temporary parameter packing arrays; a failure leaves the previous pipelines in use.
	void SubmitMaterial
	(
		MaterialProgram& program,
		Device& device,
		material::ShaderService& service,
		u64 key,
		const material::IR& ir,
		bool wantsSurfaceDump,
		core::Allocator allocator = core::HeapAllocator()
	);

	// Call every frame (no blocking): when new blobs are ready it creates the pipelines.
	MaterialProgramState PollMaterial(MaterialProgram& program);

	// Blocks until the service is idle, then polls.
	MaterialProgramState WaitMaterial(MaterialProgram& program);

	// Updates the active and pending parameter blocks where the slot exists; no recompile is queued.
	void SetMaterialParameter(MaterialProgram& program, u32 slot, const material::Vec4& value);

	// Binds an RGBA8 texture (CreateTexture, UploadToTexture) to slot 0..TEXTURE_SLOT_COUNT-1; the program does not own it.
	void SetMaterialTexture(MaterialProgram& program, u32 slot, TextureHandle texture);

	void DestroyMaterial(MaterialProgram& program);

	// Borrows the parameter block; refresh the binding after the block changes or reallocates.
	// Empty texture slots use white; an empty slot without a fallback texture leaves the pipeline null.
	MaterialBinding MakeMaterialBinding(const MaterialProgram& program);

	// ---- editor feed. The editor compiles the material document on every edit and publishes (version, HLSL text, parameter
	// block): editor::MaterialResult. SyncMaterial turns that into program updates without the render library depending on the
	// editor: a new version submits a compile (the old pipeline keeps drawing), the same version with changed values only rewrites
	// the parameter block (the layout is stable while the version stays). Call it every frame; it calls PollMaterial itself.
	struct MaterialFeed
	{
		u64 m_Version = 0; // the last version submitted; 0 = none yet
	};

	// Returns the program state.
	//
	// Arguments:
	//   - `hlsl` may include the swatch entry (EmitHLSL default); the wrapper names do not clash with it.
	//     Empty `hlsl` = nothing to do yet.
	//   - `params` is 4 floats per slot, `parameterPlaces` where `hlsl` reads each slot.
	//   - `allocator` packs the parameter block.
	//
	// Failures:
	//   - A submit that left the program failed leaves the version unseen (the next call submits it again).
	//   - The exception is a device that takes no generated shader: that one fails every time, so its version counts as seen.
	MaterialProgramState SyncMaterial
	(
		MaterialProgram& program,
		MaterialFeed& feed,
		Device& device,
		material::ShaderService& service,
		u64 key,
		u64 version,
		const std::string& hlsl,
		const std::vector<f32>& parameters,
		const std::vector<material::ParameterPlace>& parameterPlaces,
		AlphaMode alphaMode,
		core::Allocator allocator = core::HeapAllocator()
	);

	// One sample of every OpenPBR surface field, as the GPU evaluated it.
	struct SurfaceSample
	{
		f32 m_BaseColor[3] = {};
		f32 m_Metalness = 0.0f;
		f32 m_Roughness = 0.0f;
		f32 m_Ior = 0.0f;
		f32 m_Opacity = 0.0f;
		f32 m_Emission[3] = {};
		f32 m_Normal[3] = {};
	};

	// Shading inputs of pixel (x, y) of the dump pass, shared by the GPU wrapper and the CPU side so both evaluate the same
	// point: uv = pixel centre in 0..1, normal = normalize(uv - 0.5, 1), position = (uv, 0), view = normalize(0.3, 0.2, 1).
	struct DumpInputs
	{
		f32 m_Uv[2];
		f32 m_Normal[3];
		f32 m_Position[3];
		f32 m_View[3];
	};

	DumpInputs MakeDumpInputs(u32 x, u32 y, u32 size);

	// Evaluates the compiled material at every pixel of a size x size grid on the GPU (needs `wantsSurfaceDump`). Row-major, top row
	// first. False when the program is not ready or the device cannot render RGBA32F.
	bool DumpSurface(MaterialProgram& program, u32 size, std::vector<SurfaceSample>& out);
} // namespace render
