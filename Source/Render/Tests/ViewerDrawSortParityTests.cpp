// Source/Render/Tests/ViewerDrawSortParityTests.cpp
// The viewer's radix sorts give exactly the order of a comparison sort.
//
// Checked:
//   - SortFrontToBack / SortBackToFront against std::stable_sort by squared distance.
//     With ties, zero, infinite and denormal distances, on both sides of the insertion-sort cut-over.
//   - The NaN policy: every NaN distance (either sign, any payload) ties beyond +infinity.
//     NaNs are last nearest first and first farthest first, in list order.
//   - BuildViewerDrawBatchesSystem's shadow and opaque batches against a reference that sorts the batch items with std::sort.
//     The sort key is (pipeline variant or masked bit, material, first index, index count, base vertex, list position).
//     Covered: keys that pack into 64 bits, into 128 bits, and that do not pack at all.

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <random>
#include <tuple>
#include <vector>

#include "doctest/doctest.h"

#include "Render/ViewerDrawLists.h"

namespace
{
	constexpr u32 RANDOM_SEED = 20261212;
	// The reference model's own flag for the items it builds; the system under test is checked through the batches
	// it returns (m_IsMasked), so the two values need no common source.
	constexpr u32 SHADOW_KEY_MASKED = 1;
	// the reference opaque item: the variant in the low two bits, then the bit of an alpha-masked material
	constexpr u32 OPAQUE_KEY_VARIANT_MASK = 3;
	constexpr u32 OPAQUE_KEY_MASKED = 4;
	constexpr f32 HUGE_COORDINATE = 1e30f; // squares to +infinity
	constexpr f32 TINY_COORDINATE = 1e-22f; // squares to a denormal or zero

	f32 SquaredDistance(core::Vec3 a, core::Vec3 b)
	{
		const core::Vec3 offset = a - b;

		return core::Dot(offset, offset);
	}

	std::vector<core::Vec3> MakeCenters(u32 count, std::mt19937& random)
	{
		std::vector<core::Vec3> centers(count);

		for (u32 i = 0; i < count; ++i)
		{
			// Few distinct values: most distances are ties.
			const auto coordinate = [&]
			{
				return static_cast<f32>(static_cast<i32>(random() % 9) - 4);
			};

			centers[i] =
			{
				.x = coordinate(),
				.y = coordinate(),
				.z = coordinate(),
			};

			switch (random() % 16)
			{
				case 0:
					centers[i] =
					{
						.x = HUGE_COORDINATE,
						.y = 0.0f,
						.z = 0.0f,
					};

					break;
				case 1:
					centers[i] =
					{
						.x = TINY_COORDINATE,
						.y = 0.0f,
						.z = 0.0f,
					};

					break;
				case 2: centers[i] = {}; break; // the eye itself: distance zero
				default: break;
			}
		}

		return centers;
	}

	void CheckDistanceSortsMatchStableSort(u32 count, std::mt19937& random)
	{
		const std::vector<core::Vec3> centers = MakeCenters(count, random);
		std::vector<u32> order(count);

		for (u32 i = 0; i < count; ++i)
		{
			order[i] = i;
		}

		std::shuffle(order.begin(), order.end(), random);
		const core::Vec3 eye{};
		std::vector<u64> sortScratch;

		for (const bool isBackToFront : { false, true })
		{
			std::vector<u32> sorted = order;
			std::vector<u32> expected = order;

			if (isBackToFront)
			{
				render::SortBackToFront(sorted, centers, eye, sortScratch);
			}
			else
			{
				render::SortFrontToBack(sorted, centers, eye, sortScratch);
			}

			std::stable_sort
			(
				expected.begin(),
				expected.end(),
				[&](u32 a, u32 b)
				{
					const f32 distanceA = SquaredDistance(centers[a], eye);
					const f32 distanceB = SquaredDistance(centers[b], eye);

					return isBackToFront ? distanceA > distanceB : distanceA < distanceB;
				}
			);

			CHECK(sorted == expected);
		}
	}

	// ---------------------------------------------------------------------------------------------- reference batching
	struct ReferenceItem
	{
		u32 m_KeyFlags = 0;
		u32 m_Material = 0;
		u32 m_FirstIndex = 0;
		u32 m_IndexCount = 0;
		i32 m_BaseVertex = 0;
		u32 m_Position = 0;
		u32 m_Draw = 0;
	};

