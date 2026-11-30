// Source/Render/Tests/OcclusionTests.cpp
// Host-free tests of the Hi-Z maths (Occlusion.h): pyramid level sizes, the pyramid itself on sizes that are not powers of two,
// the projection of a bounding sphere to a pixel rectangle and its nearest depth, the level choice, and the property the GPU
// kernels rely on: a sphere reported as hidden lies behind every depth pixel under its rectangle (never culls a visible sphere).
#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

#include "doctest/doctest.h"

#include "Jobs/JobSystem.h"
#include "Reflect/Json.h"
#include "Reflect/Registry.h"
#include "Render/Occlusion.h"

REFLECT_DECLARE_MODULE(prismlab_render_core);

using namespace render;

namespace
{
	constexpr f32 FOV_Y = 1.0f;
	constexpr f32 NEAR_PLANE = 0.1f;
	constexpr f32 FAR_PLANE = 100.0f;

	core::Mat4 MakeCamera(f32 aspect)
	{
		const core::Mat4 view = core::LookAt({ 0.0f, 0.0f, 0.0f }, { 0.0f, 0.0f, -1.0f }, { 0.0f, 1.0f, 0.0f });
		return core::Multiply(core::Perspective(FOV_Y, aspect, NEAR_PLANE, FAR_PLANE), view);
	}

	// Depth of a point on the view axis at `distance` in front of the camera, as the rasteriser writes it.
	f32 AxisDepth(const core::Mat4& viewProjection, f32 distance)
	{
		const f32* m = viewProjection.m_Values;
		return (m[10] * -distance + m[11]) / distance; // clip z over clip w = distance
	}

	// Small deterministic generator: the tests must not depend on the platform's rand().
	struct Lcg
	{
		u32 m_State = 12345;
		f32 Next()
		{
			m_State = m_State * 1664525u + 1013904223u;
			return static_cast<f32>(m_State >> 8) / static_cast<f32>(1u << 24);
		}
	};
} // namespace

TEST_CASE("PyramidLevelSizesFollowTheDepthBuffer")
{
	CHECK((HizLevelExtent(1280, 0) == 640 && HizLevelExtent(1280, 1) == 320 && HizLevelExtent(720, 0) == 360));
	CHECK((HizLevelExtent(5, 0) == 3 && HizLevelExtent(5, 1) == 2 && HizLevelExtent(5, 2) == 1));
	CHECK((HizLevelExtent(1, 0) == 1 && HizLevelExtent(1, 5) == 1));
	CHECK(HizLevelCount(5, 3) == 3);
	CHECK((HizLevelCount(1, 1) == 1 && HizLevelCount(2, 2) == 1));
	CHECK(HizLevelCount(1280, 720) == 11); // 640, 320, ... 5, 3, 2, 1
	CHECK
	(
		(HizLevelExtent(1280, HizLevelCount(1280, 720) - 1) == 1 &&
		 HizLevelExtent(720, HizLevelCount(1280, 720) - 1) == 1)
	);
	CHECK(HizLevelCount(100000, 100000) == HIZ_MAX_LEVELS);
}

TEST_CASE("PyramidAtlasHoldsEveryLevelWithoutOverlap")
{
	struct AtlasCase
	{
		u32 m_Width;
		u32 m_Height;
	};
	const AtlasCase cases[] = { { 1280, 720 }, { 1920, 1080 }, { 5, 3 }, { 1, 1 }, { 64, 2000 }, { 8192, 8192 } };
	for (const AtlasCase& size : cases)
	{
		const u32 levels = HizLevelCount(size.m_Width, size.m_Height);
		const HizAtlasLayout layout = MakeHizAtlasLayout(size.m_Width, size.m_Height, levels);
		std::vector<u8> covered(static_cast<size_t>(layout.m_Width) * layout.m_Height, 0);
		bool isInside = true;
		bool isDisjoint = true;
		for (u32 level = 0; level < levels; ++level)
		{
			const u32 width = HizLevelExtent(size.m_Width, level);
			const u32 height = HizLevelExtent(size.m_Height, level);
			isInside &= layout.m_OriginX[level] + width <= layout.m_Width &&
				layout.m_OriginY[level] + height <= layout.m_Height;
			for (u32 y = 0; y < height && isInside; ++y)
			{
				for (u32 x = 0; x < width; ++x)
				{
					u8& texel = covered[static_cast<size_t>(layout.m_OriginY[level] + y) * layout.m_Width +
										layout.m_OriginX[level] + x];
					isDisjoint &= texel == 0;
					texel = 1;
				}
			}
		}
		CHECK(isInside);
		CHECK(isDisjoint);
		// Level 0 at the corner, the rest in a column beside it: about one and a half times level 0.
		CHECK((layout.m_OriginX[0] == 0 && layout.m_OriginY[0] == 0));
		CHECK(layout.m_Width <= HizLevelExtent(size.m_Width, 0) + HizLevelExtent(size.m_Width, 1));
	}
}

