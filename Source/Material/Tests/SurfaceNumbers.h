// Source/Material/Tests/SurfaceNumbers.h
// The numbers of a material surface in one order, with their names, for the tests that compare them one by one.

#pragma once

#include <array>

#include "Material/Compiler.h"

namespace material::test
{
	inline constexpr u32 SURFACE_NUMBER_COUNT = 13;

	inline constexpr const char* SURFACE_NUMBER_NAMES[SURFACE_NUMBER_COUNT] =
	{
		"base_color.r",
		"base_color.g",
		"base_color.b",
		"metalness",
		"roughness",
		"ior",
		"opacity",
		"emission.r",
		"emission.g",
		"emission.b",
		"normal.x",
		"normal.y",
		"normal.z",
	};

	using SurfaceNumbers = std::array<f32, SURFACE_NUMBER_COUNT>;

	inline SurfaceNumbers NumbersOf(const MaterialSurface& surface)
	{
		return
		{
			surface.m_BaseColor.x,
			surface.m_BaseColor.y,
			surface.m_BaseColor.z,
			surface.m_BaseMetalness,
			surface.m_SpecularRoughness,
			surface.m_SpecularIor,
			surface.m_GeometryOpacity,
			surface.m_EmissionColor.x,
			surface.m_EmissionColor.y,
			surface.m_EmissionColor.z,
			surface.m_GeometryNormal.x,
			surface.m_GeometryNormal.y,
			surface.m_GeometryNormal.z,
		};
	}
} // namespace material::test
