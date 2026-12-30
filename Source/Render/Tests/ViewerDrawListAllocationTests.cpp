// Source/Render/Tests/ViewerDrawListAllocationTests.cpp
// Model viewer draw list test.
//
// What it checks:
//   - The order of the two lists and their instanced batches.
//   - A repeated frame takes nothing from the global heap.
//
// Why its own executable:
//   - It replaces the global operator new to count.
//   - core::AllocationTracker would not do here: it sees only what goes through a core::Allocator.
//   - The std::vector storage of the lists does not.

#include <algorithm>
#include <vector>

#include "doctest/doctest.h"

#include "HeapAllocationCounting.h" // shared with FrameGraphTests

#include "Render/ViewerDrawLists.h"

namespace
{
	// Indices into the material list of MakeMaterials.
	constexpr u32 OPAQUE_MATERIAL = 0;
	constexpr u32 MASKED_MATERIAL = 1;
	constexpr u32 BLEND_MATERIAL = 2;
	constexpr u32 MATERIAL_COUNT = 3;

	// A third of the draws is blended: 3001 of them. std::stable_sort of the Microsoft library allocates only above 2048
	// four-byte elements, so with fewer draws the test would not detect a sort that allocates. The odd number leaves a short
	// run in the merge passes.
	constexpr u32 LARGE_SCENE_DRAWS = 3001 * MATERIAL_COUNT;
	constexpr u32 DISTINCT_DEPTHS = 7; // far fewer than the blended draws: most distances are ties
	constexpr u32 REPEATED_FRAMES = 3;

	// The graph material of these tests is an opaque one.
	render::GraphMaterialUse UseOfGraph(bool usesGraphMaterial)
	{
		return usesGraphMaterial ? render::GraphMaterialUse::OPAQUE_SURFACE : render::GraphMaterialUse::NONE;
	}

	// One frame of list building; returns how many allocations it made. Nothing of the test itself runs while counting.
	u64 BuildAndCountAllocations
	(
		render::ViewerDrawLists& lists,
		const std::vector<render::ViewerDraw>& draws,
		const std::vector<render::ViewerMaterial>& materials,
		bool usesGraphMaterial,
		core::Vec3 eye,
		const core::Frustum* frustum = nullptr
	)
	{
		g_HeapCounter.m_Count.store(0);
		g_HeapCounter.m_IsCounting.store(true);
		render::BuildViewerDrawListsSystem(lists, draws, materials, UseOfGraph(usesGraphMaterial), eye, frustum);
		g_HeapCounter.m_IsCounting.store(false);

		return g_HeapCounter.m_Count.load();
	}

	// One frame of list and batch building, as ViewerRender does it; returns how many allocations it made.
	u64 BuildBatchesAndCountAllocations
	(
		render::ViewerDrawLists& lists,
		const std::vector<render::ViewerDraw>& draws,
		const std::vector<render::ViewerMaterial>& materials,
		bool usesGraphMaterial,
		core::Vec3 eye
	)
	{
		g_HeapCounter.m_Count.store(0);
		g_HeapCounter.m_IsCounting.store(true);
		render::BuildViewerDrawListsSystem(lists, draws, materials, UseOfGraph(usesGraphMaterial), eye);
		render::BuildViewerDrawBatchesSystem(lists, draws, materials, UseOfGraph(usesGraphMaterial), true);
		g_HeapCounter.m_IsCounting.store(false);

		return g_HeapCounter.m_Count.load();
	}

	// Lists and batches of one frame, without counting.
	void BuildBatches
	(
		render::ViewerDrawLists& lists,
		const std::vector<render::ViewerDraw>& draws,
		const std::vector<render::ViewerMaterial>& materials,
		bool usesGraphMaterial,
		core::Vec3 eye
	)
	{
		render::BuildViewerDrawListsSystem(lists, draws, materials, UseOfGraph(usesGraphMaterial), eye);
		render::BuildViewerDrawBatchesSystem(lists, draws, materials, UseOfGraph(usesGraphMaterial), true);
	}

	// The draw indices of a batch's instances, in instance order.
	std::vector<u32> InstancesOf(const render::ViewerDrawLists& lists, const render::ViewerDrawBatch& batch)
	{
		return std::vector<u32>
		(
			lists.m_InstanceIndices.begin() + batch.m_FirstInstance,
			lists.m_InstanceIndices.begin() + batch.m_FirstInstance + batch.m_InstanceCount
		);
	}

	// A transform that mirrors x: a negative determinant.
	core::Affine MakeMirroredAffine()
	{
		core::Affine mirrored;
		mirrored.m_Values[0] = -1.0f;

		return mirrored;
	}

	std::vector<render::ViewerMaterial> MakeMaterials()
	{
		std::vector<render::ViewerMaterial> materials(MATERIAL_COUNT);
		materials[MASKED_MATERIAL].m_AlphaMode = render::AlphaMode::MASK;
		materials[BLEND_MATERIAL].m_AlphaMode = render::AlphaMode::BLEND;

		return materials;
	}

	// A draw of one triangle whose centre lies on the z axis.
	render::ViewerDraw MakeDraw(u32 material, f32 depth)
	{
		render::ViewerDraw draw;
		draw.m_IndexCount = 3;
		draw.m_Material = material;
		draw.m_WorldCenter =
		{
			.x = 0.0f,
			.y = 0.0f,
			.z = depth,
		};

		return draw;
	}

	// The blend order a library stable sort gives, worked out apart from the code under test.
	std::vector<u32> ExpectedBlendOrder(const std::vector<render::ViewerDraw>& draws, core::Vec3 eye)
	{
		std::vector<u32> order;

		for (u32 i = 0; i < draws.size(); ++i)
		{
			if (draws[i].m_Material == BLEND_MATERIAL)
			{
				order.push_back(i);
			}
		}

		std::stable_sort
		(
			order.begin(),
			order.end(),
			[&](u32 a, u32 b)
			{
				const core::Vec3 offsetA = draws[a].m_WorldCenter - eye;
				const core::Vec3 offsetB = draws[b].m_WorldCenter - eye;

				return Dot(offsetA, offsetA) > Dot(offsetB, offsetB);
			}
		);

		return order;
	}

	// Element capacities of every vector inside ViewerDrawLists, used to check that peak capacity stays flat after warmup.
	struct ViewerDrawListCapacities
	{
		size_t m_OpaqueDraws = 0;
		size_t m_BlendDraws = 0;
		size_t m_TransmissionDraws = 0;
		size_t m_DrawCenters = 0;
		size_t m_SortScratch = 0;
		size_t m_DistanceSortScratch = 0;
		size_t m_DrawRanges = 0;
		size_t m_ShadowBatches = 0;
		size_t m_OpaqueBatches = 0;
		size_t m_BlendBatches = 0;
		size_t m_TransmissionBatches = 0;
		size_t m_InstanceIndices = 0;
		size_t m_BatchScratch = 0;
		size_t m_BatchSortScratch = 0;
		size_t m_BatchKeyScratch = 0;
	};

