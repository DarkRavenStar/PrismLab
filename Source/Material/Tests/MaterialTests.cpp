// Source/Material/Tests/MaterialTests.cpp
// Material compiler tests.
//
// What they cover:
//   - Catalogue from the .meta records, lowering, optimiser, interpreter against hand-computed values, malformed graphs.
//   - Golden IR / HLSL dumps in Tests/Golden. Set MATERIAL_UPDATE_GOLDEN=1 to rewrite them and review the diff.
//   - DXC compiles through the shader service.
//     Without DXC: a failure when PRISMLAB_REQUIRE_DXC is defined, else a skip.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "doctest/doctest.h"

#include "Compression/Compress.h"
#include "Core/Arena.h"
#include "Core/SIMD.h"
#include "Core/TrackingAllocator.h"
#include "Material/CompileSystem.h"
#include "Material/Compiler.h"
#include "Material/DXCInProcess.h"
#include "Material/GlslangCompiler.h"
#include "Material/HLSLBackend.h"
#include "Material/MaterialX.h"
#include "Material/NodeCatalog.h"
#include "Material/ShaderCache.h"
#include "Material/ShaderService.h"
#include "Reflect/Registry.h"
#include "Test/TestSkip.h"

#ifdef _WIN32
#ifndef NOGDI
#define NOGDI // wingdi.h defines ERROR, a name of DiagnosticSeverity
#endif
#include <windows.h>
#endif

namespace fs = std::filesystem;

TEST_CASE("DiagnosticNamesAreCorrectAndInvalidCodesAreSafe")
{
	CHECK
	(
		std::strcmp
		(
			material::DiagnosticCodeName(material::DiagnosticCode::REQUIRED_INPUT_UNLINKED),
			"REQUIRED_INPUT_UNLINKED"
		) == 0
	);

	CHECK(std::strcmp(material::DiagnosticCodeName(static_cast<material::DiagnosticCode>(255)), "UNKNOWN_DIAGNOSTIC") == 0);
}

namespace
{
	constexpr f32 EPSILON = 1e-6f;
	u32 g_PackagedReadCount = 0;
	std::vector<u8> g_PackagedShader;

	bool ReadTestPackagedShader(const char* name, std::vector<u8>& data)
	{
		MARK_UNUSED(name);
		++g_PackagedReadCount;
		data = g_PackagedShader;

		return true;
	}

	// For a test that found no DXC: fails the run where DXC is required, else records the skip. The caller returns.
	void SkipWithoutDXC()
	{
#ifdef PRISMLAB_REQUIRE_DXC
		FAIL("DXC required (PRISMLAB_REQUIRE_DXC) but not found");
#else
		std::printf("  skipped: DXC not found (PRISMLAB_DXC, VULKAN_SDK, PATH)\n");
		engine::test::MarkTestSkipped();
#endif
	}

	// The dxc of the newest installed Windows SDK, or an empty text. The dxc of an old one does not know HLSL 2021.
	std::string FindWindowsSDKCompiler()
	{
		const fs::path signerFolder = material::FindDxilFolder(); // <SDK>/Redist/D3D/x64

		if (signerFolder.empty())
		{
			return {};
		}

		const fs::path versions = signerFolder.parent_path().parent_path().parent_path() / "bin";
		std::error_code ec;
		fs::path newest;

		for (const fs::directory_entry& version : fs::directory_iterator(versions, ec))
		{
			const fs::path compiler = version.path() / "x64" / "dxc.exe";
			const bool isNewer = compiler > newest; // the folders are named 10.0.22621.0: the build has five digits

			if (isNewer && fs::is_regular_file(compiler, ec))
			{
				newest = compiler;
			}
		}

		return newest.generic_string();
	}

	const material::NodeCatalog& TestCatalog()
	{
		static material::NodeCatalog catalogue = []
		{
			reflect::Registry registry = reflect::MakeRegistry();
			material::RegisterNodeRecords(registry);
			material::NodeCatalog c;
			std::string errors;

			if (!material::BuildNodeCatalog(registry, c, &errors))
			{
				std::printf("catalogue errors:\n%s", errors.c_str());
			}

			return c;
		}();

		return catalogue;
	}

	struct Fixture
	{
		graph::Graph m_Graph = graph::CreateGraph({ .m_TypeRules = material::MakeTypeRules() });
		material::SocketDefaults m_Defaults;
		bool m_AllSucceeded = true;

		~Fixture()
		{
			graph::DestroyGraph(m_Graph);
		}

		graph::NodeHandle AddNode(const char* typeName)
		{
			graph::NodeHandle n;
			m_AllSucceeded &=
				material::AddMaterialNode(m_Graph, TestCatalog(), material::FindNodeType(TestCatalog(), typeName), &n) ==
				graph::Error::NONE;

			return n;
		}

		void Link(graph::NodeHandle from, u32 outputSlot, graph::NodeHandle to, u32 inputSlot)
		{
			m_AllSucceeded &= graph::AddLink
			(
				m_Graph,
				graph::FindSocket(m_Graph, from, graph::Direction::OUTPUT, outputSlot),
				graph::FindSocket(m_Graph, to, graph::Direction::INPUT, inputSlot),
				nullptr
			) == graph::Error::NONE;
		}

		void SetInputDefault(graph::NodeHandle node, u32 inputSlot, f32 x, f32 y = 0.0f, f32 z = 0.0f)
		{
			material::SetDefault
			(
				m_Defaults,
				graph::FindSocket(m_Graph, node, graph::Direction::INPUT, inputSlot),
				{
					.x = x,
					.y = y,
					.z = z,
					.w = 0.0f,
				}
			);
		}
	};

	// A Value, `adds` Add nodes in one chain, `values` unlinked Value nodes, the surface and the output.
	graph::NodeHandle BuildAddChain(Fixture& f, u32 adds, u32 values)
	{
		graph::NodeHandle value = f.AddNode("Value");

		for (u32 i = 0; i < adds; ++i)
		{
			const graph::NodeHandle add = f.AddNode("Add");
			f.Link(value, 0, add, 0);
			f.Link(value, 0, add, 1);
			value = add;
		}

		for (u32 i = 0; i < values; ++i)
		{
			f.AddNode("Value");
		}

		const graph::NodeHandle surface = f.AddNode("OpenPbrSurface");
		f.Link(value, 0, surface, 2);
		const graph::NodeHandle output = f.AddNode("MaterialOutput");
		f.Link(surface, 0, output, 0);

		return output;
	}

	// The instructions such a graph has without any Add node; each Add node is one more.
	u32 InstructionsWithoutAdds()
	{
		Fixture f;
		BuildAddChain(f, 0, 0);
		material::IR ir;
		std::vector<material::Diagnostic> diagnostics;
		REQUIRE(material::Lower(f.m_Graph, TestCatalog(), f.m_Defaults, {}, ir, diagnostics));

		return ir.Count();
	}

	// A Value, `sines` Sine nodes in one chain, the surface and the output: the shape that takes the most stack to compile.
	void BuildSineChain(Fixture& f, u32 sines)
	{
		graph::NodeHandle value = f.AddNode("Value");

		for (u32 i = 0; i < sines; ++i)
		{
			const graph::NodeHandle sine = f.AddNode("Sine");
			f.Link(value, 0, sine, 0);
			value = sine;
		}

		const graph::NodeHandle surface = f.AddNode("OpenPbrSurface");
		f.Link(value, 0, surface, 2);
		f.Link(surface, 0, f.AddNode("MaterialOutput"), 0);
	}

	bool IsNearlyEqual(f32 a, f32 b)
	{
		return std::fabs(a - b) <= EPSILON;
	}

	// The full fixture: most node kinds; expected values computed by hand in the comments.
	//   uv (0.3, 0.6), normal (0, 0, 1), view (0, 0.6, 0.8)
	void BuildFullGraph(Fixture& f)
	{
		const graph::NodeHandle uv = f.AddNode("TextureCoordinate");
		// floor(1.2) + floor(2.4) = 3, odd -> 0.8 grey
		const graph::NodeHandle checker = f.AddNode("CheckerTexture");

		f.Link(uv, 0, checker, 0);
		f.SetInputDefault(checker, 1, 4.0f);
		// f0 0.04, cos 0.8: 0.04 + 0.96 * 0.2^5 = 0.0403072
		const graph::NodeHandle fresnel = f.AddNode("Fresnel");

		const graph::NodeHandle red = f.AddNode("RGB");
		f.SetInputDefault(red, 0, 1.0f, 0.0f, 0.0f);
		const graph::NodeHandle mix = f.AddNode("MixColor"); // lerp(0.8 grey, red, F)
		f.Link(fresnel, 0, mix, 0);
		f.Link(checker, 0, mix, 1);
		f.Link(red, 0, mix, 2);
		const graph::NodeHandle divide = f.AddNode("Divide"); // 1 / 0 -> 0
		f.SetInputDefault(divide, 1, 0.0f);
		const graph::NodeHandle power = f.AddNode("Power"); // 0.5^2 = 0.25
		f.SetInputDefault(power, 0, 0.5f);
		f.SetInputDefault(power, 1, 2.0f);
		const graph::NodeHandle add = f.AddNode("Add"); // 0.25 + 1 = 1.25
		f.Link(power, 0, add, 0);
		f.SetInputDefault(add, 1, 1.0f);
		const graph::NodeHandle clamp = f.AddNode("Clamp"); // 1.0
		f.Link(add, 0, clamp, 0);
		const graph::NodeHandle combine = f.AddNode("CombineXyz"); // (3, 0, 4)
		f.SetInputDefault(combine, 0, 3.0f);
		f.SetInputDefault(combine, 2, 4.0f);
		const graph::NodeHandle normalize = f.AddNode("Normalize"); // (0.6, 0, 0.8)
		f.Link(combine, 0, normalize, 0);
		const graph::NodeHandle separate = f.AddNode("SeparateXyz");
		f.Link(normalize, 0, separate, 0);
		const graph::NodeHandle normal = f.AddNode("GeometryNormal");
		const graph::NodeHandle view = f.AddNode("ViewDirection");
		const graph::NodeHandle dot = f.AddNode("DotProduct"); // 0.8
		f.Link(normal, 0, dot, 0);
		f.Link(view, 0, dot, 1);
		const graph::NodeHandle emission = f.AddNode("CombineXyz"); // (0.6, 0.8, 0)
		f.Link(separate, 0, emission, 0);
		f.Link(dot, 0, emission, 1);
		const graph::NodeHandle surface = f.AddNode("OpenPbrSurface");
		f.Link(mix, 0, surface, 0);
		f.Link(divide, 0, surface, 1);
		f.Link(clamp, 0, surface, 2);
		f.Link(emission, 0, surface, 4);
		const graph::NodeHandle output = f.AddNode("MaterialOutput");
		f.Link(surface, 0, output, 0);
		// Not connected to the output: removed by DCE.
		const graph::NodeHandle unused = f.AddNode("Multiply");
		f.Link(power, 0, unused, 0);
	}

	material::MaterialInputs FullInputs()
	{
		material::MaterialInputs inputSlot;
		inputSlot.m_Uv =
		{
			.x = 0.3f,
			.y = 0.6f,
			.z = 0.0f,
			.w = 0.0f,
		};

		inputSlot.m_Normal =
		{
			.x = 0.0f,
			.y = 0.0f,
			.z = 1.0f,
			.w = 0.0f,
		};

		inputSlot.m_ViewDirection =
		{
			.x = 0.0f,
			.y = 0.6f,
			.z = 0.8f,
			.w = 0.0f,
		};

		return inputSlot;
	}

	void CheckFullSurface(const material::MaterialSurface& surface)
	{
		const f32 fresnel = 0.04f + 0.96f * std::pow(0.2f, 5.0f);
		CHECK(IsNearlyEqual(surface.m_BaseColor.x, 0.8f + 0.2f * fresnel));
		CHECK(IsNearlyEqual(surface.m_BaseColor.y, 0.8f - 0.8f * fresnel));
		CHECK(IsNearlyEqual(surface.m_BaseColor.z, 0.8f - 0.8f * fresnel));
		CHECK(surface.m_BaseMetalness == 0.0f);
		CHECK(IsNearlyEqual(surface.m_SpecularRoughness, 1.0f));
		CHECK(IsNearlyEqual(surface.m_SpecularIor, 1.5f));
		CHECK
		(
			(IsNearlyEqual(surface.m_EmissionColor.x, 0.6f) &&
				IsNearlyEqual(surface.m_EmissionColor.y, 0.8f) &&
				surface.m_EmissionColor.z == 0.0f)
		);

		CHECK(surface.m_GeometryNormal.z == 1.0f);
		CHECK(surface.m_GeometryOpacity == 1.0f);
	}

	std::string ReadFileContents(const fs::path& p)
	{
		std::string text;
		std::FILE* f = std::fopen(p.string().c_str(), "rb");

		if (!f)
		{
			return text;
		}

		char buffer[4096];
		size_t got = 0;

		while ((got = std::fread(buffer, 1, sizeof(buffer), f)) > 0)
		{
			text.append(buffer, got);
		}

		std::fclose(f);

		return text;
	}

	// Compares with Tests/Golden/<name>. A missing golden FAILS (rewriting a deleted file from the current output would
	// hide a regression). MATERIAL_UPDATE_GOLDEN=1 rewrites the files, but never under ctest (which sets
	// DASHBOARD_TEST_FROM_CTEST for every test process): the update is a deliberate run by hand, reviewed in the diff.
	bool MatchesGolden(const char* name, const std::string& text)
	{
		const fs::path path = fs::path(PRISMLAB_MATERIAL_TEST_DIRECTORY) / "Golden" / name;
		const bool isUnderCtest = std::getenv("DASHBOARD_TEST_FROM_CTEST") != nullptr;

		if (std::getenv("MATERIAL_UPDATE_GOLDEN") && isUnderCtest)
		{
			std::printf
			(
				"golden NOT written: MATERIAL_UPDATE_GOLDEN is refused under ctest (run the test executable by hand): %s\n",
				path.string().c_str()
			);

			return false;
		}

		if (std::getenv("MATERIAL_UPDATE_GOLDEN"))
		{
			fs::create_directories(path.parent_path());
			std::FILE* f = std::fopen(path.string().c_str(), "wb");

			if (!f)
			{
				std::printf("golden open failed: %s\n", path.string().c_str());

				return false;
			}

			const size_t written = std::fwrite(text.data(), 1, text.size(), f);
			const int closeResult = std::fclose(f);

			if (written != text.size() || closeResult != 0)
			{
				std::printf("golden %s failed: %s\n", written != text.size() ? "write" : "close", path.string().c_str());

				return false;
			}

			std::printf("golden written: %s\n", path.string().c_str());

			return true;
		}

		if (!fs::exists(path))
		{
			std::printf("golden MISSING: %s (MATERIAL_UPDATE_GOLDEN=1 writes it when run by hand)\n", path.string().c_str());

			return false;
		}

		const std::string want = ReadFileContents(path);

		if (want != text)
		{
			std::printf("golden differs: %s (MATERIAL_UPDATE_GOLDEN=1 rewrites it)\n", path.string().c_str());
		}

		return want == text;
	}

	bool HasCode(const std::vector<material::Diagnostic>& diagnostics, material::DiagnosticCode code)
	{
		for (const material::Diagnostic& d : diagnostics)
		{
			if (d.m_Code == code)
			{
				return true;
			}
		}

		return false;
	}
} // namespace

TEST_CASE("CatalogueFromMetaRecords")
{
	REQUIRE(TestCatalog().Count() >= 15);
	const u32 surface = material::FindNodeType(TestCatalog(), "OpenPbrSurface");
	REQUIRE(surface != material::INVALID_TYPE);
	CHECK(TestCatalog().m_InputCount[surface] == material::SURFACE_FIELD_COUNT);
	CHECK(TestCatalog().m_Sockets.m_Name[TestCatalog().m_InputBegin[surface]] == "base_color");
	const u32 separate = material::FindNodeType(TestCatalog(), "SeparateXyz");
	REQUIRE(separate != material::INVALID_TYPE);
	CHECK(TestCatalog().m_Sockets.m_Op[TestCatalog().m_OutputBegin[separate] + 2] == material::Op::EXTRACT);
	CHECK(TestCatalog().m_Sockets.m_Immediate[TestCatalog().m_OutputBegin[separate] + 2] == 2);
	const u32 fresnel = material::FindNodeType(TestCatalog(), "Fresnel");
	CHECK(TestCatalog().m_Sockets.m_DefaultType[TestCatalog().m_InputBegin[fresnel] + 1] == material::DefaultType::ATTRIBUTE);
}

TEST_CASE("CatalogueRejectsBadRecords")
{
	// Typed rows: an unknown op or socket type cannot be written (a compile error); what is left are missing ones and shapes.
	static const material::SocketRecord untypedInput[] =
	{
		{
			.m_Name = "a",
			.m_Type = material::SocketType::COUNT,
			.m_DefaultValue = 0.0f,
			.m_DefaultAttribute = material::Attribute::COUNT,
		},
	};

	static const material::SocketRecord floatOutput[] =
	{
		{
			.m_Name = "r",
			.m_Type = material::SocketType::FLOAT,
			.m_DefaultValue = 0.0f,
			.m_DefaultAttribute = material::Attribute::COUNT,
		},
	};

	// Rows are filled by assignment: designated initializers that skip a member warn under clang (-Werror).
	material::NodeRecord records[3];
	records[0].m_Name = "BadType";
	records[0].m_SourceFile = "test.meta";
	records[0].m_Line = 1;
	records[0].m_Inputs = untypedInput;
	records[0].m_Op = { .m_Op = material::Op::ADD, .m_Immediate = 0 };
	records[1].m_Name = "NoOp";
	records[1].m_SourceFile = "test.meta";
	records[1].m_Line = 2;
	records[1].m_Outputs = floatOutput;
	records[2].m_Name = "BadShape";
	records[2].m_SourceFile = "test.meta";
	records[2].m_Line = 3;
	records[2].m_Outputs = floatOutput;
	records[2].m_Op = { .m_Op = material::Op::MIX, .m_Immediate = 0 };
	reflect::Registry registry = reflect::MakeRegistry();
	reflect::AddTypedRecords(registry, "node", records, 3, sizeof(material::NodeRecord));
	material::NodeCatalog c;
	std::string errors;
	CHECK(!material::BuildNodeCatalog(registry, c, &errors));
	CHECK(errors.find("socket 'a' has no type") != std::string::npos);
	CHECK(errors.find("test.meta:2: node NoOp: missing op") != std::string::npos);
	CHECK(errors.find("do not fit op 'mix'") != std::string::npos);
}

// The shape check and the immediate come from the first output, so a node whose outputs name different ops is refused.
TEST_CASE("CatalogueRejectsOutputsWithDifferentOps")
{
	static const material::SocketRecord floatInput[] =
	{
		{
			.m_Name = "a",
			.m_Type = material::SocketType::FLOAT,
			.m_DefaultValue = 0.0f,
			.m_DefaultAttribute = material::Attribute::COUNT,
		},
	};

	static const material::SocketRecord twoOutputs[] =
	{
		{
			.m_Name = "x",
			.m_Type = material::SocketType::FLOAT,
			.m_DefaultValue = 0.0f,
			.m_DefaultAttribute = material::Attribute::COUNT,
		},
		{
			.m_Name = "y",
			.m_Type = material::SocketType::FLOAT,
			.m_DefaultValue = 0.0f,
			.m_DefaultAttribute = material::Attribute::COUNT,
		},
	};

	static const material::OpRecord mixedOps[] =
	{
		{ .m_Op = material::Op::EXTRACT, .m_Immediate = 0 },
		{ .m_Op = material::Op::ADD, .m_Immediate = 0 },
	};

	// Filled by assignment: designated initializers that skip a member warn under clang (-Werror).
	material::NodeRecord record;
	record.m_Name = "MixedOps";
	record.m_SourceFile = "test.meta";
	record.m_Line = 1;
	record.m_Inputs = floatInput;
	record.m_Outputs = twoOutputs;
	record.m_Ops = mixedOps;
	reflect::Registry registry = reflect::MakeRegistry();
	reflect::AddTypedRecords(registry, "node", &record, 1, sizeof(material::NodeRecord));
	material::NodeCatalog c;
	std::string errors;
	CHECK(!material::BuildNodeCatalog(registry, c, &errors));
	CHECK(errors.find("one op for every output") != std::string::npos);
}

TEST_CASE("InterpreterMatchesHandComputedValues")
{
	Fixture f;
	BuildFullGraph(f);
	REQUIRE(f.m_AllSucceeded);

	for (bool bake : { false, true })
	{
		for (bool optimize : { false, true })
		{
			material::IR ir;
			std::vector<material::Diagnostic> diagnostics;
			REQUIRE(material::Lower(f.m_Graph, TestCatalog(), f.m_Defaults, { .m_BakeDefaults = bake }, ir, diagnostics));

			if (optimize)
			{
				material::Optimize(ir);
				std::string error;
				CHECK_MESSAGE(material::ValidateIR(ir, &error), error.c_str());
			}

			std::vector<material::Vec4> values;
			material::MaterialSurface surface;
			material::Interpret(ir, FullInputs(), {}, values, &surface);
			CheckFullSurface(surface);
		}
	}
}

