// Source/Material/Bench/DXCBench.cpp
// Where the time of a shader compile goes: the dxc child process against dxcompiler loaded into this process.
//
// What is compiled:
//   - The 200-node material, DXIL and SPIR-V, cold and warm.
//   - With 1, 2 and 4 compiles at the same time (blocking threads of the job system).
//
// Results: Docs/Benchmarks/Material.md.
//
// USAGE: PrismLabMaterialDXCBench [--repeat N] [--batch K]
// N repeats of the warm batch, best taken; K compiles per batch.
//
// Method:
//   - Every compile gets a distinct text (a trailing comment) so no cache can answer it.
//   - Cold = the first compile after the service is created.
//   - In process, cold includes loading dxcompiler.dll and creating the first compiler instance.
//   - The operating system's file cache is not dropped, so a cold child process is cold for the process, not for the disk.
//   - Warm = batches after that.

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <numeric>
#include <string>
#include <system_error>
#include <vector>

#include "ChainMaterial.h"

#include "Jobs/JobSystem.h"
#include "Material/Compiler.h"
#include "Material/DXCInProcess.h"
#include "Material/HLSLBackend.h"
#include "Material/NodeCatalog.h"
#include "Material/ShaderService.h"
#include "Reflect/Registry.h"

namespace mat = material;

namespace
{
	constexpr u32 NODE_COUNT = 200;
	constexpr u32 WORKER_COUNTS[] = { 1, 2, 4 };
	constexpr u32 STARTUP_SAMPLES = 15;
	constexpr double MILLISECONDS = 1e3;

	double Median(std::vector<double> values)
	{
		std::sort(values.begin(), values.end());

		return values.empty() ? 0.0 : values[values.size() / 2];
	}

	struct BatchTiming
	{
		double m_WallMilliseconds = 0.0; // submit of the first to the end of the last
		double m_MeanCompileMilliseconds = 0.0; // mean of ShaderResult::m_CompileMilliseconds
		bool m_IsOk = false;
	};

	// Compiles `count` distinct texts at the same time (as many as the service's blocking threads allow).
	BatchTiming CompileBatch
	(
		mat::ShaderService& service,
		const std::string& hlsl,
		mat::ShaderTarget target,
		u32 count,
		u32 seed
	)
	{
		const double start = mat::bench::NowSeconds();

		for (u32 i = 0; i < count; ++i)
		{
			mat::SubmitShader
			(
				service,
				{
					.m_Key = { .m_Material = seed + i },
					.m_Hlsl = hlsl + "\n// batch " + std::to_string(seed + i) + "\n",
					.m_Target = target,
				}
			);
		}

		mat::WaitIdle(service);
		BatchTiming timing;
		timing.m_WallMilliseconds = (mat::bench::NowSeconds() - start) * MILLISECONDS;
		timing.m_IsOk = true;
		double sum = 0.0;

		for (u32 i = 0; i < count; ++i)
		{
			mat::ShaderResult result;
			mat::QueryShader(service, { .m_Material = seed + i }, target, &result);
			timing.m_IsOk = timing.m_IsOk && result.m_State == mat::ShaderState::READY;
			sum += static_cast<double>(result.m_CompileMilliseconds);
		}

		timing.m_MeanCompileMilliseconds = sum / count;

		if (!timing.m_IsOk)
		{
			mat::ShaderResult failed;
			mat::QueryShader(service, { .m_Material = seed }, target, &failed);
			std::printf("compile failed: %s\n", failed.m_Error.c_str());
		}

		return timing;
	}

	// Reads a whole decimal number above zero (a zero batch would divide by zero below); false for anything else.
	bool ParsePositiveCount(const char* text, u32& count)
	{
		const char* const textEnd = text + std::strlen(text);
		u32 parsed = 0;
		const auto [end, error] = std::from_chars(text, textEnd, parsed);

		if (error != std::errc{} || end != textEnd || parsed == 0)
		{
			return false;
		}

		count = parsed;

		return true;
	}
} // namespace

