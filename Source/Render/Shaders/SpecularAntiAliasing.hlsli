// Source/Render/Shaders/SpecularAntiAliasing.hlsli
// The surface constants and the roughness filter of the forward renderer's image based lighting, shared by ForwardEnvironment.hlsl
// (fixed descriptor sets) and ForwardEnvironmentBindless.hlsl (bindless): both light a surface with the same numbers.

#pragma once

static const float DIELECTRIC_F0 = 0.04;
static const float MIN_ROUGHNESS = 0.04;
// Specular anti-aliasing: how much of the normal's change across a pixel widens the GGX lobe, and the most it may add to
// alpha squared. Distant instances are a few pixels wide and would sparkle without it.
static const float SPECULAR_AA_VARIANCE_SCALE = 0.25;
static const float SPECULAR_AA_MAX_KERNEL = 0.18;

float FilteredRoughness(float roughness, float3 normal)
{
	const float3 dx = ddx(normal);
	const float3 dy = ddy(normal);
	const float kernel = min(SPECULAR_AA_VARIANCE_SCALE * (dot(dx, dx) + dot(dy, dy)), SPECULAR_AA_MAX_KERNEL);

	const float alpha = roughness * roughness;

	return sqrt(sqrt(saturate(alpha * alpha + kernel)));
}