	ViewerDrawListCapacities CaptureCapacities(const render::ViewerDrawLists& lists)
	{
		return
		{
			.m_OpaqueDraws = lists.m_OpaqueDraws.capacity(),
			.m_BlendDraws = lists.m_BlendDraws.capacity(),
			.m_TransmissionDraws = lists.m_TransmissionDraws.capacity(),
			.m_DrawCenters = lists.m_DrawCenters.capacity(),
			.m_SortScratch = lists.m_SortScratch.capacity(),
			.m_DistanceSortScratch = lists.m_DistanceSortScratch.capacity(),
			.m_DrawRanges = lists.m_DrawRanges.capacity(),
			.m_ShadowBatches = lists.m_ShadowBatches.capacity(),
			.m_OpaqueBatches = lists.m_OpaqueBatches.capacity(),
			.m_BlendBatches = lists.m_BlendBatches.capacity(),
			.m_TransmissionBatches = lists.m_TransmissionBatches.capacity(),
			.m_InstanceIndices = lists.m_InstanceIndices.capacity(),
			.m_BatchScratch = lists.m_BatchScratch.capacity(),
			.m_BatchSortScratch = lists.m_BatchSortScratch.capacity(),
			.m_BatchKeyScratch = lists.m_BatchKeyScratch.capacity(),
		};
	}

	void RecordPeakCapacities(ViewerDrawListCapacities& peak, const ViewerDrawListCapacities& current)
	{
		peak.m_OpaqueDraws = std::max(peak.m_OpaqueDraws, current.m_OpaqueDraws);
		peak.m_BlendDraws = std::max(peak.m_BlendDraws, current.m_BlendDraws);
		peak.m_TransmissionDraws = std::max(peak.m_TransmissionDraws, current.m_TransmissionDraws);
		peak.m_DrawCenters = std::max(peak.m_DrawCenters, current.m_DrawCenters);
		peak.m_SortScratch = std::max(peak.m_SortScratch, current.m_SortScratch);
		peak.m_DistanceSortScratch = std::max(peak.m_DistanceSortScratch, current.m_DistanceSortScratch);
		peak.m_DrawRanges = std::max(peak.m_DrawRanges, current.m_DrawRanges);
		peak.m_ShadowBatches = std::max(peak.m_ShadowBatches, current.m_ShadowBatches);
		peak.m_OpaqueBatches = std::max(peak.m_OpaqueBatches, current.m_OpaqueBatches);
		peak.m_BlendBatches = std::max(peak.m_BlendBatches, current.m_BlendBatches);
		peak.m_TransmissionBatches = std::max(peak.m_TransmissionBatches, current.m_TransmissionBatches);
		peak.m_InstanceIndices = std::max(peak.m_InstanceIndices, current.m_InstanceIndices);
		peak.m_BatchScratch = std::max(peak.m_BatchScratch, current.m_BatchScratch);
		peak.m_BatchSortScratch = std::max(peak.m_BatchSortScratch, current.m_BatchSortScratch);
		peak.m_BatchKeyScratch = std::max(peak.m_BatchKeyScratch, current.m_BatchKeyScratch);
	}
} // namespace

TEST_CASE("ViewerDrawListsSortOpaqueDrawsFrontToBackAndBlendedDrawsBackToFront")
{
	const std::vector<render::ViewerMaterial> materials = MakeMaterials();
	std::vector<render::ViewerDraw> draws =
	{
		MakeDraw(BLEND_MATERIAL, 1.0f), // 0: the nearest blended draw
		MakeDraw(OPAQUE_MATERIAL, 2.0f), // 1
		MakeDraw(BLEND_MATERIAL, 5.0f), // 2: as far as draw 4
		MakeDraw(MASKED_MATERIAL, 9.0f), // 3: masked draws are in the opaque list
		MakeDraw(BLEND_MATERIAL, -5.0f), // 4
		MakeDraw(OPAQUE_MATERIAL, 4.0f), // 5: hidden
		MakeDraw(BLEND_MATERIAL, 8.0f), // 6: no indices
		MakeDraw(BLEND_MATERIAL, 3.0f), // 7
		MakeDraw(BLEND_MATERIAL, 7.0f), // 8: the farthest
	};

	draws[5].m_IsVisible = false;
	draws[6].m_IndexCount = 0;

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
			.z = 0.0f,
		}
	);

	CHECK((lists.m_OpaqueDraws == std::vector<u32>{ 1, 3 }));
	CHECK((lists.m_BlendDraws == std::vector<u32>{ 8, 2, 4, 7, 0 }));

	// The same lists again, seen from the far side: refilled, not appended to.
	render::BuildViewerDrawListsSystem
	(
		lists,
		draws,
		materials,
		render::GraphMaterialUse::NONE,
		{
			.x = 0.0f,
			.y = 0.0f,
			.z = 10.0f,
		}
	);

	CHECK((lists.m_OpaqueDraws == std::vector<u32>{ 3, 1 }));
	CHECK((lists.m_BlendDraws == std::vector<u32>{ 4, 0, 7, 2, 8 }));

	// A graph material replaces every model material and is opaque.
	render::BuildViewerDrawListsSystem
	(
		lists,
		draws,
		materials,
		render::GraphMaterialUse::OPAQUE_SURFACE,
		{
			.x = 0.0f,
			.y = 0.0f,
			.z = 0.0f,
		}
	);

	CHECK((lists.m_OpaqueDraws == std::vector<u32>{ 0, 1, 7, 2, 4, 8, 3 }));
	CHECK(lists.m_BlendDraws.empty());
}

TEST_CASE("ViewerABlendedGraphMaterialIsDrawnAsBlendedMaterialsAre")
{
	const std::vector<render::ViewerMaterial> materials = MakeMaterials();
	const std::vector<render::ViewerDraw> draws =
	{
		MakeDraw(OPAQUE_MATERIAL, 1.0f), // 0
		MakeDraw(MASKED_MATERIAL, 3.0f), // 1
		MakeDraw(OPAQUE_MATERIAL, 2.0f), // 2
	};

	render::ViewerDrawLists lists;
	render::BuildViewerDrawListsSystem(lists, draws, materials, render::GraphMaterialUse::BLENDED, {});
	render::BuildViewerDrawBatchesSystem(lists, draws, materials, render::GraphMaterialUse::BLENDED, true);

	CHECK(lists.m_OpaqueDraws.empty());
	CHECK((lists.m_BlendDraws == std::vector<u32>{ 1, 2, 0 })); // back to front
	CHECK(lists.m_OpaqueBatches.empty());
	CHECK(lists.m_ShadowBatches.empty());
	CHECK(!lists.m_BlendBatches.empty());
}

