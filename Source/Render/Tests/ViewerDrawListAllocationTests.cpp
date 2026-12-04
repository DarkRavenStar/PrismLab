// Source/Render/Tests/ViewerDrawListAllocationTests.cpp
// Model viewer draw list test: the order of the two lists, and a repeated frame takes nothing from the global heap.
// Its own executable, because it replaces the global operator new to count. core::AllocationTracker would not do here: it sees
// only what goes through a core::Allocator, and the std::vector storage of the lists does not.
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <new>
#include <vector>

#include "doctest/doctest.h"

#include "Render/ViewerDrawLists.h"

using namespace render;

namespace
{
	// Indices into the material list of MakeMaterials.
	constexpr u32 OPAQUE_MATERIAL = 0;
	constexpr u32 MASKED_MATERIAL = 1;
	constexpr u32 BLEND_MATERIAL = 2;
	constexpr u32 MATERIAL_COUNT = 3;

	// A third of the draws is blended: 3001 of them. std::stable_sort of the Microsoft library only goes to the heap above 2048
	// four-byte elements, so a smaller scene would not notice its return. The odd number leaves a short run in the merge passes.
	constexpr u32 LARGE_SCENE_DRAWS = 3001 * MATERIAL_COUNT;
	constexpr u32 DISTINCT_DEPTHS = 7; // far fewer than the blended draws: most distances are ties
	constexpr u32 REPEATED_FRAMES = 3;

	// Counts the global heap allocations of this test executable while m_IsCounting is set. The replaced operator new
	// below forwards to the C runtime. Atomics only keep a stray thread from tearing the numbers.
	struct HeapAllocationCounter
	{
		std::atomic<bool> m_IsCounting{ false };
		std::atomic<u64> m_Count{ 0 };
	};

	HeapAllocationCounter g_HeapCounter;

	void* CountedAllocate(std::size_t size, std::size_t alignment)
	{
		if (g_HeapCounter.m_IsCounting.load(std::memory_order_relaxed))
		{
			g_HeapCounter.m_Count.fetch_add(1, std::memory_order_relaxed);
		}
		void* memory = nullptr;
#if defined(_WIN32)
		memory = _aligned_malloc(size == 0 ? 1 : size, alignment);
#else
		memory = std::aligned_alloc(alignment, ((size == 0 ? 1 : size) + alignment - 1) / alignment * alignment);
#endif
		if (memory == nullptr)
		{
			throw std::bad_alloc();
		}
		return memory;
	}

	void CountedFree(void* memory)
	{
#if defined(_WIN32)
		_aligned_free(memory);
#else
		std::free(memory);
#endif
	}

	// One frame of list building; returns how many allocations it made. Nothing of the test itself runs while counting.
	u64 BuildAndCountAllocations(
		ViewerDrawLists& lists,
		const std::vector<ViewerDraw>& draws,
		const std::vector<ViewerMaterial>& materials,
		bool usesGraphMaterial,
		core::Vec3 eye,
		const core::Frustum* frustum = nullptr
	)
	{
		g_HeapCounter.m_Count.store(0);
		g_HeapCounter.m_IsCounting.store(true);
		BuildViewerDrawListsSystem(lists, draws, materials, usesGraphMaterial, eye, frustum);
		g_HeapCounter.m_IsCounting.store(false);
		return g_HeapCounter.m_Count.load();
	}

	std::vector<ViewerMaterial> MakeMaterials()
	{
		std::vector<ViewerMaterial> materials(MATERIAL_COUNT);
		materials[MASKED_MATERIAL].m_AlphaMode = AlphaMode::MASK;
		materials[BLEND_MATERIAL].m_AlphaMode = AlphaMode::BLEND;
		return materials;
	}

	// A draw of one triangle whose centre lies on the z axis.
	ViewerDraw MakeDraw(u32 material, f32 depth)
	{
		ViewerDraw draw;
		draw.m_IndexCount = 3;
		draw.m_Material = material;
		draw.m_WorldCenter = { 0.0f, 0.0f, depth };
		return draw;
	}