TEST_CASE("PyramidTexelsAreTheFarthestDepthOfTheirBlock")
{
	constexpr u32 WIDTH = 37;
	constexpr u32 HEIGHT = 23;
	std::vector<f32> depth(static_cast<size_t>(WIDTH) * HEIGHT);
	Lcg random;
	for (f32& d : depth)
	{
		d = random.Next();
	}
	HizPyramid pyramid;
	BuildHizPyramid(depth.data(), WIDTH, HEIGHT, pyramid);
	REQUIRE(pyramid.m_LevelCount == HizLevelCount(WIDTH, HEIGHT));
	bool areAllTexelsRight = true;
	for (u32 level = 0; level < pyramid.m_LevelCount; ++level)
	{
		const u32 block = 1u << (level + HIZ_BASE_SHIFT);
		for (u32 y = 0; y < pyramid.m_Height[level]; ++y)
		{
			for (u32 x = 0; x < pyramid.m_Width[level]; ++x)
			{
				f32 farthest = 0.0f;
				for (u32 py = y * block; py < std::min((y + 1) * block, HEIGHT); ++py)
				{
					for (u32 px = x * block; px < std::min((x + 1) * block, WIDTH); ++px)
					{
						farthest = std::max(farthest, depth[static_cast<size_t>(py) * WIDTH + px]);
					}
				}
				areAllTexelsRight &=
					pyramid.m_Levels[level][static_cast<size_t>(y) * pyramid.m_Width[level] + x] == farthest;
			}
		}
	}
	CHECK(areAllTexelsRight); // every texel of every level, also at the ragged right and bottom edge
}

TEST_CASE("LevelChoiceCoversTheRectangleWithTwoTexels")
{
	SphereScreenBounds bounds;
	bounds.m_IsValid = true;
	bounds.m_MinX = bounds.m_MinY = 0;
	bounds.m_MaxX = bounds.m_MaxY = 1;
	CHECK(SelectHizLevel(bounds, 10) == 0); // one level-0 texel
	bounds.m_MaxX = bounds.m_MaxY = 3;
	CHECK(SelectHizLevel(bounds, 10) == 0); // two texels per side is allowed
	bounds.m_MaxX = bounds.m_MaxY = 5;
	CHECK(SelectHizLevel(bounds, 10) == 1); // three at level 0, two at level 1
	bounds.m_MinX = bounds.m_MinY = 3; // 3..5 straddles a level-1 boundary at 4: texels 1 and 1..2
	bounds.m_MaxX = bounds.m_MaxY = 5;
	CHECK(SelectHizLevel(bounds, 10) == 0);
	bounds.m_MinX = bounds.m_MinY = 0;
	bounds.m_MaxX = bounds.m_MaxY = 1000;
	CHECK(SelectHizLevel(bounds, 4) == 3); // never past the last level
	CHECK(SelectHizLevel(bounds, 1) == 0);
}