TEST_CASE("ViewerOpaqueDrawsGoFrontToBackSingleSidedFirst")
{
	std::vector<render::ViewerMaterial> materials = MakeMaterials();
	std::vector<render::ViewerDraw> draws =
	{
		MakeDraw(OPAQUE_MATERIAL, 3.0f), // 0
		MakeDraw(OPAQUE_MATERIAL, 1.0f), // 1
		MakeDraw(OPAQUE_MATERIAL, 2.0f), // 2
	};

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
			.z = 0.0f,
		}
	);

	CHECK((lists.m_OpaqueDraws == std::vector<u32>{ 1, 2, 0 }));

	const u32 doubleSidedMaterial = static_cast<u32>(materials.size());
	render::ViewerMaterial doubleSided;
	doubleSided.m_IsDoubleSided = true;
	materials.push_back(doubleSided);
	draws.push_back(MakeDraw(doubleSidedMaterial, 4.0f)); // 3
	draws.push_back(MakeDraw(doubleSidedMaterial, 0.5f)); // 4: the nearest draw of all
	draws.push_back(MakeDraw(MASKED_MATERIAL, -2.0f)); // 5: as far as draw 2, so it stays behind it
	render::BuildViewerDrawListsSystem
	(
		lists,
		draws,
		materials,
		render::GraphMaterialUse::NONE,
		{
			.x = 0.0f,
			.y = 0.0f,
			.z = 0.0f,
		}
	);

	CHECK((lists.m_OpaqueDraws == std::vector<u32>{ 1, 2, 5, 0, 4, 3 }));

	// A graph material replaces the look of the surfaces, but a double-sided one keeps its own pipeline: the same order.
	render::BuildViewerDrawListsSystem
	(
		lists,
		draws,
		materials,
		render::GraphMaterialUse::OPAQUE_SURFACE,
		{
			.x = 0.0f,
			.y = 0.0f,
			.z = 0.0f,
		}
	);

	CHECK((lists.m_OpaqueDraws == std::vector<u32>{ 1, 2, 5, 0, 4, 3 }));
}

TEST_CASE("ViewerDrawListsCullCameraSpheresWithoutAffectingShadowVisibility")
{
	const std::vector<render::ViewerMaterial> materials = MakeMaterials();
	std::vector<render::ViewerDraw> draws =
	{
		MakeDraw(OPAQUE_MATERIAL, 0.0f),
		MakeDraw(BLEND_MATERIAL, 12.0f),
		MakeDraw(MASKED_MATERIAL, -12.0f),
		MakeDraw(BLEND_MATERIAL, 11.0f),
	};

	draws[2].m_LocalRadius = 1.0f;
	draws[2].m_WorldScale = 3.0f;
	draws[3].m_LocalRadius = 1.0f;
	core::Frustum frustum = {};

	for (u32 plane = 0; plane < 6; ++plane)
	{
		frustum.m_Planes[plane][plane / 2] = (plane & 1u) != 0 ? -1.0f : 1.0f;
		frustum.m_Planes[plane][3] = 10.0f;
	}

	render::ViewerDrawLists lists;
	render::BuildViewerDrawListsSystem(lists, draws, materials, render::GraphMaterialUse::NONE, {}, &frustum);
	CHECK((lists.m_OpaqueDraws == std::vector<u32>{ 0, 2 }));
	CHECK((lists.m_BlendDraws == std::vector<u32>{ 3 }));
	CHECK(draws[1].m_IsVisible);
	render::BuildViewerDrawListsSystem(lists, draws, materials, render::GraphMaterialUse::OPAQUE_SURFACE, {}, &frustum);
	CHECK((lists.m_OpaqueDraws == std::vector<u32>{ 0, 3, 2 }));
	CHECK(lists.m_BlendDraws.empty());
	CHECK(BuildAndCountAllocations(lists, draws, materials, false, {}, &frustum) == 0);

	frustum.m_Planes[4][3] = -20.0f;
	render::BuildViewerDrawListsSystem(lists, draws, materials, render::GraphMaterialUse::NONE, {}, &frustum);
	CHECK(lists.m_OpaqueDraws.empty());
	CHECK(lists.m_BlendDraws.empty());
}

TEST_CASE("ViewerBoundsKeepAnUnmovedSceneExactly")
{
	core::Sphere modelSphere =
	{
		.m_Center =
		{
			.x = 1.0f,
			.y = 2.0f,
			.z = 3.0f,
		},
		.m_Radius = 5.0f,
	};

	render::ViewerDraw draw;
	draw.m_WorldCenter =
	{
		.x = 1.0f,
		.y = 2.0f,
		.z = 3.0f,
	};

	draw.m_LocalRadius = 2.0f;
	const core::Sphere grownSphere =
		render::GrowViewerBoundingSphere(modelSphere, std::span<const render::ViewerDraw>(&draw, 1));

	CHECK(grownSphere.m_Center.x == modelSphere.m_Center.x);
	CHECK(grownSphere.m_Center.y == modelSphere.m_Center.y);
	CHECK(grownSphere.m_Center.z == modelSphere.m_Center.z);
	CHECK(grownSphere.m_Radius == modelSphere.m_Radius);
}