// One math node at a time: its result goes to base_metalness, which nothing clamps.
TEST_CASE("MathNodesEvaluateZeroAndNegativeInputs")
{
	struct Case
	{
		const char* m_Node;
		u32 m_InputCount;
		material::Vec4 m_Inputs[material::REMAP_ARGUMENT_COUNT];
		f32 m_Expected;
	};

	const Case cases[] =
	{
		{
			.m_Node = "Absolute",
			.m_InputCount = 1,
			.m_Inputs=
			{
				{ .x = -0.75f },
			},
			.m_Expected = 0.75f,
		},
		{
			.m_Node = "Absolute",
			.m_InputCount = 1,
			.m_Inputs=
			{
				{ .x = 0.0f },
			},
			.m_Expected = 0.0f,
		},
		{
			.m_Node = "Absolute",
			.m_InputCount = 1,
			.m_Inputs=
			{
				{ .x = 2.0f },
			},
			.m_Expected = 2.0f,
		},
		{
			.m_Node = "Minimum",
			.m_InputCount = 2,
			.m_Inputs=
			{
				{ .x = -0.5f },
				{ .x = 0.25f },
			},
			.m_Expected = -0.5f,
		},
		{
			.m_Node = "Minimum",
			.m_InputCount = 2,
			.m_Inputs=
			{
				{ .x = 0.0f },
				{ .x = -2.0f },
			},
			.m_Expected = -2.0f,
		},
		{
			.m_Node = "Minimum",
			.m_InputCount = 2,
			.m_Inputs=
			{
				{ .x = 0.0f },
				{ .x = 0.0f },
			},
			.m_Expected = 0.0f,
		},
		{
			.m_Node = "Maximum",
			.m_InputCount = 2,
			.m_Inputs=
			{
				{ .x = -0.5f },
				{ .x = 0.25f },
			},
			.m_Expected = 0.25f,
		},
		{
			.m_Node = "Maximum",
			.m_InputCount = 2,
			.m_Inputs=
			{
				{ .x = -3.0f },
				{ .x = -2.0f },
			},
			.m_Expected = -2.0f,
		},
		{
			.m_Node = "Maximum",
			.m_InputCount = 2,
			.m_Inputs=
			{
				{ .x = 0.0f },
				{ .x = 0.0f },
			},
			.m_Expected = 0.0f,
		},
		{
			.m_Node = "SquareRoot",
			.m_InputCount = 1,
			.m_Inputs=
			{
				{ .x = 4.0f },
			},
			.m_Expected = 2.0f,
		},
		{
			.m_Node = "SquareRoot",
			.m_InputCount = 1,
			.m_Inputs=
			{
				{ .x = 0.0f },
			},
			.m_Expected = 0.0f,
		},
		{
			.m_Node = "SquareRoot",
			.m_InputCount = 1,
			.m_Inputs=
			{
				{ .x = -4.0f },
			},
			.m_Expected = 0.0f,
		},
		{
			.m_Node = "Sine",
			.m_InputCount = 1,
			.m_Inputs=
			{
				{ .x = 0.0f },
			},
			.m_Expected = 0.0f,
		},
		{
			.m_Node = "Sine",
			.m_InputCount = 1,
			.m_Inputs=
			{
				{ .x = -1.0f },
			},
			.m_Expected = -0.84147098f,
		},
		{
			.m_Node = "Sine",
			.m_InputCount = 1,
			.m_Inputs=
			{
				{ .x = 1.5707964f },
			},
			.m_Expected = 1.0f,
		},
		{
			.m_Node = "Cosine",
			.m_InputCount = 1,
			.m_Inputs=
			{
				{ .x = 0.0f },
			},
			.m_Expected = 1.0f,
		},
		{
			.m_Node = "Cosine",
			.m_InputCount = 1,
			.m_Inputs=
			{
				{ .x = -1.0f },
			},
			.m_Expected = 0.54030231f,
		},
		{
			.m_Node = "Cosine",
			.m_InputCount = 1,
			.m_Inputs=
			{
				{ .x = 3.1415927f },
			},
			.m_Expected = -1.0f,
		},
		{
			.m_Node = "Floor",
			.m_InputCount = 1,
			.m_Inputs=
			{
				{ .x = 1.5f },
			},
			.m_Expected = 1.0f,
		},
		{
			.m_Node = "Floor",
			.m_InputCount = 1,
			.m_Inputs=
			{
				{ .x = 0.0f },
			},
			.m_Expected = 0.0f,
		},
		{
			.m_Node = "Floor",
			.m_InputCount = 1,
			.m_Inputs=
			{
				{ .x = -1.5f },
			},
			.m_Expected = -2.0f,
		},
		{
			.m_Node = "Fraction",
			.m_InputCount = 1,
			.m_Inputs=
			{
				{ .x = 1.25f },
			},
			.m_Expected = 0.25f,
		},
		{
			.m_Node = "Fraction",
			.m_InputCount = 1,
			.m_Inputs=
			{
				{ .x = 0.0f },
			},
			.m_Expected = 0.0f,
		},
		{
			.m_Node = "Fraction",
			.m_InputCount = 1,
			.m_Inputs=
			{
				{ .x = -1.25f },
			},
			.m_Expected = 0.75f,
		},
		{
			.m_Node = "SmoothStep",
			.m_InputCount = 3,
			.m_Inputs=
			{
				{ .x = 0.5f },
				{ .x = 0.0f },
				{ .x = 1.0f },
			},
			.m_Expected = 0.5f,
		},
		{
			.m_Node = "SmoothStep",
			.m_InputCount = 3,
			.m_Inputs=
			{
				{ .x = -0.5f },
				{ .x = -1.0f },
				{ .x = 1.0f },
			},
			.m_Expected = 0.15625f,
		},
		{
			.m_Node = "SmoothStep",
			.m_InputCount = 3,
			.m_Inputs=
			{
				{ .x = -2.0f },
				{ .x = -1.0f },
				{ .x = 1.0f },
			},
			.m_Expected = 0.0f,
		},
		{
			.m_Node = "SmoothStep",
			.m_InputCount = 3,
			.m_Inputs=
			{
				{ .x = 0.0f },
				{ .x = 0.0f },
				{ .x = 0.0f },
			},
			.m_Expected = 1.0f,
		}, // equal edges: a step
		{
			.m_Node = "SmoothStep",
			.m_InputCount = 3,
			.m_Inputs=
			{
				{ .x = 0.0f },
				{ .x = 1.0f },
				{ .x = -1.0f },
			},
			.m_Expected = 1.0f,
		}, // reversed edges: the upper edge wins
		{
			.m_Node = "SmoothStep",
			.m_InputCount = 3,
			.m_Inputs=
			{
				{ .x = -2.0f },
				{ .x = 1.0f },
				{ .x = -1.0f },
			},
			.m_Expected = 0.0f,
		},
		{
			.m_Node = "Remap",
			.m_InputCount = 5,
			.m_Inputs=
			{
				{ .x = 0.5f },
				{ .x = 0.0f },
				{ .x = 1.0f },
				{ .x = 2.0f },
				{ .x = 4.0f },
			},
			.m_Expected = 3.0f,
		},
		{
			.m_Node = "Remap",
			.m_InputCount = 5,
			.m_Inputs=
			{
				{ .x = -0.5f },
				{ .x = -1.0f },
				{ .x = 1.0f },
				{ .x = 0.0f },
				{ .x = 1.0f },
			},
			.m_Expected = 0.25f,
		},
		{
			.m_Node = "Remap",
			.m_InputCount = 5,
			.m_Inputs=
			{
				{ .x = 0.0f },
				{ .x = 0.0f },
				{ .x = 0.0f },
				{ .x = 0.25f },
				{ .x = 0.75f },
			},
			.m_Expected = 0.25f,
		}, // empty source range
		{
			.m_Node = "Remap",
			.m_InputCount = 5,
			.m_Inputs=
			{
				{ .x = -1.0f },
				{ .x = 0.0f },
				{ .x = 1.0f },
				{ .x = 0.0f },
				{ .x = 2.0f },
			},
			.m_Expected = -2.0f,
		}, // not clamped
		{
			.m_Node = "Length",
			.m_InputCount = 1,
			.m_Inputs=
			{
				{
					.x = -3.0f,
					.y = 0.0f,
					.z = -4.0f,
				},
			},
			.m_Expected = 5.0f,
		},
		{
			.m_Node = "Length",
			.m_InputCount = 1,
			.m_Inputs=
			{
				{
					.x = 0.0f,
					.y = 0.0f,
					.z = 0.0f,
				},
			},
			.m_Expected = 0.0f,
		},
	};

	for (const Case& testCase : cases)
	{
		Fixture f;
		const graph::NodeHandle node = f.AddNode(testCase.m_Node);

		for (u32 i = 0; i < testCase.m_InputCount; ++i)
		{
			const material::Vec4& value = testCase.m_Inputs[i];
			f.SetInputDefault(node, i, value.x, value.y, value.z);
		}

		const graph::NodeHandle surface = f.AddNode("OpenPbrSurface");
		f.Link(node, 0, surface, 1);
		const graph::NodeHandle output = f.AddNode("MaterialOutput");
		f.Link(surface, 0, output, 0);
		REQUIRE(f.m_AllSucceeded);

		for (bool bake : { false, true })
		{
			for (bool optimize : { false, true })
			{
				material::IR ir;
				std::vector<material::Diagnostic> diagnostics;
				REQUIRE(material::Lower(f.m_Graph, TestCatalog(), f.m_Defaults, { .m_BakeDefaults = bake }, ir, diagnostics));

				if (optimize)
				{
					material::Optimize(ir);
				}

				std::string error;
				CHECK_MESSAGE(material::ValidateIR(ir, &error), error.c_str());
				std::vector<material::Vec4> values;
				material::MaterialSurface result;
				material::Interpret(ir, FullInputs(), {}, values, &result);

				if (!IsNearlyEqual(result.m_BaseMetalness, testCase.m_Expected))
				{
					std::printf("%s: got %g, expected %g\n", testCase.m_Node, result.m_BaseMetalness, testCase.m_Expected);

					CHECK(false);
				}
			}
		}
	}
}

TEST_CASE("OptimizerFoldsMergesAndRemoves")
{
	Fixture f;
	BuildFullGraph(f);
	material::IR ir;
	std::vector<material::Diagnostic> diagnostics;
	REQUIRE(material::Lower(f.m_Graph, TestCatalog(), f.m_Defaults, { .m_BakeDefaults = true }, ir, diagnostics));

	const u32 before = ir.Count();
	const material::OptimizeStats stats = material::Optimize(ir);
	CHECK(stats.m_Folded > 0); // power, add, clamp, divide, combine, normalize ... are constant
	CHECK(stats.m_Merged > 0); // repeated attributes and equal constants
	CHECK(stats.m_Removed > 0); // the unused Multiply
	CHECK(ir.Count() < before);
	CHECK(MatchesGolden("FullBaked.opt.ir", material::DumpIR(ir)));

	// Editor mode: defaults stay parameters, so their arithmetic is not folded; unused parameter slots go.
	material::IR live;
	REQUIRE(material::Lower(f.m_Graph, TestCatalog(), f.m_Defaults, {}, live, diagnostics));
	CHECK(MatchesGolden("FullParameters.ir", material::DumpIR(live)));
	const material::OptimizeStats liveStats = material::Optimize(live);
	CHECK(liveStats.m_ParametersRemoved > 0); // the unused Multiply's second input
	CHECK(MatchesGolden("FullParameters.opt.ir", material::DumpIR(live)));
	CHECK(MatchesGolden("FullParameters.hlsl", material::EmitHLSL(live)));
}

TEST_CASE("SwatchUsesTheInterpolatedNormalForAZeroGeometryNormal")
{
	Fixture fixture;
	BuildFullGraph(fixture);
	material::IR ir;
	std::vector<material::Diagnostic> diagnostics;
	REQUIRE(material::Lower(fixture.m_Graph, TestCatalog(), fixture.m_Defaults, {}, ir, diagnostics));
	const std::string text = material::EmitHLSL(ir);
	CHECK(text.find("dot(s.geometry_normal, s.geometry_normal) > 0.0") != std::string::npos);
	CHECK(text.find("= normalize(s.geometry_normal);") == std::string::npos);
}

TEST_CASE("ParameterEditNeedsNoRecompile")
{
	Fixture f;
	BuildFullGraph(f);
	material::IR ir;
	std::vector<material::Diagnostic> diagnostics;
	REQUIRE(material::Lower(f.m_Graph, TestCatalog(), f.m_Defaults, {}, ir, diagnostics));
	material::Optimize(ir);
	// Find the slot that edits the RGB node's colour and change it to green.
	std::vector<material::Vec4> params = ir.m_Parameters;
	const graph::NodeHandle red{ 3, 1 }; // fourth node added in BuildFullGraph (slot 3)
	bool found = false;

	for (u32 p = 0; p < params.size(); ++p)
	{
		if (ir.m_ParameterSource[p].m_Node.m_Index == red.m_Index)
		{
			params[p] =
			{
				.x = 0.0f,
				.y = 1.0f,
				.z = 0.0f,
				.w = 0.0f,
			};

			found = true;
		}
	}

	REQUIRE(found);
	std::vector<material::Vec4> values;
	material::MaterialSurface surface;
	material::Interpret(ir, FullInputs(), params, values, &surface);
	const f32 fresnel = 0.04f + 0.96f * std::pow(0.2f, 5.0f);
	CHECK(IsNearlyEqual(surface.m_BaseColor.x, 0.8f - 0.8f * fresnel));
	CHECK(IsNearlyEqual(surface.m_BaseColor.y, 0.8f + 0.2f * fresnel));
}

TEST_CASE("ParametersPackByConstantBufferRows")
{
	const auto appendParameter = [](material::IR& ir, material::ValueType type, const material::Vec4& value)
	{
		ir.m_Parameters.push_back(value);
		material::AppendInstruction(ir, material::Op::PARAMETER, type, {}, static_cast<u32>(ir.m_Parameters.size() - 1), {});
	};

	material::IR ir;
	appendParameter
	(
		ir,
		material::ValueType::F1,
		{
			.x = 1.0f,
			.y = 0.0f,
			.z = 0.0f,
			.w = 0.0f,
		}
	);

	appendParameter
	(
		ir,
		material::ValueType::F3,
		{
			.x = 2.0f,
			.y = 3.0f,
			.z = 4.0f,
			.w = 0.0f,
		}
	);

	appendParameter
	(
		ir,
		material::ValueType::F1,
		{
			.x = 5.0f,
			.y = 0.0f,
			.z = 0.0f,
			.w = 0.0f,
		}
	);

	const std::vector<material::ParameterPlace> places = material::PlaceParameters(ir);
	REQUIRE(places.size() == 3);
	CHECK(places[0].m_FirstFloat == 0u);
	CHECK(places[1].m_FirstFloat == 1u);
	CHECK(places[2].m_FirstFloat == 4u);
	CHECK(material::ParameterRowCount(places) == 2u);
	std::vector<f32> block = material::PackParameterBlock(places, ir.m_Parameters);
	const std::vector<f32> packed = { 1.0f, 2.0f, 3.0f, 4.0f, 5.0f, 0.0f, 0.0f, 0.0f };
	CHECK(block == packed);
	const std::string hlsl = material::EmitHLSL(ir);
	CHECK(hlsl.find("float4 g_MaterialParams[2];") != std::string::npos);
	CHECK(hlsl.find("float v0 = g_MaterialParams[0].x;") != std::string::npos);
	CHECK(hlsl.find("float3 v1 = g_MaterialParams[0].yzw;") != std::string::npos);
	CHECK(hlsl.find("float v2 = g_MaterialParams[1].x;") != std::string::npos);

	// An edit stays inside the slot's own components, whatever the value holds beyond them.
	WriteParameter
	(
		block,
		places[0],
		{
			.x = 9.0f,
			.y = 9.0f,
			.z = 9.0f,
			.w = 9.0f,
		}
	);

	const std::vector<f32> edited = { 9.0f, 2.0f, 3.0f, 4.0f, 5.0f, 0.0f, 0.0f, 0.0f };
	CHECK(block == edited);
	const material::Vec4 middle = material::ReadParameter(block, places[1]);
	CHECK(middle.x == 2.0f);
	CHECK(middle.z == 4.0f);
	CHECK(middle.w == 0.0f);

	// A value that does not fit in the rest of a row starts the next one; a whole row is read without a swizzle.
	material::IR straddling;
	appendParameter(straddling, material::ValueType::F3, {});
	appendParameter(straddling, material::ValueType::F2, {});
	appendParameter(straddling, material::ValueType::F4, {});
	const std::vector<material::ParameterPlace> straddlingPlaces = material::PlaceParameters(straddling);
	CHECK(straddlingPlaces[1].m_FirstFloat == 4u);
	CHECK(straddlingPlaces[2].m_FirstFloat == 8u);
	CHECK(material::ParameterRowCount(straddlingPlaces) == 3u);
	CHECK(material::EmitHLSL(straddling).find("float4 v2 = g_MaterialParams[2];") != std::string::npos);

	CHECK(material::ParameterRowCount(material::PlaceParameters(material::IR{})) == 1u);
	CHECK(material::PackParameterBlock({}, {}).size() == material::PARAMETER_ROW_FLOATS);
}

TEST_CASE("ParameterPackingUsesThePassedAllocator")
{
	material::IR ir;
	const material::ValueType types[] = { material::ValueType::F1, material::ValueType::F3, material::ValueType::F2 };

	for (const material::ValueType type : types)
	{
		const u32 slot = static_cast<u32>(ir.m_Parameters.size());
		ir.m_Parameters.push_back
		(
			{
				.x = 1.0f,
				.y = 2.0f,
				.z = 3.0f,
				.w = 4.0f,
			}
		);

		material::AppendInstruction(ir, material::Op::PARAMETER, type, {}, slot, {});
	}

	const std::vector<material::ParameterPlace> expectedPlaces = material::PlaceParameters(ir);
	const std::vector<f32> expectedBlock = material::PackParameterBlock(expectedPlaces, ir.m_Parameters);

	core::AllocationTracker tracker{ .m_Parent = core::HeapAllocator(), .m_Name = "parameters" };
	{
		core::Array<material::ParameterPlace> places(core::TrackingAllocator(tracker));
		core::Array<f32> block(core::TrackingAllocator(tracker));
		REQUIRE(material::PlaceParameters(ir, places));
		REQUIRE(material::PackParameterBlock(core::AsSpan(places), ir.m_Parameters, block));
		// the two arrays, no temporaries
		CHECK(core::GetAllocationStats(tracker).m_AllocationCount == 2);

		REQUIRE(places.m_Count == expectedPlaces.size());

		for (size_t slot = 0; slot < expectedPlaces.size(); ++slot)
		{
			CHECK(places[slot].m_FirstFloat == expectedPlaces[slot].m_FirstFloat);
			CHECK(places[slot].m_ComponentCount == expectedPlaces[slot].m_ComponentCount);
		}

		CHECK(std::vector<f32>(block.begin(), block.end()) == expectedBlock);

		// Packing again into the same array leaves no old value behind and asks for no more memory.
		REQUIRE(material::PackParameterBlock(core::AsSpan(places), {}, block));
		CHECK(std::vector<f32>(block.begin(), block.end()) == std::vector<f32>(expectedBlock.size(), 0.0f));

		CHECK(core::GetAllocationStats(tracker).m_AllocationCount == 2);
	}
	CHECK(core::ReportLeaks(tracker, false) == 0);

	// Out of memory is reported: an arena that is too small gives the arrays nothing.
	alignas(16) u8 memory[4] = {};
	core::Arena arena = core::CreateArenaFromBuffer(memory, sizeof memory);
	core::Array<material::ParameterPlace> places(core::ArenaAllocator(arena));
	core::Array<f32> block(core::ArenaAllocator(arena));
	CHECK(!material::PlaceParameters(ir, places));
	CHECK(places.m_Count == 0);
	CHECK(!material::PackParameterBlock(expectedPlaces, ir.m_Parameters, block));
	CHECK(block.m_Count == 0);
}

TEST_CASE("SourceMappingPointsAtNodes")
{
	Fixture f;
	BuildFullGraph(f);
	material::IR ir;
	std::vector<material::Diagnostic> diagnostics;
	REQUIRE(material::Lower(f.m_Graph, TestCatalog(), f.m_Defaults, {}, ir, diagnostics));

	for (u32 i = 0; i < ir.Count(); ++i)
	{
		CHECK(graph::IsValid(f.m_Graph, ir.m_Source[i].m_Node));
	}
}

