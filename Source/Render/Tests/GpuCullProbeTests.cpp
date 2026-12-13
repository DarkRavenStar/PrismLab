// Source/Render/Tests/GpuCullProbeTests.cpp
// The GPU-driven culling recommendation (RecommendGpuCulling, the part of ProbeGpuCulling after the compute pipelines are
// made): mobile Vulkan devices with indirect draw get the GPU path like desktop ones (measured faster on a Mali-G78), and a
// device without indirect draw cannot run it anywhere.
#include "doctest/doctest.h"

#include "Render/GpuCuller.h"

TEST_CASE("gpu culling probe: mobile platforms with indirect draw recommend the GPU path")
{
	for (const char* platform : { "Android", "OpenHarmony", "iOS" })
	{
		const render::GpuCullingProbe probe = render::RecommendGpuCulling(true, platform);
		CHECK_MESSAGE(probe.m_IsSupported, platform);
		CHECK_MESSAGE(probe.m_IsRecommended, platform);
	}
}

TEST_CASE("gpu culling probe: desktop platforms with indirect draw recommend the GPU path")
{
	for (const char* platform : { "Windows", "Linux", "macOS" })
	{
		const render::GpuCullingProbe probe = render::RecommendGpuCulling(true, platform);
		CHECK_MESSAGE(probe.m_IsSupported, platform);
		CHECK_MESSAGE(probe.m_IsRecommended, platform);
	}

	CHECK(render::RecommendGpuCulling(true, nullptr).m_IsRecommended);
}

TEST_CASE("gpu culling probe: no indirect draw means no GPU path, on any platform")
{
	for (const char* platform : { "Android", "Windows" })
	{
		const render::GpuCullingProbe probe = render::RecommendGpuCulling(false, platform);
		CHECK_FALSE(probe.m_IsSupported);
		CHECK_FALSE(probe.m_IsRecommended);
	}
}
