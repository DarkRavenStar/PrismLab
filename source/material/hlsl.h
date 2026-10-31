// source/material/hlsl.h
// HLSL backend: one self-contained HLSL text per material IR. Contract with the renderer (README.md, "Shader API"):
//   struct MaterialInputs  { float2 uv; float3 normal; float3 position; float3 view; };
//   struct MaterialSurface { float3 base_color; float base_metalness; float specular_roughness; float specular_ior;
//                            float3 emission_color; float3 geometry_normal; float geometry_opacity; };
//   cbuffer MaterialParams : register(b0, space3) { float4 g_MaterialParams[N]; };   // Ir::m_Params, slot order
//   MaterialSurface EvaluateMaterial(MaterialInputs input);
//   float4 PrismSwatchPS(PrismSwatchVaryings v) : SV_Target0;   // preview entry (simple lighting), for compile tests
#pragma once

#include <string>

#include <material/ir.h>

namespace material
{
constexpr const char* SWATCH_ENTRY = "PrismSwatchPS";

struct HlslOptions
{
    bool m_SwatchEntry = true; // emit PrismSwatchPS; false: only the functions (the renderer includes the text)
};

std::string EmitHlsl(const Ir& ir, const HlslOptions& options = {});
} // namespace material
