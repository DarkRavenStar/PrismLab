// Source/Material/HLSLBackend.h
// HLSL backend: one self-contained HLSL text per material IR.
// Contract with the renderer (Docs/Modules/Material.md, "Shader API"):
//   struct MaterialInputs  { float2 uv; float3 normal; float3 position; float3 view; };
//   struct MaterialSurface { float3 base_color; float base_metalness; float specular_roughness; float specular_ior;
//                            float3 emission_color; float3 geometry_normal; float geometry_opacity; };
//   cbuffer MaterialParams : register(b0, space3) { float4 g_MaterialParams[N]; };   // IR::m_Parameters at PlaceParameters
//   MaterialSurface EvaluateMaterial(MaterialInputs input);
//   float4 prism_texture(uint slot, float2 uv);   // TEXTURE op; Texture2D g_Texture0..3 : register(t0..t3, space2) +
//                                                 // SamplerState g_Sampler0..3 : register(s0..s3, space2)
//   float4 PrismSwatchPS(PrismSwatchVaryings v) : SV_Target0;   // preview entry (simple lighting), for compile tests

#pragma once

#include <span>
#include <string>

#include "Material/IR.h"

namespace material
{
	inline constexpr const char* SWATCH_ENTRY = "PrismSwatchPS";

	struct HLSLOptions
	{
		// emit PrismSwatchPS; false: only the functions (the renderer includes the text)
		bool m_HasSwatchEntry = true;
		// Emit the texture slot declarations and prism_texture (guarded by PRISMLAB_TEXTURE_SLOTS_DECLARED). Off by default:
		// the renderer puts its own copy ahead of the text (MaterialProgram.cpp, TEXTURE_DECLARATIONS_HLSL). On for a self-contained text.
		bool m_DeclareTextures = false;
	};

	// `ir` must have passed ValidateIR (Compiler.h): the emitter indexes its tables with the immediates of the instructions
	// unchecked.
	std::string EmitHLSL(const IR& ir, const HLSLOptions& options = {});

	// The same text into `out` (its contents replaced), with the IR's parameter places (PlaceParameters) given: a caller that
	// keeps `out` and the places between compiles (Editor/MaterialDocument.cpp) reuses their memory, and every piece is
	// appended in place instead of through a temporary string per instruction.
	void EmitHLSL(const IR& ir, const HLSLOptions& options, std::span<const ParameterPlace> places, std::string& out);
} // namespace material