TEST_CASE("SphereProjectionGivesTheRectangleAndTheNearestDepth")
{
	constexpr u32 WIDTH = 160;
	constexpr u32 HEIGHT = 90;
	const core::Mat4 camera = MakeCamera(static_cast<f32>(WIDTH) / HEIGHT);
	const SphereScreenBounds centered = ProjectSphere(camera, { { 0.0f, 0.0f, -10.0f }, 1.0f }, WIDTH, HEIGHT);
	REQUIRE(centered.m_IsValid);
	// Symmetric about the screen centre, a few pixels wide, and the nearest depth is that of the box face at distance 9.
	CHECK
	(
		(centered.m_MinX + centered.m_MaxX == static_cast<i32>(WIDTH) - 1 ||
		 centered.m_MinX + centered.m_MaxX == static_cast<i32>(WIDTH))
	);
	CHECK((centered.m_MaxX - centered.m_MinX > 4 && centered.m_MaxX - centered.m_MinX < 40));
	CHECK(std::fabs(centered.m_NearestDepth - AxisDepth(camera, 9.0f)) < 1e-4f);
	// Up on the screen is row 0: a sphere above the axis has a smaller row than one below it.
	const SphereScreenBounds above = ProjectSphere(camera, { { 0.0f, 3.0f, -10.0f }, 1.0f }, WIDTH, HEIGHT);
	const SphereScreenBounds below = ProjectSphere(camera, { { 0.0f, -3.0f, -10.0f }, 1.0f }, WIDTH, HEIGHT);
	CHECK(above.m_MaxY < below.m_MinY);
	// Farther away: a smaller rectangle and a larger depth.
	const SphereScreenBounds far = ProjectSphere(camera, { { 0.0f, 0.0f, -40.0f }, 1.0f }, WIDTH, HEIGHT);
	CHECK((far.m_MaxX - far.m_MinX < centered.m_MaxX - centered.m_MinX && far.m_NearestDepth > centered.m_NearestDepth)
	);
	// A box that reaches the camera plane cannot be bounded; behind the camera likewise.
	CHECK(!ProjectSphere(camera, { { 0.0f, 0.0f, -0.5f }, 1.0f }, WIDTH, HEIGHT).m_IsValid);
	CHECK(!ProjectSphere(camera, { { 0.0f, 0.0f, 5.0f }, 1.0f }, WIDTH, HEIGHT).m_IsValid);
	// Partly outside the screen: clamped to the depth buffer.
	const SphereScreenBounds edge = ProjectSphere(camera, { { -30.0f, 0.0f, -10.0f }, 1.0f }, WIDTH, HEIGHT);
	CHECK((edge.m_IsValid && edge.m_MinX >= 0 && edge.m_MaxX <= static_cast<i32>(WIDTH) - 1));
}

TEST_CASE("AWallHidesWhatIsBehindItAndNotWhatIsInFrontOrInside")
{
	constexpr u32 WIDTH = 160;
	constexpr u32 HEIGHT = 90;
	const core::Mat4 camera = MakeCamera(static_cast<f32>(WIDTH) / HEIGHT);
	const f32 wallDepth = AxisDepth(camera, 10.0f);
	const std::vector<f32> wall(static_cast<size_t>(WIDTH) * HEIGHT, wallDepth);
	HizPyramid pyramid;
	BuildHizPyramid(wall.data(), WIDTH, HEIGHT, pyramid);
	CHECK(IsSphereOccluded(pyramid, camera, { { 0.0f, 0.0f, -20.0f }, 1.0f }, WIDTH, HEIGHT)); // behind
	CHECK(!IsSphereOccluded(pyramid, camera, { { 0.0f, 0.0f, -5.0f }, 1.0f }, WIDTH, HEIGHT)); // in front
	CHECK(!IsSphereOccluded(pyramid, camera, { { 0.0f, 0.0f, -10.0f }, 1.0f }, WIDTH, HEIGHT)
	); // sticks through the wall
	CHECK(!IsSphereOccluded(pyramid, camera, { { 0.0f, 0.0f, -0.5f }, 1.0f }, WIDTH, HEIGHT)); // not testable
}

TEST_CASE("AHoleInTheDepthKeepsTheSphereVisible")
{
	constexpr u32 WIDTH = 160;
	constexpr u32 HEIGHT = 90;
	const core::Mat4 camera = MakeCamera(static_cast<f32>(WIDTH) / HEIGHT);
	std::vector<f32> depth(static_cast<size_t>(WIDTH) * HEIGHT, AxisDepth(camera, 10.0f));
	const core::Sphere sphere = { { 0.0f, 0.0f, -20.0f }, 1.0f };
	HizPyramid pyramid;
	BuildHizPyramid(depth.data(), WIDTH, HEIGHT, pyramid);
	REQUIRE(IsSphereOccluded(pyramid, camera, sphere, WIDTH, HEIGHT));
	// One far pixel (the clear value) inside the rectangle: the farthest depth over the rectangle is now the far plane.
	depth[static_cast<size_t>(HEIGHT / 2) * WIDTH + WIDTH / 2] = 1.0f;
	BuildHizPyramid(depth.data(), WIDTH, HEIGHT, pyramid);
	CHECK(!IsSphereOccluded(pyramid, camera, sphere, WIDTH, HEIGHT));
}

