// Source/Material/Tests/MaterialXTests.cpp
// MaterialX interchange tests: the library boundary (MaterialXDocument.h), the exporter (golden text), the importer against hand-written files in
// Tests/Mtlx (open_pbr_surface, standard_surface, gltf_pbr, unsupported nodes), malformed and truncated input, and the
// round trip description -> .mtlx -> description with the interpreter result compared before and after.
// The round trip of the graph fixtures of MaterialTests.cpp lives there (RoundTrip... cases).
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

#include "doctest/doctest.h"

#include "Material/Compiler.h"
#include "Material/MaterialX.h"
#include "Material/MaterialXDocument.h"
#include "Material/NodeCatalog.h"
#include "Reflect/Registry.h"

namespace fs = std::filesystem;
using namespace material;

namespace
{
	constexpr f32 TOLERANCE = 1e-5f;

	const NodeCatalog& Catalog()
	{
		static NodeCatalog catalogue = []
		{
			reflect::Registry registry = reflect::MakeRegistry();
			RegisterNodeRecords(registry);
			NodeCatalog c;
			std::string errors;
			BuildNodeCatalog(registry, c, &errors);

			return c;
		}();

		return catalogue;
	}

	std::string ReadText(const fs::path& path)
	{
		std::string text;

		if (std::FILE* f = std::fopen(path.string().c_str(), "rb"))
		{
			char buffer[4096];
			size_t count = 0;

			while ((count = std::fread(buffer, 1, sizeof(buffer), f)) > 0)
			{
				text.append(buffer, count);
			}

			std::fclose(f);
		}

		return text;
	}

	std::string Fixture(const char* name)
	{
		return ReadText(fs::path(PRISMLAB_MATERIAL_TEST_DIRECTORY) / "Mtlx" / name);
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
				std::printf
				(
					"golden %s failed: %s\n",
					written != text.size() ? "write" : "close",
					path.string().c_str()
				);

				return false;
			}

			std::printf("golden written: %s\n", path.string().c_str());

			return true;
		}

		if (!fs::exists(path))
		{
			std::printf
			(
				"golden MISSING: %s (MATERIAL_UPDATE_GOLDEN=1 writes it when run by hand)\n",
				path.string().c_str()
			);

			return false;
		}

		const std::string want = ReadText(path);

		if (want != text)
		{
			std::printf
			(
				"golden differs: %s (MATERIAL_UPDATE_GOLDEN=1 rewrites it)\n",
				path.string().c_str()
			);
		}

		return want == text;
	}

	bool HasMessage(const Report& report, Severity severity, const char* fragment)
	{
		for (const Message& message : report.m_Messages)
		{
			if (message.m_Severity == severity &&
				message.m_Text.find(fragment) != std::string::npos)
			{
				return true;
			}
		}

		return false;
	}

	void PrintReport(const Report& report)
	{
		for (const Message& message : report.m_Messages)
		{
			std::printf
			(
				"  [%d] %s\n",
				static_cast<int>(message.m_Severity),
				message.m_Text.c_str()
			);
		}
	}

	// First node of the named kind, or ~0.
	u32 FindNode(const MaterialDescription& description, const char* kindName, u32 occurrence = 0)
	{
		const u32 kind = FindNodeType(Catalog(), kindName);

		for (u32 i = 0; i < description.m_Nodes.size(); ++i)
		{
			if (description.m_Nodes[i].m_Type == kind && occurrence-- == 0)
			{
				return i;
			}
		}

		return 0xffffffffu;
	}

	// The node feeding input `input` of `node`, or ~0.
	u32 LinkedFrom(const MaterialDescription& description, u32 node, u32 input)
	{
		for (const DescriptionLink& link : description.m_Links)
		{
			if (link.m_ToNode == node && link.m_ToInput == input)
			{
				return link.m_FromNode;
			}
		}

		return 0xffffffffu;
	}

	bool IsNear(f32 a, f32 b)
	{
		return std::fabs(a - b) <= TOLERANCE;
	}

	bool ValueIs(
		const MaterialDescription& description,
		u32 node,
		u32 input,
		f32 x,
		f32 y = 0.0f,
		f32 z = 0.0f
	)
	{
		const Vec4 v = EffectiveValue(description, Catalog(), node, input);

		return IsNear(v.x, x) && IsNear(v.y, y) && IsNear(v.z, z);
	}

	MaterialInputs SampleInputs()
	{
		MaterialInputs inputs;
		inputs.m_Uv =
		{
			.x = 0.3f,
			.y = 0.6f,
			.z = 0.0f,
			.w = 0.0f,
		};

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
			.y = 0.6f,
			.z = 0.8f,
			.w = 0.0f,
		};

		return inputs;
	}

	// Lowers and interprets a description through a real graph. False when it does not compile.
	bool Evaluate(const MaterialDescription& description, MaterialSurface& surface)
	{
		graph::Graph g = graph::CreateGraph({ .m_TypeRules = MakeTypeRules() });
		SocketDefaults defaults;
		bool isOk = BuildGraph(description, Catalog(), g, defaults) == graph::Error::NONE;
		IR ir;
		std::vector<Diagnostic> diagnostics;
		isOk = isOk && Lower(g, Catalog(), defaults, { .m_BakeDefaults = true }, ir, diagnostics);

		if (isOk)
		{
			Optimize(ir);
			std::vector<Vec4> values;
			Interpret(ir, SampleInputs(), {}, values, &surface);
		}

		graph::DestroyGraph(g);

		return isOk;
	}

	bool SameSurface(const MaterialSurface& a, const MaterialSurface& b)
	{
		return IsNear(a.m_BaseColor.x, b.m_BaseColor.x) &&
			IsNear(a.m_BaseColor.y, b.m_BaseColor.y) && IsNear(a.m_BaseColor.z, b.m_BaseColor.z) &&
			IsNear(a.m_BaseMetalness, b.m_BaseMetalness) &&
			IsNear(a.m_SpecularRoughness, b.m_SpecularRoughness) &&
			IsNear(a.m_SpecularIor, b.m_SpecularIor) &&
			IsNear(a.m_EmissionColor.x, b.m_EmissionColor.x) &&
			IsNear(a.m_EmissionColor.y, b.m_EmissionColor.y) &&
			IsNear(a.m_EmissionColor.z, b.m_EmissionColor.z) &&
			IsNear(a.m_GeometryOpacity, b.m_GeometryOpacity);
	}
} // namespace