	auto KeyOf(const ReferenceItem& item)
	{
		return std::tie(item.m_KeyFlags, item.m_Material, item.m_FirstIndex, item.m_IndexCount, item.m_BaseVertex);
	}

	// The batches of `items` after std::sort by key then position, with their instances appended to `instances`.
	std::vector<render::ViewerDrawBatch> BatchReference
	(
		std::vector<ReferenceItem> items,
		const std::vector<render::ViewerDraw>& draws,
		bool isShadow,
		std::vector<u32>& instances
	)
	{
		std::sort
		(
			items.begin(),
			items.end(),
			[](const ReferenceItem& a, const ReferenceItem& b)
			{
				return std::tuple_cat(KeyOf(a), std::tie(a.m_Position)) < std::tuple_cat(KeyOf(b), std::tie(b.m_Position));
			}
		);

		std::vector<render::ViewerDrawBatch> batches;
		std::vector<u32> firstItems;

		for (u32 i = 0; i < items.size(); ++i)
		{
			if (i > 0 && KeyOf(items[i - 1]) == KeyOf(items[i]))
			{
				++batches.back().m_InstanceCount;
				continue;
			}

			const ReferenceItem& item = items[i];
			batches.push_back
			(
				{
					.m_FirstIndex = item.m_FirstIndex,
					.m_IndexCount = item.m_IndexCount,
					.m_BaseVertex = item.m_BaseVertex,
					.m_Material = draws[item.m_Draw].m_Material,
					.m_InstanceCount = 1,
					.m_Order = item.m_Position,
					.m_Variant = isShadow
						? render::ViewerPipelineVariant::SINGLE_SIDED
						: static_cast<render::ViewerPipelineVariant>(item.m_KeyFlags & OPAQUE_KEY_VARIANT_MASK),
					.m_IsMasked = (item.m_KeyFlags & (isShadow ? SHADOW_KEY_MASKED : OPAQUE_KEY_MASKED)) != 0,
				}
			);

			firstItems.push_back(i);
		}

		std::vector<u32> batchOrder(batches.size());

		for (u32 i = 0; i < batches.size(); ++i)
		{
			batchOrder[i] = i;
		}

		if (!isShadow)
		{
			std::sort
			(
				batchOrder.begin(),
				batchOrder.end(),
				[&](u32 a, u32 b)
				{
					return batches[a].m_Order < batches[b].m_Order;
				}
			);
		}

		std::vector<render::ViewerDrawBatch> ordered;

		for (const u32 batchIndex : batchOrder)
		{
			render::ViewerDrawBatch batch = batches[batchIndex];
			batch.m_FirstInstance = static_cast<u32>(instances.size());

			for (u32 i = 0; i < batch.m_InstanceCount; ++i)
			{
				instances.push_back(items[firstItems[batchIndex] + i].m_Draw);
			}

			ordered.push_back(batch);
		}

		return ordered;
	}

	bool IsSameBatch(const render::ViewerDrawBatch& a, const render::ViewerDrawBatch& b)
	{
		return a.m_FirstIndex == b.m_FirstIndex &&
			a.m_IndexCount == b.m_IndexCount &&
			a.m_BaseVertex == b.m_BaseVertex &&
			a.m_Material == b.m_Material &&
			a.m_FirstInstance == b.m_FirstInstance &&
			a.m_InstanceCount == b.m_InstanceCount &&
			a.m_Order == b.m_Order &&
			a.m_Variant == b.m_Variant &&
			a.m_IsMasked == b.m_IsMasked;
	}

	// How wide the random index ranges and base vertices are.
	enum class KeyRange
	{
		NARROW, // a few meshes: the packed key fits 64 bits
		FULL, // any u32 / i32: the packed key needs 128 bits
	};

	struct Scene
	{
		std::vector<render::ViewerDraw> m_Draws;
		std::vector<render::ViewerMaterial> m_Materials;
	};