TEST_CASE("MalformedGraphs")
{
	{
		Fixture f; // no output
		f.AddNode("Value");
		material::IR ir;
		std::vector<material::Diagnostic> diagnostics;
		CHECK
		(
			(!material::Lower(f.m_Graph, TestCatalog(), f.m_Defaults, {}, ir, diagnostics) &&
				HasCode(diagnostics, material::DiagnosticCode::NO_OUTPUT))
		);
	}
	{
		Fixture f; // two outputs, unlinked surface input
		const graph::NodeHandle surface = f.AddNode("OpenPbrSurface");
		const graph::NodeHandle a = f.AddNode("MaterialOutput");
		f.Link(surface, 0, a, 0);
		f.AddNode("MaterialOutput");
		material::IR ir;
		std::vector<material::Diagnostic> diagnostics;
		CHECK(!material::Lower(f.m_Graph, TestCatalog(), f.m_Defaults, {}, ir, diagnostics));
		CHECK(HasCode(diagnostics, material::DiagnosticCode::REQUIRED_INPUT_UNLINKED));
	}
	{
		Fixture f; // two outputs, both complete
		const graph::NodeHandle surface = f.AddNode("OpenPbrSurface");
		const graph::NodeHandle first = f.AddNode("MaterialOutput");
		const graph::NodeHandle second = f.AddNode("MaterialOutput");
		f.Link(surface, 0, first, 0);
		f.Link(surface, 0, second, 0);
		REQUIRE(f.m_AllSucceeded);
		material::IR ir;
		std::vector<material::Diagnostic> diagnostics;
		CHECK(!material::Lower(f.m_Graph, TestCatalog(), f.m_Defaults, {}, ir, diagnostics));
		CHECK(HasCode(diagnostics, material::DiagnosticCode::MULTIPLE_OUTPUTS));
	}
	{
		Fixture f; // unknown node type and wrong sockets
		graph::NodeHandle n;
		graph::AddNode(f.m_Graph, { .m_Type = 9999 }, &n);
		const graph::SocketTypeID one[] = { 0 };
		graph::AddNode
		(
			f.m_Graph,
			{
				.m_Type = material::FindNodeType(TestCatalog(), "Add"),
				.m_InputTypes = one,
				.m_OutputTypes = one,
			},
			&n
		);

		material::IR ir;
		std::vector<material::Diagnostic> diagnostics;
		CHECK(!material::Lower(f.m_Graph, TestCatalog(), f.m_Defaults, {}, ir, diagnostics));
		CHECK
		(
			(HasCode(diagnostics, material::DiagnosticCode::UNKNOWN_TYPE) &&
				HasCode(diagnostics, material::DiagnosticCode::SOCKET_MISMATCH))
		);

		CHECK(diagnostics[0].m_Message.size() > 10);
	}
	{
		Fixture f; // a vec3 into a float input (loader path without type checks)
		const graph::NodeHandle n = f.AddNode("GeometryNormal");
		const graph::NodeHandle add = f.AddNode("Add");
		graph::AddLinkUnchecked
		(
			f.m_Graph,
			graph::FindSocket(f.m_Graph, n, graph::Direction::OUTPUT, 0),
			graph::FindSocket(f.m_Graph, add, graph::Direction::INPUT, 0),
			nullptr
		);

		material::IR ir;
		std::vector<material::Diagnostic> diagnostics;
		CHECK
		(
			(!material::Lower(f.m_Graph, TestCatalog(), f.m_Defaults, {}, ir, diagnostics) &&
				HasCode(diagnostics, material::DiagnosticCode::TYPE_MISMATCH))
		);

		CHECK((diagnostics[0].m_Node == add && diagnostics[0].m_Slot == 0));
	}
	{
		Fixture f; // cycle
		const graph::NodeHandle a = f.AddNode("Add");
		const graph::NodeHandle b = f.AddNode("Add");
		f.Link(a, 0, b, 0);
		graph::AddLinkUnchecked
		(
			f.m_Graph,
			graph::FindSocket(f.m_Graph, b, graph::Direction::OUTPUT, 0),
			graph::FindSocket(f.m_Graph, a, graph::Direction::INPUT, 0),
			nullptr
		);

		material::IR ir;
		std::vector<material::Diagnostic> diagnostics;
		CHECK
		(
			(!material::Lower(f.m_Graph, TestCatalog(), f.m_Defaults, {}, ir, diagnostics) &&
				HasCode(diagnostics, material::DiagnosticCode::CYCLE))
		);
	}
}

// ValidateIR checks the immediate of every instruction against its operation, and the argument count of every operation.
TEST_CASE("ValidateIRRejectsBadImmediatesAndArity")
{
	// A valid prefix: a constant uv-sized value (f2) and a float, then one instruction under test.
	struct Case
	{
		const char* m_Name;
		material::Op m_Op;
		material::ValueType m_Type;
		u32 m_Immediate;
		u32 m_ArgumentCount; // arguments are value 0 (f2) and value 1 (f1)
	};

	const Case cases[] =
	{
		{
			.m_Name = "attribute past the table",
			.m_Op = material::Op::ATTRIBUTE,
			.m_Type = material::ValueType::F2,
			.m_Immediate = static_cast<u32>(material::Attribute::COUNT),
			.m_ArgumentCount = 0,
		},
		{
			.m_Name = "extract component 4",
			.m_Op = material::Op::EXTRACT,
			.m_Type = material::ValueType::F1,
			.m_Immediate = 4,
			.m_ArgumentCount = 1,
		},
		{
			.m_Name = "extract past the argument (f2 has x, y)",
			.m_Op = material::Op::EXTRACT,
			.m_Type = material::ValueType::F1,
			.m_Immediate = 2,
			.m_ArgumentCount = 1,
		},
		{
			.m_Name = "builtin past the table",
			.m_Op = material::Op::CALL,
			.m_Type = material::ValueType::F3,
			.m_Immediate = static_cast<u32>(material::Builtin::COUNT),
			.m_ArgumentCount = 2,
		},
		{
			.m_Name = "checker with one argument",
			.m_Op = material::Op::CALL,
			.m_Type = material::ValueType::F3,
			.m_Immediate = static_cast<u32>(material::Builtin::CHECKER),
			.m_ArgumentCount = 1,
		},
		{
			.m_Name = "saturate with two arguments",
			.m_Op = material::Op::SATURATE,
			.m_Type = material::ValueType::F1,
			.m_Immediate = 0,
			.m_ArgumentCount = 2,
		},
		{
			.m_Name = "normalize with no argument",
			.m_Op = material::Op::NORMALIZE,
			.m_Type = material::ValueType::F2,
			.m_Immediate = 0,
			.m_ArgumentCount = 0,
		},
		{
			.m_Name = "combine with one argument",
			.m_Op = material::Op::COMBINE_XYZ,
			.m_Type = material::ValueType::F3,
			.m_Immediate = 0,
			.m_ArgumentCount = 1,
		},
		{
			.m_Name = "smooth step with two arguments",
			.m_Op = material::Op::SMOOTH_STEP,
			.m_Type = material::ValueType::F1,
			.m_Immediate = 0,
			.m_ArgumentCount = 2,
		},
		{
			.m_Name = "length with a vector result",
			.m_Op = material::Op::LENGTH,
			.m_Type = material::ValueType::F2,
			.m_Immediate = 0,
			.m_ArgumentCount = 1,
		},
		{
			.m_Name = "absolute value with a result of another type",
			.m_Op = material::Op::ABSOLUTE,
			.m_Type = material::ValueType::F1,
			.m_Immediate = 0,
			.m_ArgumentCount = 1,
		},
	};

	for (const Case& testCase : cases)
	{
		material::IR ir;
		ir.m_Constants.push_back
		(
			{
				.x = 1.0f,
				.y = 2.0f,
				.z = 0.0f,
				.w = 0.0f,
			}
		);

		material::AppendInstruction(ir, material::Op::CONSTANT, material::ValueType::F2, {}, 0, {});
		material::AppendInstruction(ir, material::Op::CONSTANT, material::ValueType::F1, {}, 0, {});
		const u32 arguments[] = { 0, 1 };
		material::EmitArgs(ir, testCase.m_Op, testCase.m_Type, arguments, testCase.m_ArgumentCount, testCase.m_Immediate, {});

		std::string error;
		const bool isValid = material::ValidateIR(ir, &error);

		// The IR also lacks an output, so require the message of the instruction, not only a failure.
		if (isValid || error.find("instruction %2") == std::string::npos)
		{
			std::printf("not rejected as expected: %s (%s)\n", testCase.m_Name, error.c_str());
			CHECK(false);
		}
	}
}

TEST_CASE("ValidateIRRejectsSurfaceArithmetic")
{
	for (material::Op op : { material::Op::LENGTH, material::Op::ADD })
	{
		material::IR ir;
		ir.m_Constants.push_back({});
		material::AppendInstruction(ir, material::Op::CONSTANT, material::ValueType::SURFACE, {}, 0, {});

		if (op == material::Op::ADD)
		{
			const u32 arguments[] = { 0, 0 };
			material::EmitArgs(ir, op, material::ValueType::SURFACE, arguments, 2, 0, {});
		}
		else
		{
			const u32 arguments[] = { 0 };
			material::EmitArgs(ir, op, material::ValueType::F1, arguments, 1, 0, {});
		}

		material::AppendInstruction(ir, material::Op::CONSTANT, material::ValueType::SURFACE, {}, 0, {});
		const u32 outputArgument[] = { static_cast<u32>(ir.Count() - 1) };
		material::EmitArgs(ir, material::Op::OUTPUT, material::ValueType::NONE, outputArgument, 1, 0, {});
		std::string error;
		CHECK(!material::ValidateIR(ir, &error));
		CHECK(error.find("instruction %1") != std::string::npos);
	}
}

// ValidateIR checks the types of the arguments and of the result, not only their count.
TEST_CASE("ValidateIRRejectsMistypedOperands")
{
	struct Case
	{
		const char* m_Name;
		material::Op m_Op;
		material::ValueType m_Type;
		u32 m_Immediate;
		u32 m_ArgumentCount;
		u32 m_Arguments[3]; // values 0 (f2), 1 (f1) and 2 (f3) of the prefix
	};

	const Case cases[] =
	{
		{
			.m_Name = "saturate of an f2 into an f1",
			.m_Op = material::Op::SATURATE,
			.m_Type = material::ValueType::F1,
			.m_Immediate = 0,
			.m_ArgumentCount = 1,
			.m_Arguments = { 0, 0, 0 },
		},
		{
			.m_Name = "normalize of an f1 into an f3",
			.m_Op = material::Op::NORMALIZE,
			.m_Type = material::ValueType::F3,
			.m_Immediate = 0,
			.m_ArgumentCount = 1,
			.m_Arguments = { 1, 0, 0 },
		},
		{
			.m_Name = "combine with an f2 component",
			.m_Op = material::Op::COMBINE_XYZ,
			.m_Type = material::ValueType::F3,
			.m_Immediate = 0,
			.m_ArgumentCount = 3,
			.m_Arguments = { 1, 1, 0 },
		},
		{
			.m_Name = "combine into an f2",
			.m_Op = material::Op::COMBINE_XYZ,
			.m_Type = material::ValueType::F2,
			.m_Immediate = 0,
			.m_ArgumentCount = 3,
			.m_Arguments = { 1, 1, 1 },
		},
		{
			.m_Name = "extract into an f2",
			.m_Op = material::Op::EXTRACT,
			.m_Type = material::ValueType::F2,
			.m_Immediate = 0,
			.m_ArgumentCount = 1,
			.m_Arguments = { 0, 0, 0 },
		},
		{
			.m_Name = "checker with the scale first",
			.m_Op = material::Op::CALL,
			.m_Type = material::ValueType::F3,
			.m_Immediate = static_cast<u32>(material::Builtin::CHECKER),
			.m_ArgumentCount = 2,
			.m_Arguments = { 1, 1, 0 },
		},
		{
			.m_Name = "fresnel with an f2 view",
			.m_Op = material::Op::CALL,
			.m_Type = material::ValueType::F1,
			.m_Immediate = static_cast<u32>(material::Builtin::FRESNEL_SCHLICK),
			.m_ArgumentCount = 3,
			.m_Arguments = { 1, 2, 0 },
		},
	};

	for (const Case& testCase : cases)
	{
		material::IR ir;
		ir.m_Constants.push_back({});
		material::AppendInstruction(ir, material::Op::CONSTANT, material::ValueType::F2, {}, 0, {});
		material::AppendInstruction(ir, material::Op::CONSTANT, material::ValueType::F1, {}, 0, {});
		material::AppendInstruction(ir, material::Op::CONSTANT, material::ValueType::F3, {}, 0, {});
		material::EmitArgs
		(
			ir,
			testCase.m_Op,
			testCase.m_Type,
			testCase.m_Arguments,
			testCase.m_ArgumentCount,
			testCase.m_Immediate,
			{}
		);

		std::string error;
		const bool isValid = material::ValidateIR(ir, &error);

		if (isValid || error.find("instruction %3") == std::string::npos)
		{
			std::printf("not rejected as expected: %s (%s)\n", testCase.m_Name, error.c_str());
			CHECK(false);
		}
	}
}

// The SURFACE op reads its arguments by position, and the MaterialX importer and exporter write the OpenPbrSurface
// inputs by position too: a reordered or retyped socket list in the .meta file must fail here,
// not become a silently wrong material.
TEST_CASE("SurfaceSocketOrderMatchesSurfaceFieldOrder")
{
	struct Field
	{
		material::SurfaceField m_Field;
		const char* m_Name;
		material::SocketType m_Type;
	};

	const Field fields[] =
	{
		{
			.m_Field = material::SurfaceField::BASE_COLOR,
			.m_Name = "base_color",
			.m_Type = material::SocketType::COLOR,
		},
		{
			.m_Field = material::SurfaceField::BASE_METALNESS,
			.m_Name = "base_metalness",
			.m_Type = material::SocketType::FLOAT,
		},
		{
			.m_Field = material::SurfaceField::SPECULAR_ROUGHNESS,
			.m_Name = "specular_roughness",
			.m_Type = material::SocketType::FLOAT,
		},
		{
			.m_Field = material::SurfaceField::SPECULAR_IOR,
			.m_Name = "specular_ior",
			.m_Type = material::SocketType::FLOAT,
		},
		{
			.m_Field = material::SurfaceField::EMISSION_COLOR,
			.m_Name = "emission_color",
			.m_Type = material::SocketType::COLOR,
		},
		{
			.m_Field = material::SurfaceField::GEOMETRY_NORMAL,
			.m_Name = "geometry_normal",
			.m_Type = material::SocketType::VEC3,
		},
		{
			.m_Field = material::SurfaceField::GEOMETRY_OPACITY,
			.m_Name = "geometry_opacity",
			.m_Type = material::SocketType::FLOAT,
		},
	};

	static_assert(sizeof(fields) / sizeof(fields[0]) == material::SURFACE_FIELD_COUNT);
	const u32 surface = material::FindNodeType(TestCatalog(), "OpenPbrSurface");
	REQUIRE(surface != material::INVALID_TYPE);
	REQUIRE(TestCatalog().m_InputCount[surface] == material::SURFACE_FIELD_COUNT);

	for (const Field& field : fields)
	{
		const u32 row = TestCatalog().m_InputBegin[surface] + static_cast<u32>(field.m_Field);
		CHECK(TestCatalog().m_Sockets.m_Name[row] == field.m_Name);
		CHECK(TestCatalog().m_Sockets.m_Type[row] == field.m_Type);
	}
}

// A SURFACE instruction whose arguments are in the wrong order (a type moved to another field) is rejected.
TEST_CASE("ValidateIRChecksSurfaceFieldTypes")
{
	// Values 0 (f1) and 1 (f3); the surface takes f3, f1, f1, f1, f3, f3, f1 in this order.
	const u32 inOrder[] = { 1, 0, 0, 0, 1, 1, 0 };
	const u32 swapped[] = { 0, 1, 0, 0, 1, 1, 0 };

	for (const bool isOrdered : { true, false })
	{
		material::IR ir;
		ir.m_Constants.push_back({});
		material::AppendInstruction(ir, material::Op::CONSTANT, material::ValueType::F1, {}, 0, {});
		material::AppendInstruction(ir, material::Op::CONSTANT, material::ValueType::F3, {}, 0, {});
		material::EmitArgs
		(
			ir,
			material::Op::SURFACE,
			material::ValueType::SURFACE,
			isOrdered ? inOrder : swapped,
			material::SURFACE_FIELD_COUNT,
			0,
			{}
		);

		const u32 outputArgument[] = { 2 };
		material::EmitArgs(ir, material::Op::OUTPUT, material::ValueType::NONE, outputArgument, 1, 0, {});

		std::string error;
		CHECK_MESSAGE(material::ValidateIR(ir, &error) == isOrdered, error.c_str());
	}
}

// A folded constant that is not finite (1e30 ^ 10) is a diagnostic on its source node; no HLSL is produced for it.
TEST_CASE("NonFiniteConstantIsADiagnosticOnItsNode")
{
	Fixture f;
	const graph::NodeHandle power = f.AddNode("Power");
	f.SetInputDefault(power, 0, 1e30f);
	f.SetInputDefault(power, 1, 10.0f);
	const graph::NodeHandle surface = f.AddNode("OpenPbrSurface");
	f.Link(power, 0, surface, 1);
	const graph::NodeHandle output = f.AddNode("MaterialOutput");
	f.Link(surface, 0, output, 0);
	REQUIRE(f.m_AllSucceeded);
	material::CompileRequest request
	{
		.m_Graph = &f.m_Graph,
		.m_Defaults = &f.m_Defaults,
		.m_Options = { .m_BakeDefaults = true },
	};

	jobs::JobSystem jobSystem(0);
	material::CompileResult result;
	material::CompileMaterials({ .m_Jobs = &jobSystem }, TestCatalog(), { &request, 1 }, { &result, 1 });
	CHECK(!result.m_IsOk);
	CHECK(result.m_Hlsl.empty());
	bool isOnPowerNode = false;

	for (const material::Diagnostic& diagnostic : result.m_Diagnostics)
	{
		isOnPowerNode |= diagnostic.m_Code == material::DiagnosticCode::NON_FINITE_CONSTANT && diagnostic.m_Node == power;
	}

	CHECK(isOnPowerNode);

	material::CompileResult inlineResult;
	material::CompileMaterials({}, TestCatalog(), { &request, 1 }, { &inlineResult, 1 });
	CHECK_FALSE(inlineResult.m_IsOk);
	REQUIRE_FALSE(inlineResult.m_Diagnostics.empty());
	CHECK(inlineResult.m_Diagnostics[0].m_Code == material::DiagnosticCode::NON_FINITE_CONSTANT);
}

TEST_CASE("PowerAndFresnelStayFiniteOnSingularInputs")
{
	// Power(0, -1), Power(0, 0), Power(-2, 0.5), and Fresnel(ior = -1) must all produce finite values.
	{
		Fixture f;
		const graph::NodeHandle power = f.AddNode("Power");
		f.SetInputDefault(power, 0, 0.0f);
		f.SetInputDefault(power, 1, -1.0f);
		const graph::NodeHandle surface = f.AddNode("OpenPbrSurface");
		f.Link(power, 0, surface, 1);
		const graph::NodeHandle output = f.AddNode("MaterialOutput");
		f.Link(surface, 0, output, 0);
		REQUIRE(f.m_AllSucceeded);
		material::IR ir;
		std::vector<material::Diagnostic> diagnostics;
		REQUIRE(material::Lower(f.m_Graph, TestCatalog(), f.m_Defaults, { .m_BakeDefaults = true }, ir, diagnostics));

		material::Optimize(ir);
		CHECK(material::CheckFiniteConstants(ir, diagnostics));
		std::vector<material::Vec4> values;
		material::MaterialSurface evaluated;
		material::Interpret(ir, {}, {}, values, &evaluated);
		CHECK(std::isfinite(evaluated.m_BaseMetalness));
		CHECK(evaluated.m_BaseMetalness == doctest::Approx(0.0f));
	}
	{
		Fixture f;
		const graph::NodeHandle fresnel = f.AddNode("Fresnel");
		f.SetInputDefault(fresnel, 0, -1.0f);
		const graph::NodeHandle surface = f.AddNode("OpenPbrSurface");
		f.Link(fresnel, 0, surface, 1);
		const graph::NodeHandle output = f.AddNode("MaterialOutput");
		f.Link(surface, 0, output, 0);
		REQUIRE(f.m_AllSucceeded);
		material::IR ir;
		std::vector<material::Diagnostic> diagnostics;
		REQUIRE(material::Lower(f.m_Graph, TestCatalog(), f.m_Defaults, { .m_BakeDefaults = true }, ir, diagnostics));

		material::Optimize(ir);
		CHECK(material::CheckFiniteConstants(ir, diagnostics));
		material::MaterialInputs inputs;
		inputs.m_Normal =
		{
			.x = 0.0f,
			.y = 0.0f,
			.z = 1.0f,
			.w = 0.0f,
		};

		inputs.m_ViewDirection =
		{
			.x = 0.0f,
			.y = 0.0f,
			.z = 1.0f,
			.w = 0.0f,
		};

		std::vector<material::Vec4> values;
		material::MaterialSurface evaluated;
		material::Interpret(ir, inputs, {}, values, &evaluated);
		CHECK(std::isfinite(evaluated.m_BaseMetalness));
	}
}

