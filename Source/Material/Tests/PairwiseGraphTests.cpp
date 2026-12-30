// Source/Material/Tests/PairwiseGraphTests.cpp
// Every node output linked into every node input, once with the default values and once for each edge value in every input
// that stays unlinked. For each graph the compiler accepts:
//   the IR is valid before and after Optimize, and both give the same surface;
//   the packet evaluator gives the scalar evaluator's values;
//   the generated HLSL compiles with glslang (SPIR-V) and with DXC (SPIR-V and DXIL), where they are there.
// An ordinary run takes every PAIR_STRIDE-th pair. PRISMLAB_PAIRWISE_STRIDE=1 takes them all;
// PRISMLAB_PAIRWISE_FIRST=<pair number> starts at the pair a failure names.

#include <cstdio>
#include <set>
#include <string>
#include <vector>

#include "doctest/doctest.h"

#include "Graph/Graph.h"
#include "Material/Compiler.h"
#include "Material/DXCInProcess.h"
#include "Material/GlslangCompiler.h"
#include "Material/HLSLBackend.h"
#include "Material/InterpretPacket.h"
#include "Material/MaterialX.h"
#include "Material/ShaderService.h"
#include "Material/Tests/MaterialTestSupport.h"
#include "Test/RandomSource.h"
#include "Test/TestSkip.h"

namespace
{
	// a prime, so that the pairs taken spread over consumers and producers
	constexpr u32 PAIR_STRIDE = 47;
	constexpr u32 MAXIMUM_REPORTS = 40; // further failures are only counted
	constexpr f32 EDGE_VALUES[] = { 0.0f, 1.0f, -1.0f, 0.5f, 2.0f, -0.5f, 1.0e-30f, 1.0e6f, -1.0e6f, 3.0e38f };

	struct Totals
	{
		u32 m_PairCount = 0;
		u32 m_CheckedPairCount = 0;
		u32 m_GraphCount = 0;
		u32 m_GlslangCount = 0;
		u32 m_DXCCount = 0;
		u32 m_FailureCount = 0;
		std::set<std::string> m_CompiledShaders; // each text is compiled once
	};

	void Report(Totals& totals, const std::string& name, const std::string& detail)
	{
		if (totals.m_FailureCount++ < MAXIMUM_REPORTS)
		{
			FAIL_CHECK(name, ": ", detail);
		}
	}

	bool IsBuilding(const material::MaterialDescription& description)
	{
		graph::Graph graph = graph::CreateGraph({ .m_TypeRules = material::MakeTypeRules() });
		material::SocketDefaults defaults;
		const bool isBuilt =
			material::BuildGraph(description, material::test::TestCatalog(), graph, defaults) == graph::Error::NONE;
		graph::DestroyGraph(graph);

		return isBuilt;
	}

	material::MaterialInputs MakeInputs(u32 sample)
	{
		const f32 t = static_cast<f32>(sample) / static_cast<f32>(material::PACKET_WIDTH - 1);

		return
		{
			.m_Uv = { .x = t, .y = 1.0f - t * 0.7f },
			.m_Normal =
			{
				.x = 0.0f,
				.y = 0.6f,
				.z = 0.8f,
			},
			.m_Position =
			{
				.x = 3.0f * t - 1.5f,
				.y = t,
				.z = -2.0f * t,
			},
			.m_ViewDirection =
			{
				.x = 0.0f,
				.y = 0.0f,
				.z = 1.0f,
			},
		};
	}

	bool IsSameVector(const material::Vec4& first, const material::Vec4& second, f32 tolerance)
	{
		return material::test::IsSameNumber(first.x, second.x, tolerance) &&
			material::test::IsSameNumber(first.y, second.y, tolerance) &&
			material::test::IsSameNumber(first.z, second.z, tolerance);
	}

	std::string Numbers(f32 first, f32 second)
	{
		char text[64];
		std::snprintf(text, sizeof text, "%.9g and %.9g", static_cast<f64>(first), static_cast<f64>(second));

		return text;
	}

	void CheckEvaluators(Totals& totals, const std::string& name, const material::IR& ir, const material::IR& optimized)
	{
		material::PacketScratch scratch;
		material::ReservePacketScratch(scratch, ir);
		material::MaterialInputs packet[material::PACKET_WIDTH];

		for (u32 lane = 0; lane < material::PACKET_WIDTH; ++lane)
		{
			packet[lane] = MakeInputs(lane);
		}

		material::InterpretPacket(ir, packet, {}, scratch);
		std::vector<material::Vec4> values;
		std::vector<material::Vec4> optimizedValues;

		for (u32 lane = 0; lane < material::PACKET_WIDTH; ++lane)
		{
			material::MaterialSurface surface;
			material::MaterialSurface optimizedSurface;
			material::Interpret(ir, packet[lane], {}, values, &surface);
			material::Interpret(optimized, packet[lane], {}, optimizedValues, &optimizedSurface);
			const material::test::SurfaceNumbers plain = material::test::NumbersOf(surface);
			const material::test::SurfaceNumbers folded = material::test::NumbersOf(optimizedSurface);

			for (u32 number = 0; number < material::test::SURFACE_NUMBER_COUNT; ++number)
			{
				// no tolerance, as in the random graph test
				if (!material::test::IsSameNumber(plain[number], folded[number], 0.0f))
				{
					Report
					(
						totals,
						name,
						std::string("Optimize changes ") + material::test::SURFACE_NUMBER_NAMES[number] + ": " +
							Numbers(plain[number], folded[number])
					);
				}
			}

			for (u32 value = 0; value < static_cast<u32>(values.size()); ++value)
			{
				const material::Vec4 packed = material::PacketValueAt(scratch, value, lane);

				if (!IsSameVector(values[value], packed, material::test::PACKET_TOLERANCE))
				{
					Report
					(
						totals,
						name,
						"the packet evaluator differs at value " + std::to_string(value) + ", x " +
							Numbers(values[value].x, packed.x) + ", y " + Numbers(values[value].y, packed.y) + ", z " +
							Numbers(values[value].z, packed.z)
					);
				}
			}
		}
	}