TEST_CASE("ViewerBoundsEncloseScaledMovedAndVisibleDraws")
{
	const core::Sphere modelSphere =
	{
		.m_Center =
		{
			.x = 0.0f,
			.y = 0.0f,
			.z = 0.0f,
		},
		.m_Radius = 1.0f,
	};

	render::ViewerDraw draw;
	draw.m_LocalRadius = 1.0f;
	draw.m_WorldScale = 10.0f;
	core::Sphere grownSphere = render::GrowViewerBoundingSphere(modelSphere, std::span<const render::ViewerDraw>(&draw, 1));

	CHECK(grownSphere.m_Radius >= 10.0f);
	CHECK
	(
		core::Length(grownSphere.m_Center - draw.m_WorldCenter) +
			draw.m_LocalRadius * draw.m_WorldScale <= grownSphere.m_Radius
	);

	draw.m_WorldCenter =
	{
		.x = 100.0f,
		.y = 0.0f,
		.z = 0.0f,
	};

	draw.m_WorldScale = 1.0f;
	grownSphere = render::GrowViewerBoundingSphere(modelSphere, std::span<const render::ViewerDraw>(&draw, 1));
	CHECK(core::Length(grownSphere.m_Center - draw.m_WorldCenter) + draw.m_LocalRadius <= grownSphere.m_Radius);

	CHECK(grownSphere.m_Radius > modelSphere.m_Radius);

	// A large draw off centre holds the whole model sphere: a sphere between the two would cut the draw.
	draw.m_WorldCenter =
	{
		.x = 5.0f,
		.y = 0.0f,
		.z = 0.0f,
	};

	draw.m_WorldScale = 10.0f;
	grownSphere = render::GrowViewerBoundingSphere(modelSphere, std::span<const render::ViewerDraw>(&draw, 1));
	CHECK(grownSphere.m_Center.x == draw.m_WorldCenter.x);
	CHECK(grownSphere.m_Radius == 10.0f);

	draw.m_IsVisible = false;
	grownSphere = render::GrowViewerBoundingSphere(modelSphere, std::span<const render::ViewerDraw>(&draw, 1));
	CHECK(grownSphere.m_Center.x == modelSphere.m_Center.x);
	CHECK(grownSphere.m_Center.y == modelSphere.m_Center.y);
	CHECK(grownSphere.m_Center.z == modelSphere.m_Center.z);
	CHECK(grownSphere.m_Radius == modelSphere.m_Radius);
}

TEST_CASE("ViewerRepeatedDrawListFrameDoesNotAllocate")
{
	const std::vector<render::ViewerMaterial> materials = MakeMaterials();
	std::vector<render::ViewerDraw> draws;

	for (u32 i = 0; i < LARGE_SCENE_DRAWS; ++i)
	{
		draws.push_back(MakeDraw(i % MATERIAL_COUNT, static_cast<f32>(i % DISTINCT_DEPTHS)));
	}

	// The first frame gives the lists their storage: this also shows that the counter counts.
	render::ViewerDrawLists lists;
	core::Vec3 eye =
	{
		.x = 0.0f,
		.y = 0.0f,
		.z = 20.0f,
	};

	CHECK(BuildAndCountAllocations(lists, draws, materials, false, eye) > 0);
	CHECK(lists.m_BlendDraws == ExpectedBlendOrder(draws, eye));

	// Later frames, each from another eye so that the sort has work to do.
	for (u32 frame = 0; frame < REPEATED_FRAMES; ++frame)
	{
		eye = { .x = 0.0f, .y = 0.0f, .z = static_cast<f32>(frame) * 2.5f };
		CHECK(BuildAndCountAllocations(lists, draws, materials, false, eye) == 0);
		CHECK(lists.m_BlendDraws == ExpectedBlendOrder(draws, eye));
		CHECK(lists.m_OpaqueDraws.size() == LARGE_SCENE_DRAWS / MATERIAL_COUNT * 2);
	}

	// Switching the graph material moves every draw to the opaque list and back without growing a list.
	CHECK(BuildAndCountAllocations(lists, draws, materials, true, eye) == 0);
	CHECK(lists.m_OpaqueDraws.size() == LARGE_SCENE_DRAWS);
	CHECK(BuildAndCountAllocations(lists, draws, materials, false, eye) == 0);
	CHECK(lists.m_BlendDraws == ExpectedBlendOrder(draws, eye));
}

TEST_CASE("ViewerBatchesCollapseOneMeshAndMaterialIntoOneInstancedDraw")
{
	const std::vector<render::ViewerMaterial> materials = MakeMaterials();
	constexpr u32 COPIES = 25;
	std::vector<render::ViewerDraw> draws;

	for (u32 i = 0; i < COPIES; ++i)
	{
		draws.push_back(MakeDraw(OPAQUE_MATERIAL, static_cast<f32>(i)));
	}

	render::ViewerDrawLists lists;
	BuildBatches
	(
		lists,
		draws,
		materials,
		false,
		{
			.x = 0.0f,
			.y = 0.0f,
			.z = -1.0f,
		}
	);

	REQUIRE(lists.m_ShadowBatches.size() == 1);
	REQUIRE(lists.m_OpaqueBatches.size() == 1);
	CHECK(lists.m_BlendBatches.empty());
	CHECK(lists.m_ShadowBatches[0].m_InstanceCount == COPIES);
	CHECK(lists.m_OpaqueBatches[0].m_InstanceCount == COPIES);
	CHECK(lists.m_OpaqueBatches[0].m_Material == OPAQUE_MATERIAL);
	CHECK(lists.m_OpaqueBatches[0].m_Variant == render::ViewerPipelineVariant::SINGLE_SIDED);
	CHECK(lists.m_InstanceIndices.size() == COPIES * 2);
	// The opaque instances keep the front-to-back order of the list.
	CHECK(InstancesOf(lists, lists.m_OpaqueBatches[0]) == lists.m_OpaqueDraws);
	CHECK(lists.m_ShadowBatches[0].m_FirstInstance == 0);
	CHECK(lists.m_OpaqueBatches[0].m_FirstInstance == COPIES);

	// Without a shadow map there are no shadow batches and the camera instances start at 0.
	render::BuildViewerDrawBatchesSystem(lists, draws, materials, render::GraphMaterialUse::NONE, false);
	CHECK(lists.m_ShadowBatches.empty());
	REQUIRE(lists.m_OpaqueBatches.size() == 1);
	CHECK(lists.m_OpaqueBatches[0].m_FirstInstance == 0);
	CHECK(lists.m_InstanceIndices.size() == COPIES);

	// Another mesh (index range or vertices) is another batch.
	draws[3].m_FirstIndex = 3;
	draws[4].m_BaseVertex = 7;
	BuildBatches
	(
		lists,
		draws,
		materials,
		false,
		{
			.x = 0.0f,
			.y = 0.0f,
			.z = -1.0f,
		}
	);

	CHECK(lists.m_ShadowBatches.size() == 3);
	CHECK(lists.m_OpaqueBatches.size() == 3);
}