TEST_CASE("ABypassedMixPassesAAndNeverItsBlendFactor")
{
	constexpr u32 BASE_METALNESS_INPUT = 1;
	Fixture f;
	const graph::NodeHandle mix = f.AddNode("Mix");
	f.SetInputDefault(mix, 0, 0.3f); // factor
	f.SetInputDefault(mix, 1, 0.7f); // a
	const graph::NodeHandle surface = f.AddNode("OpenPbrSurface");
	f.Link(mix, 0, surface, BASE_METALNESS_INPUT);
	const graph::NodeHandle output = f.AddNode("MaterialOutput");
	f.Link(surface, 0, output, 0);
	REQUIRE(f.m_AllSucceeded);

	std::vector<u8> isBypassed(static_cast<size_t>(mix.m_Index) + 1, 0);
	isBypassed[mix.m_Index] = 1;
	material::IR ir;
	std::vector<material::Diagnostic> diagnostics;
	REQUIRE(material::Lower
	(
		f.m_Graph,
		TestCatalog(),
		f.m_Defaults,
		{ .m_BakeDefaults = true, .m_IsBypassed = isBypassed },
		ir,
		diagnostics
	));

	std::vector<material::Vec4> values;
	material::MaterialSurface evaluated;
	material::Interpret(ir, {}, {}, values, &evaluated);
	CHECK(evaluated.m_BaseMetalness == doctest::Approx(0.7f));
}

TEST_CASE("BypassedNodePassesThroughMatchingInput")
{
	Fixture f;
	const graph::NodeHandle mix = f.AddNode("MixColor");
	f.SetInputDefault(mix, 0, 1.0f); // factor = 1 -> selects B when active
	f.SetInputDefault(mix, 1, 0.2f, 0.4f, 0.6f); // A
	f.SetInputDefault(mix, 2, 0.9f, 0.1f, 0.1f); // B
	const graph::NodeHandle surface = f.AddNode("OpenPbrSurface");
	f.Link(mix, 0, surface, 0);
	const graph::NodeHandle output = f.AddNode("MaterialOutput");
	f.Link(surface, 0, output, 0);
	REQUIRE(f.m_AllSucceeded);

	// Active: Mix evaluates to B (0.9, 0.1, 0.1).
	{
		material::IR ir;
		std::vector<material::Diagnostic> diagnostics;
		REQUIRE(material::Lower(f.m_Graph, TestCatalog(), f.m_Defaults, { .m_BakeDefaults = true }, ir, diagnostics));

		std::vector<material::Vec4> values;
		material::MaterialSurface evaluated;
		material::Interpret(ir, {}, {}, values, &evaluated);
		CHECK(evaluated.m_BaseColor.x == doctest::Approx(0.9f));
		CHECK(evaluated.m_BaseColor.y == doctest::Approx(0.1f));
	}
	// Bypassed: Mix passes its first matching Color input (A: 0.2, 0.4, 0.6) straight through.
	{
		std::vector<u8> isBypassed(static_cast<size_t>(mix.m_Index) + 1, 0);
		isBypassed[mix.m_Index] = 1;
		material::IR ir;
		std::vector<material::Diagnostic> diagnostics;
		REQUIRE(material::Lower
		(
			f.m_Graph,
			TestCatalog(),
			f.m_Defaults,
			{ .m_BakeDefaults = true, .m_IsBypassed = isBypassed },
			ir,
			diagnostics
		));

		std::vector<material::Vec4> values;
		material::MaterialSurface evaluated;
		material::Interpret(ir, {}, {}, values, &evaluated);
		CHECK(evaluated.m_BaseColor.x == doctest::Approx(0.2f));
		CHECK(evaluated.m_BaseColor.y == doctest::Approx(0.4f));
		CHECK(evaluated.m_BaseColor.z == doctest::Approx(0.6f));
	}
}

namespace
{
	// A 2 x 2 RGBA8 test texture: red, green / blue, yellow (top row first).
	const u8 TEXELS[2 * 2 * 4] =
	{
		255,
		0,
		0,
		255,
		0,
		255,
		0,
		255,
		0,
		0,
		255,
		255,
		255,
		255,
		0,
		128,
	};

	// uv -> ImageTexture (scale 2, slot 2) -> base colour; returns the output node of the texture for diagnostics.
	graph::NodeHandle BuildTextured(Fixture& f)
	{
		const graph::NodeHandle uv = f.AddNode("TextureCoordinate");
		const graph::NodeHandle imageTexture = f.AddNode("ImageTexture");
		f.Link(uv, 0, imageTexture, 0);
		f.SetInputDefault(imageTexture, 1, 2.0f);
		f.SetInputDefault(imageTexture, 2, 2.0f);
		const graph::NodeHandle surface = f.AddNode("OpenPbrSurface");
		f.Link(imageTexture, 0, surface, 0);
		const graph::NodeHandle output = f.AddNode("MaterialOutput");
		f.Link(surface, 0, output, 0);

		return imageTexture;
	}

	void CheckSampledColor(const material::Vec4& actual, const material::Vec4& expected)
	{
		CHECK(IsNearlyEqual(actual.x, expected.x));
		CHECK(IsNearlyEqual(actual.y, expected.y));
		CHECK(IsNearlyEqual(actual.z, expected.z));
		CHECK(IsNearlyEqual(actual.w, expected.w));
	}
} // namespace

// A uv that is NaN, infinite or far beyond any texture samples a texel;
// the integer conversion of the coordinate is defined.
TEST_CASE("TextureSamplerSurvivesNonFiniteAndHugeUv")
{
	const material::RGBA8Image texture
	{
		.m_Rgba8 = TEXELS,
		.m_Width = 2,
		.m_Height = 2,
	};

	const f32 coordinates[] =
	{
		std::numeric_limits<f32>::quiet_NaN(),
		std::numeric_limits<f32>::infinity(),
		-std::numeric_limits<f32>::infinity(),
		std::numeric_limits<f32>::max(),
		-std::numeric_limits<f32>::max(),
	};

	for (const f32 coordinate : coordinates)
	{
		const material::Vec4 color = material::SampleTexture(texture, coordinate, 0.5f);
		CHECK((std::isfinite(color.x) && color.x >= 0.0f && color.x <= 1.0f));
		const material::Vec4 other = material::SampleTexture(texture, 0.5f, coordinate);
		CHECK((std::isfinite(other.y) && other.y >= 0.0f && other.y <= 1.0f));
	}
}

// A NaN coordinate samples the first texel (the same as the coordinate at the first texel's centre), not a random one.
TEST_CASE("TextureSamplerReadsTheFirstTexelForANaNCoordinate")
{
	const material::RGBA8Image texture
	{
		.m_Rgba8 = TEXELS,
		.m_Width = 2,
		.m_Height = 2,
	};

	constexpr f32 FIRST_TEXEL_CENTER = 0.25f; // texel 0 of 2 is centred at (0 + 0.5) / 2
	const f32 notANumber = std::numeric_limits<f32>::quiet_NaN();
	const material::Vec4 expected = material::SampleTexture(texture, FIRST_TEXEL_CENTER, FIRST_TEXEL_CENTER);
	const material::Vec4 actual = material::SampleTexture(texture, notANumber, notANumber);
	CHECK((actual.x == expected.x && actual.y == expected.y && actual.z == expected.z && actual.w == expected.w));
}

// A NaN coordinate counts as texel coordinate 0; an infinite or huge one is clamped to an even texel count, which wraps to
// texel 0 with no fraction. Every such uv therefore samples exactly the texels a coordinate of 0 reads.
TEST_CASE("TextureSamplerGivesExactTexelsForNonFiniteAndHugeUv")
{
	const material::RGBA8Image texture
	{
		.m_Rgba8 = TEXELS,
		.m_Width = 2,
		.m_Height = 2,
	};

	const f32 coordinates[] =
	{
		std::numeric_limits<f32>::quiet_NaN(),
		std::numeric_limits<f32>::infinity(),
		-std::numeric_limits<f32>::infinity(),
		std::numeric_limits<f32>::max(),
		-std::numeric_limits<f32>::max(),
		1.0e30f,
		-1.0e30f,
	};

	// Texel 0 is red (1, 0, 0, 1), the texel to its right green, the texel below blue (0, 0, 1, 1).
	constexpr f32 HALF = 0.5f;
	const material::Vec4 red =
	{
		.x = 1.0f,
		.y = 0.0f,
		.z = 0.0f,
		.w = 1.0f,
	};

	const material::Vec4 redBlueMix =
	{
		.x = HALF,
		.y = 0.0f,
		.z = HALF,
		.w = 1.0f,
	};

	const material::Vec4 redGreenMix =
	{
		.x = HALF,
		.y = HALF,
		.z = 0.0f,
		.w = 1.0f,
	};

	for (const f32 coordinate : coordinates)
	{
		// u picks column 0 exactly; v = 0.5 blends the first column's two rows: red and blue.
		CheckSampledColor(material::SampleTexture(texture, coordinate, HALF), redBlueMix);
		// v picks row 0 exactly; u = 0.5 blends the first row's two columns: red and green.
		CheckSampledColor(material::SampleTexture(texture, HALF, coordinate), redGreenMix);
		// Both pick texel 0.
		CheckSampledColor(material::SampleTexture(texture, coordinate, coordinate), red);
	}

	// An infinite coordinate gives the same result as the largest finite one.
	const material::Vec4 infinite = material::SampleTexture(texture, std::numeric_limits<f32>::infinity(), HALF);
	const material::Vec4 largest = material::SampleTexture(texture, std::numeric_limits<f32>::max(), HALF);
	CHECK(infinite.x == largest.x);
	CHECK(infinite.y == largest.y);
	CHECK(infinite.z == largest.z);
	CHECK(infinite.w == largest.w);
}

TEST_CASE("TextureOpSamplesItsSlot")
{
	// Sampler by hand: texel centres at 0.25 / 0.75; (0.5, 0.25) lies halfway between red and green on the top row;
	// (0.5, 0.5) is the average of all four; (1.25, -0.75) wraps to (0.25, 0.25) = red; empty texture = white.
	const material::RGBA8Image texture
	{
		.m_Rgba8 = TEXELS,
		.m_Width = 2,
		.m_Height = 2,
	};

	const material::Vec4 top = material::SampleTexture(texture, 0.5f, 0.25f);
	CHECK((IsNearlyEqual(top.x, 0.5f) && IsNearlyEqual(top.y, 0.5f) && top.z == 0.0f && IsNearlyEqual(top.w, 1.0f)));

	const material::Vec4 mid = material::SampleTexture(texture, 0.5f, 0.5f);
	CHECK((IsNearlyEqual(mid.x, 0.5f) && IsNearlyEqual(mid.y, 0.5f) && IsNearlyEqual(mid.z, 0.25f)));

	CHECK(IsNearlyEqual(mid.w, (3.0f + 128.0f / 255.0f) / 4.0f));
	const material::Vec4 wrapped = material::SampleTexture(texture, 1.25f, -0.75f);
	CHECK((IsNearlyEqual(wrapped.x, 1.0f) && wrapped.y == 0.0f && wrapped.z == 0.0f));
	const material::Vec4 white = material::SampleTexture(material::RGBA8Image{}, 0.3f, 0.7f);
	CHECK((white.x == 1.0f && white.y == 1.0f && white.z == 1.0f && white.w == 1.0f));

	for (bool bake : { false, true })
	{
		Fixture f;
		BuildTextured(f);
		REQUIRE(f.m_AllSucceeded);
		material::IR ir;
		std::vector<material::Diagnostic> diagnostics;
		REQUIRE(material::Lower(f.m_Graph, TestCatalog(), f.m_Defaults, { .m_BakeDefaults = bake }, ir, diagnostics));

		material::Optimize(ir);
		std::string error;
		CHECK_MESSAGE(material::ValidateIR(ir, &error), error.c_str());
		u32 textures = 0;

		for (u32 i = 0; i < ir.Count(); ++i)
		{
			if (ir.m_Op[i] == material::Op::TEXTURE)
			{
				++textures;
				CHECK((ir.m_Immediate[i] == 2 && ir.m_Type[i] == material::ValueType::F3));
			}
		}

		CHECK(textures == 1); // not folded, even with constant uv inputs

		if (bake)
		{
			CHECK(MatchesGolden("TextureBaked.opt.ir", material::DumpIR(ir)));
			CHECK(MatchesGolden
			(
				"TextureBaked.hlsl",
				material::EmitHLSL(ir, { .m_HasSwatchEntry = false, .m_DeclareTextures = true })
			));
		}

		// uv (0.25, 0.125) * scale 2 = (0.5, 0.25): halfway between red and green. The texture sits in slot 2 only.
		material::RGBA8Image slots[material::TEXTURE_SLOT_COUNT] = {};
		slots[2] = texture;
		material::MaterialInputs inputSlot;
		inputSlot.m_Uv =
		{
			.x = 0.25f,
			.y = 0.125f,
			.z = 0.0f,
			.w = 0.0f,
		};

		inputSlot.m_Normal =
		{
			.x = 0.0f,
			.y = 0.0f,
			.z = 1.0f,
			.w = 0.0f,
		};

		inputSlot.m_Textures = slots;
		std::vector<material::Vec4> values;
		material::MaterialSurface surface;
		material::Interpret(ir, inputSlot, {}, values, &surface);
		CHECK
		(
			(IsNearlyEqual(surface.m_BaseColor.x, 0.5f) &&
				IsNearlyEqual(surface.m_BaseColor.y, 0.5f) &&
				surface.m_BaseColor.z == 0.0f)
		);

		CHECK(surface.m_BaseColor.w == 0.0f); // colour = F3: alpha masked off

		inputSlot.m_Textures = nullptr; // nothing bound: white, like the renderer's empty slots
		material::Interpret(ir, inputSlot, {}, values, &surface);
		CHECK((surface.m_BaseColor.x == 1.0f && surface.m_BaseColor.y == 1.0f && surface.m_BaseColor.z == 1.0f));
	}

	// HLSL: the call names the slot; declarations only on request, guarded for a host that declares them too.
	Fixture f;
	BuildTextured(f);
	material::IR ir;
	std::vector<material::Diagnostic> diagnostics;
	REQUIRE(material::Lower(f.m_Graph, TestCatalog(), f.m_Defaults, {}, ir, diagnostics));
	material::Optimize(ir);
	const std::string plain = material::EmitHLSL(ir);
	CHECK(plain.find("prism_texture(2, ") != std::string::npos);
	CHECK(plain.find("register(t0, space2)") == std::string::npos);
	const std::string declared = material::EmitHLSL(ir, { .m_DeclareTextures = true });
	CHECK(declared.find("Texture2D g_Texture2 : register(t2, space2)") != std::string::npos);
	CHECK(declared.find("SamplerState g_Sampler2 : register(s2, space2)") != std::string::npos);
	CHECK(declared.find("#ifndef PRISMLAB_TEXTURE_SLOTS_DECLARED") != std::string::npos);
}

// The message is for a material without the node. A node that is there but has an error, or gets nothing because another
// node has one, must not be reported as missing on top of the real error.
TEST_CASE("AnOutputNodeWithAnErrorBeforeItIsNotReportedAsMissing")
{
	Fixture unlinked;
	unlinked.AddNode("MaterialOutput");
	material::IR ir;
	std::vector<material::Diagnostic> diagnostics;
	CHECK(!material::Lower(unlinked.m_Graph, TestCatalog(), unlinked.m_Defaults, {}, ir, diagnostics));
	CHECK(HasCode(diagnostics, material::DiagnosticCode::REQUIRED_INPUT_UNLINKED));
	CHECK(!HasCode(diagnostics, material::DiagnosticCode::NO_OUTPUT));
	CHECK(material::CountErrorDiagnostics(diagnostics) == 1);

	Fixture linkedSlot;
	const graph::NodeHandle texture = BuildTextured(linkedSlot);
	const graph::NodeHandle value = linkedSlot.AddNode("Value");
	linkedSlot.Link(value, 0, texture, 2);
	REQUIRE(linkedSlot.m_AllSucceeded);
	diagnostics.clear();
	CHECK(!material::Lower(linkedSlot.m_Graph, TestCatalog(), linkedSlot.m_Defaults, {}, ir, diagnostics));
	CHECK(HasCode(diagnostics, material::DiagnosticCode::NOT_CONSTANT));
	CHECK(!HasCode(diagnostics, material::DiagnosticCode::NO_OUTPUT));
}

TEST_CASE("TextureSlotMustBeTyped")
{
	Fixture f; // a link into the slot input: NOT_CONSTANT on that node and slot
	const graph::NodeHandle tex = BuildTextured(f);
	const graph::NodeHandle value = f.AddNode("Value");
	f.Link(value, 0, tex, 2);
	REQUIRE(f.m_AllSucceeded);
	material::IR ir;
	std::vector<material::Diagnostic> diagnostics;
	CHECK
	(
		(!material::Lower(f.m_Graph, TestCatalog(), f.m_Defaults, {}, ir, diagnostics) &&
			HasCode(diagnostics, material::DiagnosticCode::NOT_CONSTANT))
	);

	CHECK((!diagnostics.empty() && diagnostics[0].m_Node == tex && diagnostics[0].m_Slot == 2));

	Fixture clampFixture; // slot 9 clamps to the last slot; the slot never becomes a parameter
	const graph::NodeHandle t2 = BuildTextured(clampFixture);
	clampFixture.SetInputDefault(t2, 2, 9.0f);
	material::IR ir2;
	std::vector<material::Diagnostic> diags2;
	REQUIRE(material::Lower(clampFixture.m_Graph, TestCatalog(), clampFixture.m_Defaults, {}, ir2, diags2));
	u32 textureCount = 0;

	for (u32 i = 0; i < ir2.Count(); ++i)
	{
		if (ir2.m_Op[i] == material::Op::TEXTURE)
		{
			++textureCount;
			CHECK(ir2.m_Immediate[i] == material::TEXTURE_SLOT_COUNT - 1);
		}
	}

	REQUIRE(textureCount > 0); // without a sample the check above would pass on nothing

	for (const material::SourceRef& p : ir2.m_ParameterSource)
	{
		CHECK(!(p.m_Node == t2 && p.m_Slot == 2));
	}

	// A slot that is not a finite number: no integer to convert it to, so a diagnostic on that node and slot.
	const f32 badSlots[] =
	{
		std::numeric_limits<f32>::quiet_NaN(),
		std::numeric_limits<f32>::infinity(),
	};

	for (const f32 badSlot : badSlots)
	{
		Fixture badFixture;
		const graph::NodeHandle t3 = BuildTextured(badFixture);
		badFixture.SetInputDefault(t3, 2, badSlot);
		material::IR ir3;
		std::vector<material::Diagnostic> diags3;
		CHECK(!material::Lower(badFixture.m_Graph, TestCatalog(), badFixture.m_Defaults, {}, ir3, diags3));
		REQUIRE(HasCode(diags3, material::DiagnosticCode::NON_FINITE_CONSTANT));
		CHECK((diags3[0].m_Node == t3 && diags3[0].m_Slot == 2));
	}
}

// A typed slot outside 0..3 is moved to the nearest slot: the compile still succeeds and says so with one WARNING that
// names the node and the input; a slot inside the range says nothing.
TEST_CASE("TextureSlotOutOfRangeIsAWarningNotAnError")
{
	const f32 outOfRange[] = { 9.0f, -2.0f };

	for (const f32 typedSlot : outOfRange)
	{
		Fixture f;
		const graph::NodeHandle texture = BuildTextured(f);
		f.SetInputDefault(texture, 2, typedSlot);
		material::IR ir;
		std::vector<material::Diagnostic> diagnostics;
		const bool isLowered = material::Lower(f.m_Graph, TestCatalog(), f.m_Defaults, {}, ir, diagnostics);
		CHECK(isLowered);
		REQUIRE(diagnostics.size() == 1);
		CHECK(diagnostics[0].m_Code == material::DiagnosticCode::TEXTURE_SLOT_CLAMPED);
		CHECK(diagnostics[0].m_Severity == material::DiagnosticSeverity::WARNING);
		CHECK(diagnostics[0].m_Node == texture);
		CHECK(diagnostics[0].m_Slot == 2);
		CHECK(diagnostics[0].m_Message.find("'slot'") != std::string::npos);
		CHECK(material::CountErrorDiagnostics(diagnostics) == 0);
	}

	for (const f32 typedSlot : { 0.0f, 3.0f })
	{
		Fixture f;
		const graph::NodeHandle texture = BuildTextured(f);
		f.SetInputDefault(texture, 2, typedSlot);
		material::IR ir;
		std::vector<material::Diagnostic> diagnostics;
		const bool isLowered = material::Lower(f.m_Graph, TestCatalog(), f.m_Defaults, {}, ir, diagnostics);
		CHECK(isLowered);
		CHECK(diagnostics.empty());
	}
}

