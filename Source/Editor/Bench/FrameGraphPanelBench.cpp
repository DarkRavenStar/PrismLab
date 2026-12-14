// Source/Editor/Bench/FrameGraphPanelBench.cpp
// Not a CTest test: the cost of rebuilding the Frame Graph panel's canvas rows (editor::SetFrameGraph), which a running
// renderer triggers whenever its plan changes. Measures the demo frame and synthetic plans of many passes whose textures are
// written once and read by later passes. Run the Release build: prismlab_frame_graph_panel_bench.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <string>

#include "Editor/FrameGraphPanel.h"

namespace
{
	constexpr u32 SAMPLE_COUNT = 7;
	constexpr u32 TARGET_PASSES_PER_SAMPLE = 20000;
	constexpr u32 PASS_COUNTS[] = { 50, 200, 800 };
	constexpr u32 WRITES_PER_PASS = 2;
	constexpr u32 READS_PER_PASS = 3;
	constexpr u32 READ_DISTANCE = 7; // a pass reads textures written up to this many passes before

	// Every pass writes WRITES_PER_PASS textures of its own and reads READS_PER_PASS of the earlier ones; names look like a
	// renderer's ("bloom_mip_12_color").
	render::FrameGraphDebugView MakeSyntheticView(u32 passCount)
	{
		render::FrameGraphDebugView view;

		for (u32 pass = 0; pass < passCount; ++pass)
		{
			render::FrameGraphDebugPass& debugPass = view.m_Passes.emplace_back();
			debugPass.m_Name = "synthetic_pass_" + std::to_string(pass);
			debugPass.m_CompiledPass = static_cast<i32>(pass);

			for (u32 write = 0; write < WRITES_PER_PASS; ++write)
			{
				const std::string name =
					"bloom_mip_" + std::to_string(pass) + "_attachment_" + std::to_string(write);

				debugPass.m_Writes.push_back(name);
				view.m_Textures.push_back({
					.m_Name = name,
					.m_Width = 64,
					.m_Height = 64,
					.m_SharesSlotWith = {},
				});
			}

			for (u32 read = 0; read < READS_PER_PASS && pass > 0; ++read)
			{
				const u32 source = pass - 1 - (read * 3) % std::min(pass, READ_DISTANCE);
				debugPass.m_Reads.push_back
				(
					"bloom_mip_" + std::to_string(source) + "_attachment_" +
					std::to_string(read % WRITES_PER_PASS)
				);
			}
		}

		return view;
	}

	void Measure(const char* label, const render::FrameGraphDebugView& view)
	{
		editor::FrameGraphPanel panel;
		editor::SetFrameGraph(panel, view, true);
		const u32 passCount = std::max<u32>(1, static_cast<u32>(view.m_Passes.size()));
		const u32 iterations = std::max(1u, TARGET_PASSES_PER_SAMPLE / passCount);
		f64 samples[SAMPLE_COUNT] = {};

		for (f64& sample : samples)
		{
			const auto start = std::chrono::steady_clock::now();

			for (u32 i = 0; i < iterations; ++i)
			{
				editor::SetFrameGraph(panel, view, true);
			}

			sample =
				std::chrono::duration<f64, std::micro>(std::chrono::steady_clock::now() - start)
					.count() /
				iterations;
		}

		std::sort(samples, samples + SAMPLE_COUNT);
		std::printf
		(
			"%s: %zu passes, %zu sockets, %zu links: %.2f us per SetFrameGraph (median of %u samples)\n",
			label,
			view.m_Passes.size(),
			panel.m_Sockets.size(),
			panel.m_Links.size(),
			samples[SAMPLE_COUNT / 2],
			SAMPLE_COUNT
		);
	}
} // namespace

int main()
{
	Measure("demo", editor::MakeDemoFrameGraph());

	for (const u32 passCount : PASS_COUNTS)
	{
		Measure("synthetic", MakeSyntheticView(passCount));
	}

	return 0;
}