TEST_CASE("ViewerBatchesShareShadowCastersAcrossMaterialsButNotTheOpaquePass")
{
	// a 5 x 5 material grid: one sphere mesh, a material per sphere
	constexpr u32 GRID_MATERIALS = 25;
	const std::vector<render::ViewerMaterial> materials(GRID_MATERIALS);
	std::vector<render::ViewerDraw> draws;

	for (u32 i = 0; i < GRID_MATERIALS; ++i)
	{
		draws.push_back(MakeDraw(i, static_cast<f32>(i % DISTINCT_DEPTHS)));
	}

	render::ViewerDrawLists lists;
	BuildBatches
	(
		lists,
		draws,
		materials,
		false,
		{
			.x = 0.0f,
			.y = 0.0f,
			.z = 20.0f,
		}
	);

	REQUIRE(lists.m_ShadowBatches.size() == 1);
	CHECK(lists.m_ShadowBatches[0].m_InstanceCount == GRID_MATERIALS);
	CHECK(!lists.m_ShadowBatches[0].m_IsMasked);
	CHECK(lists.m_OpaqueBatches.size() == GRID_MATERIALS);

	// The batches go front to back, one per draw, in the order of the list.
	for (u32 i = 0; i < lists.m_OpaqueBatches.size(); ++i)
	{
		CHECK(lists.m_OpaqueBatches[i].m_InstanceCount == 1);
		CHECK((InstancesOf(lists, lists.m_OpaqueBatches[i]) == std::vector<u32>{ lists.m_OpaqueDraws[i] }));

		CHECK(lists.m_OpaqueBatches[i].m_Material == lists.m_OpaqueDraws[i]);
	}

	// A graph material replaces every model material: one opaque batch too.
	BuildBatches
	(
		lists,
		draws,
		materials,
		true,
		{
			.x = 0.0f,
			.y = 0.0f,
			.z = 20.0f,
		}
	);

	REQUIRE(lists.m_OpaqueBatches.size() == 1);
	CHECK(lists.m_OpaqueBatches[0].m_InstanceCount == GRID_MATERIALS);
	CHECK(lists.m_ShadowBatches.size() == 1);
}

TEST_CASE("ViewerShadowBatchesKeepMaskedMaterialsApartAndSkipBlendedOnes")
{
	std::vector<render::ViewerMaterial> materials = MakeMaterials();
	const u32 secondMasked = static_cast<u32>(materials.size());
	materials.push_back(materials[MASKED_MATERIAL]);
	const std::vector<render::ViewerDraw> draws =
	{
		MakeDraw(MASKED_MATERIAL, 1.0f), // 0
		MakeDraw(OPAQUE_MATERIAL, 2.0f), // 1
		MakeDraw(secondMasked, 3.0f), // 2
		MakeDraw(BLEND_MATERIAL, 4.0f), // 3: casts nothing
		MakeDraw(MASKED_MATERIAL, 5.0f), // 4
		MakeDraw(OPAQUE_MATERIAL, 6.0f), // 5
	};

	render::ViewerDrawLists lists;
	BuildBatches(lists, draws, materials, false, {});
	REQUIRE(lists.m_ShadowBatches.size() == 3);
	// Unmasked first, then the masked ones by material.
	CHECK(!lists.m_ShadowBatches[0].m_IsMasked);
	CHECK((InstancesOf(lists, lists.m_ShadowBatches[0]) == std::vector<u32>{ 1, 5 }));
	CHECK(lists.m_ShadowBatches[1].m_IsMasked);
	CHECK(lists.m_ShadowBatches[1].m_Material == MASKED_MATERIAL);
	CHECK((InstancesOf(lists, lists.m_ShadowBatches[1]) == std::vector<u32>{ 0, 4 }));
	CHECK(lists.m_ShadowBatches[2].m_IsMasked);
	CHECK(lists.m_ShadowBatches[2].m_Material == secondMasked);
	CHECK((InstancesOf(lists, lists.m_ShadowBatches[2]) == std::vector<u32>{ 2 }));
}

TEST_CASE("ViewerShadowBatchesOfAGraphMaterialAreOpaqueWhateverTheModelMaterialsSay")
{
	std::vector<render::ViewerMaterial> materials = MakeMaterials();
	materials.push_back({});
	materials.back().m_IsTransmissive = true;
	const u32 transmissiveMaterial = static_cast<u32>(materials.size() - 1);
	const std::vector<render::ViewerDraw> draws =
	{
		MakeDraw(OPAQUE_MATERIAL, 0.0f),
		MakeDraw(MASKED_MATERIAL, 1.0f),
		MakeDraw(BLEND_MATERIAL, 2.0f),
		MakeDraw(transmissiveMaterial, 3.0f),
	};

	render::ViewerDrawLists lists;
	BuildBatches(lists, draws, materials, true, {});

	// All four are drawn solid with the graph material, so all four cast a solid shadow.
	CHECK(lists.m_OpaqueDraws.size() == draws.size());
	REQUIRE(lists.m_ShadowBatches.size() == 1);
	CHECK(!lists.m_ShadowBatches[0].m_IsMasked);
	CHECK((InstancesOf(lists, lists.m_ShadowBatches[0]) == std::vector<u32>{ 0, 1, 2, 3 }));
}

TEST_CASE("ViewerOpaqueBatchesKeepMirroredAndDoubleSidedDrawsApart")
{
	std::vector<render::ViewerMaterial> materials = MakeMaterials();
	const u32 doubleSidedMaterial = static_cast<u32>(materials.size());
	render::ViewerMaterial doubleSided;
	doubleSided.m_IsDoubleSided = true;
	materials.push_back(doubleSided);
	std::vector<render::ViewerDraw> draws =
	{
		MakeDraw(OPAQUE_MATERIAL, 1.0f), // 0
		MakeDraw(OPAQUE_MATERIAL, 2.0f), // 1: mirrored
		MakeDraw(OPAQUE_MATERIAL, 3.0f), // 2
		MakeDraw(OPAQUE_MATERIAL, 4.0f), // 3: mirrored
		MakeDraw(doubleSidedMaterial, 0.5f), // 4: the nearest, but double sided
		MakeDraw
		(
			doubleSidedMaterial,
			5.0f
		), // 5: double sided and mirrored: the winding does not matter
	};

	draws[1].m_WorldFromLocal = MakeMirroredAffine();
	draws[3].m_WorldFromLocal = MakeMirroredAffine();
	draws[5].m_WorldFromLocal = MakeMirroredAffine();

	render::ViewerDrawLists lists;
	BuildBatches(lists, draws, materials, false, {});
	REQUIRE(lists.m_OpaqueBatches.size() == 3);
	// Ordered by the nearest instance, single-sided batches before the double-sided one.
	CHECK(lists.m_OpaqueBatches[0].m_Variant == render::ViewerPipelineVariant::SINGLE_SIDED);
	CHECK((InstancesOf(lists, lists.m_OpaqueBatches[0]) == std::vector<u32>{ 0, 2 }));
	CHECK(lists.m_OpaqueBatches[1].m_Variant == render::ViewerPipelineVariant::MIRRORED);
	CHECK((InstancesOf(lists, lists.m_OpaqueBatches[1]) == std::vector<u32>{ 1, 3 }));
	CHECK(lists.m_OpaqueBatches[2].m_Variant == render::ViewerPipelineVariant::DOUBLE_SIDED);
	CHECK((InstancesOf(lists, lists.m_OpaqueBatches[2]) == std::vector<u32>{ 4, 5 }));
	// The shadow pass culls nothing: one batch of the opaque mesh, mirrored or not. The double-sided material is opaque too.
	REQUIRE(lists.m_ShadowBatches.size() == 1);
	CHECK(lists.m_ShadowBatches[0].m_InstanceCount == draws.size());

	// A graph material replaces the look of a surface, not its shape: a part with two sides keeps both.
	BuildBatches(lists, draws, materials, true, {});
	REQUIRE(lists.m_OpaqueBatches.size() == 3);
	CHECK(lists.m_OpaqueBatches[0].m_Variant == render::ViewerPipelineVariant::SINGLE_SIDED);
	CHECK(lists.m_OpaqueBatches[1].m_Variant == render::ViewerPipelineVariant::MIRRORED);
	CHECK(lists.m_OpaqueBatches[2].m_Variant == render::ViewerPipelineVariant::DOUBLE_SIDED);
}