	void CheckShaders(Totals& totals, const std::string& name, const material::IR& optimized, material::DXCLibrary* dxc)
	{
		material::ShaderRequest request;
		request.m_Hlsl = material::EmitHLSL(optimized, { .m_HasSwatchEntry = true, .m_DeclareTextures = true });

		if (!totals.m_CompiledShaders.insert(request.m_Hlsl).second)
		{
			return;
		}

		if (material::IsGlslangBuilt())
		{
			++totals.m_GlslangCount;
			const material::GlslangCompileOutput compiled = material::CompileGlslang(request);

			if (!compiled.m_IsOk)
			{
				Report(totals, name, "glslang: " + compiled.m_Message + request.m_Hlsl);
			}
		}

		if (dxc == nullptr)
		{
			return;
		}

		for (const material::ShaderTarget target : { material::ShaderTarget::SPIRV, material::ShaderTarget::DXIL })
		{
			request.m_Target = target;
			++totals.m_DXCCount;
			const material::DXCCompileOutput compiled = material::DXCCompileInProcess(*dxc, request);

			if (!compiled.m_IsOk)
			{
				Report(totals, name, "dxc: " + compiled.m_Message + request.m_Hlsl);
			}
		}
	}

	// `dxc` and `shouldCompile` decide which shader compilers see the graph's text.
	void CheckGraph
	(
		Totals& totals,
		const std::string& name,
		const material::MaterialDescription& description,
		bool shouldBake,
		bool shouldCompile,
		material::DXCLibrary* dxc
	)
	{
		graph::Graph graph = graph::CreateGraph({ .m_TypeRules = material::MakeTypeRules() });
		material::SocketDefaults defaults;
		material::IR ir;
		std::vector<material::Diagnostic> diagnostics;
		const bool isBuilt =
			material::BuildGraph(description, material::test::TestCatalog(), graph, defaults) == graph::Error::NONE;
		const bool isLowered = isBuilt &&
			material::Lower(graph, material::test::TestCatalog(), defaults, { .m_BakeDefaults = shouldBake }, ir, diagnostics);

		graph::DestroyGraph(graph);

		if (!isLowered)
		{
			if (isBuilt && material::CountErrorDiagnostics(diagnostics) == 0)
			{
				Report(totals, name, "refused without an error");
			}

			return;
		}

		++totals.m_GraphCount;
		std::string error;

		if (!material::ValidateIR(ir, &error))
		{
			Report(totals, name, "invalid IR: " + error);

			return;
		}

		material::IR optimized = ir;
		material::Optimize(optimized);

		if (!material::ValidateIR(optimized, &error))
		{
			Report(totals, name, "invalid optimized IR: " + error);

			return;
		}

		CheckEvaluators(totals, name, ir, optimized);

		if (shouldCompile && material::CheckFiniteConstants(optimized, diagnostics))
		{
			CheckShaders(totals, name, optimized, dxc);
		}
	}

	// Gives every unlinked input that takes a typed value this one.
	void SetValues(material::MaterialDescription& description, f32 value)
	{
		const material::NodeCatalog& catalogue = material::test::TestCatalog();
		description.m_Values.clear();

		for (u32 node = 0; node < static_cast<u32>(description.m_Nodes.size()); ++node)
		{
			const u32 type = description.m_Nodes[node].m_Type;

			for (u32 input = 0; input < catalogue.m_InputCount[type]; ++input)
			{
				bool isLinked = false;

				for (const material::DescriptionLink& link : description.m_Links)
				{
					isLinked = isLinked || (link.m_ToNode == node && link.m_ToInput == input);
				}

				if (isLinked ||
					catalogue.m_Sockets.m_DefaultType[catalogue.m_InputBegin[type] + input] != material::DefaultType::VALUE)
				{
					continue;
				}

				description.m_Values.push_back
				(
					{
						.m_Node = node,
						.m_Input = input,
						.m_Value = { value, value, value, value },
					}
				);

				if (!IsBuilding(description))
				{
					description.m_Values.pop_back();
				}
			}
		}
	}

