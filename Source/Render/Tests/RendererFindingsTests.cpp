// Source/Render/Tests/RendererFindingsTests.cpp
// Host-free tests of renderer policy and constant-building helpers (Renderer.h, RendererEnvironment.cpp).

#include "doctest/doctest.h"

#include "Render/Renderer.h"

TEST_CASE("GPUCullStatsReadbackIsOptional")
{
	render::Renderer renderer;

	// Enabled by default so stats panels and tests receive GPU cull counts.
	CHECK(renderer.m_ReadsCullStats);
	CHECK(render::ShouldReadGPUCullStats(renderer, true));
	CHECK_FALSE(render::ShouldReadGPUCullStats(renderer, false));

	// Disabling stats readbacks skips the per-frame state buffer download on GPU-culled frames.
	renderer.m_ReadsCullStats = false;
	CHECK_FALSE(render::ShouldReadGPUCullStats(renderer, true));
	CHECK_FALSE(render::ShouldReadGPUCullStats(renderer, false));
}

TEST_CASE("BindlessEnvironmentConstantsClampsZeroSpecularMipCount")
{
	constexpr u32 TYPICAL_SPECULAR_MIP_COUNT = 8;

	render::Renderer renderer;
	renderer.m_EnvironmentSettings.m_Exposure = 1.5f;
	renderer.m_EnvironmentSettings.m_Yaw = 0.25f;

	// A zero mip count must clamp to 0 rather than underflow u32 to ~4.29e9.
	renderer.m_Environment.m_SpecularMipCount = 0;
	const render::BindlessEnvironmentConstants zeroMipConstants = render::MakeBindlessEnvironmentConstants(renderer);
	CHECK(zeroMipConstants.m_ExposureAndSpecularMip[0] == doctest::Approx(1.5f));
	CHECK(zeroMipConstants.m_ExposureAndSpecularMip[1] == doctest::Approx(0.0f));
	CHECK(zeroMipConstants.m_ExposureAndSpecularMip[2] == doctest::Approx(0.25f));

	renderer.m_Environment.m_SpecularMipCount = 1;
	const render::BindlessEnvironmentConstants singleMipConstants = render::MakeBindlessEnvironmentConstants(renderer);
	CHECK(singleMipConstants.m_ExposureAndSpecularMip[1] == doctest::Approx(0.0f));

	renderer.m_Environment.m_SpecularMipCount = TYPICAL_SPECULAR_MIP_COUNT;
	const render::BindlessEnvironmentConstants multiMipConstants = render::MakeBindlessEnvironmentConstants(renderer);
	CHECK(multiMipConstants.m_ExposureAndSpecularMip[1] == doctest::Approx(7.0f));
}
