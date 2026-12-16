// Source/Material/Bench/MaterialBench.cpp
// Compile-time benchmark of the material compiler: lower + optimise + HLSL for chains of 20, 200 and 2000 nodes,
// then one DXC compile (DXIL and SPIR-V) of the 200-node material when DXC is found. Results: Source/Material/README.md.
// It also times InterpretImage (SIMD packets) against the per-pixel scalar Interpret loop it replaced (ms and MPix/s).
// USAGE: prismlab_material_bench [--repeat N]

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>
#include <vector>

#include "ChainMaterial.h"

#include "Core/SIMD.h"
#include "Jobs/JobSystem.h"
#include "Material/CompileSystem.h"
#include "Material/Compiler.h"
#include "Material/HLSLBackend.h"
#include "Material/NodeCatalog.h"
#include "Material/ShaderService.h"
#include "Reflect/Registry.h"

namespace simd = core::simd;

namespace mat = material;

namespace
{
	constexpr u32 IMAGE_BENCH_SIZE = 256; // pixels per side
	constexpr u32 IMAGE_BENCH_VALUE_COUNT = 3; // values per pixel, like the node thumbnails
	constexpr double MILLISECONDS_PER_SECOND = 1e3;
	constexpr double PIXELS_PER_MEGAPIXEL = 1e6;

	// What InterpretImage did before the packet evaluator: one scalar Interpret per pixel, one ParallelFor item per row.
	void InterpretImageScalar(
		const mat::MaterialContext& context,
		const mat::IR& ir,
		u32 size,
		std::span<const u32> valueIds,
		std::vector<mat::Vec4>& colors
	)
	{
		const size_t perPixel = valueIds.size();
		colors.assign(static_cast<size_t>(size) * size * perPixel, mat::Vec4{});
		jobs::ParallelFor
		(
			context.m_Jobs,
			"material.interpret.scalar",
			size,
			1,
			[&](u32 begin, u32 end, u32)
			{
				std::vector<mat::Vec4> values;
				mat::MaterialSurface surface;

				for (u32 y = begin; y < end; ++y)
				{
					for (u32 x = 0; x < size; ++x)
					{
						mat::Interpret(ir, mat::ImagePixelInputs(x, y, size, size), {}, values, &surface);
						mat::Vec4* out = &colors[(static_cast<size_t>(y) * size + x) * perPixel];

						for (size_t k = 0; k < perPixel; ++k)
						{
							out[k] = values[valueIds[k]];
						}
					}
				}
			}
		);
	}

	// Best-of-`repeat` seconds of the scalar loop (isPacket false) or of InterpretImage (true).
	double TimeImage(
		const mat::MaterialContext& context,
		const mat::IR& ir,
		std::span<const u32> valueIds,
		bool isPacket,
		int repeat,
		std::vector<mat::Vec4>& colors
	)
	{
		double best = 1e9;

		for (int r = 0; r < repeat; ++r)
		{
			const double start = mat::bench::NowSeconds();

			if (isPacket)
			{
				mat::InterpretImage(context, ir, {}, IMAGE_BENCH_SIZE, IMAGE_BENCH_SIZE, valueIds, colors);
			}
			else
			{
				InterpretImageScalar(context, ir, IMAGE_BENCH_SIZE, valueIds, colors);
			}

			best = std::min(best, mat::bench::NowSeconds() - start);
		}

		return best;
	}