	Scene MakeScene(u32 drawCount, u32 materialCount, KeyRange range, std::mt19937& random)
	{
		Scene scene;
		scene.m_Materials.resize(materialCount);

		for (render::ViewerMaterial& material : scene.m_Materials)
		{
			switch (random() % 6)
			{
				case 0: material.m_AlphaMode = render::AlphaMode::BLEND; break;
				case 1: material.m_AlphaMode = render::AlphaMode::MASK; break;
				case 2: material.m_IsDoubleSided = true; break;
				case 3: material.m_IsTransmissive = true; break;
				default: break;
			}
		}

		constexpr u32 NARROW_MESH_COUNT = 7;
		constexpr u32 INDICES_PER_MESH = 300;
		scene.m_Draws.resize(drawCount);

		for (render::ViewerDraw& draw : scene.m_Draws)
		{
			const u32 mesh = random() % NARROW_MESH_COUNT;
			draw.m_FirstIndex = range == KeyRange::FULL ? random() : mesh * INDICES_PER_MESH;
			draw.m_IndexCount = range == KeyRange::FULL ? random() | 1u : INDICES_PER_MESH;
			// Narrow: a few base vertices of both signs, independent of the mesh, so the base vertex decides many orders.
			constexpr i32 BASE_VERTEX_STEP = 1000;
			const i32 signedStep = static_cast<i32>(random() % 5) - 2;
			draw.m_BaseVertex = range == KeyRange::FULL
				? static_cast<i32>(random())
				: signedStep * BASE_VERTEX_STEP;
			draw.m_Material = random() % materialCount;
			draw.m_IsVisible = random() % 10 != 0;
			draw.m_WorldCenter =
			{
				.x = static_cast<f32>(random() % 5),
				.y = static_cast<f32>(random() % 5),
				.z = 1.0f,
			};

			if (random() % 3 == 0)
			{
				draw.m_WorldFromLocal.m_Values[0] = -1.0f; // mirrored: negative determinant
			}
		}

		// Sign extremes of the base vertex.
		if (drawCount > 2 && range == KeyRange::FULL)
		{
			scene.m_Draws[0].m_BaseVertex = std::numeric_limits<i32>::min();
			scene.m_Draws[1].m_BaseVertex = std::numeric_limits<i32>::max();
		}

		return scene;
	}

	// Builds the frame's lists and batches and checks the shadow and opaque batches and instances against the reference.
	void CheckBatchesMatchReference(const Scene& scene, bool usesDrawRanges, std::mt19937& random)
	{
		const std::vector<render::ViewerDraw>& draws = scene.m_Draws;
		const std::vector<render::ViewerMaterial>& materials = scene.m_Materials;
		render::ViewerDrawLists lists;
		render::BuildViewerDrawListsSystem
		(
			lists,
			draws,
			materials,
			render::GraphMaterialUse::NONE,
			{
				.x = 0.0f,
				.y = 0.0f,
				.z = -10.0f,
			}
		);

		if (usesDrawRanges)
		{
			lists.m_DrawRanges.resize(draws.size());

			for (u32 i = 0; i < draws.size(); ++i)
			{
				// a coarser level for some draws
				const bool isSimplified = random() % 2 == 0;
				lists.m_DrawRanges[i] =
				{
					.m_FirstIndex = draws[i].m_FirstIndex + (isSimplified ? 3u : 0u),
					.m_IndexCount = isSimplified ? 3u : draws[i].m_IndexCount,
				};
			}
		}

		render::BuildViewerDrawBatchesSystem(lists, draws, materials, render::GraphMaterialUse::NONE, true);

		std::vector<ReferenceItem> shadowItems;

		for (u32 i = 0; i < draws.size(); ++i)
		{
			const render::ViewerDraw& draw = draws[i];
			const render::ViewerMaterial& material = materials[draw.m_Material];

			if (!draw.m_IsVisible ||
				draw.m_IndexCount == 0 ||
				material.m_AlphaMode == render::AlphaMode::BLEND ||
				material.m_IsTransmissive)
			{
				continue;
			}

			const bool isMasked = material.m_AlphaMode == render::AlphaMode::MASK;
			shadowItems.push_back
			(
				{
					.m_KeyFlags = isMasked ? SHADOW_KEY_MASKED : 0u,
					.m_Material = isMasked ? draw.m_Material : 0u,
					.m_FirstIndex = draw.m_FirstIndex,
					.m_IndexCount = draw.m_IndexCount,
					.m_BaseVertex = draw.m_BaseVertex,
					.m_Position = i,
					.m_Draw = i,
				}
			);
		}

		std::vector<ReferenceItem> opaqueItems;

		for (u32 position = 0; position < lists.m_OpaqueDraws.size(); ++position)
		{
			const u32 drawIndex = lists.m_OpaqueDraws[position];
			const render::ViewerDraw& draw = draws[drawIndex];
			const render::ViewerMaterial& material = materials[draw.m_Material];
			const render::ViewerPipelineVariant variant = material.m_IsDoubleSided ? render::ViewerPipelineVariant::DOUBLE_SIDED
				: core::LinearDeterminant(draw.m_WorldFromLocal) < 0.0f            ? render::ViewerPipelineVariant::MIRRORED
				: render::ViewerPipelineVariant::SINGLE_SIDED;

			const render::ViewerIndexRange range = usesDrawRanges
				? lists.m_DrawRanges[drawIndex]
				: render::ViewerIndexRange
				{
					.m_FirstIndex = draw.m_FirstIndex,
					.m_IndexCount = draw.m_IndexCount,
				};

			opaqueItems.push_back
			(
				{
					.m_KeyFlags = static_cast<u32>(variant) |
					(material.m_AlphaMode == render::AlphaMode::MASK ? OPAQUE_KEY_MASKED : 0u),
					.m_Material = draw.m_Material,
					.m_FirstIndex = range.m_FirstIndex,
					.m_IndexCount = range.m_IndexCount,
					.m_BaseVertex = draw.m_BaseVertex,
					.m_Position = position,
					.m_Draw = drawIndex,
				}
			);
		}

		std::vector<u32> instances;
		const std::vector<render::ViewerDrawBatch> shadow = BatchReference(shadowItems, draws, true, instances);

		const std::vector<render::ViewerDrawBatch> opaque = BatchReference(opaqueItems, draws, false, instances);

		REQUIRE(lists.m_ShadowBatches.size() == shadow.size());
		REQUIRE(lists.m_OpaqueBatches.size() == opaque.size());
		CHECK(std::equal(shadow.begin(), shadow.end(), lists.m_ShadowBatches.begin(), IsSameBatch));
		CHECK(std::equal(opaque.begin(), opaque.end(), lists.m_OpaqueBatches.begin(), IsSameBatch));
		REQUIRE(lists.m_InstanceIndices.size() >= instances.size());
		CHECK(std::equal(instances.begin(), instances.end(), lists.m_InstanceIndices.begin()));
	}