	// producer.output -> consumer.input, then the consumer's first output into the first surface input that takes it.
	// False when the two sockets cannot be linked.
	bool MakePair(u32 producer, u32 output, u32 consumer, u32 input, material::MaterialDescription& description)
	{
		const material::NodeCatalog& catalogue = material::test::TestCatalog();
		const u32 outputType = material::FindNodeType(catalogue, "MaterialOutput");
		const u32 surfaceType = material::FindNodeType(catalogue, "OpenPbrSurface");
		description = {};
		description.m_Nodes.push_back({ .m_Type = producer });

		if (consumer != surfaceType)
		{
			description.m_Nodes.push_back({ .m_Type = consumer });
		}

		const u32 surface = static_cast<u32>(description.m_Nodes.size());
		description.m_Nodes.push_back({ .m_Type = surfaceType });
		description.m_Nodes.push_back({ .m_Type = outputType });
		const u32 target = consumer == surfaceType ? surface : 1u;
		description.m_Links.push_back
		(
			{
				.m_FromNode = surface,
				.m_FromOutput = 0,
				.m_ToNode = surface + 1,
				.m_ToInput = 0,
			}
		);

		description.m_Links.push_back
		(
			{
				.m_FromNode = 0,
				.m_FromOutput = output,
				.m_ToNode = target,
				.m_ToInput = input,
			}
		);

		if (!IsBuilding(description))
		{
			return false;
		}

		if (consumer == surfaceType)
		{
			return true;
		}

		for (u32 slot = 0; slot < catalogue.m_InputCount[surfaceType] && catalogue.m_OutputCount[consumer] > 0; ++slot)
		{
			description.m_Links.push_back
			(
				{
					.m_FromNode = 1,
					.m_FromOutput = 0,
					.m_ToNode = surface,
					.m_ToInput = slot,
				}
			);

			if (IsBuilding(description))
			{
				return true;
			}

			description.m_Links.pop_back();
		}

		return false;
	}

	void CheckPair
	(
		Totals& totals,
		const std::string& name,
		material::MaterialDescription& description,
		material::DXCLibrary* dxc
	)
	{
		CheckGraph(totals, name, description, false, true, dxc);

		for (const f32 value : EDGE_VALUES)
		{
			SetValues(description, value);
			const std::string valueName = name + " with " + std::to_string(value);
			CheckGraph(totals, valueName + " baked", description, true, true, dxc);
			// live parameters leave the shader text as it was
			CheckGraph(totals, valueName + " live", description, false, false, nullptr);
		}
	}
} // namespace

TEST_CASE("EveryOutputLinksIntoEveryInput")
{
	const material::NodeCatalog& catalogue = material::test::TestCatalog();
	const u32 outputType = material::FindNodeType(catalogue, "MaterialOutput");
	const u32 stride = std::max(1u, engine::test::EnvironmentNumber("PRISMLAB_PAIRWISE_STRIDE", PAIR_STRIDE));
	const u32 first = engine::test::EnvironmentNumber("PRISMLAB_PAIRWISE_FIRST", 0);
	std::string error;
	material::DXCLibrary* dxc = material::DXCLibraryLoad(material::FindDXC(), material::FindDxilFolder(), &error);

#ifdef PRISMLAB_REQUIRE_DXC
	REQUIRE_MESSAGE(dxc != nullptr, "DXC required (PRISMLAB_REQUIRE_DXC): ", error);
#endif

	Totals totals;
	material::MaterialDescription description;

	for (u32 consumer = 0; consumer < catalogue.Count(); ++consumer)
	{
		for (u32 input = 0; input < catalogue.m_InputCount[consumer] && consumer != outputType; ++input)
		{
			for (u32 producer = 0; producer < catalogue.Count(); ++producer)
			{
				for (u32 output = 0; output < catalogue.m_OutputCount[producer] && producer != outputType; ++output)
				{
					if (!MakePair(producer, output, consumer, input, description))
					{
						continue;
					}

					const u32 pair = totals.m_PairCount++;

					if (pair < first || (pair - first) % stride != 0)
					{
						continue;
					}

					++totals.m_CheckedPairCount;
					const std::string name = "pair " + std::to_string(pair) + " " + std::string(catalogue.m_Name[producer]) +
						"." +
						std::to_string(output) + " -> " + std::string(catalogue.m_Name[consumer]) + "." +
						std::to_string(input);

					CheckPair(totals, name, description, dxc);
				}
			}
		}
	}

	material::DXCLibraryUnload(dxc);
	MESSAGE
	(
		totals.m_CheckedPairCount,
		" of ",
		totals.m_PairCount,
		" pairs, ",
		totals.m_GraphCount,
		" graphs, ",
		totals.m_GlslangCount,
		" glslang compiles, ",
		totals.m_DXCCount,
		" DXC compiles, ",
		totals.m_FailureCount,
		" failures"
	);

	CHECK(totals.m_GraphCount > 0);
	CHECK(totals.m_FailureCount == 0);

	if (dxc == nullptr && !material::IsGlslangBuilt() && totals.m_FailureCount == 0)
	{
		std::printf("  skipped: the shaders were not compiled, neither DXC nor glslang is here\n");
		engine::test::MarkTestSkipped();
	}
}
