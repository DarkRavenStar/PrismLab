// Source/Render/Tests/GPUCullProbeTests.cpp
// The GPU-driven culling recommendation (RecommendGPUCulling, the part of ProbeGPUCulling after the compute pipelines are
// made): mobile Vulkan devices with indirect draw get the GPU path like desktop ones (measured faster on a ARM Mali GPU), and a
// device without indirect draw cannot run it anywhere. ChooseCullMode: --cull auto (and no --cull) follow that verdict.

#include "doctest/doctest.h"

#include "Render/GPUCuller.h"

TEST_CASE("gpu culling probe: mobile platforms with indirect draw recommend the GPU path")
{
	for (const char* platform : { "Android", "OpenHarmony", "iOS" })
	{
		const render::GPUCullingProbe probe = render::RecommendGPUCulling(true, platform);
		CHECK_MESSAGE(probe.m_IsSupported, platform);
		CHECK_MESSAGE(probe.m_IsRecommended, platform);
	}
}

TEST_CASE("gpu culling probe: desktop platforms with indirect draw recommend the GPU path")
{
	for (const char* platform : { "Windows", "Linux", "macOS" })
	{
		const render::GPUCullingProbe probe = render::RecommendGPUCulling(true, platform);
		CHECK_MESSAGE(probe.m_IsSupported, platform);
		CHECK_MESSAGE(probe.m_IsRecommended, platform);
	}

	CHECK(render::RecommendGPUCulling(true, nullptr).m_IsRecommended);
}

TEST_CASE("gpu culling probe: no indirect draw means no GPU path, on any platform")
{
	for (const char* platform : { "Android", "Windows" })
	{
		const render::GPUCullingProbe probe = render::RecommendGPUCulling(false, platform);
		CHECK_FALSE(probe.m_IsSupported);
		CHECK_FALSE(probe.m_IsRecommended);
	}
}

TEST_CASE("gpu culling probe: auto and the default follow the recommendation, explicit cpu and gpu win")
{
	const render::GPUCullingProbe mobile = render::RecommendGPUCulling(true, "Android");
	const render::GPUCullingProbe desktop = render::RecommendGPUCulling(true, "Windows");
	const render::GPUCullingProbe unsupported = render::RecommendGPUCulling(false, "Android");

	// A recommendation measured at every size selects the GPU path outright; the desktop one from the crossover (AUTO).
	CHECK(render::ChooseCullMode("auto", mobile) == render::CullMode::GPU);
	CHECK(render::ChooseCullMode(nullptr, mobile) == render::CullMode::GPU);
	CHECK(render::ChooseCullMode("auto", desktop) == render::CullMode::AUTO);
	CHECK(render::ChooseCullMode("auto", unsupported) == render::CullMode::CPU);
	CHECK(render::ChooseCullMode(nullptr, unsupported) == render::CullMode::CPU);

	for (const render::GPUCullingProbe& probe : { mobile, desktop, unsupported })
	{
		CHECK(render::ChooseCullMode("cpu", probe) == render::CullMode::CPU);
		CHECK(render::ChooseCullMode("gpu", probe) == render::CullMode::GPU);
	}
}
