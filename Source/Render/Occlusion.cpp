// Source/Render/Occlusion.cpp
// Hi-Z occlusion maths (see Occlusion.h). The compute kernels repeat these functions; keep them in step.

#include "Occlusion.h"

#include <algorithm>
#include <cmath>

#include "Jobs/JobSystem.h"

namespace
{
	// a corner closer to the camera plane than this cannot be projected
	constexpr f32 MIN_CLIP_W = 1e-6f;
	constexpr u32 BOX_CORNER_COUNT = 8;
	// rows one job reduces (a few thousand texels: well above the cost of a job)
	constexpr u32 HIZ_ROWS_PER_JOB = 32;

	// The farthest depth of the 2 x 2 block of the source under texel (x, y) of the next level, the block clamped to the
	// source (the edge block of an odd size has fewer pixels).
	f32 FarthestOfBlock(const f32* source, u32 sourceWidth, u32 sourceHeight, u32 x, u32 y)
	{
		f32 farthest = 0.0f;

		for (u32 dy = 0; dy < 2; ++dy)
		{
			for (u32 dx = 0; dx < 2; ++dx)
			{
				const u32 sx = std::min(2 * x + dx, sourceWidth - 1);
				const u32 sy = std::min(2 * y + dy, sourceHeight - 1);
				farthest = std::max(farthest, source[static_cast<size_t>(sy) * sourceWidth + sx]);
			}
		}

		return farthest;
	}

	// Reduces row `y` of a level: every texel takes the farthest depth of its 2 x 2 source block.
	void ReduceHizRow(const f32* source, u32 sourceWidth, u32 sourceHeight, f32* destination, u32 levelWidth, u32 y)
	{
		for (u32 x = 0; x < levelWidth; ++x)
		{
			const f32 farthest = FarthestOfBlock(source, sourceWidth, sourceHeight, x, y);

			destination[static_cast<size_t>(y) * levelWidth + x] = farthest;
		}
	}
} // namespace

namespace render
{
	u32 HizLevelExtent(u32 fullSize, u32 level)
	{
		const u32 block = 1u << (level + HIZ_BASE_SHIFT);

		return std::max(1u, (fullSize + block - 1u) / block);
	}

	u32 HizLevelCount(u32 width, u32 height, u32 maxLevels)
	{
		const u32 limit = std::clamp(maxLevels, 1u, HIZ_MAX_LEVELS);
		u32 levels = 1;

		while (levels < limit)
		{
			const bool isWidthAboveOne = HizLevelExtent(width, levels - 1) > 1;
			const bool isHeightAboveOne = HizLevelExtent(height, levels - 1) > 1;

			if (!isWidthAboveOne && !isHeightAboveOne)
			{
				break;
			}

			++levels;
		}

		return levels;
	}

	SphereScreenBounds ProjectSphere(const core::Mat4& viewProjection, const core::Sphere& sphere, u32 width, u32 height)
	{
		SphereScreenBounds bounds;
		const f32* m = viewProjection.m_Values;
		f32 minX = 1e30f;
		f32 minY = 1e30f;
		f32 maxX = -1e30f;
		f32 maxY = -1e30f;
		f32 nearest = 1e30f;

		for (u32 corner = 0; corner < BOX_CORNER_COUNT; ++corner)
		{
			const f32 x = sphere.m_Center.x + ((corner & 1u) ? sphere.m_Radius : -sphere.m_Radius);
			const f32 y = sphere.m_Center.y + ((corner & 2u) ? sphere.m_Radius : -sphere.m_Radius);
			const f32 z = sphere.m_Center.z + ((corner & 4u) ? sphere.m_Radius : -sphere.m_Radius);
			const f32 clipX = m[0] * x + m[1] * y + m[2] * z + m[3];
			const f32 clipY = m[4] * x + m[5] * y + m[6] * z + m[7];
			const f32 clipZ = m[8] * x + m[9] * y + m[10] * z + m[11];
			const f32 clipW = m[12] * x + m[13] * y + m[14] * z + m[15];

			if (clipW <= MIN_CLIP_W)
			{
				return bounds; // not valid: the box reaches the camera plane
			}

			const f32 inverseW = 1.0f / clipW;
			const f32 pixelX = (clipX * inverseW * 0.5f + 0.5f) * static_cast<f32>(width);
			// row 0 is the top
			const f32 pixelY = (0.5f - clipY * inverseW * 0.5f) * static_cast<f32>(height);

			minX = std::min(minX, pixelX);
			maxX = std::max(maxX, pixelX);
			minY = std::min(minY, pixelY);
			maxY = std::max(maxY, pixelY);
			nearest = std::min(nearest, clipZ * inverseW);
		}

		const i32 lastX = static_cast<i32>(width) - 1;
		const i32 lastY = static_cast<i32>(height) - 1;
		bounds.m_MinX = std::clamp(static_cast<i32>(std::floor(minX)), 0, lastX);
		bounds.m_MaxX = std::clamp(static_cast<i32>(std::floor(maxX)), 0, lastX);
		bounds.m_MinY = std::clamp(static_cast<i32>(std::floor(minY)), 0, lastY);
		bounds.m_MaxY = std::clamp(static_cast<i32>(std::floor(maxY)), 0, lastY);
		bounds.m_NearestDepth = std::max(nearest, 0.0f);
		bounds.m_IsValid = true;

		return bounds;
	}