// The library boundary: .mtlx text <-> element table. Escaped attribute values come back decoded and are escaped again on
// write; malformed text, a foreign root and a too-deep tree are an ERROR (the library's exception is caught); an xi:include
// and a second element with an existing name are reported, not skipped quietly; an older version is upgraded.
TEST_CASE("MaterialXDocumentReadsWritesAndRejects")
{
	mtlx::Document document;
	Report report;
	const char* good =
		"\xEF\xBB\xBF<?xml version=\"1.0\"?>\n<!-- c --><materialx version=\"1.39\">\n"
		"  <constant name=\"c\" type=\"float\" doc=\"1 &amp; 2 &lt;&gt; &#65;&quot;\"><input name=\"value\" type=\"float\" value=\"0.5\" /></constant>"
		"</materialx>";
	REQUIRE(mtlx::ReadDocument(good, document, report));
	const mtlx::Element& root = document.m_Elements[document.m_Root];
	CHECK((root.m_Category == "materialx" && root.m_Children.size() == 1));
	const mtlx::Element& constant = document.m_Elements[root.m_Children[0]];
	CHECK((constant.m_Category == "constant" && constant.m_Name == "c"));
	CHECK(mtlx::AttributeOr(constant, "doc") == "1 & 2 <> A\"");
	CHECK(mtlx::FindChild(document, root.m_Children[0], "input", "value") != mtlx::NO_ELEMENT);
	std::string written;
	REQUIRE(mtlx::WriteDocument(document, written, report));
	// & and " are escaped; < and > are written as they are: MaterialX patches its pugixml to allow angle brackets in
	// attribute values (ThirdParty/materialx/source/MaterialXFormat/External/PugiXML/pugixml.cpp, text_output_escaped).
	CHECK_MESSAGE
	(
		written.find("doc=\"1 &amp; 2 <> A&quot;\"") != std::string::npos,
		written.c_str()
	);

	mtlx::Document again;
	REQUIRE(mtlx::ReadDocument(written, again, report));
	CHECK
	(
		mtlx::AttributeOr(again.m_Elements[again.m_Elements[again.m_Root].m_Children[0]], "doc") ==
		"1 & 2 <> A\""
	);

	const char* bad[] =
	{
		"",          "<a>",      "<materialx></b>", "<materialx x=1/>", "<materialx x=\"1/>",
		"just text", "<other/>",
	};

	for (const char* text : bad)
	{
		Report badReport;
		CHECK_MESSAGE
		(
			(!mtlx::ReadDocument(text, document, badReport) && badReport.Count(Severity::ERROR) == 1
			),
			text
		);
	}

	std::string deep = "<materialx version=\"1.39\">";

	for (u32 i = 0; i < 400; ++i)
	{
		deep += "<nodegraph name=\"g" + std::to_string(i) + "\">";
	}

	for (u32 i = 0; i < 400; ++i)
	{
		deep += "</nodegraph>";
	}

	deep += "</materialx>";
	Report deepReport;
	CHECK
	(
		(!mtlx::ReadDocument(deep, document, deepReport) && deepReport.Count(Severity::ERROR) == 1)
	);

	Report skippedReport;
	const char* skipped =
		"<materialx version=\"1.39\" xmlns:xi=\"http://www.w3.org/2001/XInclude\">"
		"<xi:include href=\"C:/secret/other.mtlx\" />"
		"<constant name=\"twice\" type=\"float\" /><constant name=\"twice\" type=\"color3\" /></materialx>";
	REQUIRE(mtlx::ReadDocument(skipped, document, skippedReport));
	CHECK(HasMessage
	(
		skippedReport,
		Severity::WARNING,
		"xi:include 'C:/secret/other.mtlx' is not followed"
	));

	CHECK(HasMessage
	(
		skippedReport,
		Severity::WARNING,
		"constant 'twice' in <materialx> has the name of an earlier element"
	));

	CHECK(document.m_Elements[document.m_Root].m_Children.size() == 1);

	// MaterialX 1.38 is upgraded by the library on read.
	Report oldReport;
	REQUIRE(mtlx::ReadDocument
	(
		"<materialx version=\"1.38\"><constant name=\"c\" type=\"float\" /></materialx>",
		document,
		oldReport
	));

	CHECK(mtlx::AttributeOr(document.m_Elements[document.m_Root], "version") == "1.39");

	// A table the library refuses (two children with one name) is an ERROR, not an exception.
	mtlx::Document twice = mtlx::MakeDocument();
	mtlx::AddElement(twice, twice.m_Root, "constant", "same");
	mtlx::AddElement(twice, twice.m_Root, "constant", "same");
	Report twiceReport;
	CHECK((
		!mtlx::WriteDocument(twice, written, twiceReport) && twiceReport.Count(Severity::ERROR) == 1
	));
}

TEST_CASE("ExportOfSampleMatchesGoldenAndIsWellFormed")
{
	const MaterialDescription sample = MakeSampleDescription(Catalog(), "copper");
	REQUIRE(sample.m_Nodes.size() == 8);
	std::string text;
	Report report;
	REQUIRE(ExportMaterialX(sample, Catalog(), text, report));
	PrintReport(report);
	CHECK(report.m_Messages.empty());
	mtlx::Document document;
	Report readReport;
	CHECK(mtlx::ReadDocument(text, document, readReport));
	PrintReport(readReport);
	CHECK(readReport.m_Messages.empty());
	CHECK(text.find("<open_pbr_surface") != std::string::npos);
	CHECK(text.find("<surfacematerial") != std::string::npos);
	CHECK(text.find("<checkerboard") != std::string::npos);
	CHECK(text.find("<prism_fresnel") != std::string::npos);
	CHECK(text.find("emission_luminance") != std::string::npos);
	CHECK(MatchesGolden("copper.mtlx", text));
}

TEST_CASE("SampleRoundTripsAndEvaluatesTheSame")
{
	const MaterialDescription sample = MakeSampleDescription(Catalog(), "copper");
	std::string text;
	Report report;
	REQUIRE(ExportMaterialX(sample, Catalog(), text, report));
	MaterialDescription back;
	Report importReport;
	REQUIRE(ImportMaterialX(text, Catalog(), {}, back, importReport));
	std::string difference;
	CHECK_MESSAGE(AreEquivalent(sample, back, Catalog(), 1e-6f, &difference), difference.c_str());
	CHECK((importReport.Count(Severity::WARNING) == 0 && importReport.Count(Severity::ERROR) == 0));
	CHECK((
		IsNear(back.m_Nodes[1].m_Position.x, 300.0f) && IsNear(back.m_Nodes[3].m_Position.y, 540.0f)
	));

	MaterialSurface before;
	MaterialSurface after;
	REQUIRE((Evaluate(sample, before) && Evaluate(back, after)));
	CHECK(SameSurface(before, after));
	// A second pass is a fixed point: the text does not change.
	std::string again;
	REQUIRE(ExportMaterialX(back, Catalog(), again, report));
	CHECK(again == text);
}