	// The blend order a library stable sort gives, worked out apart from the code under test.
	std::vector<u32> ExpectedBlendOrder(const std::vector<ViewerDraw>& draws, core::Vec3 eye)
	{
		std::vector<u32> order;
		for (u32 i = 0; i < draws.size(); ++i)
		{
			if (draws[i].m_Material == BLEND_MATERIAL)
			{
				order.push_back(i);
			}
		}

		std::stable_sort(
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
} // namespace

// Replacement global allocation functions (the whole test executable): count, then allocate. The default alignment goes through
// the same path so one release function matches every form.
void* operator new(std::size_t size)
{
	return CountedAllocate(size, alignof(std::max_align_t));
}

void* operator new[](std::size_t size)
{
	return CountedAllocate(size, alignof(std::max_align_t));
}

void* operator new(std::size_t size, std::align_val_t alignment)
{
	return CountedAllocate(size, static_cast<std::size_t>(alignment));
}

void* operator new[](std::size_t size, std::align_val_t alignment)
{
	return CountedAllocate(size, static_cast<std::size_t>(alignment));
}

void operator delete(void* memory) noexcept
{
	CountedFree(memory);
}

void operator delete[](void* memory) noexcept
{
	CountedFree(memory);
}

void operator delete(void* memory, std::size_t) noexcept
{
	CountedFree(memory);
}

void operator delete[](void* memory, std::size_t) noexcept
{
	CountedFree(memory);
}

void operator delete(void* memory, std::align_val_t) noexcept
{
	CountedFree(memory);
}

void operator delete[](void* memory, std::align_val_t) noexcept
{
	CountedFree(memory);
}

void operator delete(void* memory, std::size_t, std::align_val_t) noexcept
{
	CountedFree(memory);
}

void operator delete[](void* memory, std::size_t, std::align_val_t) noexcept
{
	CountedFree(memory);
}

TEST_CASE("ViewerDrawListsSortOpaqueDrawsFrontToBackAndBlendedDrawsBackToFront")
{
	const std::vector<ViewerMaterial> materials = MakeMaterials();
	std::vector<ViewerDraw> draws =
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

	ViewerDrawLists lists;
	BuildViewerDrawListsSystem(lists, draws, materials, false, { 0.0f, 0.0f, 0.0f });
	CHECK((lists.m_OpaqueDraws == std::vector<u32>{ 1, 3 }));
	CHECK((lists.m_BlendDraws == std::vector<u32>{ 8, 2, 4, 7, 0 }));

	// The same lists again, seen from the far side: refilled, not appended to.
	BuildViewerDrawListsSystem(lists, draws, materials, false, { 0.0f, 0.0f, 10.0f });
	CHECK((lists.m_OpaqueDraws == std::vector<u32>{ 3, 1 }));
	CHECK((lists.m_BlendDraws == std::vector<u32>{ 4, 0, 7, 2, 8 }));

	// A graph material replaces every model material and is opaque.
	BuildViewerDrawListsSystem(lists, draws, materials, true, { 0.0f, 0.0f, 0.0f });
	CHECK((lists.m_OpaqueDraws == std::vector<u32>{ 0, 1, 7, 2, 4, 8, 3 }));
	CHECK(lists.m_BlendDraws.empty());
}

TEST_CASE("ViewerOpaqueDrawsGoFrontToBackSingleSidedFirst")
{
	std::vector<ViewerMaterial> materials = MakeMaterials();
	std::vector<ViewerDraw> draws =
	{
		MakeDraw(OPAQUE_MATERIAL, 3.0f), // 0
		MakeDraw(OPAQUE_MATERIAL, 1.0f), // 1
		MakeDraw(OPAQUE_MATERIAL, 2.0f), // 2
	};

	ViewerDrawLists lists;
	BuildViewerDrawListsSystem(lists, draws, materials, false, { 0.0f, 0.0f, 0.0f });
	CHECK((lists.m_OpaqueDraws == std::vector<u32>{ 1, 2, 0 }));

	const u32 doubleSidedMaterial = static_cast<u32>(materials.size());
	ViewerMaterial doubleSided;
	doubleSided.m_IsDoubleSided = true;
	materials.push_back(doubleSided);
	draws.push_back(MakeDraw(doubleSidedMaterial, 4.0f)); // 3
	draws.push_back(MakeDraw(doubleSidedMaterial, 0.5f)); // 4: the nearest draw of all
	draws.push_back(MakeDraw(MASKED_MATERIAL, -2.0f)); // 5: as far as draw 2, so it stays behind it
	BuildViewerDrawListsSystem(lists, draws, materials, false, { 0.0f, 0.0f, 0.0f });
	CHECK((lists.m_OpaqueDraws == std::vector<u32>{ 1, 2, 5, 0, 4, 3 }));

	// A graph material has one pipeline for every surface: the distance alone orders the draws.
	BuildViewerDrawListsSystem(lists, draws, materials, true, { 0.0f, 0.0f, 0.0f });
	CHECK((lists.m_OpaqueDraws == std::vector<u32>{ 4, 1, 2, 5, 0, 3 }));
}

TEST_CASE("ViewerDrawListsCullCameraSpheresWithoutAffectingShadowVisibility")
{
	const std::vector<ViewerMaterial> materials = MakeMaterials();
	std::vector<ViewerDraw> draws =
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

	ViewerDrawLists lists;
	BuildViewerDrawListsSystem(lists, draws, materials, false, {}, &frustum);
	CHECK((lists.m_OpaqueDraws == std::vector<u32>{ 0, 2 }));
	CHECK((lists.m_BlendDraws == std::vector<u32>{ 3 }));
	CHECK(draws[1].m_IsVisible);
	BuildViewerDrawListsSystem(lists, draws, materials, true, {}, &frustum);
	CHECK((lists.m_OpaqueDraws == std::vector<u32>{ 0, 3, 2 }));
	CHECK(lists.m_BlendDraws.empty());
	CHECK(BuildAndCountAllocations(lists, draws, materials, false, {}, &frustum) == 0);

	frustum.m_Planes[4][3] = -20.0f;
	BuildViewerDrawListsSystem(lists, draws, materials, false, {}, &frustum);
	CHECK(lists.m_OpaqueDraws.empty());
	CHECK(lists.m_BlendDraws.empty());
}

TEST_CASE("ViewerBoundsKeepAnUnmovedSceneExactly")
{
	core::Sphere modelSphere = { { 1.0f, 2.0f, 3.0f }, 5.0f };
	ViewerDraw draw;
	draw.m_WorldCenter = { 1.0f, 2.0f, 3.0f };
	draw.m_LocalRadius = 2.0f;
	const core::Sphere grownSphere = GrowViewerBoundingSphere(modelSphere, std::span<const ViewerDraw>(&draw, 1));
	CHECK(grownSphere.m_Center.x == modelSphere.m_Center.x);
	CHECK(grownSphere.m_Center.y == modelSphere.m_Center.y);
	CHECK(grownSphere.m_Center.z == modelSphere.m_Center.z);
	CHECK(grownSphere.m_Radius == modelSphere.m_Radius);
}

TEST_CASE("ViewerBoundsEncloseScaledMovedAndVisibleDraws")
{
	const core::Sphere modelSphere = { { 0.0f, 0.0f, 0.0f }, 1.0f };
	ViewerDraw draw;
	draw.m_LocalRadius = 1.0f;
	draw.m_WorldScale = 10.0f;
	core::Sphere grownSphere = GrowViewerBoundingSphere(modelSphere, std::span<const ViewerDraw>(&draw, 1));
	CHECK(grownSphere.m_Radius >= 10.0f);
	CHECK
	(
		core::Length(grownSphere.m_Center - draw.m_WorldCenter) + draw.m_LocalRadius * draw.m_WorldScale <=
		grownSphere.m_Radius
	);

	draw.m_WorldCenter = { 100.0f, 0.0f, 0.0f };
	draw.m_WorldScale = 1.0f;
	grownSphere = GrowViewerBoundingSphere(modelSphere, std::span<const ViewerDraw>(&draw, 1));
	CHECK(core::Length(grownSphere.m_Center - draw.m_WorldCenter) + draw.m_LocalRadius <= grownSphere.m_Radius);
	CHECK(grownSphere.m_Radius > modelSphere.m_Radius);

	// A large draw off centre holds the whole model sphere: a sphere between the two would cut the draw.
	draw.m_WorldCenter = { 5.0f, 0.0f, 0.0f };
	draw.m_WorldScale = 10.0f;
	grownSphere = GrowViewerBoundingSphere(modelSphere, std::span<const ViewerDraw>(&draw, 1));
	CHECK(grownSphere.m_Center.x == draw.m_WorldCenter.x);
	CHECK(grownSphere.m_Radius == 10.0f);

	draw.m_IsVisible = false;
	grownSphere = GrowViewerBoundingSphere(modelSphere, std::span<const ViewerDraw>(&draw, 1));
	CHECK(grownSphere.m_Center.x == modelSphere.m_Center.x);
	CHECK(grownSphere.m_Center.y == modelSphere.m_Center.y);
	CHECK(grownSphere.m_Center.z == modelSphere.m_Center.z);
	CHECK(grownSphere.m_Radius == modelSphere.m_Radius);
}

TEST_CASE("ViewerRepeatedDrawListFrameDoesNotAllocate")
{
	const std::vector<ViewerMaterial> materials = MakeMaterials();
	std::vector<ViewerDraw> draws;
	for (u32 i = 0; i < LARGE_SCENE_DRAWS; ++i)
	{
		draws.push_back(MakeDraw(i % MATERIAL_COUNT, static_cast<f32>(i % DISTINCT_DEPTHS)));
	}

	// The first frame gives the lists their storage: this also shows that the counter counts.
	ViewerDrawLists lists;
	core::Vec3 eye = { 0.0f, 0.0f, 20.0f };
	CHECK(BuildAndCountAllocations(lists, draws, materials, false, eye) > 0);
	CHECK(lists.m_BlendDraws == ExpectedBlendOrder(draws, eye));

	// Later frames, each from another eye so that the sort has work to do.
	for (u32 frame = 0; frame < REPEATED_FRAMES; ++frame)
	{
		eye = { 0.0f, 0.0f, static_cast<f32>(frame) * 2.5f };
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
