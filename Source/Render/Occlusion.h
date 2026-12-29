// Source/Render/Occlusion.h
// Hi-Z occlusion culling, the host-free part: the depth pyramid layout, the projection of a bounding sphere to a screen
// rectangle with its nearest depth, the pyramid level choice, and a CPU reference of the whole test.
//
// Kernels and tests:
//   - The compute kernels follow these functions.
//   - Shaders/Cull.hlsl (CSCount, CSHistory) follows them line by line.
//   - Shaders/Hiz.hlsl (CSBuildLevel) does it with one gather per 2 x 2 block of BuildHizPyramid.
//   - Tests/OcclusionTests.cpp checks the maths here.
//   - Tests/OcclusionGPUTest.cpp compares the GPU's pyramid with this one byte for byte.
//   - It also checks that GPU culling is conservative.
//
// The pyramid:
//   - Level 0 is half the depth resolution. Each texel holds the FARTHEST depth of a 2x2 block of the depth buffer.
//   - Level n + 1 holds the farthest depth of 2x2 texels of level n, down to a 1x1 level.
//   - One texel of level n therefore covers 2^(n + 1) x 2^(n + 1) depth pixels.
//   - That also holds at the right and bottom edge of a size that is not a power of two.
//   - There the edge block is smaller and its farthest depth is taken over the pixels that exist.
//   - Depth is 0 at the near plane and 1 at the far plane (core::Perspective), so "farthest" is the maximum.
//
// The test:
//   - Project the eight corners of the axis-aligned box around the sphere (so the box is conservative).
//   - Take the pixel rectangle they span and their smallest depth.
//   - The sphere is hidden when that depth lies behind the farthest depth stored for every pixel of the rectangle.
//   - A small bias is added to that farthest depth.
//   - Anything the projection cannot bound (a corner at or behind the camera plane) counts as visible.

#pragma once

#include <vector>

#include "Core/BasicTypes.h"
#include "Core/Math.h"
#include "Reflect/MetaTags.h"

namespace jobs
{
	struct JobSystem;
}

namespace render
{
	// levels the shaders bind (one texture each); level 0 is half resolution, so 12 levels end at 2x2
	// for sizes up to 8192 (4096 >> 11)
	inline constexpr u32 HIZ_MAX_LEVELS = 12;
	inline constexpr u32 HIZ_BASE_SHIFT = 1; // level 0 texel = 2 x 2 depth pixels
	// Levels one compute dispatch builds (Shaders/Hiz.hlsl CSBuildLevels): one read-write storage texture each, and 4 is what every
	// Vulkan device binds per stage (maxPerStageDescriptorStorageImages) and Device.h MAX_BOUND_STORAGE_TEXTURES allows.
	inline constexpr u32 HIZ_LEVELS_PER_PASS = 4;
	// slack against depth rounding: hidden only when behind by more than this
	inline constexpr f32 HIZ_DEPTH_BIAS = 1e-5f;
	// The GPU time scope the renderer opens around the whole pyramid build (Device::m_LastFrameGpuTimings, timestamps tier).
	inline constexpr const char* HIZ_GPU_TIMER_NAME = "HiZ";
	// Maximum pyramid texels read per axis for one sphere.
	// When "Most pyramid levels" cuts the pyramid short, a sphere needing more samples counts as visible.
	// This bounds work per thread without culling wrongly.
	// Cull.hlsl mirrors this value.
	inline constexpr u32 HIZ_MAX_SAMPLES_PER_AXIS = 4;

	// The occlusion settings of a renderer. Reflected (Tools/Metagen, Source/Reflect): the inspector and JSON read the field table.
	META_STRUCT(inspect)

	struct OcclusionSettings
	{
		META_PROPERTY(tooltip = "Two-phase Hi-Z occlusion culling (GPU culling path only)")
		bool m_IsEnabled = false;

		META_PROPERTY
		(
			ui.drag,
			min = 0.0f,
			max = 0.01f,
			step = 0.000001f,
			tooltip = "Slack against depth rounding: hidden only when behind by more than this"
		)
		f32 m_DepthBias = HIZ_DEPTH_BIAS;

		META_PROPERTY
		(
			min = 1.0f,
			max = 12.0f,
			step = 1.0f,
			tooltip = "Most pyramid levels (each is a texture and a compute pass); fewer levels test big spheres less tightly"
		)
		u32 m_MaxPyramidLevels = HIZ_MAX_LEVELS;
	};

	// Texels per side of `level` for a depth buffer `fullSize` pixels wide (or high).
	u32 HizLevelExtent(u32 fullSize, u32 level);

	// Levels needed to reach a 1x1 level for a depth buffer of this size, at most `maxLevels` (and HIZ_MAX_LEVELS).
	u32 HizLevelCount(u32 width, u32 height, u32 maxLevels = HIZ_MAX_LEVELS);

	// Compute dispatches that build `levelCount` levels (HIZ_LEVELS_PER_PASS per dispatch).
	constexpr u32 HizPassCount(u32 levelCount)
	{
		return (levelCount + HIZ_LEVELS_PER_PASS - 1) / HIZ_LEVELS_PER_PASS;
	}

	// A sphere as the depth buffer sees it.
	struct SphereScreenBounds
	{
		// false: a corner is at or behind the camera plane, the sphere cannot be tested
		bool m_IsValid = false;
		i32 m_MinX = 0; // pixel rectangle, inclusive, clamped to the depth buffer
		i32 m_MinY = 0;
		i32 m_MaxX = 0;
		i32 m_MaxY = 0;
		f32 m_NearestDepth = 0.0f; // smallest depth of the box corners, never below 0
	};

	// Bounds are invalid if any corner of the sphere's enclosing box reaches the camera plane.
	SphereScreenBounds ProjectSphere(const core::Mat4& viewProjection, const core::Sphere& sphere, u32 width, u32 height);

	// The lowest-resolution level whose texels cover the rectangle with at most two texels per side (all of them are then read at
	// one level), at most `levelCount - 1`.
	u32 SelectHizLevel(const SphereScreenBounds& bounds, u32 levelCount);

	// CPU pyramid (reference for the tests; the GPU builds the same one with compute passes).
	struct HizPyramid
	{
		u32 m_LevelCount = 0;
		u32 m_Width[HIZ_MAX_LEVELS] = {};
		u32 m_Height[HIZ_MAX_LEVELS] = {};
		std::vector<f32> m_Levels[HIZ_MAX_LEVELS]; // row-major, farthest depth
	};

	// Every level is a parallel loop over its rows on `jobs` (the app's job system; null = on the calling thread).
	void BuildHizPyramid(const f32* depth, u32 width, u32 height, HizPyramid& pyramid, jobs::JobSystem* jobs = nullptr);

	// The farthest depth over the pyramid texels that cover `bounds` at `level`.
	f32 HizFarthestDepth(const HizPyramid& pyramid, const SphereScreenBounds& bounds, u32 level);

	// Requires a populated pyramid matching the depth buffer size. Unbounded or oversized projections count as visible.
	bool IsSphereOccluded
	(
		const HizPyramid& pyramid,
		const core::Mat4& viewProjection,
		const core::Sphere& sphere,
		u32 width,
		u32 height,
		f32 depthBias = HIZ_DEPTH_BIAS
	);
} // namespace render