TEST_CASE("ExportConvertsTypesAndWarnsForUnknownNodes")
{
	// float -> colour and colour -> vec3 links need MaterialX convert nodes; a node without a mapping is reported.
	MaterialDescription description;
	const u32 value = FindNodeType(Catalog(), "Value");
	const u32 normalize = FindNodeType(Catalog(), "Normalize");
	const u32 rgb = FindNodeType(Catalog(), "RGB");
	const u32 multiplyColor = FindNodeType(Catalog(), "MultiplyColor");
	description.m_Nodes =
	{
		{
			.m_Type = value,
			.m_Position = {},
		},
		{
			.m_Type = rgb,
			.m_Position = {},
		},
		{
			.m_Type = multiplyColor,
			.m_Position = {},
		},
		{
			.m_Type = normalize,
			.m_Position = {},
		},
	};

	description.m_Links =
	{
		{
			.m_FromNode = 0,
			.m_FromOutput = 0,
			.m_ToNode = 2,
			.m_ToInput = 0,
		},
		{
			.m_FromNode = 1,
			.m_FromOutput = 0,
			.m_ToNode = 3,
			.m_ToInput = 0,
		},
	}; // float -> colour input, colour -> vec3 input

	std::string text;
	Report report;
	REQUIRE(ExportMaterialX(description, Catalog(), text, report));
	CHECK(text.find("<convert") != std::string::npos);
	MaterialDescription back;
	Report importReport;
	// No surface in this file: the importer says so with an ERROR and fails.
	CHECK
	(
		(!ImportMaterialX(text, Catalog(), {}, back, importReport) &&
		 HasMessage(importReport, Severity::ERROR, "no surface shader"))
	);

	// A catalogue row without a mapping.
	NodeCatalog extended = Catalog();
	extended.m_Name.push_back("Mystery");
	extended.m_Category.push_back("Math");
	extended.m_Description.push_back("");
	extended.m_InputBegin.push_back(static_cast<u32>(extended.m_Sockets.m_Name.size()));
	extended.m_InputCount.push_back(0);
	extended.m_OutputBegin.push_back(static_cast<u32>(extended.m_Sockets.m_Name.size()));
	extended.m_OutputCount.push_back(0);
	extended.m_NodeOp.push_back(Op::PASS_THROUGH);
	// no `mtlx` entry: the kind has no MaterialX equivalent
	extended.m_MaterialXCategory.emplace_back();

	extended.m_MaterialXType.emplace_back();
	extended.m_MaterialXForm.push_back(MaterialXForm::NONE);
	MaterialDescription withMystery;
	withMystery.m_Nodes =
	{
		{
			.m_Type = extended.Count() - 1,
			.m_Position = {},
		},
	};

	Report mysteryReport;
	CHECK(ExportMaterialX(withMystery, extended, text, mysteryReport));
	CHECK(HasMessage(mysteryReport, Severity::WARNING, "no MaterialX equivalent"));
	// Invalid links are an ERROR, not a crash.
	MaterialDescription broken;
	broken.m_Nodes =
	{
		{
			.m_Type = value,
			.m_Position = {},
		},
	};

	broken.m_Links =
	{
		{
			.m_FromNode = 0,
			.m_FromOutput = 0,
			.m_ToNode = 5,
			.m_ToInput = 0,
		},
	};

	Report brokenReport;
	CHECK
	(
		(!ExportMaterialX(broken, Catalog(), text, brokenReport) &&
		 brokenReport.Count(Severity::ERROR) == 1)
	);
}

TEST_CASE("ImportsOpenPbrFixture")
{
	MaterialDescription d;
	Report report;
	REQUIRE(ImportMaterialX(Fixture("open_pbr_basic.mtlx"), Catalog(), {}, d, report));
	PrintReport(report);
	// uv, image, constant, multiply (colour), surface, output; the vector2 multiply is folded
	CHECK(d.m_Nodes.size() == 6);
	const u32 image = FindNode(d, "ImageTexture");
	const u32 uv = FindNode(d, "TextureCoordinate");
	const u32 surface = FindNode(d, "OpenPbrSurface");
	const u32 output = FindNode(d, "MaterialOutput");
	const u32 tinted = FindNode(d, "MultiplyColor");
	REQUIRE
	(
		(image != 0xffffffffu && uv != 0xffffffffu && surface != 0xffffffffu &&
		 output != 0xffffffffu && tinted != 0xffffffffu)
	);

	CHECK(LinkedFrom(d, image, 0) == uv);
	CHECK((ValueIs(d, image, 1, 3.0f) && ValueIs(d, image, 2, 0.0f)));
	CHECK((LinkedFrom(d, tinted, 0) == image && LinkedFrom(d, tinted, 1) == FindNode(d, "RGB")));
	CHECK((LinkedFrom(d, surface, 0) == tinted && LinkedFrom(d, output, 0) == surface));
	CHECK
	(
		(ValueIs(d, surface, 1, 0.6f) && ValueIs(d, surface, 2, 0.45f) &&
		 ValueIs(d, surface, 3, 1.4f))
	);

	CHECK(ValueIs(d, surface, 4, 1.0f, 0.5f, 0.0f)); // emission_color 0.5, 0.25, 0 x luminance 2
	CHECK(ValueIs(d, surface, 6, 0.9f));
	CHECK((
		IsNear(d.m_Nodes[image].m_Position.x, 400.0f) && IsNear(d.m_Nodes[uv].m_Position.y, 200.0f)
	));

	CHECK((report.Count(Severity::WARNING) == 0 && report.Count(Severity::ERROR) == 0));
	CHECK(HasMessage(report, Severity::INFO, "texture slot 0"));
	MaterialSurface surfaceValues;
	CHECK
	(
		(Evaluate(d, surfaceValues) && IsNear(surfaceValues.m_BaseMetalness, 0.6f) &&
		 IsNear(surfaceValues.m_EmissionColor.y, 0.5f))
	);
}

TEST_CASE("ImportsStandardSurfaceThroughNodegraph")
{
	MaterialDescription d;
	Report report;
	REQUIRE(ImportMaterialX(Fixture("standard_surface.mtlx"), Catalog(), {}, d, report));
	PrintReport(report);
	const u32 surface = FindNode(d, "OpenPbrSurface");
	const u32 weight = FindNode(d, "MultiplyColor"); // base (0.5) x base_color
	REQUIRE((surface != 0xffffffffu && weight != 0xffffffffu));
	CHECK
	(
		(LinkedFrom(d, surface, 0) == weight && LinkedFrom(d, weight, 0) == FindNode(d, "RGB") &&
		 ValueIs(d, weight, 1, 0.5f, 0.5f, 0.5f))
	);

	CHECK(ValueIs(d, FindNode(d, "RGB"), 0, 0.2f, 0.4f, 0.8f));
	CHECK
	(
		(ValueIs(d, surface, 1, 1.0f) && ValueIs(d, surface, 2, 0.4f) &&
		 ValueIs(d, surface, 3, 1.45f))
	);

	CHECK(ValueIs(d, surface, 4, 0.5f, 0.25f, 0.0f)); // emission 0.5 x emission_color
	CHECK(ValueIs(d, surface, 6, 0.5f)); // mean of the coloured opacity
	CHECK(HasMessage(report, Severity::WARNING, "opacity has different channels"));
	CHECK(HasMessage(report, Severity::WARNING, "'coat'"));
	CHECK(report.Count(Severity::WARNING) == 2);
}