// An error still fails Lower and is counted as an error, also when a warning sits beside it.
TEST_CASE("LowerStillFailsOnAnErrorBesideAWarning")
{
	Fixture f;
	const graph::NodeHandle first = BuildTextured(f);
	f.SetInputDefault(first, 2, 9.0f); // the warning
	const graph::NodeHandle second = f.AddNode("ImageTexture");
	const graph::NodeHandle value = f.AddNode("Value");
	f.Link(value, 0, second, 2); // the error: a link into the compile-time slot
	REQUIRE(f.m_AllSucceeded);
	material::IR ir;
	std::vector<material::Diagnostic> diagnostics;
	const bool isLowered = material::Lower(f.m_Graph, TestCatalog(), f.m_Defaults, {}, ir, diagnostics);
	CHECK(!isLowered);
	CHECK(diagnostics.size() == 2);
	CHECK(material::CountErrorDiagnostics(diagnostics) == 1);

	u32 warningCount = 0;

	for (const material::Diagnostic& diagnostic : diagnostics)
	{
		const bool isWarning = diagnostic.m_Severity == material::DiagnosticSeverity::WARNING;
		warningCount += isWarning ? 1u : 0u;

		if (diagnostic.m_Code == material::DiagnosticCode::NOT_CONSTANT)
		{
			CHECK(diagnostic.m_Severity == material::DiagnosticSeverity::ERROR);
		}
	}

	CHECK(warningCount == 1);
}

// Extract entry point and descriptor decorations while checking the instruction stream bounds.
namespace
{
	struct SPIRVInterface
	{
		bool m_Valid = false;
		std::set<std::pair<u32, std::string>> m_Entries;
		std::set<std::tuple<u32, u32, u32>> m_Bindings;
	};

	SPIRVInterface ReadSPIRVInterface(const std::vector<u8>& blob)
	{
		SPIRVInterface result;

		if (blob.size() < 20 || blob.size() % 4)
		{
			return result;
		}

		std::vector<u32> words(blob.size() / 4);
		std::memcpy(words.data(), blob.data(), blob.size());

		if (words[0] != 0x07230203)
		{
			return result;
		}

		std::map<u32, std::pair<u32, u32>> decorations;
		std::map<u32, u32> storageClasses;

		for (size_t i = 5; i < words.size();)
		{
			const u32 count = words[i] >> 16, op = words[i] & 0xffff;

			if (!count || i + count > words.size())
			{
				return result;
			}

			if (op == 15 && count >= 4)
			{
				const char* name = reinterpret_cast<const char*>(&words[i + 3]);
				const size_t capacity = (count - 3) * sizeof(u32);
				const void* end = std::memchr(name, 0, capacity);

				if (!end)
				{
					return result;
				}

				result.m_Entries.emplace(words[i + 1], std::string(name, static_cast<const char*>(end)));
			}

			if (op == 59 && count >= 4)
			{
				storageClasses[words[i + 2]] = words[i + 3];
			}

			if (op == 71 && count >= 4 && (words[i + 2] == 33 || words[i + 2] == 34))
			{
				auto [it, inserted] = decorations.try_emplace(words[i + 1], ~0u, ~0u);
				MARK_UNUSED(inserted);

				if (words[i + 2] == 34)
				{
					it->second.first = words[i + 3];
				}
				else
				{
					it->second.second = words[i + 3];
				}
			}

			i += count;
		}

		for (const auto& [id, binding] : decorations)
		{
			if (binding.first != ~0u && binding.second != ~0u)
			{
				const auto variable = storageClasses.find(id);

				if (variable == storageClasses.end())
				{
					return result;
				}

				result.m_Bindings.emplace(binding.first, binding.second, variable->second);
			}
		}

		result.m_Valid = true;

		return result;
	}
} // namespace

TEST_CASE("DXCAndGlslangCompileMaterialGraphWithMatchingInterface")
{
	if (material::FindDXC().empty())
	{
		SkipWithoutDXC();

		return;
	}

	REQUIRE_MESSAGE(material::IsGlslangBuilt(), "glslang is required for compiler parity");
	Fixture fixture;
	BuildFullGraph(fixture);
	REQUIRE(fixture.m_AllSucceeded);
	material::IR ir;
	std::vector<material::Diagnostic> diagnostics;
	REQUIRE(material::Lower(fixture.m_Graph, TestCatalog(), fixture.m_Defaults, {}, ir, diagnostics));
	material::Optimize(ir);
	material::ShaderRequest request;
	request.m_Hlsl = material::EmitHLSL(ir);
	const auto glslang = material::CompileGlslang(request);
	REQUIRE_MESSAGE(glslang.m_IsOk, glslang.m_Message);
	jobs::JobSystem jobs(1);
	material::ShaderService* service = material::ShaderServiceCreate({ .m_UseInProcessCompiler = false }, &jobs);
	material::SubmitShader(*service, request);
	material::WaitIdle(*service);
	material::ShaderResult dxc;
	const bool found = material::QueryShader(*service, request.m_Key, request.m_Target, &dxc);
	material::ShaderServiceDestroy(service);
	REQUIRE(found);
	REQUIRE_MESSAGE(dxc.m_State == material::ShaderState::READY, dxc.m_Error);
	const SPIRVInterface a = ReadSPIRVInterface(dxc.m_Blob);
	const SPIRVInterface b = ReadSPIRVInterface(glslang.m_Blob);
	REQUIRE(a.m_Valid);
	REQUIRE(b.m_Valid);
	CHECK(a.m_Entries == b.m_Entries);
	CHECK(a.m_Entries.count({ 4, request.m_EntryPoint }) == 1);
	CHECK(a.m_Bindings == b.m_Bindings);
	CHECK_FALSE(a.m_Bindings.empty());
}

TEST_CASE("DXCCompilesDxilAndSPIRVWithCache")
{
	const std::string dxc = material::FindDXC();

	if (dxc.empty())
	{
		SkipWithoutDXC();

		return;
	}

	Fixture f;
	BuildFullGraph(f);
	material::IR ir;
	std::vector<material::Diagnostic> diagnostics;
	REQUIRE(material::Lower(f.m_Graph, TestCatalog(), f.m_Defaults, {}, ir, diagnostics));
	material::Optimize(ir);
	const std::string hlsl = material::EmitHLSL(ir);
	// A folder per run, so parallel runs (CTest jobs) do not delete each other's cache.
	std::random_device entropy;
	const fs::path cache = fs::temp_directory_path() / ("prismlab_material_tests_cache_" + std::to_string(entropy()));

	std::error_code ec;
	fs::remove_all(cache, ec);
	jobs::JobSystem jobSystem(1);
	material::ShaderService* service = material::ShaderServiceCreate({ .m_CacheDirectory = cache.string() }, &jobSystem);

	for (material::ShaderTarget target : { material::ShaderTarget::DXIL, material::ShaderTarget::SPIRV })
	{
		material::SubmitShader
		(
			*service,
			{
				.m_Key = { .m_Material = 1 },
				.m_Hlsl = hlsl,
				.m_Target = target,
			}
		);
	}

	material::WaitIdle(*service);

	for (material::ShaderTarget target : { material::ShaderTarget::DXIL, material::ShaderTarget::SPIRV })
	{
		material::ShaderResult r;
		REQUIRE(material::QueryShader(*service, { .m_Material = 1 }, target, &r));
		CHECK_MESSAGE(r.m_State == material::ShaderState::READY, r.m_Error.c_str());
		CHECK(r.m_Blob.size() > 100);
		CHECK(r.m_CompileMilliseconds > 0.0f);

		if (target == material::ShaderTarget::SPIRV && r.m_Blob.size() >= 4)
		{
			// SPIR-V magic
			CHECK((r.m_Blob[0] == 0x03 && r.m_Blob[1] == 0x02 && r.m_Blob[2] == 0x23 && r.m_Blob[3] == 0x07));
		}
	}

	// Reuse the same slot: a cache hit must discard the previous compile's timing.
	material::SubmitShader
	(
		*service,
		{
			.m_Key = { .m_Material = 1 },
			.m_Hlsl = hlsl,
			.m_Target = material::ShaderTarget::SPIRV,
		}
	);

	material::ShaderResult sameSlot;
	REQUIRE(material::QueryShader(*service, { .m_Material = 1 }, material::ShaderTarget::SPIRV, &sameSlot));
	CHECK(sameSlot.m_IsFromCache);
	CHECK(sameSlot.m_CompileMilliseconds == 0.0f);

	// Same text again (another key): served from the cache, no DXC run.
	material::SubmitShader
	(
		*service,
		{
			.m_Key = { .m_Material = 2 },
			.m_Hlsl = hlsl,
			.m_Target = material::ShaderTarget::SPIRV,
		}
	);

	material::ShaderResult again;
	material::QueryShader(*service, { .m_Material = 2 }, material::ShaderTarget::SPIRV, &again);
	CHECK((again.m_State == material::ShaderState::READY && again.m_IsFromCache));

	// Broken HLSL: FAILED with DXC's message, the last good blob stays.
	material::SubmitShader
	(
		*service,
		{
			.m_Key = { .m_Material = 1 },
			.m_Hlsl = hlsl + "\n#error broken on purpose\n",
			.m_Target = material::ShaderTarget::SPIRV,
		}
	);

	material::WaitIdle(*service);
	material::ShaderResult failed;
	material::QueryShader(*service, { .m_Material = 1 }, material::ShaderTarget::SPIRV, &failed);
	CHECK(failed.m_State == material::ShaderState::FAILED);
	CHECK(failed.m_Error.find("broken on purpose") != std::string::npos);
	CHECK(!failed.m_Blob.empty());

	// Supersede: a burst of edits on one key; only the last result is kept, earlier ones are cancelled or dropped.
	for (int i = 0; i < 6; ++i)
	{
		material::SubmitShader
		(
			*service,
			{
				.m_Key = { .m_Material = 3 },
				.m_Hlsl = hlsl + "\n// edit " + std::to_string(i) + "\n",
				.m_Target = material::ShaderTarget::DXIL,
			}
		);
	}

	material::WaitIdle(*service);
	material::ShaderResult last;
	material::QueryShader(*service, { .m_Material = 3 }, material::ShaderTarget::DXIL, &last);
	CHECK(last.m_State == material::ShaderState::READY);
	CHECK
	(
		last.m_Hash ==
		material::ShaderHash
		(
			*service,
			{
				.m_Key = { .m_Material = 3 },
				.m_Hlsl = hlsl + "\n// edit 5\n",
				.m_Target = material::ShaderTarget::DXIL,
			}
		)
	);

	const material::ShaderServiceStats stats = material::Stats(*service);
	CHECK(stats.m_Cancelled >= 1);

	// A textured material with its own texture declarations (set 2) compiles to both targets.
	{
		Fixture texturedFixture;
		BuildTextured(texturedFixture);
		material::IR tir;
		std::vector<material::Diagnostic> tdiags;
		REQUIRE(material::Lower(texturedFixture.m_Graph, TestCatalog(), texturedFixture.m_Defaults, {}, tir, tdiags));

		material::Optimize(tir);
		const std::string textured = material::EmitHLSL(tir, { .m_DeclareTextures = true });

		for (material::ShaderTarget target : { material::ShaderTarget::DXIL, material::ShaderTarget::SPIRV })
		{
			material::SubmitShader
			(
				*service,
				{
					.m_Key = { .m_Material = 4 },
					.m_Hlsl = textured,
					.m_Target = target,
				}
			);
		}

		material::WaitIdle(*service);

		for (material::ShaderTarget target : { material::ShaderTarget::DXIL, material::ShaderTarget::SPIRV })
		{
			material::ShaderResult r;
			REQUIRE(material::QueryShader(*service, { .m_Material = 4 }, target, &r));
			CHECK_MESSAGE(r.m_State == material::ShaderState::READY, r.m_Error.c_str());
		}
	}
	material::ShaderServiceDestroy(service);
	// Both compiles ran as blocking jobs of the job system, not on a thread of the service.
	CHECK(jobs::GetJobStats(jobSystem).m_BlockingExecutedCount >= 2);

	// A new service finds the blobs on disk.
	service = material::ShaderServiceCreate({ .m_CacheDirectory = cache.string() }, &jobSystem);
	material::SubmitShader
	(
		*service,
		{
			.m_Key = { .m_Material = 9 },
			.m_Hlsl = hlsl,
			.m_Target = material::ShaderTarget::DXIL,
		}
	);

	material::ShaderResult disk;
	material::QueryShader(*service, { .m_Material = 9 }, material::ShaderTarget::DXIL, &disk);
	CHECK((disk.m_State == material::ShaderState::READY && disk.m_IsFromCache));
	material::ShaderServiceDestroy(service);
	fs::remove_all(cache, ec);
}

TEST_CASE("ShaderDiskCacheWorksInAFolderWithANonAsciiName")
{
	const std::string dxc = material::FindDXC();

	if (dxc.empty())
	{
		SkipWithoutDXC();

		return;
	}

	Fixture f;
	BuildFullGraph(f);
	material::IR ir;
	std::vector<material::Diagnostic> diagnostics;
	REQUIRE(material::Lower(f.m_Graph, TestCatalog(), f.m_Defaults, {}, ir, diagnostics));
	material::Optimize(ir);
	const std::string hlsl = material::EmitHLSL(ir);
	// u-umlaut: not ASCII, so the ANSI and the UTF-8 spelling of the path differ on Windows.
	std::random_device entropy;
	const std::u8string name = u8"prismlab_material_tests_\u00fcber_";
	const fs::path cache = fs::temp_directory_path() / (fs::path(name) += std::to_string(entropy()));

	std::error_code ec;
	fs::remove_all(cache, ec);
	jobs::JobSystem jobSystem(1);
	const std::u8string cacheUtf8 = cache.u8string(); // the service takes UTF-8
	const std::string cacheText(cacheUtf8.begin(), cacheUtf8.end());
	material::ShaderService* service = material::ShaderServiceCreate({ .m_CacheDirectory = cacheText }, &jobSystem);
	material::SubmitShader
	(
		*service,
		{
			.m_Key = { .m_Material = 1 },
			.m_Hlsl = hlsl,
			.m_Target = material::ShaderTarget::SPIRV,
		}
	);

	material::WaitIdle(*service);
	material::ShaderServiceDestroy(service);

	// A new service finds the blob that the first one wrote into the non-ASCII folder.
	service = material::ShaderServiceCreate({ .m_CacheDirectory = cacheText }, &jobSystem);
	material::SubmitShader
	(
		*service,
		{
			.m_Key = { .m_Material = 2 },
			.m_Hlsl = hlsl,
			.m_Target = material::ShaderTarget::SPIRV,
		}
	);

	material::ShaderResult result;
	REQUIRE(material::QueryShader(*service, { .m_Material = 2 }, material::ShaderTarget::SPIRV, &result));
	CHECK((result.m_State == material::ShaderState::READY && result.m_IsFromCache));
	material::ShaderServiceDestroy(service);
	fs::remove_all(cache, ec);
}

// The cache folder is given as UTF-8 (ShaderServiceDesc::m_CacheDirectory). The name here holds Greek and Han characters,
// which are outside the system code page: reading its bytes as ANSI would create a folder with another name.
TEST_CASE("ShaderServiceTakesTheCacheFolderAsUtf8")
{
	std::random_device entropy;
	const std::u8string name = u8"prismlab_shader_utf8_\u03a9\u65e5\u672c_";
	const fs::path cache = fs::temp_directory_path() / (fs::path(name) += std::to_string(entropy()));
	const std::u8string utf8Text = cache.u8string();
	const std::string utf8Path(utf8Text.begin(), utf8Text.end());
	std::error_code ec;
	fs::remove_all(cache, ec);
	material::ShaderService* service = material::ShaderServiceCreate
	(
		{
			.m_CacheDirectory = utf8Path,
			.m_DXCPath = "prismlab_no_such_dxc",
			.m_UseInProcessCompiler = false,
		},
		nullptr
	);

	CHECK(fs::is_directory(cache, ec));
	material::ShaderServiceDestroy(service);
	fs::remove_all(cache, ec);
}

#ifdef _WIN32
namespace
{
	// Hides the installed DXC from FindDXC for its lifetime: a machine without the Vulkan SDK.
	struct WithoutInstalledDXC
	{
		static constexpr const wchar_t* NAMES[] = { L"PRISMLAB_DXC", L"VULKAN_SDK", L"PATH" };
		std::wstring m_Values[std::size(NAMES)];

		WithoutInstalledDXC()
		{
			for (std::size_t i = 0; i < std::size(NAMES); ++i)
			{
				const DWORD length = GetEnvironmentVariableW(NAMES[i], nullptr, 0);
				m_Values[i].resize(length);
				m_Values[i].resize(GetEnvironmentVariableW(NAMES[i], m_Values[i].data(), length));
				SetEnvironmentVariableW(NAMES[i], nullptr);
			}
		}

		~WithoutInstalledDXC()
		{
			for (std::size_t i = 0; i < std::size(NAMES); ++i)
			{
				SetEnvironmentVariableW(NAMES[i], m_Values[i].empty() ? nullptr : m_Values[i].c_str());
			}
		}
	};
} // namespace

// A PATH entry such as "." or "bin" names another folder whenever the current one changes: its dxc is not started.
TEST_CASE("ACompilerInARelativeEntryOfThePathIsNotUsed")
{
	std::random_device entropy;
	const fs::path folder = "RelativeCompiler" + std::to_string(entropy());
	std::error_code ec;
	REQUIRE(fs::create_directories(folder, ec));
	std::ofstream(folder / "dxc.exe").close();

	{
		const WithoutInstalledDXC withoutInstalledDXC;
		SetEnvironmentVariableW(L"PATH", folder.c_str());
		CHECK(material::FindDXC().empty());
		SetEnvironmentVariableW(L"PATH", fs::absolute(folder).c_str());
		CHECK(!material::FindDXC().empty());
	}

	fs::remove_all(folder, ec);
}

// The release archive holds dxcompiler.dll beside the editor. Without the Vulkan SDK it is the only compiler for Direct3D 12.
TEST_CASE("TheCompilerPackedBesideTheProgramCompilesDXILWithoutAnInstalledDXC")
{
	const std::string dxc = material::FindDXC();

	if (dxc.empty())
	{
		SkipWithoutDXC();

		return;
	}

	// The dxc of a Windows SDK can be on the PATH while the header that this build needs for the packed one is missing.
	if (!material::IsDXCLibraryBuilt())
	{
		std::printf("  skipped: the in-process DXC API is not available in this build\n");
		engine::test::MarkTestSkipped();

		return;
	}

	std::random_device entropy;
	const fs::path folder = fs::temp_directory_path() / ("prismlab_packed_compiler_" + std::to_string(entropy()));
	const std::u8string dxcText(dxc.begin(), dxc.end());
	std::error_code ec;
	fs::create_directories(folder, ec);
	REQUIRE(fs::copy_file(fs::path(dxcText).parent_path() / "dxcompiler.dll", folder / "dxcompiler.dll", ec));
	const std::u8string folderText = folder.u8string();

	{
		const WithoutInstalledDXC withoutInstalledDXC;
		REQUIRE(material::FindDXC().empty());
		jobs::JobSystem jobSystem(1);
		material::ShaderService* service = material::ShaderServiceCreate
		(
			{
				.m_DxilFolder = material::FindDxilFolder(),
				.m_PackagedCompilerFolder = std::string(folderText.begin(), folderText.end()),
			},
			&jobSystem
		);

		for (const material::ShaderTarget target : { material::ShaderTarget::DXIL, material::ShaderTarget::SPIRV })
		{
			material::ShaderRequest request;
			request.m_Key = { .m_Material = 1 };
			request.m_Target = target;
			request.m_EntryPoint = "PSMain";
			request.m_Hlsl = "float4 PSMain() : SV_Target0 { return float4(1.0, 0.5, 0.25, 1.0); }";
			material::SubmitShader(*service, request);
			material::WaitIdle(*service);
			material::ShaderResult result;
			REQUIRE(material::QueryShader(*service, request.m_Key, target, &result));
			CHECK_MESSAGE(result.m_State == material::ShaderState::READY, result.m_Error);
		}

		material::ShaderServiceDestroy(service);
	}

	fs::remove_all(folder, ec);
}

// The DXC fallback starts a child process: its path, its arguments and its output files must survive a folder name that the
// system code page cannot spell. The stand-in is a copy of cmd.exe named dxc.exe in such a folder; it fails on the DXC
// arguments, but it must START (a narrow CreateProcess would report "cannot start" because it sees a different name).
TEST_CASE("DXCFallbackProcessStartsFromAFolderTheCodePageCannotSpell")
{
	std::random_device entropy;
	const std::u8string name = u8"prismlab_dxc_utf8_\u03a9\u65e5\u672c_";
	const fs::path folder = fs::temp_directory_path() / (fs::path(name) += std::to_string(entropy()));
	std::error_code ec;
	fs::create_directories(folder, ec);
	REQUIRE(fs::is_directory(folder, ec));
	const char* const systemRoot = std::getenv("SystemRoot");
	REQUIRE(systemRoot != nullptr);
	const fs::path standIn = folder / "dxc.exe";
	REQUIRE(fs::copy_file(fs::path(systemRoot) / "System32" / "cmd.exe", standIn, ec));
	const std::u8string standInText = standIn.u8string();
	const std::u8string cacheText = (folder / "cache").u8string();
	jobs::JobSystem jobSystem(1);
	material::ShaderService* service = material::ShaderServiceCreate
	(
		{
			.m_CacheDirectory = std::string(cacheText.begin(), cacheText.end()),
			.m_DXCPath = std::string(standInText.begin(), standInText.end()),
			.m_UseInProcessCompiler = false,
		},
		&jobSystem
	);

	material::SubmitShader
	(
		*service,
		{
			.m_Key = { .m_Material = 1 },
			.m_Hlsl = "float4 main() : SV_Target { return 0; }",
			.m_Target = material::ShaderTarget::SPIRV,
		}
	);

	material::WaitIdle(*service);
	material::ShaderResult result;
	REQUIRE(material::QueryShader(*service, { .m_Material = 1 }, material::ShaderTarget::SPIRV, &result));
	CHECK(result.m_State == material::ShaderState::FAILED); // the stand-in is not a compiler
	CHECK(result.m_Error.find("cannot start") == std::string::npos);
	material::ShaderServiceDestroy(service);
	fs::remove_all(folder, ec);
}
#endif

