// Source/Render/MaterialProgram.h
// Compiled materials on the GPU. A material graph is lowered to IR (Source/Material), the IR becomes HLSL, this file wraps
// the HLSL with the renderer's vertex shader and lighting, DXC compiles it through material::ShaderService (asynchronously,
// cached, last known good kept), and the result becomes a pipeline the forward renderer draws with (Renderer::m_MaterialBinding).
//
// Binding contract with the generated HLSL (Source/Material/README.md, "Shader API"), checked against SDL main of 2026-10-25 (dedb925):
//   fragment uniform slot 0  cbuffer MaterialParams : register(b0, space3)   float4 g_MaterialParams[N]   (edit = rewrite it)
//   fragment uniform slot 1  frame constants of the renderer                  register(b1, space3)
//   vertex   uniform slot 0  frame constants (view-projection, camera, light)  register(b0, space1)
//   vertex   storage slot 0  instance records                                  register(t0, space0)
// Texture slots: fragment set 2, sampled textures first: Texture2D g_Texture0..3 : register(t0..t3, space2) with
// SamplerState g_Sampler0..3 : register(s0..s3, space2), declared as combined image samplers for SPIR-V. Generated HLSL
// samples with prism_texture(slot, uv), declared ahead of it. ImageTexture compiles to the IR's
// texture op, which samples these slots.
//
// USAGE:
//   material::ShaderService* service = material::ShaderServiceCreate({ .m_CacheDirectory = cacheDir }, &jobSystem);
//   render::MaterialProgram program;
//   render::SubmitMaterial(program, device, *service, materialId, ir);   // returns at once
//   while (render::PollMaterial(program) == render::MaterialProgramState::COMPILING) { /* draw with the last good one */ }
//   renderer.m_MaterialBinding = render::MakeMaterialBinding(program);             // draws with it
//   render::SetMaterialParameter(program, slot, { 0.5f });                  // a value edit: no recompile
#pragma once

#include <string>
#include <vector>

#include "Device.h"
#include "Renderer.h"

#include "Core/BasicTypes.h"
#include "Material/Ir.h"
#include "Material/ShaderService.h"

namespace render
{
	// Texture slots per material (set 2, Texture2D + sampler pairs per material; a bindless table
	// is a later capability tier).
	constexpr u32 TEXTURE_SLOT_COUNT = MATERIAL_TEXTURE_SLOT_COUNT;
	constexpr u32 SURFACE_DUMP_MODE_COUNT = 4; // four RGBA32F renders carry the 13 surface fields

	enum class MaterialProgramState : u8
	{
		EMPTY, // nothing submitted
		COMPILING, // the latest submit is still compiling (a previous good pipeline, if any, stays in use)
		READY,
		FAILED, // the latest submit failed; m_Error has DXC's message, the previous good pipeline stays
	};

	struct MaterialProgram
	{
		Device* m_Device = nullptr;
		material::ShaderService* m_Service = nullptr;
		u64 m_Key = 0;
		bool m_WantsSurfaceDump = false;
		std::vector<f32> m_Parameters; // the packed constant block that matches the pipelines in use
		std::vector<material::ParameterPlace> m_ParameterPlaces; // where each slot sits in m_Parameters
		std::vector<f32>
			m_PendingParameters; // the block of the newest submit; becomes m_Parameters when its pipelines are ready
		std::vector<material::ParameterPlace> m_PendingParameterPlaces; // of m_PendingParameters, taken over with it
		ShaderHandle m_LitVertexShader;
		ShaderHandle m_LitFragmentShader;
		ShaderHandle m_DumpVertexShader;
		ShaderHandle m_DumpFragmentShader;
		GraphicsPipelineHandle m_LitPipeline;
		GraphicsPipelineHandle m_DumpPipeline;
		TextureHandle m_Textures[TEXTURE_SLOT_COUNT]; // bound to the material's texture slots; empty ones read white
		TextureHandle m_WhiteTexture; // 1 x 1 white, made by SubmitMaterial
		u64 m_BlobHash[4] = {};
		MaterialProgramState m_State = MaterialProgramState::EMPTY;
		std::string m_Error;
		u64 m_ErrorRevision =
			0; // shader result m_Error was last copied from, so a poll copies the text once (0 = none)
	};

	// The texture slot declarations that precede generated material HLSL (g_Texture0..3, prism_texture); exposed so other
	// pipelines (the model viewer's PBR shader) can compile the same material text.
	const char* MaterialTextureDeclarations();
	// The shader target for the device's backend (SPIR-V for Vulkan, DXIL otherwise).
	material::ShaderTarget MaterialShaderTarget(const Device& device);

	// The HLSL text the service compiles: generated material text plus the renderer's wrapper (exposed for tests and tools).
	std::string BuildMaterialHlsl(const material::Ir& ir);

	// The same with the material HLSL given as text (EmitHlsl without the swatch entry, or hand-written against the contract),
	// and the initial parameter values, one per slot, with the places the text reads them from (material::PlaceParameters).
	void SubmitMaterialHlsl(
		MaterialProgram& program,
		Device& device,
		material::ShaderService& service,
		u64 key,
		const std::string& materialHlsl,
		const std::vector<material::Vec4>& parameters,
		const std::vector<material::ParameterPlace>& parameterPlaces,
		bool wantsSurfaceDump
	);

	// Queues the four compiles (lit vertex, lit pixel, and with `wantsSurfaceDump` the surface-dump pair). Keeps the previous pipelines.
	void SubmitMaterial(
		MaterialProgram& program,
		Device& device,
		material::ShaderService& service,
		u64 key,
		const material::Ir& ir,
		bool wantsSurfaceDump
	);
	// Call every frame (no blocking): when new blobs are ready it creates the pipelines.
	MaterialProgramState PollMaterial(MaterialProgram& program);
	// Blocks until the service is idle, then polls.
	MaterialProgramState WaitMaterial(MaterialProgram& program);
	void SetMaterialParameter(MaterialProgram& program, u32 slot, const material::Vec4& value);
	// Binds an RGBA8 texture (CreateTexture, UploadToTexture) to slot 0..TEXTURE_SLOT_COUNT-1; the program does not own it.
	void SetMaterialTexture(MaterialProgram& program, u32 slot, TextureHandle texture);
	void DestroyMaterial(MaterialProgram& program);

	MaterialBinding MakeMaterialBinding(const MaterialProgram& program);

	// ---- editor feed. The editor compiles the material document on every edit and publishes (version, HLSL text, parameter
	// block): editor::MaterialResult. SyncMaterial turns that into program updates without the render library depending on the
	// editor: a new version submits a compile (the old pipeline keeps drawing), the same version with changed values only rewrites
	// the parameter block (the layout is stable while the version stays). Call it every frame, then PollMaterial happens inside.
	struct MaterialFeed
	{
		u64 m_Version = 0; // the last version submitted; 0 = none yet
	};

	// `hlsl` may include the swatch entry (EmitHlsl default); the wrapper names do not clash with it. Empty `hlsl` = nothing to
	// do yet. `params` is 4 floats per slot, `parameterPlaces` where `hlsl` reads each slot. Returns the program state.
	MaterialProgramState SyncMaterial(
		MaterialProgram& program,
		MaterialFeed& feed,
		Device& device,
		material::ShaderService& service,
		u64 key,
		u64 version,
		const std::string& hlsl,
		const std::vector<f32>& parameters,
		const std::vector<material::ParameterPlace>& parameterPlaces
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
