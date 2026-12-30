// Source/Render/Bench/ViewerPrepareBench.cpp
// Measures the viewer's warmed per-frame draw-list preparation without a GPU.
//
// Usage: PrismLabViewerPrepareBench [--zones]
//
// --zones:
//   - Adds one more pass per draw count, after the timing, with zone statistics on.
//   - It prints the two profile zones of BuildViewerDrawBatchesSystem as microseconds per frame.
//   - They are render::ViewerBatchItems (building the items) and render::ViewerBatches (sort, grouping, instance writing).
//   - The zone clock counts whole microseconds.
//     So a zone of a few draws reads 0 and only the larger draw counts are meaningful.
//   - Exits with 1 when a zone is missing.

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <span>
#include <vector>

#include "Profile/Profile.h"
#include "Render/ViewerDrawLists.h"

namespace
{
	constexpr u32 DRAW_COUNTS[] = { 100, 1000, 10000, 100000 };
	constexpr u32 MATERIAL_COUNT = 4;
	constexpr u32 SAMPLE_COUNT = 7;
	constexpr u32 TARGET_DRAWS_PER_SAMPLE = 1000000;
	// distinct index ranges the draws share, so the batches group several instances each
	constexpr u32 MESH_COUNT = 64;
	constexpr u32 INDICES_PER_MESH = 3;
	constexpr u32 ZONE_FRAME_COUNT = 200; // frames of the zone pass; the zone buffer holds far more zones than 5 per frame
	constexpr u32 ZONE_SUMMARY_CAPACITY = 16;
	constexpr const char* ITEMS_ZONE_NAME = "render::ViewerBatchItems";
	constexpr const char* BATCHES_ZONE_NAME = "render::ViewerBatches";
	constexpr const char* USAGE = "usage: PrismLabViewerPrepareBench [--zones]\n";

	// The median of the samples, each the average microseconds of enough calls of `prepare` to cover TARGET_DRAWS_PER_SAMPLE.
	template <typename Prepare>
	f64 MeasureMedianMicroseconds(u32 drawCount, Prepare prepare)
	{
		prepare(); // warms the reused buffers
		const u32 iterations = std::max(1u, TARGET_DRAWS_PER_SAMPLE / drawCount);
		f64 samples[SAMPLE_COUNT] = {};

		for (u32 sample = 0; sample < SAMPLE_COUNT; ++sample)
		{
			const auto start = std::chrono::steady_clock::now();

			for (u32 iteration = 0; iteration < iterations; ++iteration)
			{
				prepare();
			}

			const auto elapsed = std::chrono::steady_clock::now() - start;
			samples[sample] = std::chrono::duration<f64, std::micro>(elapsed).count() / iterations;
		}

		std::sort(samples, samples + SAMPLE_COUNT);

		return samples[SAMPLE_COUNT / 2];
	}

	// Runs the batch build ZONE_FRAME_COUNT times with zone statistics on and prints the microseconds per frame of the two
	// zones of the build. False when statistics cannot start or a zone was never recorded (profiler compiled out).
	bool PrintZones
	(
		u32 drawCount,
		render::ViewerDrawLists& lists,
		std::span<const render::ViewerDraw> draws,
		std::span<const render::ViewerMaterial> materials
	)
	{
		if (!profile::BeginZoneStatistics())
		{
			std::fprintf(stderr, "%u draws: zone statistics could not start\n", drawCount);

			return false;
		}

		for (u32 frame = 0; frame < ZONE_FRAME_COUNT; ++frame)
		{
			render::BuildViewerDrawBatchesSystem(lists, draws, materials, render::GraphMaterialUse::NONE, true);
		}

		profile::ZoneSummary summaries[ZONE_SUMMARY_CAPACITY];
		const u32 summaryCount = std::min(profile::SummarizeZones(summaries, ZONE_SUMMARY_CAPACITY), ZONE_SUMMARY_CAPACITY);
		bool hasItemsZone = false;
		bool hasBatchesZone = false;

		for (u32 i = 0; i < summaryCount; ++i)
		{
			const bool isItems = std::strcmp(summaries[i].m_Name, ITEMS_ZONE_NAME) == 0;
			const bool isBatches = std::strcmp(summaries[i].m_Name, BATCHES_ZONE_NAME) == 0;
			hasItemsZone = hasItemsZone || isItems;
			hasBatchesZone = hasBatchesZone || isBatches;

			if (isItems || isBatches)
			{
				std::printf
				(
					"%u draws, zone %s: %.2f us/frame (%u zones in %u frames)\n",
					drawCount,
					summaries[i].m_Name,
					static_cast<f64>(summaries[i].m_TotalMicroseconds) / ZONE_FRAME_COUNT,
					summaries[i].m_Count,
					ZONE_FRAME_COUNT
				);
			}
		}

		profile::EndZoneStatistics();

		if (!hasItemsZone || !hasBatchesZone)
		{
			std::fprintf(stderr, "%u draws: a profile zone of the batch build was not recorded\n", drawCount);
		}

		return hasItemsZone && hasBatchesZone;
	}

