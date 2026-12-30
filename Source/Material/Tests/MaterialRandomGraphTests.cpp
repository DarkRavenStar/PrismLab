// Source/Material/Tests/MaterialRandomGraphTests.cpp
// Random material graphs, each evaluated in several ways that must agree.
//
// Compared:
//   - The IR as lowered and after Optimize.
//   - Live parameters and baked values.
//   - The packet evaluator against the scalar one.
//   - The graph rebuilt from its description.
//   - The graph read back from its own .mtlx file when the exporter reported no loss.
//
// The HLSL of some of them has to compile.
//
// Seeds:
//   - They are fixed; PRISMLAB_RANDOM_MATERIAL_SEEDS=<count> runs more of them.
//   - PRISMLAB_RANDOM_MATERIAL_FIRST_SEED=<seed> starts elsewhere.

#include <algorithm>
#include <cmath>
#include <iterator>
#include <string>
#include <vector>

#include "doctest/doctest.h"

#include "Material/Compiler.h"
#include "Material/GlslangCompiler.h"
#include "Material/HLSLBackend.h"
#include "Material/InterpretPacket.h"
#include "Material/MaterialX.h"
#include "Material/NodeCatalog.h"
#include "Material/ShaderService.h"
#include "Material/Tests/MaterialTestSupport.h"
#include "Material/Tests/RandomMaterial.h"
#include "Test/RandomSource.h"

namespace
{
	constexpr u32 DEFAULT_SEED_COUNT = 16; // about 4 s in a Debug build
	constexpr u32 PIXEL_COUNT = 8;
	constexpr u32 SHADER_SEED_STEP = 8; // compiling a shader is slow: only every eighth graph
	constexpr f32 ROUND_TRIP_TOLERANCE = 1e-4f; // relative above 1, absolute below

	const material::NodeCatalog& RandomGraphCatalog()
	{
		return material::test::TestCatalog();
	}

	std::vector<material::MaterialInputs> MakePixels(engine::test::RandomSource& random)
	{
		std::vector<material::MaterialInputs> pixels(PIXEL_COUNT);

		for (material::MaterialInputs& pixel : pixels)
		{
			const f32 angle = random.Unit() * 6.0f;
			const f32 height = random.Unit() * 2.0f - 1.0f;
			const f32 radius = std::sqrt(1.0f - height * height);
			pixel.m_Uv = { .x = random.Unit() * 3.0f - 1.0f, .y = random.Unit() * 3.0f - 1.0f };
			pixel.m_Normal =
			{
				.x = radius * std::cos(angle),
				.y = radius * std::sin(angle),
				.z = height,
			};

			pixel.m_Position =
			{
				.x = random.Unit(),
				.y = random.Unit(),
				.z = random.Unit(),
			};

			pixel.m_ViewDirection =
			{
				.x = 0.0f,
				.y = 0.6f,
				.z = 0.8f,
			};
		}

		return pixels;
	}

	// False when the graph does not lower; `ir` is valid otherwise.
	bool LowerDescription(const material::MaterialDescription& description, bool shouldBake, material::IR& ir)
	{
		graph::Graph graph = graph::CreateGraph({ .m_TypeRules = material::MakeTypeRules() });
		material::SocketDefaults defaults;
		const graph::Error buildError = material::BuildGraph(description, RandomGraphCatalog(), graph, defaults);
		REQUIRE(buildError == graph::Error::NONE);

		const material::MaterialDescription described = material::DescribeGraph(graph, RandomGraphCatalog(), defaults);
		std::string difference;
		const bool isSameGraph = material::AreEquivalent(description, described, RandomGraphCatalog(), 0.0f, &difference);
		CHECK_MESSAGE(isSameGraph, "BuildGraph and DescribeGraph: ", difference);

		std::vector<material::Diagnostic> diagnostics;
		const bool isLowered =
			material::Lower(graph, RandomGraphCatalog(), defaults, { .m_BakeDefaults = shouldBake }, ir, diagnostics);

		graph::DestroyGraph(graph);

		// the one refusal these graphs can get: a link into an input that is read at compile time (a texture slot)
		for (const material::Diagnostic& diagnostic : diagnostics)
		{
			const bool isExpected = diagnostic.m_Code == material::DiagnosticCode::NOT_CONSTANT ||
				diagnostic.m_Code == material::DiagnosticCode::TEXTURE_SLOT_CLAMPED;
			CHECK_MESSAGE(isExpected, diagnostic.m_Message);
		}

		if (isLowered)
		{
			std::string error;
			CHECK_MESSAGE(material::ValidateIR(ir, &error), error);
		}

		return isLowered;
	}