	// Quiet NaNs of both signs and with different payloads. Whether the squared distance keeps the sign bit is up to the
	// CPU; the policy holds for either sign, so the checks do not depend on it.
	constexpr u32 NAN_BIT_PATTERNS[] = { 0x7FC00000u, 0xFFC00000u, 0x7FC12345u,
		0xFFC54321u, 0x7FFFFFFFu, 0xFFFFFFFFu };

	// A list of finite, infinite and NaN centres: every NaN must tie beyond +infinity, in list order, in both directions.
	void CheckNanDistancesSortBeyondInfinity(u32 count, std::mt19937& random)
	{
		std::vector<core::Vec3> centers = MakeCenters(count, random);
		std::vector<bool> isNan(count, false);

		for (u32 i = 0; i < count; ++i)
		{
			if (random() % 4 == 0)
			{
				const u32 bits = NAN_BIT_PATTERNS[random() % std::size(NAN_BIT_PATTERNS)];
				centers[i].x = std::bit_cast<f32>(bits);
				isNan[i] = true;
			}
		}

		// Two NaNs of each sign up front, so both directions see a NaN before finite values on the short lists too.
		for (u32 i = 0; i < count && i < std::size(NAN_BIT_PATTERNS); ++i)
		{
			centers[i].x = std::bit_cast<f32>(NAN_BIT_PATTERNS[i]);
			isNan[i] = true;
		}

		std::vector<u32> order(count);

		for (u32 i = 0; i < count; ++i)
		{
			order[i] = i;
		}

		std::shuffle(order.begin(), order.end(), random);
		const core::Vec3 eye{};
		std::vector<u64> sortScratch;

		for (const bool isBackToFront : { false, true })
		{
			std::vector<u32> sorted = order;
			std::vector<u32> expected = order;

			if (isBackToFront)
			{
				render::SortBackToFront(sorted, centers, eye, sortScratch);
			}
			else
			{
				render::SortFrontToBack(sorted, centers, eye, sortScratch);
			}

			// The reference: a NaN is one value above +infinity, so the comparison is a strict weak order.
			std::stable_sort
			(
				expected.begin(),
				expected.end(),
				[&](u32 a, u32 b)
				{
					if (isNan[a] || isNan[b])
					{
						const bool isAFirst = isBackToFront ? isNan[a] : isNan[b];

						return isAFirst && isNan[a] != isNan[b];
					}

					const f32 distanceA = SquaredDistance(centers[a], eye);
					const f32 distanceB = SquaredDistance(centers[b], eye);

					return isBackToFront ? distanceA > distanceB : distanceA < distanceB;
				}
			);

			CAPTURE(isBackToFront);
			CHECK(sorted == expected);
		}
	}
} // namespace