TEST_CASE("ViewerOpaqueBatchesSplitMaskedMaterialsFromOpaqueOnes")
{
	std::vector<render::ViewerMaterial> materials = MakeMaterials();
	const u32 maskedDoubleSided = static_cast<u32>(materials.size());
	materials.push_back(materials[MASKED_MATERIAL]);
	materials.back().m_IsDoubleSided = true;
	const u32 maskedTransmissive = static_cast<u32>(materials.size());
	materials.push_back(materials[MASKED_MATERIAL]);
	materials.back().m_IsTransmissive = true;
	std::vector<render::ViewerDraw> draws =
	{
		MakeDraw(MASKED_MATERIAL, 1.0f), // 0
		MakeDraw(OPAQUE_MATERIAL, 2.0f), // 1
		MakeDraw(MASKED_MATERIAL, 3.0f), // 2: mirrored
		MakeDraw(maskedDoubleSided, 4.0f), // 3
		MakeDraw(maskedTransmissive, 5.0f), // 4: the transmission pass
		MakeDraw(BLEND_MATERIAL, 6.0f), // 5
	};

	draws[2].m_WorldFromLocal = MakeMirroredAffine();

	render::ViewerDrawLists lists;
	BuildBatches(lists, draws, materials, false, {});
	REQUIRE(lists.m_OpaqueBatches.size() == 4);
	// Only the alpha-masked materials ask for the pixel shader with the alpha test; the variant stays the geometry of the draw.
	CHECK(lists.m_OpaqueBatches[0].m_IsMasked);
	CHECK(lists.m_OpaqueBatches[0].m_Variant == render::ViewerPipelineVariant::SINGLE_SIDED);
	CHECK(!lists.m_OpaqueBatches[1].m_IsMasked);
	CHECK(lists.m_OpaqueBatches[1].m_Variant == render::ViewerPipelineVariant::SINGLE_SIDED);
	CHECK(lists.m_OpaqueBatches[2].m_IsMasked);
	CHECK(lists.m_OpaqueBatches[2].m_Variant == render::ViewerPipelineVariant::MIRRORED);
	CHECK(lists.m_OpaqueBatches[3].m_IsMasked);
	CHECK(lists.m_OpaqueBatches[3].m_Variant == render::ViewerPipelineVariant::DOUBLE_SIDED);
	// The transmission and blend passes keep their own pixel shaders.
	REQUIRE(lists.m_TransmissionBatches.size() == 1);
	CHECK(!lists.m_TransmissionBatches[0].m_IsMasked);
	REQUIRE(lists.m_BlendBatches.size() == 1);
	CHECK(!lists.m_BlendBatches[0].m_IsMasked);

	// A graph material draws every surface with its own pipelines: no masked batch.
	BuildBatches(lists, draws, materials, true, {});
	REQUIRE(!lists.m_OpaqueBatches.empty());

	for (const render::ViewerDrawBatch& batch : lists.m_OpaqueBatches)
	{
		CHECK(!batch.m_IsMasked);
	}
}

TEST_CASE("ViewerOpaqueBatchesUseTheChosenLevelOfDetail")
{
	const std::vector<render::ViewerMaterial> materials = MakeMaterials();
	const std::vector<render::ViewerDraw> draws =
	{
		MakeDraw(OPAQUE_MATERIAL, 1.0f), // 0
		MakeDraw(OPAQUE_MATERIAL, 2.0f), // 1
		MakeDraw(OPAQUE_MATERIAL, 3.0f), // 2
	};

	render::ViewerDrawLists lists;
	render::BuildViewerDrawListsSystem(lists, draws, materials, render::GraphMaterialUse::NONE, {});
	lists.m_DrawRanges =
	{
		{ .m_FirstIndex = 0, .m_IndexCount = 3 },
		{ .m_FirstIndex = 30, .m_IndexCount = 6 },
		{ .m_FirstIndex = 30, .m_IndexCount = 6 },
	}; // the far two drew a simplified level

	render::BuildViewerDrawBatchesSystem(lists, draws, materials, render::GraphMaterialUse::NONE, true);
	REQUIRE(lists.m_OpaqueBatches.size() == 2);
	CHECK((InstancesOf(lists, lists.m_OpaqueBatches[0]) == std::vector<u32>{ 0 }));
	CHECK(lists.m_OpaqueBatches[1].m_FirstIndex == 30);
	CHECK(lists.m_OpaqueBatches[1].m_IndexCount == 6);
	CHECK((InstancesOf(lists, lists.m_OpaqueBatches[1]) == std::vector<u32>{ 1, 2 }));
	// Shadows always cast the full mesh.
	REQUIRE(lists.m_ShadowBatches.size() == 1);
	CHECK(lists.m_ShadowBatches[0].m_IndexCount == 3);
}