	// Times both paths on the optimised chain material at 0 workers (one thread) and `workers` workers;
	// false = the results differ.
	bool BenchInterpretImage(const mat::NodeCatalog& catalogue, u32 nodes, u32 workers, int repeat)
	{
		graph::Graph g = graph::CreateGraph({ .m_TypeRules = mat::MakeTypeRules(), .m_ShouldRecordHistory = false });
		mat::bench::BuildChain(g, catalogue, nodes);
		mat::IR ir;
		std::vector<mat::Diagnostic> diagnostics;
		const bool isLowered = mat::Lower(g, catalogue, {}, {}, ir, diagnostics);
		graph::DestroyGraph(g);

		if (!isLowered)
		{
			return false;
		}

		mat::Optimize(ir);
		const u32 valueIds[IMAGE_BENCH_VALUE_COUNT] = { 0, ir.Count() / 2, ir.Count() - 1 };
		jobs::JobSystem jobSystem({ .m_WorkerThreadCount = workers });
		const mat::MaterialContext context{ .m_Jobs = &jobSystem };
		std::vector<mat::Vec4> scalarColors;
		std::vector<mat::Vec4> packetColors;
		const double scalarSeconds = TimeImage(context, ir, valueIds, false, repeat, scalarColors);
		const double packetSeconds = TimeImage(context, ir, valueIds, true, repeat, packetColors);
		const double megapixels = static_cast<double>(IMAGE_BENCH_SIZE) * IMAGE_BENCH_SIZE / PIXELS_PER_MEGAPIXEL;
		const bool isSame = scalarColors.size() == packetColors.size() &&
			(!simd::IS_BITWISE_EXACT ||
			 std::memcmp(scalarColors.data(), packetColors.data(), scalarColors.size() * sizeof(mat::Vec4)) == 0);

		std::printf
		(
			"%-8u %-8u %-12.3f %-12.2f %-12.3f %-12.2f %-8.2f %s\n",
			ir.Count(),
			workers,
			scalarSeconds * MILLISECONDS_PER_SECOND,
			megapixels / scalarSeconds,
			packetSeconds * MILLISECONDS_PER_SECOND,
			megapixels / packetSeconds,
			scalarSeconds / packetSeconds,
			isSame ? "same" : "DIFFERENT"
		);

		return isSame;
	}

	bool BenchInterpretImages(const mat::NodeCatalog& catalogue, int repeat)
	{
		std::printf
		(
			"\nInterpretImage %ux%u, %u values per pixel (SIMD level %s); before = per-pixel scalar Interpret\n",
			IMAGE_BENCH_SIZE,
			IMAGE_BENCH_SIZE,
			IMAGE_BENCH_VALUE_COUNT,
			simd::LevelName(simd::ACTIVE_LEVEL)
		);

		std::printf
		(
			"%-8s %-8s %-12s %-14s %-12s %-14s %-8s %s\n",
			"instrs",
			"workers",
			"before ms",
			"before MPix/s",
			"after ms",
			"after MPix/s",
			"speedup",
			"result"
		);

		bool isAllSame = true;

		for (const u32 nodes : { 20u, 200u })
		{
			for (const u32 workers : { 0u, 4u })
			{
				isAllSame = BenchInterpretImage(catalogue, nodes, workers, repeat) && isAllSame;
			}
		}

		return isAllSame;
	}
} // namespace