TEST_CASE("ShaderStatusRevisionChangesOnlyWithTheResult")
{
	// A DXC path that cannot start: with no job system every compile fails at once on this thread, so no DXC is needed.
	material::ShaderService* service =
		material::ShaderServiceCreate({ .m_DXCPath = "prismlab_no_such_dxc", .m_UseInProcessCompiler = false }, nullptr);

	const material::ShaderRequest first =
	{
		.m_Key = { .m_Material = 1 },
		.m_Hlsl = "first",
		.m_Target = material::ShaderTarget::SPIRV,
	};

	const material::ShaderRequest second =
	{
		.m_Key = { .m_Material = 2 },
		.m_Hlsl = "second",
		.m_Target = material::ShaderTarget::SPIRV,
	};

	CHECK
	(
		material::QueryShaderStatus
		(
			*service,
			{ .m_Material = 1 },
			material::ShaderTarget::SPIRV
		)
			.m_Revision == 0
	); // never submitted

	material::SubmitShader(*service, first);
	const material::ShaderStatus failed =
		material::QueryShaderStatus(*service, { .m_Material = 1 }, material::ShaderTarget::SPIRV);

	material::ShaderResult result;
	REQUIRE(material::QueryShader(*service, { .m_Material = 1 }, material::ShaderTarget::SPIRV, &result));
	CHECK(failed.m_State == material::ShaderState::FAILED);
	CHECK(failed.m_Revision != 0);
	CHECK((result.m_State == failed.m_State && result.m_Hash == failed.m_Hash));
	CHECK(result.m_Revision == failed.m_Revision);
	// Nothing happened between two polls, and another key's submit leaves this one alone.
	CHECK
	(
		material::QueryShaderStatus(*service, { .m_Material = 1 }, material::ShaderTarget::SPIRV).m_Revision ==
		failed.m_Revision
	);

	material::SubmitShader(*service, second);
	CHECK
	(
		material::QueryShaderStatus(*service, { .m_Material = 1 }, material::ShaderTarget::SPIRV).m_Revision ==
		failed.m_Revision
	);

	CHECK
	(
		material::QueryShaderStatus(*service, { .m_Material = 2 }, material::ShaderTarget::SPIRV).m_Revision !=
		failed.m_Revision
	);

	// The same text again fails the same way and still counts as a new result.
	material::SubmitShader(*service, first);
	CHECK
	(
		material::QueryShaderStatus(*service, { .m_Material = 1 }, material::ShaderTarget::SPIRV).m_Revision !=
		failed.m_Revision
	);

	material::ShaderServiceDestroy(service);
}

TEST_CASE("ShaderStatusRevisionChangesOnACacheHit")
{
	// The blob is put into the disk cache by hand, so both submits are cache hits and no DXC is needed.
	std::random_device entropy;
	const fs::path cache = fs::temp_directory_path() / ("prismlab_material_tests_hit_" + std::to_string(entropy()));

	std::error_code ec;
	material::ShaderService* service = material::ShaderServiceCreate
	(
		{
			.m_CacheDirectory = cache.string(),
			.m_DXCPath = "prismlab_no_such_dxc",
			.m_UseInProcessCompiler = false,
		},
		nullptr
	);

	const material::ShaderRequest request =
	{
		.m_Key = { .m_Material = 1 },
		.m_Hlsl = "cached",
		.m_Target = material::ShaderTarget::SPIRV,
	};

	// The service names a cache file after the request's hash (16 hex digits) and the target.
	char fileName[32] = {};
	std::snprintf
	(
		fileName,
		sizeof fileName,
		"%016llx.spv",
		static_cast<unsigned long long>(material::ShaderHash(*service, request))
	);

	const std::vector<u8> blob = { 1, 2, 3, 4 };
	std::vector<u8> packed;
	REQUIRE(compress::Compress(blob.data(), blob.size(), {}, packed) == compress::Status::OK);
	{
		std::ofstream file(cache / fileName, std::ios::binary);
		file.write(reinterpret_cast<const char*>(packed.data()), static_cast<std::streamsize>(packed.size()));

		REQUIRE(file.good());
	}

	material::SubmitShader(*service, request);
	const material::ShaderStatus first =
		material::QueryShaderStatus(*service, { .m_Material = 1 }, material::ShaderTarget::SPIRV);

	CHECK(first.m_State == material::ShaderState::READY);
	CHECK(first.m_Revision != 0);
	// A hit on the same text again: state and hash stay, only the revision tells a poll that the result was written.
	material::SubmitShader(*service, request);
	const material::ShaderStatus second =
		material::QueryShaderStatus(*service, { .m_Material = 1 }, material::ShaderTarget::SPIRV);

	CHECK((second.m_State == first.m_State && second.m_Hash == first.m_Hash));
	CHECK(second.m_Revision != first.m_Revision);
	material::ShaderResult result;
	REQUIRE(material::QueryShader(*service, { .m_Material = 1 }, material::ShaderTarget::SPIRV, &result));
	CHECK((result.m_IsFromCache && result.m_Blob == blob));
	CHECK(result.m_Revision == second.m_Revision);
	material::ShaderServiceDestroy(service);
	fs::remove_all(cache, ec);
}

TEST_CASE("ShaderKeysThatDifferInOneFieldKeepTheirOwnResults")
{
	// A DXC path that cannot start and no job system, as above: every submit fails at once and writes its own result.
	material::ShaderService* service =
		material::ShaderServiceCreate({ .m_DXCPath = "prismlab_no_such_dxc", .m_UseInProcessCompiler = false }, nullptr);

	// Keys that differ in one field keep their own results: for example part 2 of material 1 of the material
	// programs and material 3 of the model viewer must not collide, or the second submit would replace the first one's result.
	const material::ShaderKey keys[] =
	{
		{
			.m_Requester = material::ShaderRequester::MATERIAL_PROGRAM,
			.m_Material = 1,
			.m_Part = 2,
		},
		{
			.m_Requester = material::ShaderRequester::MODEL_VIEWER,
			.m_Material = 3,
		},
		{
			.m_Requester = material::ShaderRequester::MODEL_VIEWER,
			.m_Material = 1,
			.m_Part = 2,
		},
		{
			.m_Requester = material::ShaderRequester::MATERIAL_PROGRAM,
			.m_Material = 1,
			.m_Part = 3,
		},
		{
			.m_Requester = material::ShaderRequester::MATERIAL_PROGRAM,
			.m_Material = 2,
			.m_Part = 2,
		},
	};

	std::vector<u64> revisions;

	for (const material::ShaderKey& key : keys)
	{
		// not taken by an earlier key
		CHECK(material::QueryShaderStatus(*service, key, material::ShaderTarget::SPIRV).m_Revision == 0);

		material::SubmitShader
		(
			*service,
			{
				.m_Key = key,
				.m_Hlsl = "text " + std::to_string(revisions.size()),
				.m_Target = material::ShaderTarget::SPIRV,
			}
		);

		revisions.push_back(material::QueryShaderStatus(*service, key, material::ShaderTarget::SPIRV).m_Revision);
	}

	for (size_t i = 0; i < revisions.size(); ++i)
	{
		CHECK(material::QueryShaderStatus(*service, keys[i], material::ShaderTarget::SPIRV).m_Revision == revisions[i]);
	}

	material::ShaderServiceDestroy(service);
}

// ---- MaterialX round trip of the graph fixtures (the parser and file tests are in MaterialXTests.cpp)

namespace
{
	bool SameSurfaceValues(const material::MaterialSurface& a, const material::MaterialSurface& b)
	{
		return IsNearlyEqual(a.m_BaseColor.x, b.m_BaseColor.x) &&
			IsNearlyEqual(a.m_BaseColor.y, b.m_BaseColor.y) &&
			IsNearlyEqual(a.m_BaseColor.z, b.m_BaseColor.z) &&
			IsNearlyEqual(a.m_BaseMetalness, b.m_BaseMetalness) &&
			IsNearlyEqual(a.m_SpecularRoughness, b.m_SpecularRoughness) &&
			IsNearlyEqual(a.m_SpecularIor, b.m_SpecularIor) &&
			IsNearlyEqual(a.m_EmissionColor.x, b.m_EmissionColor.x) &&
			IsNearlyEqual(a.m_EmissionColor.y, b.m_EmissionColor.y) &&
			IsNearlyEqual(a.m_EmissionColor.z, b.m_EmissionColor.z) &&
			IsNearlyEqual(a.m_GeometryOpacity, b.m_GeometryOpacity);
	}

	// graph -> description -> .mtlx -> description -> graph: equal descriptions, equal interpreter results (baked and parameter
	// mode).
	void CheckMaterialXRoundTrip(Fixture& original)
	{
		REQUIRE(original.m_AllSucceeded);
		const material::MaterialDescription before =
			material::DescribeGraph(original.m_Graph, TestCatalog(), original.m_Defaults);

		std::string text;
		material::Report report;
		REQUIRE(material::ExportMaterialX(before, TestCatalog(), text, report));

		for (const material::Message& message : report.m_Messages)
		{
			std::printf("  export [%d] %s\n", static_cast<int>(message.m_Severity), message.m_Text.c_str());
		}

		CHECK(report.m_Messages.empty());
		material::MaterialDescription after;
		material::Report importReport;
		REQUIRE(material::ImportMaterialX(text, TestCatalog(), {}, after, importReport));
		CHECK((importReport.Count(material::Severity::WARNING) == 0 && importReport.Count(material::Severity::ERROR) == 0));

		std::string difference;
		CHECK_MESSAGE(material::AreEquivalent(before, after, TestCatalog(), 1e-6f, &difference), difference.c_str());

		Fixture imported;
		REQUIRE(material::BuildGraph(after, TestCatalog(), imported.m_Graph, imported.m_Defaults) == graph::Error::NONE);

		for (bool bake : { false, true })
		{
			material::MaterialSurface surfaces[2];
			Fixture* graphs[2] = { &original, &imported };

			for (u32 i = 0; i < 2; ++i)
			{
				material::IR ir;
				std::vector<material::Diagnostic> diagnostics;
				REQUIRE(material::Lower
				(
					graphs[i]->m_Graph,
					TestCatalog(),
					graphs[i]->m_Defaults,
					{ .m_BakeDefaults = bake },
					ir,
					diagnostics
				));

				material::Optimize(ir);
				std::vector<material::Vec4> values;
				material::Interpret(ir, FullInputs(), {}, values, &surfaces[i]);
			}

			CHECK(SameSurfaceValues(surfaces[0], surfaces[1]));
		}
	}
} // namespace

TEST_CASE("MaterialXRoundTripFullGraph")
{
	Fixture f;
	BuildFullGraph(f); // most node kinds, including an unconnected node
	CheckMaterialXRoundTrip(f);
}

// The math kinds BuildFullGraph does not have; every result reaches a surface input of its own.
TEST_CASE("MaterialXRoundTripRemainingMathNodes")
{
	Fixture f;
	const graph::NodeHandle value = f.AddNode("Value");
	f.SetInputDefault(value, 0, 0.75f);
	const graph::NodeHandle subtract = f.AddNode("Subtract"); // 0.75 - 0.25 = 0.5
	f.Link(value, 0, subtract, 0);
	f.SetInputDefault(subtract, 1, 0.25f);
	const graph::NodeHandle mix = f.AddNode("Mix"); // lerp(0.2, 0.6, 0.25) = 0.3
	f.SetInputDefault(mix, 0, 0.25f);
	f.SetInputDefault(mix, 1, 0.2f);
	f.SetInputDefault(mix, 2, 0.6f);
	const graph::NodeHandle multiply = f.AddNode("Multiply"); // 0.5 * 3 = 1.5
	f.SetInputDefault(multiply, 0, 0.5f);
	f.SetInputDefault(multiply, 1, 3.0f);
	const graph::NodeHandle multiplyColor = f.AddNode("MultiplyColor"); // (0.25, 0.8, 0.6)
	f.SetInputDefault(multiplyColor, 0, 0.5f, 0.4f, 0.2f);
	f.SetInputDefault(multiplyColor, 1, 0.5f, 2.0f, 3.0f);
	const graph::NodeHandle surface = f.AddNode("OpenPbrSurface");
	f.Link(multiplyColor, 0, surface, 0);
	f.Link(subtract, 0, surface, 1);
	f.Link(mix, 0, surface, 2);
	f.Link(multiply, 0, surface, 3);
	const graph::NodeHandle output = f.AddNode("MaterialOutput");
	f.Link(surface, 0, output, 0);
	REQUIRE(f.m_AllSucceeded);

	material::IR ir;
	std::vector<material::Diagnostic> diagnostics;
	REQUIRE(material::Lower(f.m_Graph, TestCatalog(), f.m_Defaults, {}, ir, diagnostics));
	material::Optimize(ir);
	std::vector<material::Vec4> values;
	material::MaterialSurface result;
	material::Interpret(ir, FullInputs(), {}, values, &result);
	CHECK(IsNearlyEqual(result.m_BaseColor.x, 0.25f));
	CHECK(IsNearlyEqual(result.m_BaseColor.y, 0.8f));
	CHECK(IsNearlyEqual(result.m_BaseColor.z, 0.6f));
	CHECK(IsNearlyEqual(result.m_BaseMetalness, 0.5f));
	CHECK(IsNearlyEqual(result.m_SpecularRoughness, 0.3f));
	CHECK(IsNearlyEqual(result.m_SpecularIor, 1.5f));

	CheckMaterialXRoundTrip(f);
}

namespace
{
	// Every math node with its own op, on zero and negative inputs; the expected surface is in the comments.
	void BuildMathGraph(Fixture& f)
	{
		const graph::NodeHandle absolute = f.AddNode("Absolute"); // 0.75
		f.SetInputDefault(absolute, 0, -0.75f);
		const graph::NodeHandle minimum = f.AddNode("Minimum"); // min(0.75, 0.5) = 0.5
		f.Link(absolute, 0, minimum, 0);
		f.SetInputDefault(minimum, 1, 0.5f);
		const graph::NodeHandle maximum = f.AddNode("Maximum"); // 0.25
		f.SetInputDefault(maximum, 0, -0.5f);
		f.SetInputDefault(maximum, 1, 0.25f);
		const graph::NodeHandle squareRoot = f.AddNode("SquareRoot"); // 0.5
		f.Link(maximum, 0, squareRoot, 0);
		const graph::NodeHandle sine = f.AddNode("Sine"); // 0
		const graph::NodeHandle cosine = f.AddNode("Cosine"); // 1
		f.Link(sine, 0, cosine, 0);
		const graph::NodeHandle fraction = f.AddNode("Fraction"); // 0.75
		f.SetInputDefault(fraction, 0, -1.25f);
		const graph::NodeHandle floor = f.AddNode("Floor"); // -2
		f.SetInputDefault(floor, 0, -1.5f);
		const graph::NodeHandle smoothStep = f.AddNode("SmoothStep"); // 0.5
		f.SetInputDefault(smoothStep, 0, 0.5f);
		const graph::NodeHandle remap = f.AddNode("Remap"); // 0.25
		f.SetInputDefault(remap, 0, -0.5f);
		f.SetInputDefault(remap, 1, -1.0f);
		const graph::NodeHandle emission = f.AddNode("CombineXyz"); // (-2, 0.5, 0.25)
		f.Link(floor, 0, emission, 0);
		f.Link(smoothStep, 0, emission, 1);
		f.Link(remap, 0, emission, 2);
		const graph::NodeHandle vector = f.AddNode("CombineXyz"); // (-3, 0, -4)
		f.SetInputDefault(vector, 0, -3.0f);
		f.SetInputDefault(vector, 2, -4.0f);
		const graph::NodeHandle length = f.AddNode("Length"); // 5
		f.Link(vector, 0, length, 0);
		const graph::NodeHandle surface = f.AddNode("OpenPbrSurface");
		f.Link(length, 0, surface, 0);
		f.Link(minimum, 0, surface, 1);
		f.Link(squareRoot, 0, surface, 2);
		f.Link(cosine, 0, surface, 3);
		f.Link(emission, 0, surface, 4);
		f.Link(fraction, 0, surface, 6);
		const graph::NodeHandle output = f.AddNode("MaterialOutput");
		f.Link(surface, 0, output, 0);
	}
} // namespace

TEST_CASE("MathNodesAreSpelledInHlsl")
{
	Fixture f;
	BuildMathGraph(f);
	REQUIRE(f.m_AllSucceeded);
	material::IR ir;
	std::vector<material::Diagnostic> diagnostics;
	REQUIRE(material::Lower(f.m_Graph, TestCatalog(), f.m_Defaults, {}, ir, diagnostics));
	material::Optimize(ir);
	const std::string hlsl = material::EmitHLSL(ir);
	const char* const spellings[] =
	{
		" = abs(",
		" = min(",
		" = max(",
		" = sqrt(max(",
		" = sin(",
		" = cos(",
		" = floor(",
		" = frac(",
		" = length(",
		" = prism_smooth(",
		"_position = prism_div(",
		" + prism_div(",
	};

	for (const char* spelling : spellings)
	{
		CHECK_MESSAGE(hlsl.find(spelling) != std::string::npos, spelling);
	}
}

// The CPU reference (EvaluateOp, Compiler.cpp) and the HLSL helper prism_pow (HLSLBackend.cpp) must give the same
// value at the edges of pow: pow(0, 0), pow(0, y), pow(negative, y) and pow(x, 0).
// The table is checked on the CPU through EvaluateOp; the generated HLSL is checked to carry the one-line helper whose
// branches this table describes, for the scalar and each vector width (the vector ones call the scalar one per component).
TEST_CASE("PowerEdgeValuesAgreeBetweenTheInterpreterAndTheHlslHelper")
{
	struct EdgeCase
	{
		f32 m_Base;
		f32 m_Exponent;
		f32 m_Expected;
	};

	const EdgeCase cases[] =
	{
		// pow(0, 0): 1, not NaN
		{
			.m_Base = 0.0f,
			.m_Exponent = 0.0f,
			.m_Expected = 1.0f,
		},
		// pow(0, y > 0)
		{
			.m_Base = 0.0f,
			.m_Exponent = 2.0f,
			.m_Expected = 0.0f,
		},
		// pow(0, y < 0): 0, not infinity
		{
			.m_Base = 0.0f,
			.m_Exponent = -1.0f,
			.m_Expected = 0.0f,
		},
		// pow(negative, fractional): 0, not NaN
		{
			.m_Base = -2.0f,
			.m_Exponent = 0.5f,
			.m_Expected = 0.0f,
		},
		// pow(negative, integer): 0, the same on every backend
		{
			.m_Base = -2.0f,
			.m_Exponent = 2.0f,
			.m_Expected = 0.0f,
		},
		// pow(negative, 0): the exponent-zero branch
		{
			.m_Base = -2.0f,
			.m_Exponent = 0.0f,
			.m_Expected = 1.0f,
		},
		// pow(x, 0)
		{
			.m_Base = 2.0f,
			.m_Exponent = 0.0f,
			.m_Expected = 1.0f,
		},
		// an ordinary value
		{
			.m_Base = 2.0f,
			.m_Exponent = 3.0f,
			.m_Expected = 8.0f,
		},
	};

	for (const EdgeCase& edge : cases)
	{
		const material::Vec4 arguments[2] =
		{
			{
				.x = edge.m_Base,
				.y = edge.m_Base,
				.z = edge.m_Base,
				.w = edge.m_Base,
			},
			{
				.x = edge.m_Exponent,
				.y = edge.m_Exponent,
				.z = edge.m_Exponent,
				.w = edge.m_Exponent,
			},
		};

		for (const material::ValueType type :
			 { material::ValueType::F1, material::ValueType::F2, material::ValueType::F3, material::ValueType::F4 })
		{
			const material::Vec4 result = material::EvaluateOp(material::Op::POWER, type, 0, arguments, 2);
			const u32 width = static_cast<u32>(type) + 1;
			const f32 components[4] = { result.x, result.y, result.z, result.w };

			for (u32 component = 0; component < width; ++component)
			{
				CAPTURE(edge.m_Base);
				CAPTURE(edge.m_Exponent);
				CAPTURE(component);
				CHECK(std::isfinite(components[component]));
				CHECK(components[component] == doctest::Approx(edge.m_Expected));
			}
		}
	}

	Fixture f;
	const graph::NodeHandle power = f.AddNode("Power");
	f.SetInputDefault(power, 0, 0.0f);
	f.SetInputDefault(power, 1, 0.0f);
	const graph::NodeHandle surface = f.AddNode("OpenPbrSurface");
	f.Link(power, 0, surface, 1);
	const graph::NodeHandle output = f.AddNode("MaterialOutput");
	f.Link(surface, 0, output, 0);
	REQUIRE(f.m_AllSucceeded);
	material::IR ir;
	std::vector<material::Diagnostic> diagnostics;
	REQUIRE(material::Lower(f.m_Graph, TestCatalog(), f.m_Defaults, {}, ir, diagnostics));
	const std::string hlsl = material::EmitHLSL(ir);
	using View = std::string_view;
	const View scalar = "float prism_pow(float a, float b) { return a > 0.0 ? pow(a, b) : (b == 0.0 ? 1.0 : 0.0); }";
	const View vector2 = "float2 prism_pow(float2 a, float2 b) { return float2(prism_pow(a.x, b.x), prism_pow(a.y, b.y)); }";
	const View vector3 = "float3 prism_pow(float3 a, float3 b) { return float3(prism_pow(a.x, b.x), prism_pow(a.y, b.y), ";
	const View vector3z = "prism_pow(a.z, b.z)); }";
	const View vector4 = "float4 prism_pow(float4 a, float4 b) { return float4(prism_pow(a.x, b.x), prism_pow(a.y, b.y), ";
	const View vector4w = "prism_pow(a.z, b.z), prism_pow(a.w, b.w)); }";
	const View helpers[] = { scalar, vector2, vector3, vector3z, vector4, vector4w };

	for (const View helper : helpers)
	{
		CHECK_MESSAGE(hlsl.find(helper) != std::string::npos, std::string(helper));
	}

	// and the Power node calls the helper (the helpers above are in the constant prelude of every shader)
	CHECK(hlsl.find(" = prism_pow(") != std::string::npos);
}