	material::test::SurfaceNumbers SurfaceNumbersOf(const material::IR& ir, const material::MaterialInputs& pixel)
	{
		std::vector<material::Vec4> values;
		material::MaterialSurface surface;
		material::Interpret(ir, pixel, {}, values, &surface);

		return material::test::NumbersOf(surface);
	}

	void CheckSameSurface
	(
		const material::IR& first,
		const material::IR& second,
		const std::vector<material::MaterialInputs>& pixels,
		f32 tolerance,
		const char* what
	)
	{
		for (const material::MaterialInputs& pixel : pixels)
		{
			const material::test::SurfaceNumbers firstNumbers = SurfaceNumbersOf(first, pixel);
			const material::test::SurfaceNumbers secondNumbers = SurfaceNumbersOf(second, pixel);

			for (std::size_t number = 0; number < firstNumbers.size(); ++number)
			{
				const bool isSame = material::test::IsSameNumber(firstNumbers[number], secondNumbers[number], tolerance);
				CHECK_MESSAGE
				(
					isSame,
					what,
					", ",
					material::test::SURFACE_NUMBER_NAMES[number],
					": ",
					firstNumbers[number],
					" and ",
					secondNumbers[number]
				);

				if (!isSame)
				{
					return; // one line per graph is enough
				}
			}
		}
	}

	void CheckPackets(const material::IR& ir, const std::vector<material::MaterialInputs>& pixels)
	{
		material::PacketScratch scratch;
		material::ReservePacketScratch(scratch, ir);

		for (u32 first = 0; first + material::PACKET_WIDTH <= pixels.size(); first += material::PACKET_WIDTH)
		{
			material::InterpretPacket(ir, &pixels[first], {}, scratch);

			for (u32 lane = 0; lane < material::PACKET_WIDTH; ++lane)
			{
				std::vector<material::Vec4> values;
				material::MaterialSurface surface;
				material::Interpret(ir, pixels[first + lane], {}, values, &surface);

				for (u32 value = 0; value < ir.Count(); ++value)
				{
					const material::Vec4 packet = material::PacketValueAt(scratch, value, lane);
					const material::Vec4 scalar = values[value];
					const bool isSame = material::test::IsSameNumber(packet.x, scalar.x, material::test::PACKET_TOLERANCE) &&
						material::test::IsSameNumber(packet.y, scalar.y, material::test::PACKET_TOLERANCE) &&
						material::test::IsSameNumber(packet.z, scalar.z, material::test::PACKET_TOLERANCE);

					CHECK_MESSAGE
					(
						isSame,
						"packet lane ",
						lane,
						", value ",
						value,
						": ",
						packet.x,
						" ",
						packet.y,
						" ",
						packet.z,
						" and ",
						scalar.x,
						" ",
						scalar.y,
						" ",
						scalar.z
					);

					if (!isSame)
					{
						return;
					}
				}
			}
		}
	}

	// The HLSL of a graph whose constants are finite compiles. False when it was not tried.
	bool CheckShaderText(material::IR& ir)
	{
		std::vector<material::Diagnostic> diagnostics;
		const bool isFinite = material::CheckFiniteConstants(ir, diagnostics);

		if (!isFinite || !material::IsGlslangBuilt())
		{
			return false;
		}

		material::ShaderRequest request;
		request.m_Hlsl = material::EmitHLSL(ir, { .m_DeclareTextures = true });
		const material::GlslangCompileOutput output = material::CompileGlslang(request);
		CHECK_MESSAGE(output.m_IsOk, output.m_Message, "\n", request.m_Hlsl);

		return true;
	}