// The property the GPU relies on, on random depth buffers and random spheres: "occluded" means the sphere's nearest depth is
// behind EVERY depth pixel of its rectangle (with the bias), checked by brute force over the pixels.
TEST_CASE("OccludedMeansBehindEveryPixelOfTheRectangle")
{
	constexpr u32 WIDTH = 97;
	constexpr u32 HEIGHT = 61;
	const core::Mat4 camera = MakeCamera(static_cast<f32>(WIDTH) / HEIGHT);
	Lcg random;
	u32 occludedCount = 0;
	u32 visibleCount = 0;
	bool isConservative = true;
	for (u32 round = 0; round < 30; ++round)
	{
		// A depth buffer made of a few rectangles at random depths over a far background.
		std::vector<f32> depth(static_cast<size_t>(WIDTH) * HEIGHT, 1.0f);
		for (u32 box = 0; box < 6; ++box)
		{
			const u32 x0 = static_cast<u32>(random.Next() * WIDTH);
			const u32 y0 = static_cast<u32>(random.Next() * HEIGHT);
			const u32 x1 = std::min(WIDTH, x0 + 5 + static_cast<u32>(random.Next() * 50));
			const u32 y1 = std::min(HEIGHT, y0 + 5 + static_cast<u32>(random.Next() * 40));
			const f32 d = AxisDepth(camera, 2.0f + random.Next() * 30.0f);
			for (u32 y = y0; y < y1; ++y)
			{
				for (u32 x = x0; x < x1; ++x)
				{
					depth[static_cast<size_t>(y) * WIDTH + x] = d;
				}
			}
		}
		HizPyramid pyramid;
		BuildHizPyramid(depth.data(), WIDTH, HEIGHT, pyramid);
		for (u32 sphereIndex = 0; sphereIndex < 200; ++sphereIndex)
		{
			const core::Sphere sphere =
			{
				{ (random.Next() - 0.5f) * 40.0f, (random.Next() - 0.5f) * 24.0f, -(1.0f + random.Next() * 60.0f) },
				0.2f + random.Next() * 4.0f,
			};
			const SphereScreenBounds bounds = ProjectSphere(camera, sphere, WIDTH, HEIGHT);
			if (!IsSphereOccluded(pyramid, camera, sphere, WIDTH, HEIGHT))
			{
				++visibleCount;
				continue;
			}
			++occludedCount;
			for (i32 y = bounds.m_MinY; y <= bounds.m_MaxY; ++y)
			{
				for (i32 x = bounds.m_MinX; x <= bounds.m_MaxX; ++x)
				{
					isConservative &= depth[static_cast<size_t>(y) * WIDTH + static_cast<size_t>(x)] + HIZ_DEPTH_BIAS <
						bounds.m_NearestDepth;
				}
			}
		}
	}
	CHECK(isConservative);
	CHECK((occludedCount > 100 && visibleCount > 100)); // the test saw both outcomes
}

// The pyramid build on the job system gives exactly the serial result (rows are independent), also with more workers than rows.
TEST_CASE("PyramidOnTheJobSystemEqualsTheSerialBuild")
{
	constexpr u32 WIDTH = 301;
	constexpr u32 HEIGHT = 197;
	std::vector<f32> depth(static_cast<size_t>(WIDTH) * HEIGHT);
	Lcg random;
	for (f32& d : depth)
	{
		d = random.Next();
	}
	jobs::JobSystem jobSystem({ .m_WorkerThreadCount = 4 });
	HizPyramid serial;
	HizPyramid parallel;
	BuildHizPyramid(depth.data(), WIDTH, HEIGHT, serial);
	BuildHizPyramid(depth.data(), WIDTH, HEIGHT, parallel, &jobSystem);
	REQUIRE(serial.m_LevelCount == parallel.m_LevelCount);
	bool areLevelsEqual = true;
	for (u32 level = 0; level < serial.m_LevelCount; ++level)
	{
		areLevelsEqual &= serial.m_Levels[level] == parallel.m_Levels[level];
	}
	CHECK(areLevelsEqual);
}