TEST_CASE("ImportsGltfPbr")
{
	MaterialDescription d;
	Report report;
	REQUIRE(ImportMaterialX(Fixture("gltf_pbr.mtlx"), Catalog(), {}, d, report));
	const u32 surface = FindNode(d, "OpenPbrSurface");
	REQUIRE((surface != 0xffffffffu && d.m_Nodes.size() == 2));
	CHECK
	(
		(ValueIs(d, surface, 0, 0.9f, 0.1f, 0.1f) && ValueIs(d, surface, 1, 0.2f) &&
		 ValueIs(d, surface, 2, 0.7f))
	);

	CHECK
	(
		(ValueIs(d, surface, 3, 1.5f) && ValueIs(d, surface, 4, 0.2f, 0.4f, 0.6f) &&
		 ValueIs(d, surface, 6, 0.8f))
	);

	CHECK((
		HasMessage(report, Severity::WARNING, "'occlusion'") && report.Count(Severity::WARNING) == 1
	));
}

TEST_CASE("ImportReportsUnsupportedNodes")
{
	MaterialDescription d;
	Report report;
	REQUIRE(ImportMaterialX(Fixture("unsupported_nodes.mtlx"), Catalog(), {}, d, report));
	PrintReport(report);
	CHECK(d.m_Nodes.size() == 3); // image, surface, material: the second material is not read
	const u32 surface = FindNode(d, "OpenPbrSurface");
	REQUIRE(surface != 0xffffffffu);
	CHECK(LinkedFrom(d, surface, 0) == FindNode(d, "ImageTexture"));
	// ramp: default kept
	CHECK((LinkedFrom(d, surface, 2) == 0xffffffffu && ValueIs(d, surface, 2, 0.3f)));

	CHECK(HasMessage(report, Severity::WARNING, "unsupported node ramplr 'roughness_ramp'"));
	CHECK(HasMessage(report, Severity::WARNING, "unsupported node add 'grain_plus'"));
	CHECK(HasMessage(report, Severity::WARNING, "unsupported node noise3d 'grain'"));
	CHECK(HasMessage(report, Severity::WARNING, "uaddressmode 'clamp'"));
	CHECK(HasMessage(report, Severity::WARNING, "'fuzz_weight'"));
	CHECK(!HasMessage(report, Severity::WARNING, "transmission_weight"));
	CHECK(HasMessage(report, Severity::INFO, "2 materials: 'M_a' imported, not imported: M_b"));
	MaterialSurface surfaceValues;
	CHECK(Evaluate(d, surfaceValues)); // the result still compiles and runs

	MaterialDescription second;
	Report secondReport;
	REQUIRE(ImportMaterialX
	(
		Fixture("unsupported_nodes.mtlx"),
		Catalog(),
		{ .m_MaterialName = "M_b" },
		second,
		secondReport
	));

	CHECK
	(
		(second.m_Nodes.size() == 2 &&
		 ValueIs(second, FindNode(second, "OpenPbrSurface"), 0, 0.0f, 1.0f, 0.0f))
	);

	Report missingReport;
	CHECK(!ImportMaterialX
	(
		Fixture("unsupported_nodes.mtlx"),
		Catalog(),
		{ .m_MaterialName = "nope" },
		second,
		missingReport
	));
}

TEST_CASE("ImportRejectsMalformedAndSurvivesTruncation")
{
	MaterialDescription d;
	Report report;
	CHECK
	(
		(!ImportMaterialX("not xml at all", Catalog(), {}, d, report) &&
		 HasMessage(report, Severity::ERROR, "not valid XML"))
	);

	Report rootReport;
	CHECK
	(
		(!ImportMaterialX("<other/>", Catalog(), {}, d, rootReport) &&
		 HasMessage(rootReport, Severity::ERROR, "not <materialx>"))
	);

	Report emptyReport;
	CHECK
	(
		(!ImportMaterialX("<materialx version=\"1.39\"/>", Catalog(), {}, d, emptyReport) &&
		 emptyReport.Count(Severity::ERROR) == 1)
	);

	// A surface with no material gets a MaterialOutput; a link to a missing node and a bad value are warnings, not failures.
	const char* loose =
		"<materialx version=\"1.39\"><open_pbr_surface name=\"s\" type=\"surfaceshader\">"
		"<input name=\"base_color\" type=\"color3\" nodename=\"missing\" />"
		"<input name=\"base_metalness\" type=\"float\" value=\"abc\" /></open_pbr_surface></materialx>";
	Report looseReport;
	REQUIRE(ImportMaterialX(loose, Catalog(), {}, d, looseReport));
	CHECK
	(
		(d.m_Nodes.size() == 2 && looseReport.Count(Severity::WARNING) == 2 &&
		 HasMessage(looseReport, Severity::INFO, "MaterialOutput was added"))
	);

	// Every prefix of a real file either imports or fails with an ERROR; never a crash.
	const std::string text = Fixture("open_pbr_basic.mtlx");
	REQUIRE(!text.empty());

	for (size_t length = 0; length < text.size(); ++length)
	{
		Report truncatedReport;
		MaterialDescription truncated;
		const bool isOk = ImportMaterialX
		(
			std::string_view(text).substr(0, length),
			Catalog(),
			{},
			truncated,
			truncatedReport
		);

		CHECK((isOk || truncatedReport.Count(Severity::ERROR) > 0));
	}
}

// A boolean reads as 0 or 1 (without a warning); nan, inf, hex floats and trailing text are not numbers.
TEST_CASE("ImportReadsBooleansAndRejectsNonFiniteNumbers")
{
	auto importMetalness =
		[](const char* type, const char* value, MaterialDescription& d, Report& report)
	{
		const std::string text =
			std::string
			(
				"<materialx version=\"1.39\"><open_pbr_surface name=\"s\" type=\"surfaceshader\">"
			) +
			"<input name=\"base_metalness\" type=\"" + type + "\" value=\"" + value + "\" />" +
			"</open_pbr_surface></materialx>";

		return ImportMaterialX(text, Catalog(), {}, d, report);
	};

	const u32 metalnessInput = 1;
	{
		MaterialDescription d;
		Report report;
		REQUIRE(importMetalness("boolean", "true", d, report));
		const u32 surface = FindNode(d, "OpenPbrSurface");
		CHECK((surface != 0xffffffffu && report.Count(Severity::WARNING) == 0));
		CHECK(ValueIs(d, surface, metalnessInput, 1.0f));
	}
	{
		MaterialDescription d;
		Report report;
		REQUIRE(importMetalness("boolean", "false", d, report));
		CHECK
		(
			(report.Count(Severity::WARNING) == 0 &&
			 ValueIs(d, FindNode(d, "OpenPbrSurface"), metalnessInput, 0.0f))
		);
	}
	for (const char* value : { "nan", "inf", "-inf", "infinity", "0x1p3", "1.5abc", "1e999" })
	{
		MaterialDescription d;
		Report report;
		REQUIRE(importMetalness("float", value, d, report));
		CHECK(HasMessage(report, Severity::WARNING, "cannot be read"));
		// The rejected value leaves the input at its catalogue default.
		const Vec4 defaultValue =
			Catalog().m_Sockets.m_Default
				[Catalog().m_InputBegin[FindNodeType(Catalog(), "OpenPbrSurface")] +
				 metalnessInput];
		CHECK(ValueIs(d, FindNode(d, "OpenPbrSurface"), metalnessInput, defaultValue.x));
	}

	{
		MaterialDescription d;
		Report report;
		REQUIRE(importMetalness("boolean", "maybe", d, report));
		CHECK(HasMessage(report, Severity::WARNING, "cannot be read"));
	}
}