TEST_CASE("ViewerDistanceSortsMatchStableSort")
{
	std::mt19937 random(RANDOM_SEED);

	for (const u32 count : { 0u, 1u, 2u, 3u, 63u, 64u, 65u, 127u, 128u, 129u, 1000u, 4097u })
	{
		CAPTURE(count);
		CheckDistanceSortsMatchStableSort(count, random);
	}
}

TEST_CASE("ViewerDistanceSortsPlaceEveryNanBeyondInfinity")
{
	// NaN centres give NaN distances regardless of the resulting sign.
	const core::Vec3 eye{};
	const f32 negativeNan = SquaredDistance({ .x = std::bit_cast<f32>(0xFFC00000u) }, eye);
	CHECK(std::isnan(negativeNan));
	CHECK(std::isnan(SquaredDistance({ .x = std::bit_cast<f32>(0x7FC12345u) }, eye)));

	// Two draws, a NaN first: front to back keeps it last, back to front moves it first, whatever its sign.
	for (const u32 bits : NAN_BIT_PATTERNS)
	{
		CAPTURE(bits);
		const std::vector<core::Vec3> centers =
		{
			{ .x = std::bit_cast<f32>(bits) },
			{ .x = 1.0f },
		};

		std::vector<u64> sortScratch;
		std::vector<u32> nearFirst = { 0, 1 };
		render::SortFrontToBack(nearFirst, centers, eye, sortScratch);
		CHECK(nearFirst == std::vector<u32>{ 1, 0 });
		std::vector<u32> farFirst = { 1, 0 };
		render::SortBackToFront(farFirst, centers, eye, sortScratch);
		CHECK(farFirst == std::vector<u32>{ 0, 1 });
	}

	std::mt19937 random(RANDOM_SEED);

	for (const u32 count : { 2u, 3u, 7u, 63u, 64u, 65u, 129u, 1000u, 4097u })
	{
		CAPTURE(count);
		CheckNanDistancesSortBeyondInfinity(count, random);
	}
}

TEST_CASE("ViewerBatchesMatchComparisonSortWithNarrowKeys")
{
	// Short lists (std::sort) and long ones (the radix sort with a 64-bit packed key).
	std::mt19937 random(RANDOM_SEED);

	for (const u32 drawCount : { 10u, 100u, 300u, 5000u })
	{
		CAPTURE(drawCount);
		CheckBatchesMatchReference(MakeScene(drawCount, 12, KeyRange::NARROW, random), false, random);

		CheckBatchesMatchReference(MakeScene(drawCount, 12, KeyRange::NARROW, random), true, random);
	}
}

TEST_CASE("ViewerBatchesMatchComparisonSortWithWideKeys")
{
	// Any first index, index count and base vertex: the packed key needs both 64-bit words.
	std::mt19937 random(RANDOM_SEED + 1);
	CheckBatchesMatchReference(MakeScene(3000, 12, KeyRange::FULL, random), false, random);
	CheckBatchesMatchReference(MakeScene(3000, 12, KeyRange::FULL, random), true, random);
}

TEST_CASE("ViewerBatchesMatchComparisonSortWhenKeysDoNotPack")
{
	// 16 bits of material and of item index on top of three full-range 32-bit fields and the flags: 129 key bits or more in
	// both passes (about 42000 shadow and opaque items each), so the unpacked 20-byte radix sort runs.
	constexpr u32 MANY_MATERIALS = 65000;
	constexpr u32 MANY_DRAWS = 70000;
	std::mt19937 random(RANDOM_SEED + 2);
	CheckBatchesMatchReference(MakeScene(MANY_DRAWS, MANY_MATERIALS, KeyRange::FULL, random), false, random);
}

TEST_CASE("ViewerBatchesMatchComparisonSortWhenEveryKeyIsEqual")
{
	// One mesh, one opaque material, no mirroring: every byte of every key is shared, so no radix pass runs.
	std::vector<render::ViewerMaterial> materials(1);
	std::vector<render::ViewerDraw> draws(1000);

	for (u32 i = 0; i < draws.size(); ++i)
	{
		draws[i].m_IndexCount = 3;
		draws[i].m_WorldCenter = { .x = static_cast<f32>(i % 13), .y = 0.0f, .z = 0.0f };
	}

	std::mt19937 random(RANDOM_SEED + 3);
	CheckBatchesMatchReference({ .m_Draws = draws, .m_Materials = materials }, false, random);
}
