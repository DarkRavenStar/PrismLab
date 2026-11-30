// Source/Render/Occlusion.h
// Hi-Z occlusion culling, the host-free part: the depth pyramid layout, the projection of a bounding sphere to a screen
// rectangle with its nearest depth, the pyramid level choice, and a CPU reference of the whole test. The compute kernels follow
// these functions: Shaders/Cull.hlsl (CSCount, CSHistory) line by line, Shaders/Hiz.hlsl (CSBuildLevel) with one gather per
// 2 x 2 block of BuildHizPyramid.
// Tests/OcclusionTests.cpp checks the maths here; Tests/OcclusionGpuTest.cpp compares the GPU's pyramid with this one byte for
// byte and checks that GPU culling is conservative.
//
// The pyramid: level 0 is half the depth resolution (each texel holds the FARTHEST depth of a 2x2 block of the depth buffer),
// level n + 1 holds the farthest depth of 2x2 texels of level n, down to a 1x1 level. One texel of level n therefore covers
// 2^(n + 1) x 2^(n + 1) depth pixels, also at the right and bottom edge of a size that is not a power of two (the edge block is
// smaller and its farthest depth is taken over the pixels that exist). Depth is 0 at the near plane and 1 at the far plane
// (core::Perspective), so "farthest" is the maximum.
//
// The test: project the eight corners of the axis-aligned box around the sphere (so the box is conservative), take the pixel
// rectangle they span and their smallest depth. The sphere is hidden when that smallest depth lies behind the farthest depth
// stored for every pixel of the rectangle, plus a small bias. Anything the projection cannot bound (a corner at or behind the
// camera plane) counts as visible.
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
	constexpr u32 HIZ_MAX_LEVELS = 12; // most pyramid levels; 12 reach 1x1 for sizes up to 8192
	constexpr u32 HIZ_BASE_SHIFT = 1; // level 0 texel = 2 x 2 depth pixels
	constexpr f32 HIZ_DEPTH_BIAS = 1e-5f; // slack against depth rounding: hidden only when behind by more than this
	// Most pyramid texels read per axis for one sphere. With every level the chosen level covers a sphere with 2 x 2 texels; when
	// the "Most pyramid levels" setting cuts the pyramid short, a large sphere would read every texel under it (about 518 000 on
	// a 1920 x 1080 target with one level, a GPU timeout risk). A sphere needing more counts as visible: never culls wrongly,
	// only culls less at such settings. Cull.hlsl mirrors this value.
	constexpr u32 HIZ_MAX_SAMPLES_PER_AXIS = 4;

	// The occlusion settings of a renderer. Reflected (tools/metagen, Engine/Reflect): the inspector and JSON read the field table.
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
			tooltip =
				"Most pyramid levels (each is a texture and a compute pass); fewer levels test big spheres less tightly"
		)
		u32 m_MaxPyramidLevels = HIZ_MAX_LEVELS;
	};

	// Texels per side of `level` for a depth buffer `fullSize` pixels wide (or high).
	u32 HizLevelExtent(u32 fullSize, u32 level);
	// Levels needed to reach a 1x1 level for a depth buffer of this size, at most `maxLevels` (and HIZ_MAX_LEVELS).
	u32 HizLevelCount(u32 width, u32 height, u32 maxLevels = HIZ_MAX_LEVELS);

	// The GPU test reads the pyramid from one R32F texture that holds every level (an atlas): level 0 at the top left, levels 1
	// and up stacked from the top in a column to its right. Why: one texture binding serves any level, so the occlusion test
	// computes a texel position instead of choosing among twelve bindings. Shaders/Cull.hlsl (HizAtlasOrigin) computes the same
	// origins; Tests/OcclusionTests.cpp checks that no two levels overlap.
	struct HizAtlasLayout
	{
		u32 m_Width = 0;
		u32 m_Height = 0;
		u32 m_OriginX[HIZ_MAX_LEVELS] = {};
		u32 m_OriginY[HIZ_MAX_LEVELS] = {};
	};

	HizAtlasLayout MakeHizAtlasLayout(u32 width, u32 height, u32 levelCount);

	// A sphere as the depth buffer sees it.
	struct SphereScreenBounds
	{
		bool m_IsValid = false; // false: a corner is at or behind the camera plane, the sphere cannot be tested
		i32 m_MinX = 0; // pixel rectangle, inclusive, clamped to the depth buffer
		i32 m_MinY = 0;
		i32 m_MaxX = 0;
		i32 m_MaxY = 0;
		f32 m_NearestDepth = 0.0f; // smallest depth of the box corners, never below 0
	};

	SphereScreenBounds ProjectSphere(
		const core::Mat4& viewProjection,
		const core::Sphere& sphere,
		u32 width,
		u32 height
	);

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
	bool IsSphereOccluded(
		const HizPyramid& pyramid,
		const core::Mat4& viewProjection,
		const core::Sphere& sphere,
		u32 width,
		u32 height,
		f32 depthBias = HIZ_DEPTH_BIAS
	);
} // namespace render