int main(int argc, char** argv)
{
	int repeat = 20;

	for (int i = 1; i < argc; ++i)
	{
		if (std::strcmp(argv[i], "--repeat") != 0 || i + 1 >= argc)
		{
			std::printf("Usage: prismlab_material_bench [--repeat N]\n");

			return 1;
		}

		const char* const value = argv[++i];
		const char* const valueEnd = value + std::strlen(value);
		int parsedRepeat = 0;
		const auto [end, error] = std::from_chars(value, valueEnd, parsedRepeat);

		if (error != std::errc{} || end != valueEnd || parsedRepeat <= 0)
		{
			std::printf("Usage: prismlab_material_bench [--repeat N]\n");

			return 1;
		}

		repeat = parsedRepeat;
	}

	reflect::Registry registry = reflect::MakeRegistry();
	mat::RegisterNodeRecords(registry);
	mat::NodeCatalog catalogue;
	std::string errors;

	if (!mat::BuildNodeCatalog(registry, catalogue, &errors))
	{
		std::printf("%s", errors.c_str());

		return 1;
	}

	std::string hlsl200;
	std::printf
	(
		"%-8s %-10s %-10s %-10s %-10s %-8s %-8s\n",
		"nodes",
		"lower ms",
		"opt ms",
		"hlsl ms",
		"total ms",
		"instrs",
		"hlsl KB"
	);

	for (u32 nodes : { 20u, 200u, 2000u })
	{
		graph::Graph g = graph::CreateGraph({ .m_TypeRules = mat::MakeTypeRules(), .m_ShouldRecordHistory = false });

		mat::bench::BuildChain(g, catalogue, nodes);
		double lower = 1e9;
		double optimizeSeconds = 1e9;
		double emit = 1e9;
		u32 instructions = 0;
		size_t bytes = 0;

		for (int r = 0; r < repeat; ++r)
		{
			mat::IR ir;
			std::vector<mat::Diagnostic> diagnostics;
			double t0 = mat::bench::NowSeconds();

			if (!mat::Lower(g, catalogue, {}, {}, ir, diagnostics))
			{
				std::printf("lower failed: %s\n", diagnostics.empty() ? "?" : diagnostics[0].m_Message.c_str());

				return 1;
			}

			double t1 = mat::bench::NowSeconds();
			mat::Optimize(ir);
			double t2 = mat::bench::NowSeconds();
			const std::string text = mat::EmitHLSL(ir, { .m_DeclareTextures = true });
			double t3 = mat::bench::NowSeconds();
			lower = std::min(lower, t1 - t0);
			optimizeSeconds = std::min(optimizeSeconds, t2 - t1);
			emit = std::min(emit, t3 - t2);
			instructions = ir.Count();
			bytes = text.size();

			if (nodes == 200)
			{
				hlsl200 = text;
			}
		}

		std::printf
		(
			"%-8u %-10.3f %-10.3f %-10.3f %-10.3f %-8u %-8.1f\n",
			graph::NodeCount(g),
			lower * 1e3,
			optimizeSeconds * 1e3,
			emit * 1e3,
			(lower + optimizeSeconds + emit) * 1e3,
			instructions,
			static_cast<double>(bytes) / 1024.0
		);

		graph::DestroyGraph(g);
	}

	if (!BenchInterpretImages(catalogue, repeat))
	{
		std::printf("InterpretImage differs from the scalar loop\n");

		return 1;
	}

	if (mat::FindDxc().empty())
	{
		std::printf("DXC not found: no shader compile timing\n");

		return 0;
	}

	jobs::JobSystem compileJobs({ .m_WorkerThreadCount = 1, .m_BlockingThreadCount = 1 });
	mat::ShaderService* service = mat::ShaderServiceCreate({}, &compileJobs);
	// The default options compile in this process where dxcompiler loads: the label says which path was timed.
	const char* compilePath = mat::IsInProcess(*service) ? "in-process dxcompiler" : "process start included";

	for (mat::ShaderTarget target : { mat::ShaderTarget::DXIL, mat::ShaderTarget::SPIRV })
	{
		double best = 1e9;

		for (int r = 0; r < 3; ++r)
		{
			const double t0 = mat::bench::NowSeconds();
			mat::SubmitShader
			(
				*service,
				{ .m_Key = { .m_Material = static_cast<u64>(r + 1) },
				  .m_Hlsl = hlsl200 + "\n// run " + std::to_string(r) + "\n",
				  .m_Target = target }
			);

			mat::WaitIdle(*service);
			// taken before the result is looked at, which is not timed
			const double seconds = mat::bench::NowSeconds() - t0;
			mat::ShaderResult result;
			mat::QueryShader(*service, { .m_Material = static_cast<u64>(r + 1) }, target, &result);

			if (result.m_State != mat::ShaderState::READY)
			{
				std::printf
				(
					"dxc %s compile %d failed: %s\n",
					target == mat::ShaderTarget::DXIL ? "DXIL" : "SPIR-V",
					r + 1,
					result.m_Error.c_str()
				);

				mat::ShaderServiceDestroy(service);

				return 1;
			}

			best = std::min(best, seconds);
		}

		std::printf
		(
			"dxc %s, 200-node material: %.1f ms (best of 3, %s)\n",
			target == mat::ShaderTarget::DXIL ? "DXIL " : "SPIR-V",
			best * 1e3,
			compilePath
		);
	}

	mat::ShaderServiceDestroy(service);

	return 0;
}