TEST_CASE("ViewerBlendBatchesKeepTheBackToFrontOrder")
{
	std::vector<render::ViewerMaterial> materials = MakeMaterials();
	const u32 otherBlend = static_cast<u32>(materials.size());
	materials.push_back(materials[BLEND_MATERIAL]);
	const std::vector<render::ViewerDraw> draws =
	{
		MakeDraw(BLEND_MATERIAL, 1.0f), // 0
		MakeDraw(BLEND_MATERIAL, 2.0f), // 1
		MakeDraw(otherBlend, 3.0f), // 2: between draws of the first material
		MakeDraw(BLEND_MATERIAL, 4.0f), // 3
		MakeDraw(BLEND_MATERIAL, 5.0f), // 4
	};

	render::ViewerDrawLists lists;
	BuildBatches(lists, draws, materials, false, {});
	REQUIRE((lists.m_BlendDraws == std::vector<u32>{ 4, 3, 2, 1, 0 }));
	// Neighbours merge; draw 2 stays between the two runs, so 4 and 3 never draw after 1 and 0.
	REQUIRE(lists.m_BlendBatches.size() == 3);
	CHECK((InstancesOf(lists, lists.m_BlendBatches[0]) == std::vector<u32>{ 4, 3 }));
	CHECK((InstancesOf(lists, lists.m_BlendBatches[1]) == std::vector<u32>{ 2 }));
	CHECK(lists.m_BlendBatches[1].m_Material == otherBlend);
	CHECK((InstancesOf(lists, lists.m_BlendBatches[2]) == std::vector<u32>{ 1, 0 }));
	CHECK(lists.m_ShadowBatches.empty());
	// The camera passes' instances follow the (absent) shadow and opaque ones.
	CHECK(lists.m_BlendBatches[0].m_FirstInstance == 0);
	CHECK(lists.m_InstanceIndices.size() == draws.size());
}

TEST_CASE("ViewerRepeatedBatchFrameDoesNotAllocate")
{
	const std::vector<render::ViewerMaterial> materials = MakeMaterials();
	std::vector<render::ViewerDraw> draws;

	for (u32 i = 0; i < LARGE_SCENE_DRAWS; ++i)
	{
		render::ViewerDraw draw = MakeDraw(i % MATERIAL_COUNT, static_cast<f32>(i % DISTINCT_DEPTHS));
		// a few meshes, so batches have several instances
		draw.m_FirstIndex = (i / MATERIAL_COUNT) % DISTINCT_DEPTHS * 3;

		if (i % 5 == 0)
		{
			draw.m_WorldFromLocal = MakeMirroredAffine();
		}

		draws.push_back(draw);
	}

	// The first frame gives the vectors their storage: this also shows that the counter counts.
	render::ViewerDrawLists lists;
	core::Vec3 eye =
	{
		.x = 0.0f,
		.y = 0.0f,
		.z = 20.0f,
	};

	CHECK(BuildBatchesAndCountAllocations(lists, draws, materials, false, eye) > 0);
	const size_t opaqueBatchCount = lists.m_OpaqueBatches.size();
	CHECK(opaqueBatchCount < lists.m_OpaqueDraws.size());

	// Later frames from other eyes, and the graph material on and off: nothing from the heap, and every listed draw drawn once.
	for (u32 frame = 0; frame < REPEATED_FRAMES; ++frame)
	{
		eye = { .x = 0.0f, .y = 0.0f, .z = static_cast<f32>(frame) * 2.5f };
		CHECK(BuildBatchesAndCountAllocations(lists, draws, materials, false, eye) == 0);
		u32 cameraInstances = 0;

		for (const render::ViewerDrawBatch& batch : lists.m_OpaqueBatches)
		{
			cameraInstances += batch.m_InstanceCount;
		}

		for (const render::ViewerDrawBatch& batch : lists.m_BlendBatches)
		{
			cameraInstances += batch.m_InstanceCount;
		}

		CHECK(cameraInstances == lists.m_OpaqueDraws.size() + lists.m_BlendDraws.size());
		CHECK(lists.m_OpaqueBatches.size() == opaqueBatchCount);
	}

	CHECK(BuildBatchesAndCountAllocations(lists, draws, materials, true, eye) == 0);
	CHECK(BuildBatchesAndCountAllocations(lists, draws, materials, false, eye) == 0);
}

TEST_CASE("ViewerTransmissiveDrawsHaveTheirOwnBackToFrontPass")
{
	std::vector<render::ViewerMaterial> materials = MakeMaterials();
	const u32 glass = static_cast<u32>(materials.size());
	materials.push_back(materials[OPAQUE_MATERIAL]);
	materials[glass].m_IsTransmissive = true;
	// A blended material that is also transmissive is a transmissive one: transmission wins, it is drawn once.
	const u32 blendGlass = static_cast<u32>(materials.size());
	materials.push_back(materials[BLEND_MATERIAL]);
	materials[blendGlass].m_IsTransmissive = true;
	const std::vector<render::ViewerDraw> draws =
	{
		MakeDraw(glass, 1.0f), // 0
		MakeDraw(OPAQUE_MATERIAL, 2.0f), // 1
		MakeDraw(glass, 3.0f), // 2
		MakeDraw(blendGlass, 4.0f), // 3
		MakeDraw(BLEND_MATERIAL, 5.0f), // 4
	};

	render::ViewerDrawLists lists;
	BuildBatches(lists, draws, materials, false, {});
	CHECK((lists.m_OpaqueDraws == std::vector<u32>{ 1 }));
	CHECK((lists.m_TransmissionDraws == std::vector<u32>{ 3, 2, 0 })); // farthest first
	CHECK((lists.m_BlendDraws == std::vector<u32>{ 4 }));
	// Draw 3 has another material than 2 and 0, which are neighbours in the order and share a batch.
	REQUIRE(lists.m_TransmissionBatches.size() == 2);
	CHECK((InstancesOf(lists, lists.m_TransmissionBatches[0]) == std::vector<u32>{ 3 }));
	CHECK(lists.m_TransmissionBatches[0].m_Material == blendGlass);
	CHECK((InstancesOf(lists, lists.m_TransmissionBatches[1]) == std::vector<u32>{ 2, 0 }));
	// Glass casts no shadow: only the opaque draw is a caster.
	REQUIRE(lists.m_ShadowBatches.size() == 1);
	CHECK(lists.m_ShadowBatches[0].m_InstanceCount == 1);
	// A graph material replaces every material: all of it is opaque, whatever the replaced materials say.
	BuildBatches(lists, draws, materials, true, {});
	CHECK(lists.m_TransmissionDraws.empty());
	CHECK(lists.m_TransmissionBatches.empty());
	CHECK(lists.m_OpaqueDraws.size() == draws.size());
}