int main(int argc, char** argv)
{
	bool anyFailed = false;
	u32 repeat = 5;
	u32 batch = 16;

	// every option takes one value, so each pass reads a flag and its value
	for (int i = 1; i < argc; i += 2)
	{
		u32* option = nullptr;

		if (std::strcmp(argv[i], "--repeat") == 0)
		{
			option = &repeat;
		}

		if (std::strcmp(argv[i], "--batch") == 0)
		{
			option = &batch;
		}

		// an unknown flag, a flag with no value and a value that is not a positive number are all a usage error
		if (option == nullptr || i + 1 >= argc || !ParsePositiveCount(argv[i + 1], *option))
		{
			std::printf("Usage: PrismLabMaterialDXCBench [--repeat N] [--batch K]\n");

			return 1;
		}
	}

	const std::string dxc = mat::FindDXC();

	if (dxc.empty())
	{
		std::printf("DXC not found: nothing to measure\n");

		return 0;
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

	graph::Graph g = graph::CreateGraph({ .m_TypeRules = mat::MakeTypeRules(), .m_ShouldRecordHistory = false });

	mat::bench::BuildChain(g, catalogue, NODE_COUNT);
	mat::IR ir;
	std::vector<mat::Diagnostic> diagnostics;

	if (!mat::Lower(g, catalogue, {}, {}, ir, diagnostics))
	{
		std::printf("lower failed\n");

		return 1;
	}

	mat::Optimize(ir);
	mat::HLSLOptions options;
	// self-contained text: the renderer's own declarations are not here
	options.m_DeclareTextures = true;
	const std::string hlsl = mat::EmitHLSL(ir, options);
	graph::DestroyGraph(g);
	std::printf
	(
		"material: %u nodes, %u instructions, %.1f KB of HLSL\n",
		NODE_COUNT,
		ir.Count(),
		static_cast<double>(hlsl.size()) / 1024.0
	);

	std::printf("dxc: %s\n", dxc.c_str());
	std::printf("in-process DXC built: %s\n\n", mat::IsDXCLibraryBuilt() ? "yes" : "no");

	// Process start-up alone: `dxc -?` loads dxcompiler.dll, prints the help and exits.
	std::vector<double> startups;
	const double firstStartup = mat::MeasureDXCStartup(dxc);

	for (u32 i = 0; i < STARTUP_SAMPLES; ++i)
	{
		startups.push_back(mat::MeasureDXCStartup(dxc));
	}

	std::printf
	(
		"dxc process start-up (dxc -?): first %.1f ms, warm median %.1f ms, min %.1f ms (%u runs)\n\n",
		firstStartup,
		Median(startups),
		*std::min_element(startups.begin(), startups.end()),
		STARTUP_SAMPLES
	);

	std::printf
	(
		"%-10s %-7s %-7s %9s %12s %12s %12s %10s\n",
		"mode",
		"target",
		"workers",
		"cold ms",
		"warm 1st ms",
		"warm wall ms",
		"ms/compile",
		"mean call"
	);

	for (const bool isInProcess : { false, true })
	{
		if (isInProcess && !mat::IsDXCLibraryBuilt())
		{
			continue;
		}

		for (const mat::ShaderTarget target : { mat::ShaderTarget::DXIL, mat::ShaderTarget::SPIRV })
		{
			for (const u32 workers : WORKER_COUNTS)
			{
				jobs::JobSystem jobSystem
				(
					{
						.m_WorkerThreadCount = 1,
						.m_BlockingThreadCount = workers,
					}
				);

				const double createStart = mat::bench::NowSeconds();
				mat::ShaderService* service = mat::ShaderServiceCreate({ .m_UseInProcessCompiler = isInProcess }, &jobSystem);

				std::string reason;

				if (isInProcess && !mat::IsInProcess(*service, &reason))
				{
					std::printf("in-process DXC not loaded: %s\n", reason.c_str());
					mat::ShaderServiceDestroy(service);
					break;
				}

				// Cold: the first compile of this service (the library load of the in-process path counts).
				const BatchTiming cold = CompileBatch(*service, hlsl, target, 1, 1000);
				const double coldMilliseconds = (mat::bench::NowSeconds() - createStart) * MILLISECONDS;
				// Warm: the first batch separately (second compile on every instance), then the best of the rest.
				u32 seed = 2000;
				const BatchTiming first = CompileBatch(*service, hlsl, target, batch, seed);
				seed += batch;
				BatchTiming best = first;
				anyFailed = anyFailed || !cold.m_IsOk || !first.m_IsOk;

				for (u32 r = 0; r < repeat; ++r)
				{
					const BatchTiming timing = CompileBatch(*service, hlsl, target, batch, seed);
					anyFailed = anyFailed || !timing.m_IsOk;
					seed += batch;

					if (timing.m_WallMilliseconds < best.m_WallMilliseconds)
					{
						best = timing;
					}
				}

				std::printf
				(
					"%-10s %-7s %-7u %9.1f %12.1f %12.1f %12.2f %10.1f%s\n",
					isInProcess ? "in-process" : "process",
					target == mat::ShaderTarget::DXIL ? "DXIL" : "SPIR-V",
					workers,
					coldMilliseconds,
					first.m_WallMilliseconds,
					best.m_WallMilliseconds,
					best.m_WallMilliseconds / batch,
					best.m_MeanCompileMilliseconds,
					cold.m_IsOk && first.m_IsOk && best.m_IsOk ? "" : "  FAILED"
				);

				if (isInProcess)
				{
					std::printf("           (compiler instances created: %u)\n", mat::InProcessInstanceCount(*service));
				}

				mat::ShaderServiceDestroy(service);
			}
		}
	}

	std::printf
	(
		"\ncold = service creation to the end of its first compile; warm 1st = first batch of %u; warm wall = best of "
		"%u batches of %u; mean call = mean time inside the compile call.\n",
		batch,
		repeat,
		batch
	);

	return anyFailed ? 1 : 0;
}