	// False when the prepared lists are empty: a time for nothing would read as a fast frame.
	bool MeasureDrawLists(u32 drawCount, bool collectsZones)
	{
		std::vector<render::ViewerMaterial> materials(MATERIAL_COUNT);
		materials[2].m_AlphaMode = render::AlphaMode::BLEND;
		materials[3].m_AlphaMode = render::AlphaMode::BLEND;
		materials[1].m_IsDoubleSided = true;
		std::vector<render::ViewerDraw> draws(drawCount);

		for (u32 index = 0; index < drawCount; ++index)
		{
			render::ViewerDraw& draw = draws[index];
			draw.m_FirstIndex = (index % MESH_COUNT) * INDICES_PER_MESH;
			draw.m_IndexCount = INDICES_PER_MESH;
			draw.m_Material = index % MATERIAL_COUNT;
			// Deterministic, unsorted positions and repeated distances exercise the stable sorts.
			const u32 position = (index * 7919u) % 10007u;
			draw.m_WorldCenter =
			{
				.x = static_cast<f32>(position % 101u),
				.y = static_cast<f32>(position / 101u),
				.z = 0.0f,
			};
		}

		render::ViewerDrawLists lists;
		const core::Vec3 eye =
		{
			.x = 3.0f,
			.y = 4.0f,
			.z = 5.0f,
		};

		const f64 listMicroseconds = MeasureMedianMicroseconds
		(
			drawCount,
			[&]
			{
				render::BuildViewerDrawListsSystem(lists, draws, materials, render::GraphMaterialUse::NONE, eye);
			}
		);

		const f64 batchMicroseconds = MeasureMedianMicroseconds
		(
			drawCount,
			[&]
			{
				render::BuildViewerDrawBatchesSystem(lists, draws, materials, render::GraphMaterialUse::NONE, true);
			}
		);

		std::printf
		(
			"%u draws: lists %.2f us/frame, batches %.2f us/frame (median of %u samples; %zu opaque, %zu blended, %zu opaque "
			"batches, %zu shadow batches)\n",
			drawCount,
			listMicroseconds,
			batchMicroseconds,
			SAMPLE_COUNT,
			lists.m_OpaqueDraws.size(),
			lists.m_BlendDraws.size(),
			lists.m_OpaqueBatches.size(),
			lists.m_ShadowBatches.size()
		);

		const bool hasWork = !lists.m_OpaqueDraws.empty() && !lists.m_OpaqueBatches.empty();

		if (!hasWork)
		{
			std::fprintf(stderr, "%u draws: the prepared lists are empty, the timing means nothing\n", drawCount);
		}

		if (collectsZones)
		{
			return PrintZones(drawCount, lists, draws, materials) && hasWork;
		}

		return hasWork;
	}
} // namespace

int main(int argc, char** argv)
{
	bool collectsZones = false;

	for (int i = 1; i < argc; ++i)
	{
		if (std::strcmp(argv[i], "--zones") != 0)
		{
			std::printf("unknown option %s\n%s", argv[i], USAGE);

			return 1;
		}

		collectsZones = true;
	}

	bool isEveryListFilled = true;

	for (const u32 drawCount : DRAW_COUNTS)
	{
		isEveryListFilled = MeasureDrawLists(drawCount, collectsZones) && isEveryListFilled;
	}

	return isEveryListFilled ? 0 : 1;
}