TEST_CASE("ViewerGlassShowsTheBlendedSurfacesThatAreNotInFrontOfIt")
{
	std::vector<render::ViewerMaterial> materials = MakeMaterials();
	const u32 glassMaterial = static_cast<u32>(materials.size());
	materials.push_back(materials[OPAQUE_MATERIAL]);
	materials[glassMaterial].m_IsTransmissive = true;
	const core::Vec3 eye = {}; // the draws lie along +z in front of it
	const auto behindGlass = [&](std::vector<render::ViewerDraw> draws)
	{
		for (render::ViewerDraw& draw : draws)
		{
			draw.m_LocalRadius = 1.0f;
		}

		render::ViewerDrawLists lists;
		render::BuildViewerDrawListsSystem(lists, draws, materials, render::GraphMaterialUse::NONE, eye);
		render::BuildViewerDrawBatchesSystem(lists, draws, materials, render::GraphMaterialUse::NONE, false);
		render::ListBlendBatchesBehindGlass(lists, draws, eye);
		std::vector<u32> listed;

		for (const render::ViewerDrawBatch& batch : lists.m_BlendBatchesBehindGlass)
		{
			listed.push_back(lists.m_InstanceIndices[batch.m_FirstInstance]);
		}

		return listed;
	};

	const render::ViewerDraw behind = MakeDraw(BLEND_MATERIAL, 20.0f);
	render::ViewerDraw inside = MakeDraw(BLEND_MATERIAL, 10.0f); // a liquid in its bottle
	inside.m_FirstIndex = 3;
	render::ViewerDraw inFront = MakeDraw(BLEND_MATERIAL, 5.0f);
	inFront.m_FirstIndex = 6;
	const render::ViewerDraw glass = MakeDraw(glassMaterial, 10.0f);
	CHECK(behindGlass({ inFront, inside, behind, glass }) == std::vector<u32>{ 2, 1 });
	CHECK(behindGlass({ inFront, glass }).empty());
	CHECK(behindGlass({ inFront, inside, behind }).empty()); // no glass
}

TEST_CASE("ViewerDrawListsPeakCapacityStaysFlatAfterWarmup")
{
	// Double-sized buffers hold ping-pong sort scratch or combined shadow and camera instances.
	constexpr size_t DOUBLE_CAPACITY_FACTOR = 2;
	constexpr u32 INDICES_PER_TRIANGLE = 3;
	constexpr u32 MIRRORED_DRAW_STRIDE = 5;
	constexpr f32 INITIAL_EYE_Z = 20.0f;
	constexpr f32 FRAME_EYE_STEP = 2.5f;

	std::vector<render::ViewerMaterial> materials = MakeMaterials();
	const u32 transmissiveMaterial = static_cast<u32>(materials.size());
	materials.push_back(materials[OPAQUE_MATERIAL]);
	materials[transmissiveMaterial].m_IsTransmissive = true;
	const u32 totalMaterials = static_cast<u32>(materials.size());

	std::vector<render::ViewerDraw> draws;
	draws.reserve(LARGE_SCENE_DRAWS);

	for (u32 i = 0; i < LARGE_SCENE_DRAWS; ++i)
	{
		render::ViewerDraw draw = MakeDraw(i % totalMaterials, static_cast<f32>(i % DISTINCT_DEPTHS));
		draw.m_FirstIndex = ((i / totalMaterials) % DISTINCT_DEPTHS) * INDICES_PER_TRIANGLE;

		if (i % MIRRORED_DRAW_STRIDE == 0)
		{
			draw.m_WorldFromLocal = MakeMirroredAffine();
		}

		draws.push_back(draw);
	}

	render::ViewerDrawLists lists;
	core::Vec3 eye =
	{
		.x = 0.0f,
		.y = 0.0f,
		.z = INITIAL_EYE_Z,
	};

	const u64 warmupAllocations = BuildBatchesAndCountAllocations(lists, draws, materials, false, eye);
	CHECK(warmupAllocations > 0);

	const ViewerDrawListCapacities warmed = CaptureCapacities(lists);
	const size_t drawCount = draws.size();
	CHECK(warmed.m_OpaqueDraws >= drawCount);
	CHECK(warmed.m_BlendDraws >= drawCount);
	CHECK(warmed.m_TransmissionDraws >= drawCount);
	CHECK(warmed.m_DrawCenters >= drawCount);
	CHECK(warmed.m_SortScratch >= drawCount);
	CHECK(warmed.m_DistanceSortScratch >= drawCount * DOUBLE_CAPACITY_FACTOR);
	CHECK(warmed.m_DrawRanges == 0);
	CHECK(warmed.m_ShadowBatches >= drawCount);
	CHECK(warmed.m_OpaqueBatches >= drawCount);
	CHECK(warmed.m_BlendBatches >= drawCount);
	CHECK(warmed.m_TransmissionBatches >= drawCount);
	CHECK(warmed.m_InstanceIndices >= drawCount * DOUBLE_CAPACITY_FACTOR);
	CHECK(warmed.m_BatchScratch >= drawCount);
	CHECK(warmed.m_BatchSortScratch >= drawCount);
	CHECK(warmed.m_BatchKeyScratch >= drawCount * DOUBLE_CAPACITY_FACTOR);

	ViewerDrawListCapacities peak = warmed;

	for (u32 frame = 0; frame < REPEATED_FRAMES; ++frame)
	{
		eye =
		{
			.x = 0.0f,
			.y = 0.0f,
			.z = static_cast<f32>(frame) * FRAME_EYE_STEP,
		};

		CHECK(BuildBatchesAndCountAllocations(lists, draws, materials, false, eye) == 0);
		RecordPeakCapacities(peak, CaptureCapacities(lists));
	}

	CHECK(BuildBatchesAndCountAllocations(lists, draws, materials, true, eye) == 0);
	RecordPeakCapacities(peak, CaptureCapacities(lists));
	CHECK(BuildBatchesAndCountAllocations(lists, draws, materials, false, eye) == 0);
	RecordPeakCapacities(peak, CaptureCapacities(lists));

	CHECK(peak.m_OpaqueDraws == warmed.m_OpaqueDraws);
	CHECK(peak.m_BlendDraws == warmed.m_BlendDraws);
	CHECK(peak.m_TransmissionDraws == warmed.m_TransmissionDraws);
	CHECK(peak.m_DrawCenters == warmed.m_DrawCenters);
	CHECK(peak.m_SortScratch == warmed.m_SortScratch);
	CHECK(peak.m_DistanceSortScratch == warmed.m_DistanceSortScratch);
	CHECK(peak.m_DrawRanges == warmed.m_DrawRanges);
	CHECK(peak.m_ShadowBatches == warmed.m_ShadowBatches);
	CHECK(peak.m_OpaqueBatches == warmed.m_OpaqueBatches);
	CHECK(peak.m_BlendBatches == warmed.m_BlendBatches);
	CHECK(peak.m_TransmissionBatches == warmed.m_TransmissionBatches);
	CHECK(peak.m_InstanceIndices == warmed.m_InstanceIndices);
	CHECK(peak.m_BatchScratch == warmed.m_BatchScratch);
	CHECK(peak.m_BatchSortScratch == warmed.m_BatchSortScratch);
	CHECK(peak.m_BatchKeyScratch == warmed.m_BatchKeyScratch);
}
