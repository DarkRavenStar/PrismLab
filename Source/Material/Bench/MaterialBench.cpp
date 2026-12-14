// Source/Material/Bench/MaterialBench.cpp
// Compile-time benchmark of the material compiler: lower + optimise + HLSL for chains of 20, 200 and 2000 nodes,
// then one DXC compile (DXIL and SPIR-V) of the 200-node material when DXC is found. Results: Source/Material/README.md.
// USAGE: prismlab_material_bench [--repeat N]
#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "ChainMaterial.h"

#include "Jobs/JobSystem.h"
#include "Material/Compiler.h"
#include "Material/HLSLBackend.h"
#include "Material/NodeCatalog.h"
#include "Material/ShaderService.h"
#include "Reflect/Registry.h"

using namespace material;
using namespace material::bench;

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
	RegisterNodeRecords(registry);
	NodeCatalog catalogue;
	std::string errors;

	if (!BuildNodeCatalog(registry, catalogue, &errors))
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
		graph::Graph g =
			graph::CreateGraph({ .m_TypeRules = MakeTypeRules(), .m_ShouldRecordHistory = false });

		BuildChain(g, catalogue, nodes);
		double lower = 1e9;
		double optimizeSeconds = 1e9;
		double emit = 1e9;
		u32 instructions = 0;
		size_t bytes = 0;

		for (int r = 0; r < repeat; ++r)
		{
			IR ir;
			std::vector<Diagnostic> diagnostics;
			double t0 = NowSeconds();

			if (!Lower(g, catalogue, {}, {}, ir, diagnostics))
			{
				std::printf
				(
					"lower failed: %s\n",
					diagnostics.empty() ? "?" : diagnostics[0].m_Message.c_str()
				);

				return 1;
			}

			double t1 = NowSeconds();
			Optimize(ir);
			double t2 = NowSeconds();
			const std::string text = EmitHLSL(ir, { .m_DeclareTextures = true });
			double t3 = NowSeconds();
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

	if (FindDxc().empty())
	{
		std::printf("DXC not found: no shader compile timing\n");

		return 0;
	}

	jobs::JobSystem compileJobs({ .m_WorkerThreadCount = 1, .m_BlockingThreadCount = 1 });
	ShaderService* service = ShaderServiceCreate({}, &compileJobs);
	// The default options compile in this process where dxcompiler loads: the label says which path was timed.
	const char* compilePath =
		IsInProcess(*service) ? "in-process dxcompiler" : "process start included";

	for (ShaderTarget target : { ShaderTarget::DXIL, ShaderTarget::SPIRV })
	{
		double best = 1e9;

		for (int r = 0; r < 3; ++r)
		{
			const double t0 = NowSeconds();
			SubmitShader
			(
				*service,
				{ .m_Key = { .m_Material = static_cast<u64>(r + 1) },
				  .m_Hlsl = hlsl200 + "\n// run " + std::to_string(r) + "\n",
				  .m_Target = target }
			);

			WaitIdle(*service);
			// taken before the result is looked at, which is not timed
			const double seconds = NowSeconds() - t0;
			ShaderResult result;
			QueryShader(*service, { .m_Material = static_cast<u64>(r + 1) }, target, &result);

			if (result.m_State != ShaderState::READY)
			{
				std::printf
				(
					"dxc %s compile %d failed: %s\n",
					target == ShaderTarget::DXIL ? "DXIL" : "SPIR-V",
					r + 1,
					result.m_Error.c_str()
				);

				ShaderServiceDestroy(service);

				return 1;
			}

			best = std::min(best, seconds);
		}

		std::printf
		(
			"dxc %s, 200-node material: %.1f ms (best of 3, %s)\n",
			target == ShaderTarget::DXIL ? "DXIL " : "SPIR-V",
			best * 1e3,
			compilePath
		);
	}

	ShaderServiceDestroy(service);

	return 0;
}