// A link or value that names a node outside the description is reported with its index, never indexed.
TEST_CASE("BuildGraphRejectsBadIndicesAndNamesTheFailingLink")
{
	MaterialDescription d = MakeSampleDescription(Catalog(), "copper");
	REQUIRE((!d.m_Nodes.empty() && d.m_Links.size() >= 3));
	const auto build = [&](const MaterialDescription& description, u32* failedLink)
	{
		graph::Graph g = graph::CreateGraph({ .m_TypeRules = MakeTypeRules() });
		SocketDefaults defaults;
		const graph::Error error = BuildGraph(description, Catalog(), g, defaults, failedLink);
		graph::DestroyGraph(g);

		return error;
	};

	u32 failedLink = NO_FAILED_LINK;
	CHECK((build(d, &failedLink) == graph::Error::NONE && failedLink == NO_FAILED_LINK));
	MaterialDescription badNode = d;
	badNode.m_Links[2].m_FromNode = 9999;
	CHECK((build(badNode, &failedLink) == graph::Error::INVALID_ARGUMENT && failedLink == 2));
	MaterialDescription badSocket = d;
	badSocket.m_Links[1].m_ToInput = 200;
	failedLink = NO_FAILED_LINK;
	CHECK((build(badSocket, &failedLink) != graph::Error::NONE && failedLink == 1));
	MaterialDescription badValue = d;
	badValue.m_Values[0].m_Node = 9999;
	failedLink = NO_FAILED_LINK;
	CHECK
	(
		(build(badValue, &failedLink) == graph::Error::INVALID_ARGUMENT &&
		 failedLink == NO_FAILED_LINK)
	);

	MaterialDescription badValueSocket = d;
	badValueSocket.m_Values[0].m_Input = 200;
	CHECK
	(
		(build(badValueSocket, &failedLink) == graph::Error::INVALID_ARGUMENT &&
		 failedLink == NO_FAILED_LINK)
	);
}

TEST_CASE("ExportedTextureSlotsAndScaleRoundTrip")
{
	MaterialDescription d;
	d.m_Nodes =
	{ {
					  .m_Type = FindNodeType(Catalog(), "ImageTexture"),
					  .m_Position = {},
				  },
				  {
					  .m_Type = FindNodeType(Catalog(), "ImageTexture"),
					  .m_Position = {},
				  },
				  {
					  .m_Type = FindNodeType(Catalog(), "OpenPbrSurface"),
					  .m_Position = {},
				  },
				  {
					  .m_Type = FindNodeType(Catalog(), "MaterialOutput"),
					  .m_Position = {},
				  } };

	d.m_Values =
	{
		{
			.m_Node = 0,
			.m_Input = 1,
			.m_Value =
			{
			    .x = 2.5f,
			    .y = 0,
			    .z = 0,
			    .w = 0,
			},
		},
		{
			.m_Node = 0,
			.m_Input = 2,
			.m_Value =
			{
			    .x = 3.0f,
			    .y = 0,
			    .z = 0,
			    .w = 0,
			},
		},
		{
			.m_Node = 1,
			.m_Input = 2,
			.m_Value =
			{
			    .x = 1.0f,
			    .y = 0,
			    .z = 0,
			    .w = 0,
			},
		},
	};

	d.m_Links =
	{
		{
			.m_FromNode = 0,
			.m_FromOutput = 0,
			.m_ToNode = 2,
			.m_ToInput = 0,
		},
		{
			.m_FromNode = 1,
			.m_FromOutput = 0,
			.m_ToNode = 2,
			.m_ToInput = 4,
		},
		{
			.m_FromNode = 2,
			.m_FromOutput = 0,
			.m_ToNode = 3,
			.m_ToInput = 0,
		},
	};

	std::string text;
	Report report;
	REQUIRE(ExportMaterialX(d, Catalog(), text, report));
	CHECK
	(
		(text.find("prismlab-slot-3.png") != std::string::npos &&
		 text.find("prismlab-slot-1.png") != std::string::npos)
	);

	MaterialDescription back;
	Report importReport;
	REQUIRE(ImportMaterialX(text, Catalog(), {}, back, importReport));
	std::string difference;
	CHECK_MESSAGE(AreEquivalent(d, back, Catalog(), 1e-6f, &difference), difference.c_str());
	CHECK(importReport.m_Messages.empty());
}

TEST_CASE("BatchImportAndExportRunOnTheCallersJobSystem")
{
	// The same files imported serially and on a job system with workers give the same descriptions and reports.
	const std::string files[4] =
	{ Fixture("open_pbr_basic.mtlx"),
								   Fixture("standard_surface.mtlx"),
								   Fixture("gltf_pbr.mtlx"),
								   Fixture("unsupported_nodes.mtlx") };

	std::vector<ImportBatchItem> serial(8);
	std::vector<ImportBatchItem> parallel(8);

	for (u32 i = 0; i < 8; ++i)
	{
		serial[i].m_Text = parallel[i].m_Text = files[i % 4];
	}

	jobs::JobSystem system({ .m_WorkerThreadCount = 3 });
	ImportMaterialXBatch(serial, Catalog(), nullptr);
	ImportMaterialXBatch(parallel, Catalog(), &system);

	for (u32 i = 0; i < 8; ++i)
	{
		std::string difference;
		CHECK((serial[i].m_IsOk && parallel[i].m_IsOk));
		CHECK_MESSAGE
		(
			AreEquivalent
			(
				serial[i].m_Description,
				parallel[i].m_Description,
				Catalog(),
				0.0f,
				&difference
			),
			difference.c_str()
		);

		CHECK(serial[i].m_Report.m_Messages.size() == parallel[i].m_Report.m_Messages.size());
	}

	std::vector<ExportBatchItem> exports(8);

	for (u32 i = 0; i < 8; ++i)
	{
		exports[i].m_Description = &serial[i].m_Description;
	}

	ExportMaterialXBatch(exports, Catalog(), &system);

	for (u32 i = 0; i < 8; ++i)
	{
		std::string again;
		Report report;
		CHECK
		(
			(exports[i].m_IsOk &&
			 ExportMaterialX(serial[i].m_Description, Catalog(), again, report) &&
			 again == exports[i].m_Text)
		);
	}
}

