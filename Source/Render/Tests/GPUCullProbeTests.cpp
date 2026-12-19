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

TEST_CASE("gpu culling draws: only the buckets whose mesh has that level are drawn without a count buffer")
{
	// slot 0: no levels; slot 1: free; slot 2: three levels; slot 3: a level count above the table's (clamped)
	render::MeshRecordGPU records[4] = {};
	records[0].m_IsValid = 1;
	records[2].m_IsValid = 1;
	records[2].m_LodCount = 3;
	records[3].m_IsValid = 1;
	records[3].m_LodCount = 7;
	constexpr u32 EXPECTED_BUCKETS = 1 + 0 + 4 + render::MAX_GPU_LOD_COUNT;
	CHECK(render::CountDrawableBuckets(records, 4) == EXPECTED_BUCKETS);
	CHECK(render::CountDrawableBuckets(records, 0) == 0);
}

TEST_CASE("device limits: one draw per indirect call also turns the indirect-count tier off")
{
	render::Capabilities capabilities;
	capabilities.m_Tiers = render::DEVICE_TIER_INDIRECT_COUNT | render::DEVICE_TIER_BINDLESS;
	render::LimitDrawIndirectCount(capabilities, 0);
	CHECK(capabilities.m_MaxDrawIndirectCount == 0xffffffffu);
	CHECK(render::HasTier(capabilities, render::DEVICE_TIER_INDIRECT_COUNT));

	constexpr u32 MULTI_DRAW_LIMIT = 64;
	render::LimitDrawIndirectCount(capabilities, MULTI_DRAW_LIMIT);
	CHECK(capabilities.m_MaxDrawIndirectCount == MULTI_DRAW_LIMIT);
	CHECK(render::HasTier(capabilities, render::DEVICE_TIER_INDIRECT_COUNT));

	// a higher limit never raises the device's own
	render::LimitDrawIndirectCount(capabilities, MULTI_DRAW_LIMIT * 2);
	CHECK(capabilities.m_MaxDrawIndirectCount == MULTI_DRAW_LIMIT);

	render::LimitDrawIndirectCount(capabilities, 1);
	CHECK(capabilities.m_MaxDrawIndirectCount == 1);
	CHECK_FALSE(render::HasTier(capabilities, render::DEVICE_TIER_INDIRECT_COUNT));
	CHECK(render::HasTier(capabilities, render::DEVICE_TIER_BINDLESS));

	// a device that reports a limit of 1 itself takes the same path with no override
	render::Capabilities oneDrawDevice;
	oneDrawDevice.m_MaxDrawIndirectCount = 1;
	oneDrawDevice.m_Tiers = render::DEVICE_TIER_INDIRECT_COUNT;
	render::LimitDrawIndirectCount(oneDrawDevice, 0);
	CHECK(oneDrawDevice.m_MaxDrawIndirectCount == 1);
	CHECK_FALSE(render::HasTier(oneDrawDevice, render::DEVICE_TIER_INDIRECT_COUNT));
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