TEST_CASE("FewerPyramidLevelsStillNeverCullAVisibleSphere")
{
	CHECK((HizLevelCount(1280, 720, 4) == 4 && HizLevelCount(1280, 720, 0) == 1 && HizLevelCount(1280, 720, 99) == 11));
	constexpr u32 WIDTH = 160;
	constexpr u32 HEIGHT = 90;
	const core::Mat4 camera = MakeCamera(static_cast<f32>(WIDTH) / HEIGHT);
	std::vector<f32> depth(static_cast<size_t>(WIDTH) * HEIGHT, AxisDepth(camera, 10.0f));
	depth[static_cast<size_t>(HEIGHT / 2) * WIDTH + WIDTH / 2] = 1.0f; // one far pixel in the middle
	HizPyramid pyramid;
	BuildHizPyramid(depth.data(), WIDTH, HEIGHT, pyramid);
	const core::Sphere sphere = { { 0.0f, 0.0f, -20.0f }, 1.0f };
	CHECK(!IsSphereOccluded(pyramid, camera, sphere, WIDTH, HEIGHT));
	// A larger bias only ever hides less.
	const core::Sphere behindWall = { { 20.0f, 0.0f, -40.0f }, 1.0f };
	const bool isHiddenByDefault = IsSphereOccluded(pyramid, camera, behindWall, WIDTH, HEIGHT);
	const bool isHiddenWithHugeBias = IsSphereOccluded(pyramid, camera, behindWall, WIDTH, HEIGHT, 1.0f);
	CHECK((isHiddenByDefault && !isHiddenWithHugeBias));
}

TEST_CASE("ASphereNeedingTooManyTexelsCountsAsVisible")
{
	// With one pyramid level a large sphere would read every level-0 texel under it; past HIZ_MAX_SAMPLES_PER_AXIS per axis
	// it counts as visible instead (bounded work on the GPU). With every level the same sphere is hidden.
	constexpr u32 WIDTH = 160;
	constexpr u32 HEIGHT = 90;
	const core::Mat4 camera = MakeCamera(static_cast<f32>(WIDTH) / HEIGHT);
	const std::vector<f32> wall(static_cast<size_t>(WIDTH) * HEIGHT, AxisDepth(camera, 10.0f));
	HizPyramid pyramid;
	BuildHizPyramid(wall.data(), WIDTH, HEIGHT, pyramid);
	const core::Sphere large = { { 0.0f, 0.0f, -20.0f }, 5.0f };
	CHECK(IsSphereOccluded(pyramid, camera, large, WIDTH, HEIGHT));
	const SphereScreenBounds bounds = ProjectSphere(camera, large, WIDTH, HEIGHT);
	REQUIRE(bounds.m_IsValid);
	const i32 levelZeroTexels = (bounds.m_MaxX >> HIZ_BASE_SHIFT) - (bounds.m_MinX >> HIZ_BASE_SHIFT) + 1;
	REQUIRE(levelZeroTexels > static_cast<i32>(HIZ_MAX_SAMPLES_PER_AXIS));
	pyramid.m_LevelCount = 1; // the "Most pyramid levels" setting at its lowest
	CHECK(!IsSphereOccluded(pyramid, camera, large, WIDTH, HEIGHT));
	// A small sphere still fits the bound at level 0 and stays hidden.
	CHECK(IsSphereOccluded(pyramid, camera, { { 0.0f, 0.0f, -40.0f }, 0.2f }, WIDTH, HEIGHT));
}

// OcclusionSettings is reflected: the field table lists the three settings with their attributes, and JSON round-trips them.
TEST_CASE("OcclusionSettingsAreReflectedAndRoundTripThroughJson")
{
	reflect::Registry registry = reflect::MakeRegistry();
	MetaRegister_prismlab_render_core(registry);
	std::string errors;
	REQUIRE(reflect::FinalizeRegistry(registry, &errors));
	const reflect::TypeInfo* type = reflect::FindType(registry, "render::OcclusionSettings");
	REQUIRE(type != nullptr);
	CHECK(reflect::FindField(*type, "m_IsEnabled") != nullptr);
	CHECK(reflect::FindField(*type, "m_DepthBias") != nullptr);
	CHECK(reflect::FindField(*type, "m_MaxPyramidLevels") != nullptr);
	OcclusionSettings settings;
	settings.m_IsEnabled = true;
	settings.m_DepthBias = 0.00025f;
	settings.m_MaxPyramidLevels = 7;
	std::string json;
	reflect::WriteJson(json, &settings, *type);
	OcclusionSettings loaded;
	CHECK(reflect::ReadJson(json, &loaded, *type).m_IsOk);
	CHECK((loaded.m_IsEnabled && loaded.m_DepthBias == 0.00025f && loaded.m_MaxPyramidLevels == 7));
}