	u32 SelectHizLevel(const SphereScreenBounds& bounds, u32 levelCount)
	{
		u32 level = 0;

		while (level + 1 < levelCount)
		{
			const u32 shift = level + HIZ_BASE_SHIFT;
			const i32 spanX = (bounds.m_MaxX >> shift) - (bounds.m_MinX >> shift);
			const i32 spanY = (bounds.m_MaxY >> shift) - (bounds.m_MinY >> shift);

			if (spanX <= 1 && spanY <= 1)
			{
				break;
			}

			++level;
		}

		return level;
	}

	void BuildHizPyramid(const f32* depth, u32 width, u32 height, HizPyramid& pyramid, jobs::JobSystem* jobs)
	{
		pyramid = HizPyramid{};
		pyramid.m_LevelCount = HizLevelCount(width, height);

		for (u32 level = 0; level < pyramid.m_LevelCount; ++level)
		{
			const u32 levelWidth = HizLevelExtent(width, level);
			const u32 levelHeight = HizLevelExtent(height, level);
			pyramid.m_Width[level] = levelWidth;
			pyramid.m_Height[level] = levelHeight;
			pyramid.m_Levels[level].assign(static_cast<size_t>(levelWidth) * levelHeight, 0.0f);
			// Source: the depth buffer for level 0, the level below otherwise; every texel takes the farthest of a 2 x 2 block, the
			// block clamped to the source (the edge block of an odd size has fewer pixels).
			const f32* source = level == 0 ? depth : pyramid.m_Levels[level - 1].data();
			const u32 sourceWidth = level == 0 ? width : pyramid.m_Width[level - 1];
			const u32 sourceHeight = level == 0 ? height : pyramid.m_Height[level - 1];
			f32* destination = pyramid.m_Levels[level].data();
			// Rows are independent (each reads the level below, writes its own row): a ParallelFor over rows.
			const auto reduceRows = [&](u32 firstRow, u32 endRow, u32)
			{
				for (u32 y = firstRow; y < endRow; ++y)
				{
					ReduceHizRow(source, sourceWidth, sourceHeight, destination, levelWidth, y);
				}
			};

			jobs::ParallelFor(jobs, "HizLevelRows", levelHeight, HIZ_ROWS_PER_JOB, reduceRows);
		}
	}

	f32 HizFarthestDepth(const HizPyramid& pyramid, const SphereScreenBounds& bounds, u32 level)
	{
		const u32 shift = level + HIZ_BASE_SHIFT;
		f32 farthest = 0.0f;

		for (i32 y = bounds.m_MinY >> shift; y <= (bounds.m_MaxY >> shift); ++y)
		{
			for (i32 x = bounds.m_MinX >> shift; x <= (bounds.m_MaxX >> shift); ++x)
			{
				const u32 cx = std::min(static_cast<u32>(x), pyramid.m_Width[level] - 1);
				const u32 cy = std::min(static_cast<u32>(y), pyramid.m_Height[level] - 1);
				farthest = std::max(farthest, pyramid.m_Levels[level][static_cast<size_t>(cy) * pyramid.m_Width[level] + cx]);
			}
		}

		return farthest;
	}

	bool IsSphereOccluded
	(
		const HizPyramid& pyramid,
		const core::Mat4& viewProjection,
		const core::Sphere& sphere,
		u32 width,
		u32 height,
		f32 depthBias
	)
	{
		const SphereScreenBounds bounds = ProjectSphere(viewProjection, sphere, width, height);

		if (!bounds.m_IsValid)
		{
			return false;
		}

		const u32 level = SelectHizLevel(bounds, pyramid.m_LevelCount);
		const u32 shift = level + HIZ_BASE_SHIFT;
		const i32 texelsX = (bounds.m_MaxX >> shift) - (bounds.m_MinX >> shift) + 1;
		const i32 texelsY = (bounds.m_MaxY >> shift) - (bounds.m_MinY >> shift) + 1;

		if (texelsX > static_cast<i32>(HIZ_MAX_SAMPLES_PER_AXIS) ||
			texelsY > static_cast<i32>(HIZ_MAX_SAMPLES_PER_AXIS))
		{
			return false; // too many texels at the coarsest level there is: counts as visible
		}

		return bounds.m_NearestDepth > HizFarthestDepth(pyramid, bounds, level) + depthBias;
	}
} // namespace render