TEST_CASE("MaterialXRoundTripNewMathNodes")
{
	Fixture f;
	BuildMathGraph(f);
	REQUIRE(f.m_AllSucceeded);

	material::IR ir;
	std::vector<material::Diagnostic> diagnostics;
	REQUIRE(material::Lower(f.m_Graph, TestCatalog(), f.m_Defaults, {}, ir, diagnostics));
	material::Optimize(ir);
	std::vector<material::Vec4> values;
	material::MaterialSurface result;
	material::Interpret(ir, FullInputs(), {}, values, &result);
	CHECK(IsNearlyEqual(result.m_BaseColor.x, 5.0f));
	CHECK(IsNearlyEqual(result.m_BaseColor.y, 5.0f));
	CHECK(IsNearlyEqual(result.m_BaseColor.z, 5.0f));
	CHECK(IsNearlyEqual(result.m_BaseMetalness, 0.5f));
	CHECK(IsNearlyEqual(result.m_SpecularRoughness, 0.5f));
	CHECK(IsNearlyEqual(result.m_SpecularIor, 1.0f));
	CHECK(IsNearlyEqual(result.m_EmissionColor.x, -2.0f));
	CHECK(IsNearlyEqual(result.m_EmissionColor.y, 0.5f));
	CHECK(IsNearlyEqual(result.m_EmissionColor.z, 0.25f));
	CHECK(IsNearlyEqual(result.m_GeometryOpacity, 0.75f));

	CheckMaterialXRoundTrip(f);
}

TEST_CASE("MaterialXRoundTripTexturedGraph")
{
	Fixture f;
	BuildTextured(f); // image texture: slot 2, scale 2, uv linked
	CheckMaterialXRoundTrip(f);
}

// CompileMaterials runs one job per material on the shared job system: same text as the serial pipeline at any worker
// count, and the job system's ParallelFor item counter moves by exactly the number of materials.
TEST_CASE("CompileMaterialsMatchesTheSerialPipelineAndUsesTheJobSystem")
{
	constexpr u32 MATERIAL_COUNT = 6;
	constexpr u32 WORKER_COUNTS[] = { 0, 1, 8 };
	std::vector<std::unique_ptr<Fixture>> fixtures;
	std::vector<material::CompileRequest> requests;

	for (u32 i = 0; i < MATERIAL_COUNT; ++i)
	{
		fixtures.push_back(std::make_unique<Fixture>());
		BuildFullGraph(*fixtures.back());
		requests.push_back
		(
			{
				.m_Graph = &fixtures.back()->m_Graph,
				.m_Defaults = &fixtures.back()->m_Defaults,
				.m_Options = {},
			}
		);
	}

	material::IR referenceIR;
	std::vector<material::Diagnostic> referenceDiagnostics;
	REQUIRE(material::Lower(fixtures[0]->m_Graph, TestCatalog(), fixtures[0]->m_Defaults, {}, referenceIR, referenceDiagnostics)
	);

	material::Optimize(referenceIR);
	const std::string referenceHlsl = material::EmitHLSL(referenceIR);
	const std::string referenceDump = material::DumpIR(referenceIR);

	for (const u32 workers : WORKER_COUNTS)
	{
		jobs::JobSystem jobSystem(workers);
		std::vector<material::CompileResult> results(MATERIAL_COUNT);
		const jobs::JobStats before = jobs::GetJobStats(jobSystem);
		material::CompileMaterials({ .m_Jobs = &jobSystem }, TestCatalog(), requests, results);
		const jobs::JobStats after = jobs::GetJobStats(jobSystem);
		CHECK(after.m_ParallelForItemCount - before.m_ParallelForItemCount == MATERIAL_COUNT);

		for (const material::CompileResult& result : results)
		{
			CHECK(result.m_IsOk);
			CHECK(result.m_Hlsl == referenceHlsl);
			CHECK(material::DumpIR(result.m_IR) == referenceDump);
		}
	}
}

// Per-job scratch memory: with a MemoryContext the compile jobs take their lowering tables from the arena of the thread
// that runs them. The text is the same, the arenas are used (peak > 0 on some thread) and every arena is rewound afterwards.
TEST_CASE("CompileMaterialsUsesPerThreadScratchArenasAndRewindsThem")
{
	constexpr u32 MATERIAL_COUNT = 8;
	constexpr u32 WORKER_COUNTS[] = { 0, 3 };
	constexpr u64 ARENA_RESERVE = 16ull << 20;
	std::vector<std::unique_ptr<Fixture>> fixtures;
	std::vector<material::CompileRequest> requests;

	for (u32 i = 0; i < MATERIAL_COUNT; ++i)
	{
		fixtures.push_back(std::make_unique<Fixture>());
		BuildFullGraph(*fixtures.back());
		requests.push_back
		(
			{
				.m_Graph = &fixtures.back()->m_Graph,
				.m_Defaults = &fixtures.back()->m_Defaults,
				.m_Options = {},
			}
		);
	}

	material::IR referenceIR;
	std::vector<material::Diagnostic> referenceDiagnostics;
	REQUIRE(material::Lower(fixtures[0]->m_Graph, TestCatalog(), fixtures[0]->m_Defaults, {}, referenceIR, referenceDiagnostics)
	);

	material::Optimize(referenceIR);
	const std::string referenceHlsl = material::EmitHLSL(referenceIR);

	for (const u32 workers : WORKER_COUNTS)
	{
		jobs::JobSystem jobSystem(workers);
		core::ScratchArenas scratch;
		REQUIRE(core::CreateScratchArenas(scratch, core::HeapAllocator(), jobs::ScratchSlotCount(jobSystem), ARENA_RESERVE));

		const core::MemoryContext memory
		{
			.m_Mode = core::AllocatorMode::PASSED,
			.m_Persistent = core::HeapAllocator(),
			.m_Frames = nullptr,
			.m_Scratch = &scratch,
		};

		std::vector<material::CompileResult> results(MATERIAL_COUNT);
		material::CompileMaterials({ .m_Jobs = &jobSystem, .m_Memory = &memory }, TestCatalog(), requests, results);

		u64 peakBytes = 0;

		for (u32 i = 0; i < scratch.m_SlotCount * core::SCRATCH_ARENAS_PER_THREAD; ++i)
		{
			peakBytes += scratch.m_Arenas[i].m_PeakUsedSize;
			CHECK(scratch.m_Arenas[i].m_UsedSize == 0); // every scope rewound
		}

		CHECK(peakBytes > 0); // the lowering really took its tables from the arenas

		for (const material::CompileResult& result : results)
		{
			CHECK(result.m_IsOk);
			CHECK(result.m_Hlsl == referenceHlsl);
		}

		core::DestroyScratchArenas(scratch);
	}
}

// The shader service's description and statistics are reflected (they live in the application's registry).
TEST_CASE("ShaderServiceTypesAreReflected")
{
	reflect::Registry registry = reflect::MakeRegistry();

	material::RegisterNodeRecords(registry);
	std::string errors;
	REQUIRE(reflect::FinalizeRegistry(registry, &errors));
	const reflect::TypeInfo* desc = reflect::FindType(registry, "material::ShaderServiceDesc");
	const reflect::TypeInfo* stats = reflect::FindType(registry, "material::ShaderServiceStats");
	REQUIRE((desc != nullptr && stats != nullptr));
	CHECK(desc->m_FieldCount == 5); // cache folder, dxc path, in-process switch, dxil folder, folder of the program
	CHECK(stats->m_FieldCount == 4);
	const reflect::TypeInfo* optimize = reflect::FindType(registry, "material::OptimizeStats");
	REQUIRE(optimize != nullptr);
	CHECK(optimize->m_FieldCount == 4);
}

// The interpreter image equals a per-pixel serial Interpret at any worker count, and moves the ParallelFor counter by
// ImageSlotCount items (one logical scratch slot each).
namespace
{
	// Packet and scalar interpreters agree bit for bit only where the SIMD layer cannot fuse multiply-adds
	// (core::simd::IS_BITWISE_EXACT); with FMA or AVX2 contraction they differ in the last bits.
	bool AreColorsEquivalent(const std::vector<material::Vec4>& colors, const std::vector<material::Vec4>& reference)
	{
		if (colors.size() != reference.size())
		{
			return false;
		}

		if (core::simd::IS_BITWISE_EXACT)
		{
			return std::memcmp(colors.data(), reference.data(), colors.size() * sizeof(material::Vec4)) == 0;
		}

		constexpr f32 ROUNDING_TOLERANCE = 1e-4f;

		const auto isClose = [](f32 value, f32 expected)
		{
			return std::fabs(value - expected) <= ROUNDING_TOLERANCE * (1.0f + std::fabs(expected));
		};

		for (size_t i = 0; i < colors.size(); ++i)
		{
			const bool isMatch = isClose(colors[i].x, reference[i].x) &&
				isClose(colors[i].y, reference[i].y) &&
				isClose(colors[i].z, reference[i].z) &&
				isClose(colors[i].w, reference[i].w);

			if (!isMatch)
			{
				return false;
			}
		}

		return true;
	}
} // namespace

TEST_CASE("InterpretImageMatchesPerPixelInterpretAndUsesTheJobSystem")
{
	constexpr u32 IMAGE_WIDTH = 17;
	constexpr u32 IMAGE_HEIGHT = 13;
	constexpr u32 WORKER_COUNTS[] = { 0, 1, 8 };
	Fixture fixture;
	BuildFullGraph(fixture);
	material::IR ir;
	std::vector<material::Diagnostic> diagnostics;
	REQUIRE(material::Lower(fixture.m_Graph, TestCatalog(), fixture.m_Defaults, {}, ir, diagnostics));
	material::Optimize(ir);
	REQUIRE(ir.Count() > 2);
	const std::vector<u32> valueIds = { 0, ir.Count() / 2, ir.Count() - 1 };

	std::vector<material::Vec4> reference;

	for (u32 y = 0; y < IMAGE_HEIGHT; ++y)
	{
		for (u32 x = 0; x < IMAGE_WIDTH; ++x)
		{
			std::vector<material::Vec4> values;
			material::MaterialSurface surface;
			material::Interpret(ir, material::ImagePixelInputs(x, y, IMAGE_WIDTH, IMAGE_HEIGHT), {}, values, &surface);

			for (const u32 id : valueIds)
			{
				reference.push_back(values[id]);
			}
		}
	}

	for (const u32 workers : WORKER_COUNTS)
	{
		jobs::JobSystem jobSystem(workers);
		std::vector<material::Vec4> colors;
		const jobs::JobStats before = jobs::GetJobStats(jobSystem);
		material::InterpretImage({ .m_Jobs = &jobSystem }, ir, {}, IMAGE_WIDTH, IMAGE_HEIGHT, valueIds, colors);

		const jobs::JobStats after = jobs::GetJobStats(jobSystem);
		CHECK
		(
			after.m_ParallelForItemCount - before.m_ParallelForItemCount ==
			material::ImageSlotCount({ .m_Jobs = &jobSystem }, IMAGE_HEIGHT)
		);

		REQUIRE(colors.size() == reference.size());
		CHECK(AreColorsEquivalent(colors, reference));
	}

	std::vector<material::Vec4> inlineColors;
	// no job system: inline rows
	material::InterpretImage({}, ir, {}, IMAGE_WIDTH, IMAGE_HEIGHT, valueIds, inlineColors);

	CHECK(AreColorsEquivalent(inlineColors, reference));
}

TEST_CASE("InterpretImageLeavesColorsZeroForAValueIdOutsideTheIR")
{
	Fixture fixture;
	BuildFullGraph(fixture);
	material::IR ir;
	std::vector<material::Diagnostic> diagnostics;
	REQUIRE(material::Lower(fixture.m_Graph, TestCatalog(), fixture.m_Defaults, {}, ir, diagnostics));
	material::Optimize(ir);
	REQUIRE(ir.Count() > 0);
	// the second id is one past the last instruction
	const std::vector<u32> valueIds = { 0, ir.Count() };
	std::vector<material::Vec4> colors;
	material::InterpretImage({}, ir, {}, 3, 2, valueIds, colors);

	REQUIRE(colors.size() == 3 * 2 * valueIds.size());

	for (const material::Vec4& color : colors)
	{
		CHECK((color.x == 0.0f && color.y == 0.0f && color.z == 0.0f && color.w == 0.0f));
	}
}

TEST_CASE("InProcessDXCRefusesABareExecutableName")
{
	if (!material::IsDXCLibraryBuilt())
	{
		engine::test::MarkTestSkipped();

		return;
	}

	std::string error;
	CHECK(material::DXCLibraryLoad("dxc", "", &error) == nullptr);
	CHECK(error.find("folder") != std::string::npos);
}

TEST_CASE("MaterialOverTheInstructionLimitIsRejected")
{
	Fixture f;
	const graph::NodeHandle output = BuildAddChain(f, material::MAX_SHADER_INSTRUCTIONS + 1 - InstructionsWithoutAdds(), 0);
	REQUIRE(f.m_AllSucceeded);
	material::IR ir;
	std::vector<material::Diagnostic> diagnostics;
	CHECK_FALSE(material::Lower(f.m_Graph, TestCatalog(), f.m_Defaults, {}, ir, diagnostics));
	CHECK(ir.Count() == material::MAX_SHADER_INSTRUCTIONS + 1);
	REQUIRE(diagnostics.size() == 1);
	CHECK(diagnostics[0].m_Code == material::DiagnosticCode::TOO_MANY_INSTRUCTIONS);
	CHECK(diagnostics[0].m_Severity == material::DiagnosticSeverity::ERROR);
	CHECK(diagnostics[0].m_Node == output);
}

TEST_CASE("WideMaterialOverTheInstructionLimitIsRejected")
{
	Fixture f;
	BuildAddChain(f, 1, material::MAX_SHADER_INSTRUCTIONS);
	REQUIRE(f.m_AllSucceeded);
	material::IR ir;
	std::vector<material::Diagnostic> diagnostics;
	CHECK_FALSE(material::Lower(f.m_Graph, TestCatalog(), f.m_Defaults, {}, ir, diagnostics));
	REQUIRE(diagnostics.size() == 1);
	CHECK(diagnostics[0].m_Code == material::DiagnosticCode::TOO_MANY_INSTRUCTIONS);
}

// A full blocking queue, or an inline job system, compiles on the caller, which may be the main thread of the program:
// Windows programs reserve a job thread's stack for it (CMakeLists.txt). Without that this process ends in a stack overflow.
TEST_CASE("MaterialAtTheInstructionLimitCompilesOnTheMainThread")
{
	Fixture f;
	BuildSineChain(f, material::MAX_SHADER_INSTRUCTIONS - InstructionsWithoutAdds());
	REQUIRE(f.m_AllSucceeded);
	material::IR ir;
	std::vector<material::Diagnostic> diagnostics;
	REQUIRE(material::Lower(f.m_Graph, TestCatalog(), f.m_Defaults, {}, ir, diagnostics));
	REQUIRE(ir.Count() == material::MAX_SHADER_INSTRUCTIONS);
	const std::string path = material::FindDXC();

	if (path.empty())
	{
		SkipWithoutDXC();

		return;
	}

	std::string error;
	material::DXCLibrary* library = material::DXCLibraryLoad(path, material::FindDxilFolder(), &error);

	if (library == nullptr)
	{
		std::printf("  skipped: in-process DXC unavailable: %s\n", error.c_str());
		engine::test::MarkTestSkipped();

		return;
	}

	const material::ShaderRequest request{ .m_Hlsl = material::EmitHLSL(ir), .m_Target = material::ShaderTarget::DXIL };
	const material::DXCCompileOutput result = material::DXCCompileInProcess(*library, request);
	material::DXCLibraryUnload(library);
	CHECK_MESSAGE(result.m_IsOk, result.m_Message);
	CHECK_FALSE(result.m_Blob.empty());
}

TEST_CASE("MaterialAtTheInstructionLimitCompilesOnABlockingThread")
{
	Fixture f;
	BuildSineChain(f, material::MAX_SHADER_INSTRUCTIONS - InstructionsWithoutAdds());
	REQUIRE(f.m_AllSucceeded);
	material::IR ir;
	std::vector<material::Diagnostic> diagnostics;
	REQUIRE(material::Lower(f.m_Graph, TestCatalog(), f.m_Defaults, {}, ir, diagnostics));
	REQUIRE(ir.Count() == material::MAX_SHADER_INSTRUCTIONS);
	const std::string path = material::FindDXC();

	if (path.empty())
	{
		SkipWithoutDXC();

		return;
	}

	std::string error;
	material::DXCLibrary* library = material::DXCLibraryLoad(path, material::FindDxilFolder(), &error);

	if (library == nullptr)
	{
		std::printf("  skipped: in-process DXC unavailable: %s\n", error.c_str());
		engine::test::MarkTestSkipped();

		return;
	}

	const material::ShaderRequest request{ .m_Hlsl = material::EmitHLSL(ir), .m_Target = material::ShaderTarget::DXIL };
	material::DXCCompileOutput result;

	{
		jobs::JobSystem system({ .m_WorkerThreadCount = 1, .m_BlockingThreadCount = 1 });
		jobs::Counter counter;
		jobs::SubmitBlocking
		(
			system,
			"compile at the instruction limit",
			&counter,
			[&]() { result = material::DXCCompileInProcess(*library, request); }
		);

		jobs::Wait(system, counter);
	}

	material::DXCLibraryUnload(library);
	CHECK_MESSAGE(result.m_IsOk, result.m_Message);
	CHECK_FALSE(result.m_Blob.empty());
}

TEST_CASE("EveryExampleAndTestMaterialIsTenTimesBelowTheInstructionLimit")
{
	const std::filesystem::path tests = PRISMLAB_MATERIAL_TEST_DIRECTORY;
	u32 largest = 0;
	u32 files = 0;

	for (const std::filesystem::path& folder : { tests / "Mtlx", tests / ".." / ".." / ".." / "Examples" })
	{
		for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(folder))
		{
			if (entry.path().extension() != ".mtlx")
			{
				continue;
			}

			std::ifstream file(entry.path(), std::ios::binary);
			const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
			material::MaterialDescription description;
			material::Report report;

			if (!material::ImportMaterialX(text, TestCatalog(), {}, description, report))
			{
				continue;
			}

			Fixture f;
			REQUIRE(material::BuildGraph(description, TestCatalog(), f.m_Graph, f.m_Defaults) == graph::Error::NONE);
			material::IR ir;
			std::vector<material::Diagnostic> diagnostics;
			// some test files are refused on purpose: their instructions count all the same
			const bool isLowered = material::Lower(f.m_Graph, TestCatalog(), f.m_Defaults, {}, ir, diagnostics);
			std::printf
			(
				"  instructions %5u  %s%s\n",
				ir.Count(),
				entry.path().filename().string().c_str(),
				isLowered ? "" : " (refused)"
			);

			largest = std::max(largest, ir.Count());
			++files;
		}
	}

	std::printf("  instructions: largest of %u files %u, limit %u\n", files, largest, material::MAX_SHADER_INSTRUCTIONS);
	CHECK(files >= 8);
	CHECK(largest * 10 <= material::MAX_SHADER_INSTRUCTIONS);
}