// What the importer must report: inputs no import step reads (an image's
// `default`, a third input on a two-input node, a surfacematerial's `displacementshader`), an output name the node does
// not have, a texture slot past the last one, a second node with an existing name. Each is a WARNING, and what is kept
// survives an export and a second import unchanged and without warnings.
TEST_CASE("ImportReportsWhatItDropsAndTheRestRoundTrips")
{
	const char* text =
		"<materialx version=\"1.39\">"
		"<image name=\"img\" type=\"color3\"><input name=\"file\" type=\"filename\" value=\"prismlab-slot-12.png\" />"
		"<input name=\"default\" type=\"color3\" value=\"1, 0, 1\" /></image>"
		"<multiply name=\"tint\" type=\"color3\"><input name=\"in1\" type=\"color3\" nodename=\"img\" />"
		"<input name=\"in2\" type=\"color3\" value=\"0.5, 0.5, 0.5\" /><input name=\"in3\" type=\"float\" value=\"2\" /></multiply>"
		"<constant name=\"tint\" type=\"float\"><input name=\"value\" type=\"float\" value=\"7\" /></constant>"
		"<separate3 name=\"split\" type=\"multioutput\"><input name=\"in\" type=\"vector3\" value=\"0.1, 0.2, 0.3\" /></separate3>"
		"<open_pbr_surface name=\"s\" type=\"surfaceshader\"><input name=\"base_color\" type=\"color3\" nodename=\"tint\" />"
		"<input name=\"base_metalness\" type=\"float\" nodename=\"split\" output=\"outw\" /></open_pbr_surface>"
		"<surfacematerial name=\"m\" type=\"material\"><input name=\"surfaceshader\" type=\"surfaceshader\" nodename=\"s\" />"
		"<input name=\"displacementshader\" type=\"displacementshader\" nodename=\"s\" /></surfacematerial>"
		"</materialx>";
	MaterialDescription d;
	Report report;
	REQUIRE(ImportMaterialX(text, Catalog(), {}, d, report));
	PrintReport(report);
	CHECK(HasMessage(report, Severity::WARNING, "image 'img': input 'default' has no equivalent"));
	CHECK(HasMessage(report, Severity::WARNING, "multiply 'tint': input 'in3' has no equivalent"));
	CHECK(HasMessage
	(
		report,
		Severity::WARNING,
		"surfacematerial 'm': input 'displacementshader' has no equivalent"
	));

	CHECK(HasMessage
	(
		report,
		Severity::WARNING,
		"reads output 'outw' of separate3 'split', which has no such output"
	));

	CHECK(HasMessage
	(
		report,
		Severity::WARNING,
		"'prismlab-slot-12.png' names a texture slot past the last one"
	));

	CHECK(HasMessage
	(
		report,
		Severity::WARNING,
		"constant 'tint' in <materialx> has the name of an earlier element"
	));

	CHECK((report.Count(Severity::WARNING) == 6 && report.Count(Severity::ERROR) == 0));
	const u32 image = FindNode(d, "ImageTexture");
	const u32 surface = FindNode(d, "OpenPbrSurface");
	REQUIRE((image != 0xffffffffu && surface != 0xffffffffu && FindNode(d, "Value") == 0xffffffffu)
	);

	CHECK(ValueIs(d, image, 2, 3.0f)); // the last slot
	CHECK
	(
		(LinkedFrom(d, surface, 0) == FindNode(d, "MultiplyColor") &&
		 LinkedFrom(d, surface, 1) == 0xffffffffu)
	);

	std::string written;
	Report exportReport;
	REQUIRE(ExportMaterialX(d, Catalog(), written, exportReport));
	CHECK(exportReport.m_Messages.empty());
	MaterialDescription back;
	Report backReport;
	REQUIRE(ImportMaterialX(written, Catalog(), {}, back, backReport));
	PrintReport(backReport);
	std::string difference;
	CHECK_MESSAGE(AreEquivalent(d, back, Catalog(), 1e-6f, &difference), difference.c_str());
	CHECK((backReport.Count(Severity::WARNING) == 0 && backReport.Count(Severity::ERROR) == 0));
}

// The named material is the one imported, also when there is no choice and in a file with surface shaders only.
TEST_CASE("ImportSelectsTheRequestedMaterialOrFails")
{
	const char* shaders =
		"<materialx version=\"1.39\">"
		"<open_pbr_surface name=\"red\" type=\"surfaceshader\"><input name=\"base_color\" type=\"color3\" value=\"1, 0, 0\" />"
		"</open_pbr_surface>"
		"<open_pbr_surface name=\"green\" type=\"surfaceshader\"><input name=\"base_color\" type=\"color3\" value=\"0, 1, 0\" />"
		"</open_pbr_surface></materialx>";
	MaterialDescription d;
	Report report;
	REQUIRE(ImportMaterialX(shaders, Catalog(), { .m_MaterialName = "green" }, d, report));
	const u32 surface = FindNode(d, "OpenPbrSurface");
	REQUIRE((surface != 0xffffffffu && d.m_Nodes.size() == 2));
	CHECK(ValueIs(d, surface, 0, 0.0f, 1.0f, 0.0f));
	CHECK(LinkedFrom(d, FindNode(d, "MaterialOutput"), 0) == surface);
	Report firstReport;
	REQUIRE(ImportMaterialX(shaders, Catalog(), {}, d, firstReport));
	CHECK(ValueIs(d, FindNode(d, "OpenPbrSurface"), 0, 1.0f, 0.0f, 0.0f));

	Report unknownReport;
	CHECK
	(
		(!ImportMaterialX
		 (
			 Fixture("gltf_pbr.mtlx"),
			 Catalog(),
			 { .m_MaterialName = "nope" },
			 d,
			 unknownReport
		 ) &&
		 HasMessage(unknownReport, Severity::ERROR, "no material named 'nope'"))
	);
}

// A material no surface shader can be mapped into is refused: its graph could not be compiled.
TEST_CASE("ImportFailsWithoutAMappableSurfaceShader")
{
	const char* files[] =
	{
		"<materialx version=\"1.39\"><surfacematerial name=\"m\" type=\"material\" /></materialx>",
		"<materialx version=\"1.39\"><UsdPreviewSurface name=\"u\" type=\"surfaceshader\" />"
		"<surfacematerial name=\"m\" type=\"material\">"
		"<input name=\"surfaceshader\" type=\"surfaceshader\" nodename=\"u\" /></surfacematerial></materialx>",
	};

	for (const char* text : files)
	{
		MaterialDescription d;
		Report report;
		CHECK_MESSAGE(!ImportMaterialX(text, Catalog(), {}, d, report), text);
		CHECK(HasMessage(report, Severity::ERROR, "no surface shader"));
		CHECK(d.m_Nodes.empty());
	}
}

