// Source/Render/Bench/ViewerPrepareBench.cpp
// Measures the viewer's warmed per-frame draw-list preparation without a GPU.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <vector>

#include "Render/ViewerDrawLists.h"

namespace
{
	constexpr u32 DRAW_COUNTS[] = { 100, 1000, 10000, 100000 };
	constexpr u32 MATERIAL_COUNT = 4;
	constexpr u32 SAMPLE_COUNT = 7;
	constexpr u32 TARGET_DRAWS_PER_SAMPLE = 1000000;

	void MeasureDrawLists(u32 drawCount)
	{
		std::vector<render::ViewerMaterial> materials(MATERIAL_COUNT);
		materials[2].m_AlphaMode = render::AlphaMode::BLEND;
		materials[3].m_AlphaMode = render::AlphaMode::BLEND;
		materials[1].m_IsDoubleSided = true;
		std::vector<render::ViewerDraw> draws(drawCount);
		for (u32 index = 0; index < drawCount; ++index)
		{
			render::ViewerDraw& draw = draws[index];
			draw.m_IndexCount = 3;
			draw.m_Material = index % MATERIAL_COUNT;
			// Deterministic, unsorted positions and repeated distances exercise the stable sorts.
			const u32 position = (index * 7919u) % 10007u;
			draw.m_WorldCenter =
			{ .x = static_cast<f32>(position % 101u),
								   .y = static_cast<f32>(position / 101u),
								   .z = 0.0f };
		}

		render::ViewerDrawLists lists;
		const core::Vec3 eye =
		{
			.x = 3.0f,
			.y = 4.0f,
			.z = 5.0f,
		};

		render::BuildViewerDrawListsSystem(lists, draws, materials, false, eye);
		const u32 iterations = std::max(1u, TARGET_DRAWS_PER_SAMPLE / drawCount);
		f64 samples[SAMPLE_COUNT] = {};
		for (u32 sample = 0; sample < SAMPLE_COUNT; ++sample)
		{
			const auto start = std::chrono::steady_clock::now();
			for (u32 iteration = 0; iteration < iterations; ++iteration)
			{
				render::BuildViewerDrawListsSystem(lists, draws, materials, false, eye);
			}

			const auto elapsed = std::chrono::steady_clock::now() - start;
			samples[sample] = std::chrono::duration<f64, std::micro>(elapsed).count() / iterations;
		}

		std::sort(samples, samples + SAMPLE_COUNT);
		std::printf
		(
			"%u draws: %.2f us/frame (median of %u samples, %u frames/sample; %zu opaque, %zu blended)\n",
			drawCount,
			samples[SAMPLE_COUNT / 2],
			SAMPLE_COUNT,
			iterations,
			lists.m_OpaqueDraws.size(),
			lists.m_BlendDraws.size()
		);
	}
} // namespace

int main()
{
	for (const u32 drawCount : DRAW_COUNTS)
	{
		MeasureDrawLists(drawCount);
	}

	return 0;
}