	// True when the file held the whole graph, so the comparison was made.
	bool CheckMaterialXRoundTrip
	(
		const material::MaterialDescription& description,
		const material::IR& ir,
		const std::vector<material::MaterialInputs>& pixels
	)
	{
		std::string text;
		material::Report exportReport;
		REQUIRE(material::ExportMaterialX(description, RandomGraphCatalog(), text, exportReport));

		material::MaterialDescription back;
		material::Report importReport;
		REQUIRE_MESSAGE(material::ImportMaterialX(text, RandomGraphCatalog(), {}, back, importReport), text);

		const bool isExportComplete = exportReport.Count(material::Severity::WARNING) == 0;

		if (!isExportComplete)
		{
			return false;
		}

		std::string messages;

		for (const material::Message& message : importReport.m_Messages)
		{
			messages += message.m_Severity == material::Severity::INFO ? "" : message.m_Text + "\n";
		}

		CHECK_MESSAGE(messages.empty(), "import of our own file: ", messages);

		material::IR backIR;
		const bool isLowered = LowerDescription(back, true, backIR);
		CHECK(isLowered);

		if (isLowered)
		{
			CheckSameSurface(ir, backIR, pixels, ROUND_TRIP_TOLERANCE, "read back from .mtlx");
		}

		return true;
	}
} // namespace

TEST_CASE("RandomMaterialsEvaluateTheSameInEveryWay")
{
	const u32 seedCount = engine::test::EnvironmentNumber("PRISMLAB_RANDOM_MATERIAL_SEEDS", DEFAULT_SEED_COUNT);
	const u32 firstSeed = engine::test::EnvironmentNumber("PRISMLAB_RANDOM_MATERIAL_FIRST_SEED", 1);
	u32 loweredCount = 0;
	u32 roundTripCount = 0;
	u32 shaderCount = 0;

	for (u32 seed = firstSeed; seed < firstSeed + seedCount; ++seed)
	{
		CAPTURE(seed);
		engine::test::RandomSource random = engine::test::MakeRandomSource(seed);
		const material::MaterialDescription description = material::test::MakeRandomDescription(RandomGraphCatalog(), random);
		const std::vector<material::MaterialInputs> pixels = MakePixels(random);

		material::IR live;
		material::IR baked;
		const bool isLiveLowered = LowerDescription(description, false, live);
		const bool isBakedLowered = LowerDescription(description, true, baked);
		CHECK(isLiveLowered == isBakedLowered);

		if (!isLiveLowered || !isBakedLowered)
		{
			continue;
		}

		++loweredCount;
		CheckSameSurface(live, baked, pixels, 0.0f, "live parameters and baked values");
		CheckPackets(live, pixels);

		material::IR optimizedLive = live;
		material::IR optimizedBaked = baked;
		material::Optimize(optimizedLive);
		material::Optimize(optimizedBaked);
		std::string error;
		CHECK_MESSAGE(material::ValidateIR(optimizedLive, &error), error);
		CHECK_MESSAGE(material::ValidateIR(optimizedBaked, &error), error);
		CheckSameSurface(live, optimizedLive, pixels, 0.0f, "optimized with live parameters");
		CheckSameSurface(baked, optimizedBaked, pixels, 0.0f, "optimized with baked values");
		CheckPackets(optimizedBaked, pixels);

		if (seed % SHADER_SEED_STEP == 0)
		{
			const bool isLiveTried = CheckShaderText(optimizedLive);
			const bool isBakedTried = CheckShaderText(optimizedBaked);
			shaderCount += isLiveTried || isBakedTried ? 1u : 0u;
		}

		roundTripCount += CheckMaterialXRoundTrip(description, baked, pixels) ? 1u : 0u;
	}

	MESSAGE
	(
		loweredCount,
		" of ",
		seedCount,
		" graphs compiled, ",
		roundTripCount,
		" compared after a .mtlx round trip, ",
		shaderCount,
		" as shaders"
	);

	CHECK(loweredCount > seedCount / 2);
	CHECK(roundTripCount > 0);
}