// A surfacematerial has no output: a connection to one is reported, and only the imported material gets an output node.
TEST_CASE("ImportIgnoresAConnectionFromAMaterial")
{
	const char* text =
		"<materialx version=\"1.39\">"
		"<surfacematerial name=\"other\" type=\"material\" />"
		"<open_pbr_surface name=\"s\" type=\"surfaceshader\">"
		"<input name=\"base_metalness\" type=\"float\" nodename=\"other\" /></open_pbr_surface>"
		"<surfacematerial name=\"m\" type=\"material\">"
		"<input name=\"surfaceshader\" type=\"surfaceshader\" nodename=\"s\" /></surfacematerial></materialx>";
	MaterialDescription d;
	Report report;
	REQUIRE(ImportMaterialX(text, Catalog(), { .m_MaterialName = "m" }, d, report));
	CHECK(HasMessage(report, Severity::WARNING, "which has no output"));
	CHECK((d.m_Nodes.size() == 2 && LinkedFrom(d, FindNode(d, "OpenPbrSurface"), 1) == 0xffffffffu)
	);
}

// gltf_pbr's opacity depends on alpha_mode: OPAQUE (the default) ignores alpha, MASK compares it with alpha_cutoff,
// BLEND takes it.
TEST_CASE("ImportAppliesGltfAlphaModes")
{
	struct Case
	{
		const char* m_Inputs;
		f32 m_Opacity;
	};
	const Case cases[] =
	{
		{ .m_Inputs = "", .m_Opacity = 1.0f },
		{ .m_Inputs = "<input name=\"alpha_mode\" type=\"integer\" value=\"1\" />",
		  .m_Opacity = 0.0f },
		{
			.m_Inputs = "<input name=\"alpha_mode\" type=\"integer\" value=\"1\" />"
						"<input name=\"alpha_cutoff\" type=\"float\" value=\"0.2\" />",
			.m_Opacity = 1.0f,
		},
		{ .m_Inputs = "<input name=\"alpha_mode\" type=\"integer\" value=\"2\" />",
		  .m_Opacity = 0.3f },
	};

	for (const Case& testCase : cases)
	{
		const std::string text =
			std::string("<materialx version=\"1.39\"><gltf_pbr name=\"s\" type=\"surfaceshader\">"
			) +
			"<input name=\"alpha\" type=\"float\" value=\"0.3\" />" + testCase.m_Inputs +
			"</gltf_pbr></materialx>";
		MaterialDescription d;
		Report report;
		REQUIRE(ImportMaterialX(text, Catalog(), {}, d, report));
		CHECK_MESSAGE
		(
			ValueIs(d, FindNode(d, "OpenPbrSurface"), 6, testCase.m_Opacity),
			testCase.m_Inputs
		);

		CHECK(report.Count(Severity::WARNING) == 0);
	}
}

// A weighted colour that is not a colour is reported like any other value that does not fit.
TEST_CASE("ImportReportsAWeightedValueOfTheWrongType")
{
	const char* text =
		"<materialx version=\"1.39\"><standard_surface name=\"s\" type=\"surfaceshader\">"
		"<input name=\"base\" type=\"float\" value=\"0.5\" />"
		"<input name=\"base_color\" type=\"vector2\" value=\"0.5, 0.5\" /></standard_surface></materialx>";
	MaterialDescription d;
	Report report;
	REQUIRE(ImportMaterialX(text, Catalog(), {}, d, report));
	CHECK(HasMessage(report, Severity::WARNING, "does not fit input 'base_color'"));
}

// A "prismlab-slot-<n>" file keeps its slot whatever else the file names, in either order; a nameless image takes none.
TEST_CASE("ImportKeepsNamedTextureSlotsFree")
{
	const std::string named =
		"<image name=\"named\" type=\"color3\">"
		"<input name=\"file\" type=\"filename\" value=\"prismlab-slot-0.png\" /></image>";
	const std::string foreign =
		"<image name=\"foreign\" type=\"color3\">"
		"<input name=\"file\" type=\"filename\" value=\"wood.png\" /></image>";
	const std::string surfaceText =
		"<open_pbr_surface name=\"s\" type=\"surfaceshader\">"
		"<input name=\"base_color\" type=\"color3\" nodename=\"named\" />"
		"<input name=\"emission_color\" type=\"color3\" nodename=\"foreign\" />"
		"<input name=\"emission_luminance\" type=\"float\" value=\"1\" /></open_pbr_surface></materialx>";

	for (const std::string& images : { named + foreign, foreign + named })
	{
		MaterialDescription d;
		Report report;
		REQUIRE(ImportMaterialX
		(
			"<materialx version=\"1.39\">" + images + surfaceText,
			Catalog(),
			{},
			d,
			report
		));

		const u32 surface = FindNode(d, "OpenPbrSurface");
		REQUIRE(surface != 0xffffffffu);
		CHECK(ValueIs(d, LinkedFrom(d, surface, 0), 2, 0.0f));
		CHECK(ValueIs(d, LinkedFrom(d, surface, 4), 2, 1.0f));
	}

	const std::string nameless =
		"<materialx version=\"1.39\"><image name=\"named\" type=\"color3\" />";
	MaterialDescription d;
	Report report;
	REQUIRE(ImportMaterialX(nameless + foreign + surfaceText, Catalog(), {}, d, report));
	CHECK(HasMessage(report, Severity::WARNING, "no file name"));
	CHECK(ValueIs(d, LinkedFrom(d, FindNode(d, "OpenPbrSurface"), 4), 2, 0.0f));
}