// The dxc of the Windows SDK is built without SPIR-V, and a PATH with the SDK's tools offers it.
TEST_CASE("ACompilerWithoutSPIRVLeavesSPIRVToGlslang")
{
	const std::string compiler = FindWindowsSDKCompiler();
	const bool isRunnable = !compiler.empty() && material::IsGlslangBuilt();

	if (!isRunnable)
	{
		std::printf("  skipped: needs the dxc of a Windows SDK and a build with glslang\n");
		engine::test::MarkTestSkipped();

		return;
	}

	Fixture f;
	BuildFullGraph(f);
	material::IR ir;
	std::vector<material::Diagnostic> diagnostics;
	REQUIRE(material::Lower(f.m_Graph, TestCatalog(), f.m_Defaults, {}, ir, diagnostics));
	material::Optimize(ir);
	const std::string hlsl = material::EmitHLSL(ir);

	for (const bool isInProcess : { false, true })
	{
		CAPTURE(isInProcess);
		material::ShaderService* service = material::ShaderServiceCreate
		(
			{
				.m_DXCPath = compiler,
				.m_UseInProcessCompiler = isInProcess,
			},
			nullptr
		);

		const u64 hash = material::ShaderHash(*service, { .m_Hlsl = hlsl });

		// the first text finds out what the compiler lacks, the second starts from there
		for (u64 text = 1; text <= 2; ++text)
		{
			const material::ShaderRequest request =
			{
				.m_Key = { .m_Material = text },
				.m_Hlsl = hlsl + "\n// text " + std::to_string(text) + "\n",
				.m_Target = material::ShaderTarget::SPIRV,
			};

			material::SubmitShader(*service, request);
			material::ShaderResult result;
			REQUIRE(material::QueryShader(*service, request.m_Key, request.m_Target, &result));
			CHECK_MESSAGE(result.m_State == material::ShaderState::READY, result.m_Error);
			CHECK(!result.m_Blob.empty());
		}

		CHECK(material::ShaderHash(*service, { .m_Hlsl = hlsl }) == hash); // a request keeps its cache entry

		// a fault of the text itself is still reported
		const material::ShaderRequest broken =
		{
			.m_Key = { .m_Material = 3 },
			.m_Hlsl = hlsl + "\n#error broken on purpose\n",
			.m_Target = material::ShaderTarget::SPIRV,
		};

		material::SubmitShader(*service, broken);
		material::ShaderResult failed;
		REQUIRE(material::QueryShader(*service, broken.m_Key, broken.m_Target, &failed));
		CHECK(failed.m_State == material::ShaderState::FAILED);
		CHECK(failed.m_Error.find("broken on purpose") != std::string::npos);
		material::ShaderServiceDestroy(service);
	}
}

TEST_CASE("InProcessDXCMatchesTheChildProcess")
{
	// The same text through the dxc child process and through dxcompiler loaded into this process (ShaderServiceDesc::
	// m_UseInProcessCompiler): same blobs, same failure message, and four compiles at once on the blocking lane.
	if (material::FindDXC().empty())
	{
		SkipWithoutDXC();

		return;
	}

	if (!material::IsDXCLibraryBuilt())
	{
		std::printf("  skipped: the in-process DXC API is not available in this build\n");
		engine::test::MarkTestSkipped();

		return;
	}

	Fixture f;
	BuildFullGraph(f);
	material::IR ir;
	std::vector<material::Diagnostic> diagnostics;
	REQUIRE(material::Lower(f.m_Graph, TestCatalog(), f.m_Defaults, {}, ir, diagnostics));
	material::Optimize(ir);
	const std::string hlsl = material::EmitHLSL(ir);
	jobs::JobSystem jobSystem({ .m_WorkerThreadCount = 1, .m_BlockingThreadCount = 4 });
	material::ShaderService* process = material::ShaderServiceCreate({ .m_UseInProcessCompiler = false }, &jobSystem);
	material::ShaderService* inProcess = material::ShaderServiceCreate({ .m_UseInProcessCompiler = true }, &jobSystem);
	std::string reason;
	CHECK_MESSAGE(material::IsInProcess(*inProcess, &reason), reason.c_str());
	REQUIRE(material::IsInProcess(*inProcess));
	CHECK(!material::IsInProcess(*process));
	// The two compile paths must not share cache entries.
	CHECK(material::ShaderHash(*process, { .m_Hlsl = hlsl }) != material::ShaderHash(*inProcess, { .m_Hlsl = hlsl }));

	for (material::ShaderTarget target : { material::ShaderTarget::DXIL, material::ShaderTarget::SPIRV })
	{
		material::SubmitShader
		(
			*process,
			{
				.m_Key = { .m_Material = 1 },
				.m_Hlsl = hlsl,
				.m_Target = target,
			}
		);

		material::SubmitShader
		(
			*inProcess,
			{
				.m_Key = { .m_Material = 1 },
				.m_Hlsl = hlsl,
				.m_Target = target,
			}
		);

		material::WaitIdle(*process);
		material::WaitIdle(*inProcess);
		material::ShaderResult a;
		material::ShaderResult b;
		const material::ShaderKey key = { .m_Material = 1 };
		REQUIRE((material::QueryShader(*process, key, target, &a) && material::QueryShader(*inProcess, key, target, &b)));

		CHECK_MESSAGE(a.m_State == material::ShaderState::READY, a.m_Error.c_str());
		CHECK_MESSAGE(b.m_State == material::ShaderState::READY, b.m_Error.c_str());
		CHECK((!a.m_Blob.empty() && a.m_Blob == b.m_Blob));
		CHECK((a.m_CompileMilliseconds > 0.0f && b.m_CompileMilliseconds > 0.0f));
	}

	// A failing compile reports the compiler's message and keeps no blob.
	material::SubmitShader
	(
		*inProcess,
		{
			.m_Key = { .m_Material = 9 },
			.m_Hlsl = hlsl + "\n#error broken on purpose\n",
			.m_Target = material::ShaderTarget::SPIRV,
		}
	);

	material::WaitIdle(*inProcess);
	material::ShaderResult failed;
	material::QueryShader(*inProcess, { .m_Material = 9 }, material::ShaderTarget::SPIRV, &failed);
	CHECK((failed.m_State == material::ShaderState::FAILED &&
		failed.m_Error.find("broken on purpose") != std::string::npos));

	CHECK(failed.m_Blob.empty());

	// Eight distinct texts at once: all ready, equal to the process results, and no more compiler instances than compiles that
	// overlapped.
	for (u32 i = 0; i < 8; ++i)
	{
		const std::string text = hlsl + "\n// variant " + std::to_string(i) + "\n";
		material::SubmitShader
		(
			*process,
			{
				.m_Key = { .m_Material = 100 + i },
				.m_Hlsl = text,
				.m_Target = material::ShaderTarget::SPIRV,
			}
		);

		material::SubmitShader
		(
			*inProcess,
			{
				.m_Key = { .m_Material = 100 + i },
				.m_Hlsl = text,
				.m_Target = material::ShaderTarget::SPIRV,
			}
		);
	}

	material::WaitIdle(*process);
	material::WaitIdle(*inProcess);

	for (u32 i = 0; i < 8; ++i)
	{
		material::ShaderResult a;
		material::ShaderResult b;
		REQUIRE
		(
			(material::QueryShader(*process, { .m_Material = 100 + i }, material::ShaderTarget::SPIRV, &a) &&
				material::QueryShader(*inProcess, { .m_Material = 100 + i }, material::ShaderTarget::SPIRV, &b))
		);

		CHECK((a.m_State == material::ShaderState::READY && b.m_State == material::ShaderState::READY && a.m_Blob == b.m_Blob));
	}

	// one per thread that compiled: 4 blocking threads, or the caller when the queue overflowed
	CHECK((material::InProcessInstanceCount(*inProcess) >= 1 && material::InProcessInstanceCount(*inProcess) <= 5));
	material::ShaderServiceDestroy(process);
	material::ShaderServiceDestroy(inProcess);
}

TEST_CASE("DxilFolderIsFoundAndHandedOnWithoutEditingPath")
{
	const char* pathBefore = std::getenv("PATH");
	const std::string pathCopy = pathBefore ? pathBefore : "";
	const std::string dxilFolder = material::FindDxilFolder();

	if (!dxilFolder.empty())
	{
		std::error_code error;
		CHECK(std::filesystem::exists(std::filesystem::path(dxilFolder) / "dxil.dll", error));
	}

	jobs::JobSystem jobSystem(1);
	material::ShaderService* service = material::ShaderServiceCreate({ .m_DxilFolder = dxilFolder }, &jobSystem);

	if (!material::DXCPath(*service).empty())
	{
		material::SubmitShader
		(
			*service,
			{
				.m_Key = { .m_Material = 1 },
				.m_Hlsl = "float4 PrismSwatchPS() : SV_Target { return 0; }",
			}
		);

		material::WaitIdle(*service);
	}

	material::ShaderServiceDestroy(service);
	// The child process path with a folder to hand on: the environment of the child is built before the start is tried, so
	// this runs without DXC.
	material::ShaderService* child = material::ShaderServiceCreate
	(
		{
			.m_DXCPath = "prismlab_no_such_dxc",
			.m_UseInProcessCompiler = false,
			.m_DxilFolder = "prismlab_no_such_dxil_folder",
		},
		nullptr
	);

	material::SubmitShader
	(
		*child,
		{
			.m_Key = { .m_Material = 2 },
			.m_Hlsl = "text",
		}
	);

	material::ShaderResult result;
	REQUIRE(material::QueryShader(*child, { .m_Material = 2 }, material::ShaderTarget::SPIRV, &result));
	CHECK(result.m_State == material::ShaderState::FAILED); // the start was tried and failed
	material::ShaderServiceDestroy(child);
	const char* pathAfter = std::getenv("PATH");
	// the folder reaches the compiler through its environment block, never the process PATH
	CHECK(pathCopy == (pathAfter ? pathAfter : ""));
}

TEST_CASE("DxilCacheKeyNamesTheSigner")
{
	std::random_device entropy;
	const fs::path folder = fs::temp_directory_path() / ("prismlab_material_tests_signer_" + std::to_string(entropy()));

	std::error_code ec;
	fs::create_directories(folder / "unsigned", ec);
	fs::create_directories(folder / "signed", ec);
	{
		// Never loaded: only its size and content are part of the key.
		std::ofstream file(folder / "signed" / "dxil.dll", std::ios::binary);
		file << "not a library";
		REQUIRE(file.good());
	}
	u64 dxil[2] = {};
	u64 spirv[2] = {};
	const char* const names[2] = { "unsigned", "signed" };

	for (u32 i = 0; i < 2; ++i)
	{
		material::ShaderService* service = material::ShaderServiceCreate
		(
			{
				.m_DXCPath = "prismlab_no_such_dxc",
				.m_UseInProcessCompiler = false,
				.m_DxilFolder = (folder / names[i]).string(),
			},
			nullptr
		);

		dxil[i] = material::ShaderHash(*service, { .m_Hlsl = "text", .m_Target = material::ShaderTarget::DXIL });
		spirv[i] = material::ShaderHash(*service, { .m_Hlsl = "text", .m_Target = material::ShaderTarget::SPIRV });
		material::ShaderServiceDestroy(service);
	}

	CHECK(dxil[0] != dxil[1]);
	CHECK(spirv[0] == spirv[1]); // SPIR-V is not signed
	fs::remove_all(folder, ec);
}

// The compiler's identity in a cache key includes the content of the dxc file: a replaced binary with the same size and
// write time (a copy that keeps the time, a restore from a backup, a build in the same second) must not keep stale blobs.
TEST_CASE("DXCCacheKeyChangesWithTheBytesOfTheCompilerNotOnlyItsSizeAndTime")
{
	std::random_device entropy;
	const fs::path folder = fs::temp_directory_path() / ("prismlab_material_tests_identity_" + std::to_string(entropy()));
	std::error_code ec;
	fs::create_directories(folder / "a", ec);
	fs::create_directories(folder / "b", ec);
	const char* const contents[2] = { "compiler build one", "compiler build two" };
	static_assert(sizeof("compiler build one") == sizeof("compiler build two"), "the two binaries have the same size");
	const fs::file_time_type sameTime = fs::file_time_type::clock::now() - std::chrono::hours(24);
	const char* const names[2] = { "a", "b" };
	u64 hashes[2] = {};

	for (u32 i = 0; i < 2; ++i)
	{
		const fs::path dxc = folder / names[i] / "dxc.exe";
		{
			std::ofstream file(dxc, std::ios::binary);
			file << contents[i];
			REQUIRE(file.good());
		}

		fs::last_write_time(dxc, sameTime, ec);
		REQUIRE(!ec);
		const std::u8string dxcText = dxc.u8string();
		material::ShaderService* service = material::ShaderServiceCreate
		(
			{
				.m_DXCPath = std::string(dxcText.begin(), dxcText.end()),
				.m_UseInProcessCompiler = false,
			},
			nullptr
		);

		hashes[i] = material::ShaderHash(*service, { .m_Hlsl = "text", .m_Target = material::ShaderTarget::SPIRV });
		material::ShaderServiceDestroy(service);
	}

	CHECK(hashes[0] != hashes[1]);
	fs::remove_all(folder, ec);
}

// dxc is a front end: the compiler is the library it loads.
TEST_CASE("DXCCacheKeyChangesWithTheLibraryBesideTheCompiler")
{
	std::random_device entropy;
	const fs::path folder = fs::temp_directory_path() / ("prismlab_material_tests_library_" + std::to_string(entropy()));
	std::error_code ec;
#ifdef _WIN32
	const fs::path libraries[] = { "dxcompiler.dll" };
	const fs::path compiler = "dxc.exe";
#else
	// the SDK and release archives, then the folders of distributions
	const fs::path libraries[] =
	{
		"../lib/libdxcompiler.so",
		"../lib64/libdxcompiler.so",
		"../lib/x86_64-linux-gnu/libdxcompiler.so",
	};

	const fs::path compiler = "bin/dxc";
#endif
	const char* const contents[2] = { "library build one", "library build two" };
#ifndef _WIN32
	// the loader's own path would win over the folders made here
	const bool hasLoaderPath = std::getenv("LD_LIBRARY_PATH") != nullptr;
	const std::string loaderPath = hasLoaderPath ? std::getenv("LD_LIBRARY_PATH") : "";
	unsetenv("LD_LIBRARY_PATH");
#endif

	for (const fs::path& library : libraries)
	{
		u64 hashes[2] = {};

		for (u32 i = 0; i < 2; ++i)
		{
			fs::remove_all(folder, ec);
			const fs::path dxc = folder / compiler;
			const fs::path libraryPath = (dxc.parent_path() / library).lexically_normal();
			fs::create_directories(dxc.parent_path(), ec);
			fs::create_directories(libraryPath.parent_path(), ec);
			REQUIRE((std::ofstream(dxc, std::ios::binary) << "the same front end").good());
			REQUIRE((std::ofstream(libraryPath, std::ios::binary) << contents[i]).good());
			const std::u8string dxcText = dxc.u8string();
			const std::u8string cacheText = (folder / "cache").u8string();
			material::ShaderService* service = material::ShaderServiceCreate
			(
				{
					.m_CacheDirectory = std::string(cacheText.begin(), cacheText.end()),
					.m_DXCPath = std::string(dxcText.begin(), dxcText.end()),
					.m_UseInProcessCompiler = false,
				},
				nullptr
			);

			hashes[i] = material::ShaderHash(*service, { .m_Hlsl = "text", .m_Target = material::ShaderTarget::SPIRV });
			material::ShaderServiceDestroy(service);
		}

		CHECK(hashes[0] != hashes[1]);
	}

	fs::remove_all(folder, ec);
#ifndef _WIN32
	if (hasLoaderPath)
	{
		setenv("LD_LIBRARY_PATH", loaderPath.c_str(), 1);
	}
#endif
}

TEST_CASE("PackagedShaderIsReadOnlyOnMemoryCacheMiss")
{
	material::ShaderRequest request;
	request.m_Hlsl = "packaged shader";
	const std::vector<u8> expected = { 1, 2, 3, 4 };
	REQUIRE(material::EncodePortableShader(request, expected, g_PackagedShader));
	g_PackagedReadCount = 0;
	material::ShaderService* service =
		material::ShaderServiceCreate({ .m_DXCPath = "prismlab_no_such_dxc", .m_UseInProcessCompiler = false }, nullptr);

	REQUIRE(service != nullptr);
	material::SetPackagedShaderReader(*service, ReadTestPackagedShader);
	material::SubmitShader(*service, request);
	CHECK(g_PackagedReadCount == 1);
	material::ShaderResult first;
	CHECK(material::QueryShader(*service, request.m_Key, request.m_Target, &first));
	CHECK(first.m_State == material::ShaderState::READY);
	CHECK(first.m_Blob == expected);

	// A different result key still shares the content cache and publishes a new revision.
	++request.m_Key.m_Material;
	material::SubmitShader(*service, request);
	CHECK(g_PackagedReadCount == 1);
	material::ShaderResult second;
	CHECK(material::QueryShader(*service, request.m_Key, request.m_Target, &second));
	CHECK(second.m_State == material::ShaderState::READY);
	CHECK(second.m_Blob == expected);
	CHECK(second.m_Revision != first.m_Revision);
	CHECK(material::Stats(*service).m_CacheHits == 2);
	material::ShaderServiceDestroy(service);
	g_PackagedShader.clear();
}

TEST_CASE("portable shader cache validates hits, misses and damage")
{
	std::random_device entropy;
	const fs::path folder = fs::temp_directory_path() / ("prismlab_portable_cache_test_" + std::to_string(entropy()));
	std::error_code error;
	fs::create_directories(folder, error);
	REQUIRE_FALSE(error);
	material::ShaderRequest request;
	request.m_Hlsl = "test shader";
	const std::vector<u8> expected = { 1, 2, 3, 4 };
	std::vector<u8> actual;
	REQUIRE(material::StorePortableShader(folder.string().c_str(), request, expected));
	CHECK(material::LoadPortableShader(folder.string().c_str(), request, actual));
	CHECK(actual == expected);
	material::ShaderRequest changed = request;
	changed.m_EntryPoint = "other";
	CHECK_FALSE(material::LoadPortableShader(folder.string().c_str(), changed, actual));
	changed = request;
	changed.m_Profile = "vs_6_0";
	CHECK_FALSE(material::LoadPortableShader(folder.string().c_str(), changed, actual));
	changed = request;
	changed.m_Hlsl += " edited";
	CHECK_FALSE(material::LoadPortableShader(folder.string().c_str(), changed, actual));
	changed = request;
	changed.m_Target = material::ShaderTarget::DXIL;
	CHECK_FALSE(material::LoadPortableShader(folder.string().c_str(), changed, actual));
	const fs::path path = folder / material::PortableShaderCacheName(request);
	{
		std::ofstream file(path, std::ios::binary | std::ios::trunc);
		file << "damaged";
	}
	CHECK_FALSE(material::LoadPortableShader(folder.string().c_str(), request, actual));
	fs::remove(path, error);
	fs::remove(folder, error);
}

// Which surfaces the previews may draw without blending: geometry_opacity left at 1, or folded to 1 or more.
TEST_CASE("ASurfaceIsOpaqueOnlyWhenItsOpacityCannotBeBelowOne")
{
	constexpr u32 OPACITY_INPUT = static_cast<u32>(material::SurfaceField::GEOMETRY_OPACITY);

	struct Case
	{
		f32 m_Opacity;
		bool m_IsBaked;
		bool m_IsOpaque;
	};

	const Case cases[] =
	{
		{
			.m_Opacity = 1.0f,
			.m_IsBaked = false,
			.m_IsOpaque = true,
		},
		{
			.m_Opacity = 0.3f,
			.m_IsBaked = false,
			.m_IsOpaque = false,
		},
		{
			.m_Opacity = 1.0f,
			.m_IsBaked = true,
			.m_IsOpaque = true,
		},
		{
			.m_Opacity = 0.3f,
			.m_IsBaked = true,
			.m_IsOpaque = false,
		},
	};

	for (const Case& testCase : cases)
	{
		Fixture f;
		const graph::NodeHandle surface = f.AddNode("OpenPbrSurface");
		const graph::NodeHandle output = f.AddNode("MaterialOutput");
		f.Link(surface, 0, output, 0);
		f.SetInputDefault(surface, OPACITY_INPUT, testCase.m_Opacity);
		material::IR ir;
		std::vector<material::Diagnostic> diagnostics;
		REQUIRE
		(
			material::Lower(f.m_Graph, TestCatalog(), f.m_Defaults, { .m_BakeDefaults = testCase.m_IsBaked }, ir, diagnostics)
		);

		material::Optimize(ir);
		CHECK(material::IsSurfaceOpaque(ir) == testCase.m_IsOpaque);
	}

	// an opacity that is computed per pixel is never taken as opaque
	Fixture f;
	const graph::NodeHandle fresnel = f.AddNode("Fresnel");
	const graph::NodeHandle surface = f.AddNode("OpenPbrSurface");
	const graph::NodeHandle output = f.AddNode("MaterialOutput");
	f.Link(fresnel, 0, surface, OPACITY_INPUT);
	f.Link(surface, 0, output, 0);
	material::IR ir;
	std::vector<material::Diagnostic> diagnostics;
	REQUIRE(material::Lower(f.m_Graph, TestCatalog(), f.m_Defaults, {}, ir, diagnostics));
	material::Optimize(ir);
	CHECK(!material::IsSurfaceOpaque(ir));
}
