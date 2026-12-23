// Source/Render/EnvironmentLighting.h
// What the shaders of Shaders/PBRLighting.hlsli need from the CPU: the fragment frame constants and a baked environment
// (IBL.h) as GPU textures. Shared by the model viewer and by the forward renderer's image based lighting.

#pragma once

#include <cstddef>

#include "Device.h"
#include "IBL.h"
#include "Lights.h"

#include "Core/BasicTypes.h"
#include "Core/Math.h"

namespace render
{
	struct FrameConstantsFragment
	{
		f32 m_CameraPosition[4];
		f32 m_Sh[SH_COEFFICIENT_COUNT][4];
		// x exposure, y highest specular mip, z environment rotation in radians, w backdrop peak radiance (0 = no limit)
		f32 m_ExposureAndSpecularMip[4];
		core::Mat4 m_ShadowViewProjection;
		// depth bias (clip depth), normal offset (world units), 1 / resolution, 1 = shadow map valid
		f32 m_ShadowParameters[4];
		f32 m_LightInfo[4]; // light count, PCF radius, distance floor, 1 = a graph draw of both sides
		ShaderLight m_Lights[MAX_SHADER_LIGHTS];
	};

	// The HLSL mirror is FrameConstantsFragment in Shaders/PBRLighting.hlsli (float4 / row_major float4x4 / PunctualLight, 16-byte
	// aligned members): these offsets are what DXC lays out for it.
	static_assert(offsetof(FrameConstantsFragment, m_Sh) == 16);
	static_assert(offsetof(FrameConstantsFragment, m_ExposureAndSpecularMip) == 160);
	static_assert(offsetof(FrameConstantsFragment, m_ShadowViewProjection) == 176);
	static_assert(offsetof(FrameConstantsFragment, m_ShadowParameters) == 240);
	static_assert(offsetof(FrameConstantsFragment, m_LightInfo) == 256);
	static_assert(offsetof(FrameConstantsFragment, m_Lights) == 272);
	static_assert(sizeof(FrameConstantsFragment) == 176 + 64 + 16 + 16 + MAX_SHADER_LIGHTS * 64);

	// The inverse of a view-projection matrix, which the backdrop shaders turn a screen position into a view ray with.
	core::Mat4 InvertMatrix(const core::Mat4& m);

	struct EnvironmentTextures
	{
		TextureHandle m_SpecularCube; // prefiltered, one roughness per mip
		// the backdrop alone (BakedIBL::m_Background); null = drawn from m_SpecularCube
		TextureHandle m_BackgroundCube;
		TextureHandle m_BrdfLut;
	};

	// Creates the textures of `ibl` and uploads them in a frame of its own (call outside BeginFrame/EndFrame). `textures`
	// must hold none. False when a texture could not be created or filled; `textures` is then empty again.
	bool CreateEnvironmentTextures(Device& device, const BakedIBL& ibl, EnvironmentTextures& textures);

	void DestroyEnvironmentTextures(Device& device, EnvironmentTextures& textures);
} // namespace render