// MaterialX's checkerboard defaults: UV set 0 for the texcoord, color2 in the tile at the origin.
TEST_CASE("ImportReadsTheCheckerboardAsMaterialXDefinesIt")
{
	const auto importChecker = [](const char* inputs, MaterialDescription& d, Report& report)
	{
		const std::string text =
			std::string("<materialx version=\"1.39\"><checkerboard name=\"c\" type=\"color3\">") +
			inputs +
			"</checkerboard><open_pbr_surface name=\"s\" type=\"surfaceshader\">"
			"<input name=\"base_color\" type=\"color3\" nodename=\"c\" /></open_pbr_surface></materialx>";

		return ImportMaterialX(text, Catalog(), {}, d, report);
	};

	MaterialDescription d;
	Report bareReport;
	REQUIRE(importChecker("", d, bareReport));
	const u32 checker = FindNode(d, "CheckerTexture");
	const u32 texcoord = FindNode(d, "TextureCoordinate");
	REQUIRE((checker != 0xffffffffu && texcoord != 0xffffffffu));
	CHECK(LinkedFrom(d, checker, 0) == texcoord);
	// white and black
	CHECK(HasMessage(bareReport, Severity::WARNING, "checker colours are ignored"));

	Report fixedReport;
	REQUIRE(importChecker
	(
		"<input name=\"color1\" type=\"color3\" value=\"0.8, 0.8, 0.8\" />"
		"<input name=\"color2\" type=\"color3\" value=\"0.2, 0.2, 0.2\" />",
		d,
		fixedReport
	));

	CHECK(fixedReport.Count(Severity::WARNING) == 0);

	Report swappedReport;
	REQUIRE(importChecker
	(
		"<input name=\"color1\" type=\"color3\" value=\"0.2, 0.2, 0.2\" />"
		"<input name=\"color2\" type=\"color3\" value=\"0.8, 0.8, 0.8\" />",
		d,
		swappedReport
	));

	CHECK(HasMessage(swappedReport, Severity::WARNING, "checker colours are ignored"));
}

// MaterialX's viewdirection points from the eye to the surface, PrismLab's ViewDirection the other way; a `normal`
// without a space is in object space. The sample view direction is (0, 0.6, 0.8) in PrismLab's sense.
TEST_CASE("ImportTurnsTheViewDirectionAndNamesUnsupportedSpaces")
{
	const std::string dot =
		"<dotproduct name=\"d\" type=\"float\"><input name=\"in1\" type=\"vector3\" nodename=\"toDot\" />"
		"<input name=\"in2\" type=\"vector3\" value=\"0, 0, 1\" /></dotproduct>"
		"<open_pbr_surface name=\"s\" type=\"surfaceshader\">"
		"<input name=\"base_metalness\" type=\"float\" nodename=\"d\" /></open_pbr_surface></materialx>";
	{
		const std::string text =
			"<materialx version=\"1.39\"><viewdirection name=\"toDot\" type=\"vector3\" />" + dot;
		MaterialDescription d;
		Report report;
		REQUIRE(ImportMaterialX(text, Catalog(), {}, d, report));
		CHECK(report.Count(Severity::WARNING) == 0); // its default space is world
		CHECK(FindNode(d, "MultiplyColor") != 0xffffffffu);
		MaterialSurface surface;
		REQUIRE(Evaluate(d, surface));
		CHECK(IsNear(surface.m_BaseMetalness, -0.8f));
	}
	{
		const std::string text =
			"<materialx version=\"1.39\"><viewdirection name=\"raw\" type=\"vector3\" />"
			"<multiply name=\"toDot\" type=\"vector3\"><input name=\"in1\" type=\"vector3\" nodename=\"raw\" />"
			"<input name=\"in2\" type=\"float\" value=\"-1\" /></multiply>" +
			dot;
		MaterialDescription d;
		Report report;
		REQUIRE(ImportMaterialX(text, Catalog(), {}, d, report));
		CHECK(report.Count(Severity::WARNING) == 0);
		CHECK
		(
			(FindNode(d, "ViewDirection") != 0xffffffffu &&
			 FindNode(d, "MultiplyColor") == 0xffffffffu)
		);

		MaterialSurface surface;
		REQUIRE(Evaluate(d, surface));
		CHECK(IsNear(surface.m_BaseMetalness, 0.8f));
	}
	{
		const std::string text =
			"<materialx version=\"1.39\"><normal name=\"toDot\" type=\"vector3\" />" + dot;
		MaterialDescription d;
		Report report;
		REQUIRE(ImportMaterialX(text, Catalog(), {}, d, report));
		CHECK(HasMessage(report, Severity::WARNING, "normal 'toDot': no space input"));
	}
}

TEST_CASE("CatalogueCarriesTheMaterialXMapping")
{
	// The mapping is data of the node records (Nodes/material_nodes.meta), read through the reflected catalogue.
	const NodeCatalog& c = Catalog();
	const u32 mix = FindNodeType(c, "MixColor");
	REQUIRE(mix != INVALID_TYPE);
	CHECK
	(
		(c.m_MaterialXCategory[mix] == "mix" && c.m_MaterialXType[mix] == "color3" &&
		 c.m_MaterialXForm[mix] == MaterialXForm::DIRECT)
	);

	CHECK
	(
		(c.m_Sockets.m_MaterialXName[c.m_InputBegin[mix]] == "mix" &&
		 c.m_Sockets.m_MaterialXName[c.m_InputBegin[mix] + 1] == "bg")
	);

	const u32 separate = FindNodeType(c, "SeparateXyz");
	CHECK(c.m_Sockets.m_MaterialXName[c.m_OutputBegin[separate] + 2] == "outz");

	// every catalogue kind is mapped, so none is ever skipped on export
	for (u32 kind = 0; kind < c.Count(); ++kind)
	{
		CHECK_MESSAGE(c.m_MaterialXForm[kind] != MaterialXForm::NONE, c.m_Name[kind].c_str());
	}
}

// A long chain written last-to-first gets one column per node (depth is a longest path, not file order).
TEST_CASE("ImportLaysOutAReverseOrderedChainByDepth")
{
	constexpr u32 CHAIN_LENGTH = 600;
	constexpr f32 COLUMN_WIDTH = 320.0f; // LAYOUT_COLUMN_WIDTH in MaterialXImport.cpp
	std::string text = "<materialx version=\"1.39\">";

	// m<CHAIN_LENGTH - 1> comes first in the file and m0 last; every node reads the one before it.
	for (u32 i = CHAIN_LENGTH; i-- > 0;)
	{
		text += "<multiply name=\"m" + std::to_string(i) + "\" type=\"color3\">";

		if (i > 0)
		{
			text += "<input name=\"in1\" type=\"color3\" nodename=\"m" + std::to_string(i - 1) +
				"\" />";
		}
		else
		{
			text += "<input name=\"in1\" type=\"color3\" value=\"0.5, 0.5, 0.5\" />";
		}

		text += "<input name=\"in2\" type=\"color3\" value=\"0.9, 0.9, 0.9\" /></multiply>";
	}

	text += "<open_pbr_surface name=\"s\" type=\"surfaceshader\">"
			"<input name=\"base_color\" type=\"color3\" nodename=\"m" +
		std::to_string(CHAIN_LENGTH - 1) + "\" /></open_pbr_surface></materialx>";
	MaterialDescription d;
	Report report;
	REQUIRE(ImportMaterialX(text, Catalog(), {}, d, report));
	f32 farthest = 0.0f;

	for (const auto& node : d.m_Nodes)
	{
		farthest = std::max(farthest, node.m_Position.x);
	}

	CHECK(d.m_Nodes.size() >= CHAIN_LENGTH);
	CHECK(farthest >= static_cast<f32>(CHAIN_LENGTH - 1) * COLUMN_WIDTH);
}
