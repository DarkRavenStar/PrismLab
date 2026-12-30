// Source/Material/Tests/MaterialXTests.cpp
// MaterialX interchange tests.
//
// Covered:
//   - The library boundary (MaterialXDocument.h).
//   - The exporter (golden text).
//   - The importer against hand-written files in Tests/Mtlx (open_pbr_surface, standard_surface, gltf_pbr, unsupported nodes).
//   - Malformed and truncated input.
//   - The round trip description -> .mtlx -> description, with the interpreter result compared before and after.
//
// The round trip of the graph fixtures is in MaterialTests.cpp (MaterialXRoundTrip... cases).

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <string>
#include <vector>

#include "doctest/doctest.h"

#include "Material/Compiler.h"
#include "Material/MaterialX.h"
#include "Material/MaterialXDocument.h"
#include "Material/NodeCatalog.h"
#include "Reflect/Registry.h"

namespace fs = std::filesystem;
namespace mtlx = material::mtlx;

namespace
{
	constexpr f32 TOLERANCE = 1e-5f;

	const material::NodeCatalog& Catalog()
	{
		static material::NodeCatalog catalogue = []
		{
			reflect::Registry registry = reflect::MakeRegistry();
			material::RegisterNodeRecords(registry);
			material::NodeCatalog c;
			std::string errors;
			material::BuildNodeCatalog(registry, c, &errors);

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

		const std::string want = ReadText(path);

		if (want != text)
		{
			std::printf("golden differs: %s (MATERIAL_UPDATE_GOLDEN=1 rewrites it)\n", path.string().c_str());
		}

		return want == text;
	}

	bool HasMessage(const material::Report& report, material::Severity severity, const char* fragment)
	{
		for (const material::Message& message : report.m_Messages)
		{
			if (message.m_Severity == severity &&
				message.m_Text.find(fragment) != std::string::npos)
			{
				return true;
			}
		}

		return false;
	}

	void PrintReport(const material::Report& report)
	{
		for (const material::Message& message : report.m_Messages)
		{
			std::printf("  [%d] %s\n", static_cast<int>(message.m_Severity), message.m_Text.c_str());
		}
	}

	// First node of the named kind, or ~0.
	u32 FindNode(const material::MaterialDescription& description, const char* nodeTypeName, u32 occurrence = 0)
	{
		const u32 nodeType = material::FindNodeType(Catalog(), nodeTypeName);

		for (u32 i = 0; i < description.m_Nodes.size(); ++i)
		{
			if (description.m_Nodes[i].m_Type == nodeType && occurrence-- == 0)
			{
				return i;
			}
		}

		return 0xffffffffu;
	}

	// The node feeding input `input` of `node`, or ~0.
	u32 LinkedFrom(const material::MaterialDescription& description, u32 node, u32 input)
	{
		for (const material::DescriptionLink& link : description.m_Links)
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

	bool ValueIs(const material::MaterialDescription& description, u32 node, u32 input, f32 x, f32 y = 0.0f, f32 z = 0.0f)
	{
		const material::Vec4 v = material::EffectiveValue(description, Catalog(), node, input);

		return IsNear(v.x, x) && IsNear(v.y, y) && IsNear(v.z, z);
	}

	material::MaterialInputs SampleInputs()
	{
		material::MaterialInputs inputs;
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
	bool Evaluate(const material::MaterialDescription& description, material::MaterialSurface& surface)
	{
		graph::Graph g = graph::CreateGraph({ .m_TypeRules = material::MakeTypeRules() });
		material::SocketDefaults defaults;
		bool isOk = material::BuildGraph(description, Catalog(), g, defaults) == graph::Error::NONE;
		material::IR ir;
		std::vector<material::Diagnostic> diagnostics;
		isOk = isOk && material::Lower(g, Catalog(), defaults, { .m_BakeDefaults = true }, ir, diagnostics);

		if (isOk)
		{
			material::Optimize(ir);
			std::vector<material::Vec4> values;
			material::Interpret(ir, SampleInputs(), {}, values, &surface);
		}

		graph::DestroyGraph(g);

		return isOk;
	}

	bool SameSurface(const material::MaterialSurface& a, const material::MaterialSurface& b)
	{
		return IsNear(a.m_BaseColor.x, b.m_BaseColor.x) &&
			IsNear(a.m_BaseColor.y, b.m_BaseColor.y) &&
			IsNear(a.m_BaseColor.z, b.m_BaseColor.z) &&
			IsNear(a.m_BaseMetalness, b.m_BaseMetalness) &&
			IsNear(a.m_SpecularRoughness, b.m_SpecularRoughness) &&
			IsNear(a.m_SpecularIor, b.m_SpecularIor) &&
			IsNear(a.m_EmissionColor.x, b.m_EmissionColor.x) &&
			IsNear(a.m_EmissionColor.y, b.m_EmissionColor.y) &&
			IsNear(a.m_EmissionColor.z, b.m_EmissionColor.z) &&
			IsNear(a.m_GeometryOpacity, b.m_GeometryOpacity);
	}

	// A bare open_pbr_surface whose base_color <input> carries `connection` (its link attributes), followed by `rest`.
	// The surface comes first so that a reference never depends on the nodegraph being written before it.
	std::string FileWithBaseColorConnection(const std::string& connection, const std::string& rest)
	{
		std::string text = "<materialx version=\"1.39\">";
		text += "<open_pbr_surface name=\"s\" type=\"surfaceshader\">";
		text += "<input name=\"base_color\" type=\"color3\" " + connection + " />";
		text += "</open_pbr_surface>";
		text += rest;
		text += "</materialx>";

		return text;
	}

	// A <nodegraph> holding one color3 constant named `inner` (its value is `color`) and one output named `outputName`.
	std::string ConstantGraph
	(
		const std::string& graphName,
		const std::string& outputName,
		const std::string& inner,
		const std::string& color
	)
	{
		std::string text = "<nodegraph name=\"" + graphName + "\">";
		text += "<constant name=\"" + inner + "\" type=\"color3\">";
		text += "<input name=\"value\" type=\"color3\" value=\"" + color + "\" />";
		text += "</constant>";
		text += "<output name=\"" + outputName + "\" type=\"color3\" nodename=\"" + inner + "\" />";
		text += "</nodegraph>";

		return text;
	}

	// Imports `text` (which must succeed) and returns the node that feeds base_color of its surface, or ~0 when none does.
	u32 BaseColorSource(const std::string& text, material::MaterialDescription& description, material::Report& report)
	{
		const material::ImportOptions options{};
		const bool isImported = material::ImportMaterialX(text, Catalog(), options, description, report);
		REQUIRE(isImported);
		const u32 surface = FindNode(description, "OpenPbrSurface");
		REQUIRE(surface != 0xffffffffu);

		return LinkedFrom(description, surface, 0);
	}
} // namespace

// The library's own naming of such elements takes a time that grows with the square of their number.
TEST_CASE("AFileOfThousandsOfElementsWithoutANameIsRefused")
{
	constexpr u32 UNNAMED_COUNT = 1001;
	// text between elements becomes an element of the library as well
	constexpr const char* UNNAMED_PARTS[] =
	{
		"<constant type=\"float\"/>",
		"<![CDATA[]]>",
		"text<constant name=\"\" type=\"float\"/>",
	};

	for (const char* const part : UNNAMED_PARTS)
	{
		CAPTURE(part);
		std::string text = "<materialx version=\"1.39\">";

		for (u32 i = 0; i < UNNAMED_COUNT; ++i)
		{
			text += part;
		}

		text += "</materialx>";
		mtlx::Document document;
		material::Report report;
		CHECK(!mtlx::ReadDocument(text, document, report));
		CHECK(report.Count(material::Severity::ERROR) == 1);
	}
}

// The library boundary: .mtlx text <-> element table. Escaped attribute values come back decoded and are escaped again on
// write; malformed text, a foreign root and a too-deep tree are an ERROR (the library's exception is caught); an xi:include
// and a second element with an existing name are reported, not skipped quietly; an older version is upgraded.
TEST_CASE("MaterialXDocumentReadsWritesAndRejects")
{
	mtlx::Document document;
	material::Report report;
	const char* good =
		"\xEF\xBB\xBF<?xml version=\"1.0\"?>\n<!-- c --><materialx version=\"1.39\">\n"
		"  <constant name=\"c\" type=\"float\" doc=\"1 &amp; 2 &lt;&gt; &#65;&quot;\"><input name=\"value\" type=\"float\""
		" value=\"0.5\" /></constant>"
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
	CHECK_MESSAGE(written.find("doc=\"1 &amp; 2 <> A&quot;\"") != std::string::npos, written.c_str());

	mtlx::Document again;
	REQUIRE(mtlx::ReadDocument(written, again, report));
	CHECK(mtlx::AttributeOr(again.m_Elements[again.m_Elements[again.m_Root].m_Children[0]], "doc") == "1 & 2 <> A\"");

	const char* bad[] =
	{
		"",
		"<a>",
		"<materialx></b>",
		"<materialx x=1/>",
		"<materialx x=\"1/>",
		"just text",
		"<other/>",
	};

	for (const char* text : bad)
	{
		material::Report badReport;
		CHECK_MESSAGE
		(
			(!mtlx::ReadDocument(text, document, badReport) && badReport.Count(material::Severity::ERROR) == 1),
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
	material::Report deepReport;
	CHECK((!mtlx::ReadDocument(deep, document, deepReport) && deepReport.Count(material::Severity::ERROR) == 1));

	material::Report skippedReport;
	const char* skipped = "<materialx version=\"1.39\" xmlns:xi=\"http://www.w3.org/2001/XInclude\">"
						  "<xi:include href=\"other.mtlx\" />"
						  "<constant name=\"twice\" type=\"float\" /><constant name=\"twice\" type=\"color3\" /></materialx>";
	REQUIRE(mtlx::ReadDocument(skipped, document, skippedReport));
	CHECK(HasMessage(skippedReport, material::Severity::WARNING, "xi:include 'other.mtlx' is not followed"));

	CHECK(HasMessage
	(
		skippedReport,
		material::Severity::WARNING,
		"constant 'twice' in <materialx> has the name of an earlier element"
	));

	CHECK(document.m_Elements[document.m_Root].m_Children.size() == 1);

	// MaterialX 1.38 is upgraded by the library on read.
	material::Report oldReport;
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
	material::Report twiceReport;
	CHECK((!mtlx::WriteDocument(twice, written, twiceReport) && twiceReport.Count(material::Severity::ERROR) == 1));
}

// A parent with many children reports exactly the repeated names,
// and a text over the size limit is refused before it is parsed.
TEST_CASE("MaterialXDocumentReportsRepeatedNamesAmongManySiblings")
{
	constexpr u32 SIBLING_COUNT = 3000;
	constexpr u32 REPEAT_STEP = 500; // every REPEAT_STEP-th sibling reuses the name of the one before it
	std::string text = "<materialx version=\"1.39\">";
	u32 repeatCount = 0;

	for (u32 i = 0; i < SIBLING_COUNT; ++i)
	{
		const bool isRepeat = i > 0 && i % REPEAT_STEP == 0;
		text += "<constant name=\"c" + std::to_string(isRepeat ? i - 1 : i) + "\" type=\"float\" />";
		repeatCount += isRepeat ? 1 : 0;
	}

	text += "</materialx>";
	mtlx::Document document;
	material::Report report;
	REQUIRE(mtlx::ReadDocument(text, document, report));

	u32 warningCount = 0;

	for (const material::Message& message : report.m_Messages)
	{
		if (message.m_Severity == material::Severity::WARNING)
		{
			CHECK(message.m_Text.find("has the name of an earlier element") != std::string::npos);
			++warningCount;
		}
	}

	CHECK(warningCount == repeatCount);
	CHECK(document.m_Elements[document.m_Root].m_Children.size() == SIBLING_COUNT - repeatCount);

	const std::string oversized(17u * 1024u * 1024u, ' '); // well past the limit
	material::Report oversizedReport;
	const bool isRead = mtlx::ReadDocument(oversized, document, oversizedReport);
	CHECK((!isRead && oversizedReport.Count(material::Severity::ERROR) == 1));
	CHECK(HasMessage(oversizedReport, material::Severity::ERROR, "over the limit"));
}

TEST_CASE("ExportOfSampleMatchesGoldenAndIsWellFormed")
{
	const material::MaterialDescription sample = material::MakeSampleDescription(Catalog(), "copper");
	REQUIRE(sample.m_Nodes.size() == 8);
	std::string text;
	material::Report report;
	REQUIRE(material::ExportMaterialX(sample, Catalog(), text, report));
	PrintReport(report);
	CHECK(report.m_Messages.empty());
	mtlx::Document document;
	material::Report readReport;
	CHECK(mtlx::ReadDocument(text, document, readReport));
	PrintReport(readReport);
	CHECK(readReport.m_Messages.empty());
	CHECK(text.find("<open_pbr_surface") != std::string::npos);
	CHECK(text.find("<surfacematerial") != std::string::npos);
	CHECK(text.find("<checkerboard") != std::string::npos);
	CHECK(text.find("<prism_fresnel") != std::string::npos);
	CHECK(text.find("emission_luminance") != std::string::npos);
	CHECK(MatchesGolden("Copper.mtlx", text));
}

// A material output that nothing is linked to is exported with a WARNING.
TEST_CASE("ExportWarnsAboutAnUnwiredMaterialOutput")
{
	material::MaterialDescription sample = material::MakeSampleDescription(Catalog(), "copper");
	const u32 output = material::FindNodeType(Catalog(), "MaterialOutput");
	const auto feedsTheOutput = [&](const material::DescriptionLink& link)
	{
		return sample.m_Nodes[link.m_ToNode].m_Type == output;
	};

	REQUIRE(std::erase_if(sample.m_Links, feedsTheOutput) == 1);
	std::string text;
	material::Report report;
	REQUIRE(material::ExportMaterialX(sample, Catalog(), text, report));
	CHECK(HasMessage(report, material::Severity::WARNING, "nothing is wired to the material output"));
}

// The import of such a file fails, so the export says it while the graph can still get a surface.
TEST_CASE("ExportWarnsAboutAGraphWithoutASurface")
{
	material::MaterialDescription description;
	description.m_Nodes.push_back({ .m_Type = material::FindNodeType(Catalog(), "Value") });
	std::string text;
	material::Report report;
	REQUIRE(material::ExportMaterialX(description, Catalog(), text, report));
	CHECK(HasMessage(report, material::Severity::WARNING, "the graph has no surface"));

	material::MaterialDescription again;
	material::Report readReport;
	CHECK(!material::ImportMaterialX(text, Catalog(), {}, again, readReport));
}

TEST_CASE("ExportReplacesNonFiniteValuesAndTheFileReadsBack")
{
	material::MaterialDescription sample = material::MakeSampleDescription(Catalog(), "copper");
	REQUIRE(sample.m_Values.size() >= 2);
	sample.m_Values[0].m_Value.x = std::numeric_limits<f32>::quiet_NaN();
	sample.m_Values[1].m_Value.x = std::numeric_limits<f32>::infinity();
	std::string text;
	material::Report report;
	REQUIRE(material::ExportMaterialX(sample, Catalog(), text, report));
	CHECK(report.Count(material::Severity::ERROR) == 0);
	CHECK(report.Count(material::Severity::WARNING) == 2);
	CHECK(HasMessage(report, material::Severity::WARNING, "NaN or infinite"));

	material::MaterialDescription again;
	material::Report readReport;
	CHECK(material::ImportMaterialX(text, Catalog(), {}, again, readReport));
	CHECK(readReport.Count(material::Severity::ERROR) == 0);
}

// A node position that is NaN or infinite is written as 0 with a WARNING, so the file has no "nan" or "inf" attribute value
// and the importer keeps the position instead of laying the node out again.
TEST_CASE("ExportWritesAFinitePositionForANonFinitePosition")
{
	material::MaterialDescription sample = material::MakeSampleDescription(Catalog(), "copper");
	REQUIRE(sample.m_Nodes.size() >= 2);
	const f32 keptY = sample.m_Nodes[0].m_Position.y;
	sample.m_Nodes[0].m_Position.x = std::numeric_limits<f32>::quiet_NaN();
	sample.m_Nodes[1].m_Position.x = std::numeric_limits<f32>::infinity();
	sample.m_Nodes[1].m_Position.y = -std::numeric_limits<f32>::infinity();
	std::string text;
	material::Report report;
	REQUIRE(material::ExportMaterialX(sample, Catalog(), text, report));
	CHECK(report.Count(material::Severity::ERROR) == 0);
	CHECK(report.Count(material::Severity::WARNING) == 2);
	CHECK(HasMessage(report, material::Severity::WARNING, "canvas position"));

	// whole attribute values: the name "emission_luminance" contains "nan" as plain text
	for (const char* nonFinite : { "\"nan\"", "\"-nan\"", "\"inf\"", "\"-inf\"" })
	{
		const bool hasNonFiniteText = text.find(nonFinite) != std::string::npos;
		CHECK_MESSAGE(!hasNonFiniteText, nonFinite);
	}

	material::MaterialDescription again;
	material::Report readReport;
	CHECK(material::ImportMaterialX(text, Catalog(), {}, again, readReport));
	CHECK(readReport.Count(material::Severity::ERROR) == 0);
	REQUIRE(again.m_Nodes.size() == sample.m_Nodes.size());
	CHECK((IsNear(again.m_Nodes[0].m_Position.x, 0.0f) && IsNear(again.m_Nodes[0].m_Position.y, keptY)));
	CHECK((IsNear(again.m_Nodes[1].m_Position.x, 0.0f) && IsNear(again.m_Nodes[1].m_Position.y, 0.0f)));
}

// The effective value is the last stored one, and an input that does not exist reads zero instead of out of range.
TEST_CASE("EffectiveValueTakesTheLastStoredValueAndSurvivesBadIndices")
{
	material::MaterialDescription description = material::MakeSampleDescription(Catalog(), "copper");
	REQUIRE(!description.m_Values.empty());
	const material::DescriptionValue first = description.m_Values[0];
	material::DescriptionValue second = first;
	second.m_Value.x = first.m_Value.x + 0.25f;
	description.m_Values.push_back(second);
	CHECK(material::EffectiveValue(description, Catalog(), first.m_Node, first.m_Input).x == second.m_Value.x);

	const material::Vec4 noNode = material::EffectiveValue(description, Catalog(), 9999, 0);
	CHECK((noNode.x == 0.0f && noNode.y == 0.0f && noNode.z == 0.0f && noNode.w == 0.0f));
	const material::Vec4 noInput = material::EffectiveValue(description, Catalog(), 0, 9999);
	CHECK((noInput.x == 0.0f && noInput.y == 0.0f && noInput.z == 0.0f && noInput.w == 0.0f));
}

TEST_CASE("AreEquivalentRejectsANodeTypeOutsideTheCatalogue")
{
	material::MaterialDescription first;
	first.m_Nodes.push_back
	(
		{
			.m_Type = Catalog().Count(),
			.m_Position = {},
		}
	);

	material::MaterialDescription second = first;
	std::string difference;
	CHECK_FALSE(material::AreEquivalent(first, second, Catalog(), 0.0f, &difference));
	CHECK(difference.find("outside the catalogue") != std::string::npos);

	first.m_Nodes[0].m_Type = material::INVALID_TYPE;
	second.m_Nodes[0].m_Type = material::INVALID_TYPE;
	difference.clear();
	CHECK_FALSE(material::AreEquivalent(first, second, Catalog(), 0.0f, &difference));
	CHECK(difference.find("outside the catalogue") != std::string::npos);
}

TEST_CASE("SampleRoundTripsAndEvaluatesTheSame")
{
	const material::MaterialDescription sample = material::MakeSampleDescription(Catalog(), "copper");
	std::string text;
	material::Report report;
	REQUIRE(material::ExportMaterialX(sample, Catalog(), text, report));
	material::MaterialDescription back;
	material::Report importReport;
	REQUIRE(material::ImportMaterialX(text, Catalog(), {}, back, importReport));
	std::string difference;
	CHECK_MESSAGE(material::AreEquivalent(sample, back, Catalog(), 1e-6f, &difference), difference.c_str());
	CHECK((importReport.Count(material::Severity::WARNING) == 0 && importReport.Count(material::Severity::ERROR) == 0));
	CHECK((IsNear(back.m_Nodes[1].m_Position.x, 300.0f) && IsNear(back.m_Nodes[3].m_Position.y, 540.0f)));

	material::MaterialSurface before;
	material::MaterialSurface after;
	REQUIRE((Evaluate(sample, before) && Evaluate(back, after)));
	CHECK(SameSurface(before, after));
	// A second pass is a fixed point: the text does not change.
	std::string again;
	REQUIRE(material::ExportMaterialX(back, Catalog(), again, report));
	CHECK(again == text);
}

TEST_CASE("ExportConvertsTypesAndWarnsForUnknownNodes")
{
	// float -> colour and colour -> vec3 links need MaterialX convert nodes; a node without a mapping is reported.
	material::MaterialDescription description;
	const u32 value = material::FindNodeType(Catalog(), "Value");
	const u32 normalize = material::FindNodeType(Catalog(), "Normalize");
	const u32 rgb = material::FindNodeType(Catalog(), "RGB");
	const u32 multiplyColor = material::FindNodeType(Catalog(), "MultiplyColor");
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
	material::Report report;
	REQUIRE(material::ExportMaterialX(description, Catalog(), text, report));
	CHECK(text.find("<convert") != std::string::npos);
	material::MaterialDescription back;
	material::Report importReport;
	// No surface in this file: the importer says so with an ERROR and fails.
	CHECK
	(
		(!material::ImportMaterialX(text, Catalog(), {}, back, importReport) &&
			HasMessage(importReport, material::Severity::ERROR, "no surface shader"))
	);

	// A catalogue row without a mapping.
	material::NodeCatalog extended = Catalog();
	extended.m_Name.push_back("Mystery");
	extended.m_Category.push_back("Math");
	extended.m_Description.push_back("");
	extended.m_InputBegin.push_back(static_cast<u32>(extended.m_Sockets.m_Name.size()));
	extended.m_InputCount.push_back(0);
	extended.m_OutputBegin.push_back(static_cast<u32>(extended.m_Sockets.m_Name.size()));
	extended.m_OutputCount.push_back(0);
	extended.m_NodeOp.push_back(material::Op::PASS_THROUGH);
	// no `mtlx` entry: the kind has no MaterialX equivalent
	extended.m_MaterialXCategory.emplace_back();

	extended.m_MaterialXType.emplace_back();
	extended.m_MaterialXForm.push_back(material::MaterialXForm::NONE);
	material::MaterialDescription withMystery;
	withMystery.m_Nodes =
	{
		{
			.m_Type = extended.Count() - 1,
			.m_Position = {},
		},
	};

	material::Report mysteryReport;
	CHECK(material::ExportMaterialX(withMystery, extended, text, mysteryReport));
	CHECK(HasMessage(mysteryReport, material::Severity::WARNING, "no MaterialX equivalent"));
	// Invalid links are an ERROR, not a crash.
	material::MaterialDescription broken;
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

	material::Report brokenReport;
	CHECK((
		!material::ExportMaterialX(broken, Catalog(), text, brokenReport) &&
		brokenReport.Count(material::Severity::ERROR) == 1
	));
}

TEST_CASE("ImportsOpenPbrFixture")
{
	material::MaterialDescription d;
	material::Report report;
	REQUIRE(material::ImportMaterialX(Fixture("OpenPBRBasic.mtlx"), Catalog(), {}, d, report));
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
		(image != 0xffffffffu && uv != 0xffffffffu && surface != 0xffffffffu && output != 0xffffffffu && tinted != 0xffffffffu)
	);

	CHECK(LinkedFrom(d, image, 0) == uv);
	CHECK((ValueIs(d, image, 1, 3.0f) && ValueIs(d, image, 2, 0.0f)));
	CHECK((LinkedFrom(d, tinted, 0) == image && LinkedFrom(d, tinted, 1) == FindNode(d, "RGB")));
	CHECK((LinkedFrom(d, surface, 0) == tinted && LinkedFrom(d, output, 0) == surface));
	CHECK((ValueIs(d, surface, 1, 0.6f) && ValueIs(d, surface, 2, 0.45f) && ValueIs(d, surface, 3, 1.4f)));

	CHECK(ValueIs(d, surface, 4, 1.0f, 0.5f, 0.0f)); // emission_color 0.5, 0.25, 0 x luminance 2
	CHECK(ValueIs(d, surface, 6, 0.9f));
	CHECK((IsNear(d.m_Nodes[image].m_Position.x, 400.0f) && IsNear(d.m_Nodes[uv].m_Position.y, 200.0f)));

	CHECK((report.Count(material::Severity::WARNING) == 1 && report.Count(material::Severity::ERROR) == 0));
	CHECK(HasMessage(report, material::Severity::WARNING, "is not loaded"));
	CHECK(HasMessage(report, material::Severity::WARNING, "texture slot 0"));
	material::MaterialSurface surfaceValues;
	CHECK
	(
		(Evaluate(d, surfaceValues) &&
			IsNear(surfaceValues.m_BaseMetalness, 0.6f) &&
			IsNear(surfaceValues.m_EmissionColor.y, 0.5f))
	);
}

TEST_CASE("ImportsStandardSurfaceThroughNodegraph")
{
	material::MaterialDescription d;
	material::Report report;
	REQUIRE(material::ImportMaterialX(Fixture("StandardSurface.mtlx"), Catalog(), {}, d, report));
	PrintReport(report);
	const u32 surface = FindNode(d, "OpenPbrSurface");
	const u32 weight = FindNode(d, "MultiplyColor"); // base (0.5) x base_color
	REQUIRE((surface != 0xffffffffu && weight != 0xffffffffu));
	CHECK
	(
		(LinkedFrom(d, surface, 0) == weight &&
			LinkedFrom(d, weight, 0) == FindNode(d, "RGB") &&
			ValueIs(d, weight, 1, 0.5f, 0.5f, 0.5f))
	);

	CHECK(ValueIs(d, FindNode(d, "RGB"), 0, 0.2f, 0.4f, 0.8f));
	CHECK((ValueIs(d, surface, 1, 1.0f) && ValueIs(d, surface, 2, 0.4f) && ValueIs(d, surface, 3, 1.45f)));

	CHECK(ValueIs(d, surface, 4, 0.5f, 0.25f, 0.0f)); // emission 0.5 x emission_color
	CHECK(ValueIs(d, surface, 6, 0.5f)); // mean of the coloured opacity
	CHECK(HasMessage(report, material::Severity::WARNING, "opacity has different channels"));
	CHECK(HasMessage(report, material::Severity::WARNING, "'coat'"));
	CHECK(report.Count(material::Severity::WARNING) == 2);
}

// Two nodegraphs and the top level hold a node of the same name: a reference reads the one inside the graph it names.
TEST_CASE("ImportReadsTheNamedNodegraphWhenNodeNamesRepeat")
{
	const std::string rest = ConstantGraph("NG_a", "out", "tint", "0.9, 0.1, 0.1") +
		ConstantGraph("NG_b", "out", "tint", "0.1, 0.8, 0.2") +
		"<constant name=\"tint\" type=\"color3\"><input name=\"value\" type=\"color3\" value=\"0.5, 0.5, 0.5\" /></constant>";

	{
		material::MaterialDescription d;
		material::Report report;
		const u32 source = BaseColorSource(FileWithBaseColorConnection("nodegraph=\"NG_b\" output=\"out\"", rest), d, report);
		REQUIRE(source != 0xffffffffu);
		CHECK(ValueIs(d, source, 0, 0.1f, 0.8f, 0.2f));
	}
	{
		// without an output name the first output is read
		material::MaterialDescription d;
		material::Report report;
		const u32 source = BaseColorSource(FileWithBaseColorConnection("nodegraph=\"NG_a\"", rest), d, report);
		REQUIRE(source != 0xffffffffu);
		CHECK(ValueIs(d, source, 0, 0.9f, 0.1f, 0.1f));
	}
}

TEST_CASE("ImportKeepsScopedConnectionsWithInvalidInputsInEitherOrder")
{
	const std::string first = ConstantGraph("NG_a", "out", "tint", "0.9, 0.1, 0.1");
	const std::string second = ConstantGraph("NG_b", "out", "tint", "0.1, 0.8, 0.2");
	const std::string connection = "<input name=\"base_color\" type=\"color3\" nodegraph=\"NG_b\" output=\"out\" />";
	const std::string invalid = "<input name=\"base_metalness\" type=\"float\" value=\"abc\" />";
	const std::string unsupported = "<input name=\"coat\" type=\"float\" value=\"0.5\" />";

	constexpr u32 ORDER_COUNT = 4;
	constexpr u32 INPUT_ORDER_BIT = 1;
	constexpr u32 GRAPH_ORDER_BIT = 2;

	for (u32 order = 0; order < ORDER_COUNT; ++order)
	{
		const bool reverseInputs = (order & INPUT_ORDER_BIT) != 0;
		const bool reverseGraphs = (order & GRAPH_ORDER_BIT) != 0;
		const std::string inputs = reverseInputs ? invalid + unsupported + connection : connection + unsupported + invalid;
		const std::string graphs = reverseGraphs ? second + first : first + second;
		const std::string text = "<materialx version=\"1.39\"><open_pbr_surface name=\"s\" type=\"surfaceshader\">" +
			inputs +
			"</open_pbr_surface>" + graphs + "</materialx>";
		material::MaterialDescription description;
		material::Report report;
		const u32 source = BaseColorSource(text, description, report);
		REQUIRE(source != 0xffffffffu);
		CHECK(ValueIs(description, source, 0, 0.1f, 0.8f, 0.2f));
		CHECK(HasMessage(report, material::Severity::WARNING, "cannot be read"));
	}
}

// A nodegraph with two outputs: the output attribute picks one, none picks the first, an unknown one links nothing.
TEST_CASE("ImportPicksTheNodegraphOutputByName")
{
	const std::string rest = "<nodegraph name=\"NG_two\">"
							 "<constant name=\"first_value\" type=\"color3\">"
							 "<input name=\"value\" type=\"color3\" value=\"0.9, 0.1, 0.1\" /></constant>"
							 "<constant name=\"second_value\" type=\"color3\">"
							 "<input name=\"value\" type=\"color3\" value=\"0.1, 0.8, 0.2\" /></constant>"
							 "<output name=\"first\" type=\"color3\" nodename=\"first_value\" />"
							 "<output name=\"second\" type=\"color3\" nodename=\"second_value\" />"
							 "</nodegraph>";

	{
		material::MaterialDescription d;
		material::Report report;
		const u32 source =
			BaseColorSource(FileWithBaseColorConnection("nodegraph=\"NG_two\" output=\"second\"", rest), d, report);

		REQUIRE(source != 0xffffffffu);
		CHECK(ValueIs(d, source, 0, 0.1f, 0.8f, 0.2f));
	}
	{
		material::MaterialDescription d;
		material::Report report;
		const u32 source = BaseColorSource(FileWithBaseColorConnection("nodegraph=\"NG_two\"", rest), d, report);
		REQUIRE(source != 0xffffffffu);
		CHECK(ValueIs(d, source, 0, 0.9f, 0.1f, 0.1f));
	}
	{
		material::MaterialDescription d;
		material::Report report;
		const u32 source =
			BaseColorSource(FileWithBaseColorConnection("nodegraph=\"NG_two\" output=\"third\"", rest), d, report);

		CHECK(source == 0xffffffffu);
	}
}

// A reference to a nodegraph the file does not have links nothing and does not fail the import.
TEST_CASE("ImportLeavesAnInputUnlinkedWhenTheNodegraphIsMissing")
{
	const std::string rest = ConstantGraph("NG_a", "out", "tint", "0.9, 0.1, 0.1");
	material::MaterialDescription d;
	material::Report report;
	const u32 source = BaseColorSource(FileWithBaseColorConnection("nodegraph=\"NG_none\" output=\"out\"", rest), d, report);
	CHECK(source == 0xffffffffu);
	CHECK(report.Count(material::Severity::ERROR) == 0);
}

// Many nodegraphs that each hold a node of the same name: the reference at either end of the file still finds its own graph.
TEST_CASE("ImportFindsTheNamedNodegraphAmongManyGraphs")
{
	constexpr u32 GRAPH_COUNT = 300; // more than any hand-written file; the lookup by name must not depend on the position
	constexpr f32 VALUE_STEP = 0.001f; // graph k holds the red value k * VALUE_STEP
	std::string graphs;

	for (u32 index = 0; index < GRAPH_COUNT; ++index)
	{
		char color[32];
		std::snprintf(color, sizeof(color), "0.%03u, 0, 0", index);
		graphs += ConstantGraph("NG_" + std::to_string(index), "out", "tint", color);
	}

	for (const u32 wanted : { 0u, GRAPH_COUNT / 2, GRAPH_COUNT - 1 })
	{
		const std::string connection = "nodegraph=\"NG_" + std::to_string(wanted) + "\" output=\"out\"";
		material::MaterialDescription d;
		material::Report report;
		const u32 source = BaseColorSource(FileWithBaseColorConnection(connection, graphs), d, report);
		REQUIRE(source != 0xffffffffu);
		CHECK(ValueIs(d, source, 0, static_cast<f32>(wanted) * VALUE_STEP));
	}
}

TEST_CASE("ImportsGLTFPbr")
{
	material::MaterialDescription d;
	material::Report report;
	REQUIRE(material::ImportMaterialX(Fixture("GLTF_PBR.mtlx"), Catalog(), {}, d, report));
	const u32 surface = FindNode(d, "OpenPbrSurface");
	REQUIRE((surface != 0xffffffffu && d.m_Nodes.size() == 2));
	CHECK((ValueIs(d, surface, 0, 0.9f, 0.1f, 0.1f) && ValueIs(d, surface, 1, 0.2f) && ValueIs(d, surface, 2, 0.7f)));

	CHECK((ValueIs(d, surface, 3, 1.5f) && ValueIs(d, surface, 4, 0.2f, 0.4f, 0.6f) && ValueIs(d, surface, 6, 0.8f)));

	CHECK((HasMessage(report, material::Severity::WARNING, "'occlusion'") && report.Count(material::Severity::WARNING) == 1));
}

// The specular weight is 1 unless a file says otherwise, unlike the other weights: a 0 takes the reflection away, and PrismLab
// shows the surface with it.
TEST_CASE("ImportReportsASpecularWeightThatIsNotOne")
{
	for (const char* const weight : { "0", "0.5", "1", "1.0" })
	{
		const std::string text =
			std::string("<materialx version=\"1.39\"><open_pbr_surface name=\"s\" type=\"surfaceshader\">") +
			"<input name=\"specular_weight\" type=\"float\" value=\"" + weight + "\" />" +
			"<input name=\"transmission_weight\" type=\"float\" value=\"0\" /></open_pbr_surface></materialx>";

		material::MaterialDescription d;
		material::Report report;
		REQUIRE(material::ImportMaterialX(text, Catalog(), {}, d, report));
		const bool isNeutral = weight[0] == '1';
		CHECK(HasMessage(report, material::Severity::WARNING, "'specular_weight'") == !isNeutral);
		CHECK(!HasMessage(report, material::Severity::WARNING, "transmission_weight"));
	}
}

TEST_CASE("ImportReportsUnsupportedNodes")
{
	material::MaterialDescription d;
	material::Report report;
	REQUIRE(material::ImportMaterialX(Fixture("UnsupportedNodes.mtlx"), Catalog(), {}, d, report));
	PrintReport(report);
	CHECK(d.m_Nodes.size() == 3); // image, surface, material: the second material is not read
	const u32 surface = FindNode(d, "OpenPbrSurface");
	REQUIRE(surface != 0xffffffffu);
	CHECK(LinkedFrom(d, surface, 0) == FindNode(d, "ImageTexture"));
	// ramp: default kept
	CHECK((LinkedFrom(d, surface, 2) == 0xffffffffu && ValueIs(d, surface, 2, 0.3f)));

	CHECK(HasMessage(report, material::Severity::WARNING, "unsupported node ramplr 'roughness_ramp'"));
	CHECK(HasMessage(report, material::Severity::WARNING, "unsupported node add 'grain_plus'"));
	CHECK(HasMessage(report, material::Severity::WARNING, "unsupported node noise3d 'grain'"));
	CHECK(HasMessage(report, material::Severity::WARNING, "uaddressmode 'clamp'"));
	CHECK(HasMessage(report, material::Severity::WARNING, "'fuzz_weight'"));
	CHECK(!HasMessage(report, material::Severity::WARNING, "transmission_weight"));
	CHECK(HasMessage(report, material::Severity::INFO, "2 materials: 'M_a' imported, not imported: M_b"));
	material::MaterialSurface surfaceValues;
	CHECK(Evaluate(d, surfaceValues)); // the result still compiles and runs

	material::MaterialDescription second;
	material::Report secondReport;
	REQUIRE(material::ImportMaterialX
	(
		Fixture("UnsupportedNodes.mtlx"),
		Catalog(),
		{ .m_MaterialName = "M_b" },
		second,
		secondReport
	));

	CHECK((second.m_Nodes.size() == 2 &&
		ValueIs(second, FindNode(second, "OpenPbrSurface"), 0, 0.0f, 1.0f, 0.0f)));

	material::Report missingReport;
	CHECK(!material::ImportMaterialX
	(
		Fixture("UnsupportedNodes.mtlx"),
		Catalog(),
		{ .m_MaterialName = "nope" },
		second,
		missingReport
	));
}

TEST_CASE("ImportKeepsNodePositionsFinite")
{
	const std::string text = std::string("<materialx version=\"1.39\"><open_pbr_surface name=\"s\" type=\"surfaceshader\" ") +
		"xpos=\"2e36\" ypos=\"0\" /></materialx>";
	material::MaterialDescription description;
	material::Report report;
	REQUIRE(material::ImportMaterialX(text, Catalog(), {}, description, report));
	REQUIRE(!description.m_Nodes.empty());

	for (const material::DescriptionNode& node : description.m_Nodes)
	{
		CHECK(std::isfinite(node.m_Position.x));
		CHECK(std::isfinite(node.m_Position.y));
	}
}

// The import adds a card of its own for the weight `base`, which the file cannot place.
TEST_CASE("ImportKeepsAddedCardsClearOfThePlacedOnes")
{
	const std::string text = std::string("<materialx version=\"1.39\">") +
		"<image name=\"i\" type=\"color3\" xpos=\"-2\" ypos=\"0\"><input name=\"file\" type=\"filename\" value=\"a.png\" /></image>" +
		"<standard_surface name=\"s\" type=\"surfaceshader\" xpos=\"0\" ypos=\"0\">" +
		"<input name=\"base\" type=\"float\" value=\"0.8\" />" +
		"<input name=\"base_color\" type=\"color3\" nodename=\"i\" /></standard_surface>" +
		"<surfacematerial name=\"m\" type=\"material\" xpos=\"2\" ypos=\"0\">" +
		"<input name=\"surfaceshader\" type=\"surfaceshader\" nodename=\"s\" /></surfacematerial></materialx>";

	constexpr f32 CARD_WIDTH = 160.0f; // the narrowest card
	constexpr f32 CARD_HEIGHT = 170.0f;
	material::MaterialDescription description;
	material::Report report;
	REQUIRE(material::ImportMaterialX(text, Catalog(), {}, description, report));
	REQUIRE(description.m_Nodes.size() > 3);

	for (size_t first = 0; first < description.m_Nodes.size(); ++first)
	{
		for (size_t second = first + 1; second < description.m_Nodes.size(); ++second)
		{
			const material::Vec2 a = description.m_Nodes[first].m_Position;
			const material::Vec2 b = description.m_Nodes[second].m_Position;
			const bool isBeside = std::abs(a.x - b.x) >= CARD_WIDTH;
			const bool isBelow = std::abs(a.y - b.y) >= CARD_HEIGHT;
			CHECK((isBeside || isBelow));
		}
	}
}

// The positions inside a nodegraph count from an origin of their own.
TEST_CASE("ImportPutsTheCardsOfANodegraphBesideTheOthers")
{
	const std::string text = std::string("<materialx version=\"1.39\"><nodegraph name=\"g\">") +
		"<constant name=\"c\" type=\"color3\" xpos=\"0\" ypos=\"0\">" +
		"<input name=\"value\" type=\"color3\" value=\"0.2, 0.75, 1.0\" /></constant>" +
		"<output name=\"out\" type=\"color3\" nodename=\"c\" /></nodegraph>" +
		"<open_pbr_surface name=\"s\" type=\"surfaceshader\" xpos=\"0\" ypos=\"0\">" +
		"<input name=\"base_color\" type=\"color3\" nodegraph=\"g\" output=\"out\" /></open_pbr_surface>" +
		"<surfacematerial name=\"m\" type=\"material\" xpos=\"2\" ypos=\"0\">" +
		"<input name=\"surfaceshader\" type=\"surfaceshader\" nodename=\"s\" /></surfacematerial></materialx>";

	constexpr f32 CARD_WIDTH = 160.0f; // the narrowest card
	material::MaterialDescription description;
	material::Report report;
	REQUIRE(material::ImportMaterialX(text, Catalog(), {}, description, report));
	REQUIRE(description.m_Nodes.size() == 3);
	const material::Vec2 inGraph = description.m_Nodes[0].m_Position;
	const material::Vec2 surface = description.m_Nodes[1].m_Position;
	const material::Vec2 output = description.m_Nodes[2].m_Position;
	CHECK(inGraph.x + CARD_WIDTH <= surface.x);
	CHECK(inGraph.y == 0.0f);
	CHECK(surface.x == 0.0f); // the cards outside stay where the file has them
	CHECK(output.x > surface.x + CARD_WIDTH);
}

// The card of a surface is taller than one of a constant: the lower card can lie on its last rows.
TEST_CASE("ImportPutsTheCardsOfANodegraphBesideATallCard")
{
	const auto importWithConstantAt = [](const char* ypos)
	{
		const std::string text = std::string("<materialx version=\"1.39\"><nodegraph name=\"g\">") +
			"<constant name=\"c\" type=\"color3\" xpos=\"0\" ypos=\"" + ypos + "\">" +
			"<input name=\"value\" type=\"color3\" value=\"0.2, 0.75, 1.0\" /></constant>" +
			"<output name=\"out\" type=\"color3\" nodename=\"c\" /></nodegraph>" +
			"<open_pbr_surface name=\"s\" type=\"surfaceshader\" xpos=\"0\" ypos=\"0\">" +
			"<input name=\"base_color\" type=\"color3\" nodegraph=\"g\" output=\"out\" /></open_pbr_surface>" +
			"<surfacematerial name=\"m\" type=\"material\" xpos=\"2\" ypos=\"0\">" +
			"<input name=\"surfaceshader\" type=\"surfaceshader\" nodename=\"s\" /></surfacematerial></materialx>";

		material::MaterialDescription description;
		material::Report report;
		REQUIRE(material::ImportMaterialX(text, Catalog(), {}, description, report));
		REQUIRE(description.m_Nodes.size() == 3);

		return description;
	};

	const material::MaterialDescription onLastRows = importWithConstantAt("1");
	CHECK(onLastRows.m_Nodes[0].m_Position.x < onLastRows.m_Nodes[1].m_Position.x);

	// far below the surface nothing overlaps: the file's place stays
	const material::MaterialDescription farBelow = importWithConstantAt("5");
	CHECK(farBelow.m_Nodes[0].m_Position.x == 0.0f);
}

// The card that multiplies the emission has room between its source and the surface: it is not sent below them.
TEST_CASE("ImportLeavesAnAddedCardWhereItCoversNothing")
{
	const std::string text = std::string("<materialx version=\"1.39\">") +
		"<constant name=\"g\" type=\"color3\" xpos=\"0.3\" ypos=\"1.6\">" +
		"<input name=\"value\" type=\"color3\" value=\"0.2, 0.75, 1.0\" /></constant>" +
		"<open_pbr_surface name=\"s\" type=\"surfaceshader\" xpos=\"3.2\" ypos=\"0.6\">" +
		"<input name=\"emission_luminance\" type=\"float\" value=\"6.0\" />" +
		"<input name=\"emission_color\" type=\"color3\" nodename=\"g\" /></open_pbr_surface>" +
		"<surfacematerial name=\"m\" type=\"material\" xpos=\"5.0\" ypos=\"0.6\">" +
		"<input name=\"surfaceshader\" type=\"surfaceshader\" nodename=\"s\" /></surfacematerial></materialx>";

	material::MaterialDescription description;
	material::Report report;
	REQUIRE(material::ImportMaterialX(text, Catalog(), {}, description, report));
	REQUIRE(description.m_Nodes.size() > 3);
	f32 lowestPlaced = 0.0f;
	f32 lowest = 0.0f;

	for (const material::DescriptionNode& node : description.m_Nodes)
	{
		const bool isPlacedValue = node.m_Position.x > 0.0f && node.m_Position.x < 100.0f;
		lowestPlaced = isPlacedValue ? std::max(lowestPlaced, node.m_Position.y) : lowestPlaced;
		lowest = std::max(lowest, node.m_Position.y);
	}

	CHECK(lowestPlaced > 0.0f);
	CHECK(lowest == lowestPlaced);
}

TEST_CASE("ImportWarnsAboutAConstantOnAGeometryInput")
{
	const std::string text = std::string("<materialx version=\"1.39\"><open_pbr_surface name=\"s\" type=\"surfaceshader\">") +
		"<input name=\"geometry_normal\" type=\"vector3\" value=\"0, 1, 0\" />" +
		"</open_pbr_surface></materialx>";
	material::MaterialDescription description;
	material::Report report;
	REQUIRE(material::ImportMaterialX(text, Catalog(), {}, description, report));
	CHECK(HasMessage(report, material::Severity::WARNING, "reads the mesh attribute"));
}

TEST_CASE("ImportRejectsMalformedAndSurvivesTruncation")
{
	material::MaterialDescription d;
	material::Report report;
	CHECK
	(
		(!material::ImportMaterialX("not xml at all", Catalog(), {}, d, report) &&
			HasMessage(report, material::Severity::ERROR, "not valid XML"))
	);

	material::Report rootReport;
	CHECK
	(
		(!material::ImportMaterialX("<other/>", Catalog(), {}, d, rootReport) &&
			HasMessage(rootReport, material::Severity::ERROR, "not <materialx>"))
	);

	material::Report emptyReport;
	CHECK
	(
		(!material::ImportMaterialX("<materialx version=\"1.39\"/>", Catalog(), {}, d, emptyReport) &&
			emptyReport.Count(material::Severity::ERROR) == 1)
	);

	// A surface with no material gets a MaterialOutput; a link to a missing node and a bad value are warnings, not failures.
	const char* loose = "<materialx version=\"1.39\"><open_pbr_surface name=\"s\" type=\"surfaceshader\">"
						"<input name=\"base_color\" type=\"color3\" nodename=\"missing\" />"
						"<input name=\"base_metalness\" type=\"float\" value=\"abc\" /></open_pbr_surface></materialx>";
	material::Report looseReport;
	REQUIRE(material::ImportMaterialX(loose, Catalog(), {}, d, looseReport));
	CHECK
	(
		(d.m_Nodes.size() == 2 &&
			looseReport.Count(material::Severity::WARNING) == 2 &&
			HasMessage(looseReport, material::Severity::INFO, "MaterialOutput was added"))
	);

	// Every prefix of a real file either imports or fails with an ERROR; never a crash.
	const std::string text = Fixture("OpenPBRBasic.mtlx");
	REQUIRE(!text.empty());

	for (size_t length = 0; length < text.size(); ++length)
	{
		material::Report truncatedReport;
		material::MaterialDescription truncated;
		const bool isOk =
			material::ImportMaterialX(std::string_view(text).substr(0, length), Catalog(), {}, truncated, truncatedReport);

		CHECK((isOk || truncatedReport.Count(material::Severity::ERROR) > 0));
	}
}

// The library follows a graph's input that names an interface and is linked too back to itself until no stack is left.
TEST_CASE("ImportRefusesAGraphInputThatIsAlsoLinkedToANode")
{
	const std::string inputs[] =
	{
		// of a node graph
		"<nodegraph name=\"g\"><input name=\"a\" type=\"float\" interfacename=\"a\" nodename=\"n\" /></nodegraph>",
		// of the document itself
		"<input name=\"a\" type=\"float\" interfacename=\"a\" nodename=\"n\" />",
		// two that name each other
		"<nodegraph name=\"g\"><input name=\"a\" type=\"float\" interfacename=\"b\" nodename=\"n\" />"
		"<input name=\"b\" type=\"float\" interfacename=\"a\" nodename=\"n\" /></nodegraph>",
	};

	for (const std::string& input : inputs)
	{
		CAPTURE(input);
		const std::string text =
			"<materialx version=\"1.39\">" + input +
			"<open_pbr_surface name=\"s\" type=\"surfaceshader\" /></materialx>";
		material::MaterialDescription d;
		material::Report report;
		CHECK_FALSE(material::ImportMaterialX(text, Catalog(), {}, d, report));
		CHECK(HasMessage(report, material::Severity::ERROR, "interfacename"));
	}
}

// A boolean reads as 0 or 1 (without a warning); nan, inf, hex floats and trailing text are not numbers.
TEST_CASE("ImportReadsBooleansAndRejectsNonFiniteNumbers")
{
	auto importMetalness = [](const char* type, const char* value, material::MaterialDescription& d, material::Report& report)
	{
		const std::string text =
			std::string("<materialx version=\"1.39\"><open_pbr_surface name=\"s\" type=\"surfaceshader\">") +
			"<input name=\"base_metalness\" type=\"" + type + "\" value=\"" + value + "\" />" +
			"</open_pbr_surface></materialx>";

		return material::ImportMaterialX(text, Catalog(), {}, d, report);
	};

	const u32 metalnessInput = 1;
	{
		material::MaterialDescription d;
		material::Report report;
		REQUIRE(importMetalness("boolean", "true", d, report));
		const u32 surface = FindNode(d, "OpenPbrSurface");
		CHECK((surface != 0xffffffffu && report.Count(material::Severity::WARNING) == 0));
		CHECK(ValueIs(d, surface, metalnessInput, 1.0f));
	}
	{
		material::MaterialDescription d;
		material::Report report;
		REQUIRE(importMetalness("boolean", "false", d, report));
		CHECK
		(
			(report.Count(material::Severity::WARNING) == 0 &&
				ValueIs(d, FindNode(d, "OpenPbrSurface"), metalnessInput, 0.0f))
		);
	}
	for (const char* value : { "nan", "inf", "-inf", "infinity", "0x1p3", "1.5abc", "1e999" })
	{
		material::MaterialDescription d;
		material::Report report;
		REQUIRE(importMetalness("float", value, d, report));
		CHECK(HasMessage(report, material::Severity::WARNING, "cannot be read"));
		// The rejected value leaves the input at its catalogue default.
		const material::Vec4 defaultValue =
			Catalog()
				.m_Sockets
				.m_Default[Catalog().m_InputBegin[material::FindNodeType(Catalog(), "OpenPbrSurface")] +
					metalnessInput];
		CHECK(ValueIs(d, FindNode(d, "OpenPbrSurface"), metalnessInput, defaultValue.x));
	}

	{
		material::MaterialDescription d;
		material::Report report;
		REQUIRE(importMetalness("boolean", "maybe", d, report));
		CHECK(HasMessage(report, material::Severity::WARNING, "cannot be read"));
	}
}

// A link or value that names a node outside the description is reported with its index, never indexed.
TEST_CASE("BuildGraphRejectsBadIndicesAndNamesTheFailingLink")
{
	material::MaterialDescription d = material::MakeSampleDescription(Catalog(), "copper");
	REQUIRE((!d.m_Nodes.empty() && d.m_Links.size() >= 3));
	const auto build = [&](const material::MaterialDescription& description, u32* failedLink)
	{
		graph::Graph g = graph::CreateGraph({ .m_TypeRules = material::MakeTypeRules() });
		material::SocketDefaults defaults;
		const graph::Error error = material::BuildGraph(description, Catalog(), g, defaults, failedLink);
		graph::DestroyGraph(g);

		return error;
	};

	u32 failedLink = material::NO_FAILED_LINK;
	CHECK((build(d, &failedLink) == graph::Error::NONE && failedLink == material::NO_FAILED_LINK));
	material::MaterialDescription badNode = d;
	badNode.m_Links[2].m_FromNode = 9999;
	CHECK((build(badNode, &failedLink) == graph::Error::INVALID_ARGUMENT && failedLink == 2));
	material::MaterialDescription badSocket = d;
	badSocket.m_Links[1].m_ToInput = 200;
	failedLink = material::NO_FAILED_LINK;
	CHECK((build(badSocket, &failedLink) != graph::Error::NONE && failedLink == 1));
	material::MaterialDescription badValue = d;
	badValue.m_Values[0].m_Node = 9999;
	failedLink = material::NO_FAILED_LINK;
	CHECK((build(badValue, &failedLink) == graph::Error::INVALID_ARGUMENT &&
		failedLink == material::NO_FAILED_LINK));

	material::MaterialDescription badValueSocket = d;
	badValueSocket.m_Values[0].m_Input = 200;
	CHECK((build(badValueSocket, &failedLink) == graph::Error::INVALID_ARGUMENT &&
		failedLink == material::NO_FAILED_LINK));
}

TEST_CASE("ExportedTextureSlotsAndScaleRoundTrip")
{
	material::MaterialDescription d;
	d.m_Nodes =
	{
		{
			.m_Type = material::FindNodeType(Catalog(), "ImageTexture"),
			.m_Position = {},
		},
		{
			.m_Type = material::FindNodeType(Catalog(), "ImageTexture"),
			.m_Position = {},
		},
		{
			.m_Type = material::FindNodeType(Catalog(), "OpenPbrSurface"),
			.m_Position = {},
		},
		{
			.m_Type = material::FindNodeType(Catalog(), "MaterialOutput"),
			.m_Position = {},
		},
	};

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
	material::Report report;
	REQUIRE(material::ExportMaterialX(d, Catalog(), text, report));
	CHECK((text.find("prismlab-slot-3.png") != std::string::npos &&
		text.find("prismlab-slot-1.png") != std::string::npos));

	material::MaterialDescription back;
	material::Report importReport;
	REQUIRE(material::ImportMaterialX(text, Catalog(), {}, back, importReport));
	std::string difference;
	CHECK_MESSAGE(material::AreEquivalent(d, back, Catalog(), 1e-6f, &difference), difference.c_str());
	CHECK(importReport.m_Messages.empty());
}

// A typed slot far outside 0..3 (no integer holds it) is written as the nearest slot, not converted blindly.
TEST_CASE("ExportClampsAHugeTextureSlotToTheNearestSlot")
{
	constexpr f32 HUGE_SLOT = 1.0e30f;
	material::MaterialDescription d;
	d.m_Nodes =
	{
		{
			.m_Type = material::FindNodeType(Catalog(), "ImageTexture"),
			.m_Position = {},
		},
		{
			.m_Type = material::FindNodeType(Catalog(), "ImageTexture"),
			.m_Position = {},
		},
		{
			.m_Type = material::FindNodeType(Catalog(), "OpenPbrSurface"),
			.m_Position = {},
		},
		{
			.m_Type = material::FindNodeType(Catalog(), "MaterialOutput"),
			.m_Position = {},
		},
	};

	d.m_Values =
	{
		{
			.m_Node = 0,
			.m_Input = 2,
			.m_Value =
			{
				.x = HUGE_SLOT,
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
				.x = -HUGE_SLOT,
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
	material::Report report;
	REQUIRE(material::ExportMaterialX(d, Catalog(), text, report));
	CHECK(text.find("prismlab-slot-3.png") != std::string::npos);
	CHECK(text.find("prismlab-slot-0.png") != std::string::npos);
}

// A node of a type the catalogue does not have reads zero, like a node or input that does not exist.
TEST_CASE("EffectiveValueOfANodeWithAnUnknownTypeIsZero")
{
	material::MaterialDescription description;
	const material::DescriptionNode unknownNode
	{
		.m_Type = material::INVALID_TYPE,
		.m_Position = {},
	};

	description.m_Nodes.push_back(unknownNode);
	const material::Vec4 value = material::EffectiveValue(description, Catalog(), 0, 0);
	CHECK((value.x == 0.0f && value.y == 0.0f && value.z == 0.0f && value.w == 0.0f));
}

TEST_CASE("BatchImportAndExportRunOnTheCallersJobSystem")
{
	// The same files imported serially and on a job system with workers give the same descriptions and reports.
	const std::string files[4] =
	{
		Fixture("OpenPBRBasic.mtlx"),
		Fixture("StandardSurface.mtlx"),
		Fixture("GLTF_PBR.mtlx"),
		Fixture("UnsupportedNodes.mtlx"),
	};

	std::vector<material::ImportBatchItem> serial(8);
	std::vector<material::ImportBatchItem> parallel(8);

	for (u32 i = 0; i < 8; ++i)
	{
		serial[i].m_Text = parallel[i].m_Text = files[i % 4];
	}

	jobs::JobSystem system({ .m_WorkerThreadCount = 3 });
	material::ImportMaterialXBatch(serial, Catalog(), nullptr);
	material::ImportMaterialXBatch(parallel, Catalog(), &system);

	for (u32 i = 0; i < 8; ++i)
	{
		std::string difference;
		CHECK((serial[i].m_IsOk && parallel[i].m_IsOk));
		CHECK_MESSAGE
		(
			material::AreEquivalent(serial[i].m_Description, parallel[i].m_Description, Catalog(), 0.0f, &difference),
			difference.c_str()
		);

		CHECK(serial[i].m_Report.m_Messages.size() == parallel[i].m_Report.m_Messages.size());
	}

	std::vector<material::ExportBatchItem> exports(8);

	for (u32 i = 0; i < 8; ++i)
	{
		exports[i].m_Description = &serial[i].m_Description;
	}

	material::ExportMaterialXBatch(exports, Catalog(), &system);

	for (u32 i = 0; i < 8; ++i)
	{
		std::string again;
		material::Report report;
		CHECK
		(
			(exports[i].m_IsOk &&
				material::ExportMaterialX(serial[i].m_Description, Catalog(), again, report) &&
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
	material::MaterialDescription d;
	material::Report report;
	REQUIRE(material::ImportMaterialX(text, Catalog(), {}, d, report));
	PrintReport(report);
	CHECK(HasMessage(report, material::Severity::WARNING, "image 'img': input 'default' has no equivalent"));
	CHECK(HasMessage(report, material::Severity::WARNING, "multiply 'tint': input 'in3' has no equivalent"));
	CHECK(HasMessage(report, material::Severity::WARNING, "surfacematerial 'm': input 'displacementshader' has no equivalent"));

	CHECK(HasMessage(report, material::Severity::WARNING, "reads output 'outw' of separate3 'split', which has no such output")
	);

	CHECK(HasMessage(report, material::Severity::WARNING, "'prismlab-slot-12.png' names a texture slot past the last one"));

	CHECK(HasMessage(report, material::Severity::WARNING, "constant 'tint' in <materialx> has the name of an earlier element"));

	CHECK((report.Count(material::Severity::WARNING) == 6 && report.Count(material::Severity::ERROR) == 0));
	const u32 image = FindNode(d, "ImageTexture");
	const u32 surface = FindNode(d, "OpenPbrSurface");
	REQUIRE((image != 0xffffffffu && surface != 0xffffffffu && FindNode(d, "Value") == 0xffffffffu));

	CHECK(ValueIs(d, image, 2, 3.0f)); // the last slot
	CHECK((LinkedFrom(d, surface, 0) == FindNode(d, "MultiplyColor") &&
		LinkedFrom(d, surface, 1) == 0xffffffffu));

	std::string written;
	material::Report exportReport;
	REQUIRE(material::ExportMaterialX(d, Catalog(), written, exportReport));
	CHECK(exportReport.m_Messages.empty());
	material::MaterialDescription back;
	material::Report backReport;
	REQUIRE(material::ImportMaterialX(written, Catalog(), {}, back, backReport));
	PrintReport(backReport);
	std::string difference;
	CHECK_MESSAGE(material::AreEquivalent(d, back, Catalog(), 1e-6f, &difference), difference.c_str());
	CHECK((backReport.Count(material::Severity::WARNING) == 0 && backReport.Count(material::Severity::ERROR) == 0));
}

// An input the file leaves out has the default of its MaterialX node definition (stdlib_defs.mtlx), not PrismLab's.
TEST_CASE("ImportReadsAnOmittedInputAsMaterialXsDefault")
{
	const char* text =
		"<materialx version=\"1.39\">"
		"<constant name=\"black\" type=\"color3\" />"
		"<multiply name=\"m\" type=\"float\"><input name=\"in2\" type=\"float\" value=\"5\" /></multiply>"
		"<divide name=\"d\" type=\"float\" />"
		"<power name=\"p\" type=\"float\" />"
		"<mix name=\"x\" type=\"float\"><input name=\"fg\" type=\"float\" value=\"1\" /></mix>"
		"<open_pbr_surface name=\"s\" type=\"surfaceshader\"><input name=\"base_color\" type=\"color3\" nodename=\"black\" />"
		"<input name=\"base_metalness\" type=\"float\" nodename=\"m\" />"
		"<input name=\"specular_roughness\" type=\"float\" nodename=\"d\" />"
		"<input name=\"specular_ior\" type=\"float\" nodename=\"p\" />"
		"<input name=\"geometry_opacity\" type=\"float\" nodename=\"x\" /></open_pbr_surface>"
		"<surfacematerial name=\"mat\" type=\"material\">"
		"<input name=\"surfaceshader\" type=\"surfaceshader\" nodename=\"s\" /></surfacematerial>"
		"</materialx>";
	material::MaterialDescription d;
	material::Report report;
	REQUIRE(material::ImportMaterialX(text, Catalog(), {}, d, report));
	PrintReport(report);

	const u32 constant = FindNode(d, "RGB");
	const u32 multiply = FindNode(d, "Multiply");
	const u32 divide = FindNode(d, "Divide");
	const u32 power = FindNode(d, "Power");
	const u32 mix = FindNode(d, "Mix");
	REQUIRE((constant != 0xffffffffu && multiply != 0xffffffffu && divide != 0xffffffffu));
	REQUIRE((power != 0xffffffffu && mix != 0xffffffffu));

	CHECK(ValueIs(d, constant, 0, 0.0f, 0.0f, 0.0f));
	CHECK(ValueIs(d, multiply, 0, 0.0f));
	CHECK(ValueIs(d, multiply, 1, 5.0f));
	CHECK(ValueIs(d, divide, 0, 0.0f));
	CHECK(ValueIs(d, divide, 1, 1.0f));
	CHECK(ValueIs(d, power, 0, 0.0f));
	CHECK(ValueIs(d, power, 1, 1.0f));
	CHECK(ValueIs(d, mix, 0, 0.0f)); // factor
	CHECK(ValueIs(d, mix, 1, 0.0f)); // bg
	CHECK(ValueIs(d, mix, 2, 1.0f));
}

TEST_CASE("AnOutputNameThatANodeDoesNotHaveIsAWarning")
{
	for (const char* output : { "", " output=\"out\"", " output=\"outx\"" })
	{
		const std::string text =
			std::string("<materialx version=\"1.39\">"
						"<multiply name=\"twice\" type=\"float\"><input name=\"in1\" type=\"float\" value=\"0.25\" />"
						"<input name=\"in2\" type=\"float\" value=\"2\" /></multiply>"
						"<open_pbr_surface name=\"s\" type=\"surfaceshader\">"
						"<input name=\"base_metalness\" type=\"float\" nodename=\"twice\"") +
			output +
			" /></open_pbr_surface>"
			"<surfacematerial name=\"m\" type=\"material\">"
			"<input name=\"surfaceshader\" type=\"surfaceshader\" nodename=\"s\" /></surfacematerial>"
			"</materialx>";

		material::MaterialDescription d;
		material::Report report;
		REQUIRE(material::ImportMaterialX(text.c_str(), Catalog(), {}, d, report));
		PrintReport(report);
		const bool isUnknown = std::string(output).find("outx") != std::string::npos;
		CHECK(HasMessage(report, material::Severity::WARNING, "reads output 'outx' of multiply 'twice'") == isUnknown);
		CHECK(d.m_Links.size() == 2); // the node has one output, so the link stays
	}
}

// A convert and the multiply that scales an image's coordinates have no node of their own in the graph.
TEST_CASE("AnUnknownOutputOfAFoldedNodeIsAWarningToo")
{
	const char* const text = R"(<materialx version="1.39">
		<convert name="grey" type="color3"><input name="in" type="float" value="0.25" /></convert>
		<texcoord name="uv" type="vector2" />
		<multiply name="tiled" type="vector2">
			<input name="in1" type="vector2" nodename="uv" /><input name="in2" type="float" value="4" />
		</multiply>
		<image name="picture" type="color3">
			<input name="file" type="filename" value="grey.png" />
			<input name="texcoord" type="vector2" nodename="tiled" output="outu" />
		</image>
		<multiply name="tinted" type="color3">
			<input name="in1" type="color3" nodename="grey" output="outc" />
			<input name="in2" type="color3" nodename="picture" />
		</multiply>
		<open_pbr_surface name="s" type="surfaceshader">
			<input name="base_color" type="color3" nodename="tinted" />
		</open_pbr_surface>
		<surfacematerial name="m" type="material">
			<input name="surfaceshader" type="surfaceshader" nodename="s" />
		</surfacematerial>
	</materialx>)";

	material::MaterialDescription d;
	material::Report report;
	REQUIRE(material::ImportMaterialX(text, Catalog(), {}, d, report));
	PrintReport(report);
	CHECK(HasMessage(report, material::Severity::WARNING, "reads output 'outc' of convert 'grey'"));
	CHECK(HasMessage(report, material::Severity::WARNING, "reads output 'outu' of multiply 'tiled'"));
}

// separate3 has two node definitions: a vector3 comes out as outx, outy, outz and a color3 as outr, outg, outb.
TEST_CASE("ImportReadsTheChannelsOfASeparatedColour")
{
	const char* text =
		"<materialx version=\"1.39\">"
		"<separate3 name=\"split\" type=\"multioutput\"><input name=\"in\" type=\"color3\" value=\"0.1, 0.2, 0.3\" /></separate3>"
		"<open_pbr_surface name=\"s\" type=\"surfaceshader\">"
		"<input name=\"base_weight\" type=\"float\" nodename=\"split\" output=\"outr\" />"
		"<input name=\"base_metalness\" type=\"float\" nodename=\"split\" output=\"outg\" />"
		"<input name=\"specular_roughness\" type=\"float\" nodename=\"split\" output=\"outb\" /></open_pbr_surface>"
		"<surfacematerial name=\"m\" type=\"material\"><input name=\"surfaceshader\" type=\"surfaceshader\" nodename=\"s\" />"
		"</surfacematerial></materialx>";
	material::MaterialDescription d;
	material::Report report;
	REQUIRE(material::ImportMaterialX(text, Catalog(), {}, d, report));
	PrintReport(report);
	CHECK(report.Count(material::Severity::WARNING) == 0);
	const u32 split = FindNode(d, "SeparateXyz");
	REQUIRE(split != 0xffffffffu);
	u32 channelsRead = 0;

	for (const material::DescriptionLink& link : d.m_Links)
	{
		if (link.m_FromNode == split)
		{
			channelsRead |= 1u << link.m_FromOutput;
		}
	}

	CHECK(channelsRead == 0b111u);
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
	material::MaterialDescription d;
	material::Report report;
	REQUIRE(material::ImportMaterialX(shaders, Catalog(), { .m_MaterialName = "green" }, d, report));
	const u32 surface = FindNode(d, "OpenPbrSurface");
	REQUIRE((surface != 0xffffffffu && d.m_Nodes.size() == 2));
	CHECK(ValueIs(d, surface, 0, 0.0f, 1.0f, 0.0f));
	CHECK(LinkedFrom(d, FindNode(d, "MaterialOutput"), 0) == surface);
	material::Report firstReport;
	REQUIRE(material::ImportMaterialX(shaders, Catalog(), {}, d, firstReport));
	CHECK(ValueIs(d, FindNode(d, "OpenPbrSurface"), 0, 1.0f, 0.0f, 0.0f));

	material::Report unknownReport;
	CHECK
	(
		(!material::ImportMaterialX(Fixture("GLTF_PBR.mtlx"), Catalog(), { .m_MaterialName = "nope" }, d, unknownReport) &&
			HasMessage(unknownReport, material::Severity::ERROR, "no material named 'nope'"))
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
		material::MaterialDescription d;
		material::Report report;
		CHECK_MESSAGE(!material::ImportMaterialX(text, Catalog(), {}, d, report), text);
		CHECK(HasMessage(report, material::Severity::ERROR, "no surface shader"));
		CHECK(d.m_Nodes.empty());
	}
}

// A surfacematerial has no output: a connection to one is reported, and only the imported material gets an output node.
TEST_CASE("ImportIgnoresAConnectionFromAMaterial")
{
	const char* text = "<materialx version=\"1.39\">"
					   "<surfacematerial name=\"other\" type=\"material\" />"
					   "<open_pbr_surface name=\"s\" type=\"surfaceshader\">"
					   "<input name=\"base_metalness\" type=\"float\" nodename=\"other\" /></open_pbr_surface>"
					   "<surfacematerial name=\"m\" type=\"material\">"
					   "<input name=\"surfaceshader\" type=\"surfaceshader\" nodename=\"s\" /></surfacematerial></materialx>";
	material::MaterialDescription d;
	material::Report report;
	REQUIRE(material::ImportMaterialX(text, Catalog(), { .m_MaterialName = "m" }, d, report));
	CHECK(HasMessage(report, material::Severity::WARNING, "which has no output"));
	CHECK((d.m_Nodes.size() == 2 && LinkedFrom(d, FindNode(d, "OpenPbrSurface"), 1) == 0xffffffffu));
}

// gltf_pbr's opacity depends on alpha_mode: OPAQUE (the default) ignores alpha, MASK compares it with alpha_cutoff,
// BLEND takes it.
TEST_CASE("ImportAppliesGLTFAlphaModes")
{
	struct Case
	{
		const char* m_Inputs;
		f32 m_Opacity;
	};

	const Case cases[] =
	{
		{ .m_Inputs = "", .m_Opacity = 1.0f },
		{
			.m_Inputs = "<input name=\"alpha_mode\" type=\"integer\" value=\"1\" />",
			.m_Opacity = 0.0f,
		},
		{
			.m_Inputs = "<input name=\"alpha_mode\" type=\"integer\" value=\"1\" />"
						"<input name=\"alpha_cutoff\" type=\"float\" value=\"0.2\" />",
			.m_Opacity = 1.0f,
		},
		{
			.m_Inputs = "<input name=\"alpha_mode\" type=\"integer\" value=\"2\" />",
			.m_Opacity = 0.3f,
		},
	};

	for (const Case& testCase : cases)
	{
		const std::string text = std::string("<materialx version=\"1.39\"><gltf_pbr name=\"s\" type=\"surfaceshader\">") +
			"<input name=\"alpha\" type=\"float\" value=\"0.3\" />" + testCase.m_Inputs + "</gltf_pbr></materialx>";
		material::MaterialDescription d;
		material::Report report;
		REQUIRE(material::ImportMaterialX(text, Catalog(), {}, d, report));
		CHECK_MESSAGE(ValueIs(d, FindNode(d, "OpenPbrSurface"), 6, testCase.m_Opacity), testCase.m_Inputs);

		CHECK(report.Count(material::Severity::WARNING) == 0);
	}
}

// A weighted colour that is not a colour is reported like any other value that does not fit.
TEST_CASE("ImportReportsAWeightedValueOfTheWrongType")
{
	const char* text = "<materialx version=\"1.39\"><standard_surface name=\"s\" type=\"surfaceshader\">"
					   "<input name=\"base\" type=\"float\" value=\"0.5\" />"
					   "<input name=\"base_color\" type=\"vector2\" value=\"0.5, 0.5\" /></standard_surface></materialx>";
	material::MaterialDescription d;
	material::Report report;
	REQUIRE(material::ImportMaterialX(text, Catalog(), {}, d, report));
	CHECK(HasMessage(report, material::Severity::WARNING, "does not fit input 'base_color'"));
}

// A "prismlab-slot-<n>" file keeps its slot whatever else the file names, in either order; a nameless image takes none.
TEST_CASE("ImportKeepsNamedTextureSlotsFree")
{
	const std::string named = "<image name=\"named\" type=\"color3\">"
							  "<input name=\"file\" type=\"filename\" value=\"prismlab-slot-0.png\" /></image>";
	const std::string foreign = "<image name=\"foreign\" type=\"color3\">"
								"<input name=\"file\" type=\"filename\" value=\"wood.png\" /></image>";
	const std::string surfaceText =
		"<open_pbr_surface name=\"s\" type=\"surfaceshader\">"
		"<input name=\"base_color\" type=\"color3\" nodename=\"named\" />"
		"<input name=\"emission_color\" type=\"color3\" nodename=\"foreign\" />"
		"<input name=\"emission_luminance\" type=\"float\" value=\"1\" /></open_pbr_surface></materialx>";

	for (const std::string& images : { named + foreign, foreign + named })
	{
		material::MaterialDescription d;
		material::Report report;
		REQUIRE(material::ImportMaterialX("<materialx version=\"1.39\">" + images + surfaceText, Catalog(), {}, d, report));

		const u32 surface = FindNode(d, "OpenPbrSurface");
		REQUIRE(surface != 0xffffffffu);
		CHECK(ValueIs(d, LinkedFrom(d, surface, 0), 2, 0.0f));
		CHECK(ValueIs(d, LinkedFrom(d, surface, 4), 2, 1.0f));
	}

	const std::string nameless = "<materialx version=\"1.39\"><image name=\"named\" type=\"color3\" />";
	material::MaterialDescription d;
	material::Report report;
	REQUIRE(material::ImportMaterialX(nameless + foreign + surfaceText, Catalog(), {}, d, report));
	CHECK(HasMessage(report, material::Severity::WARNING, "no file name"));
	CHECK(ValueIs(d, LinkedFrom(d, FindNode(d, "OpenPbrSurface"), 4), 2, 0.0f));
}

// `fileprefix` stands before every file name inside its element, the innermost one alone: two materials of a library that both
// call their picture color.png mean two pictures, and one picture named in two ways is one.
TEST_CASE("ImportTellsPicturesApartByTheirFilePrefix")
{
	const auto pictureGraph = [](const char* graph, const char* graphPrefix, const char* imageAttributes, const char* file)
	{
		return std::string("<nodegraph name=\"") + graph + "\"" + graphPrefix + "><image name=\"i\" type=\"color3\"" +
			imageAttributes +
			"><input name=\"file\" type=\"filename\" value=\"" + file +
			"\" /></image><output name=\"out\" type=\"color3\" nodename=\"i\" /></nodegraph>";
	};

	const std::string surfaceText =
		"<open_pbr_surface name=\"s\" type=\"surfaceshader\">"
		"<input name=\"base_color\" type=\"color3\" nodegraph=\"a\" output=\"out\" />"
		"<input name=\"emission_color\" type=\"color3\" nodegraph=\"b\" output=\"out\" />"
		"<input name=\"emission_luminance\" type=\"float\" value=\"1\" /></open_pbr_surface></materialx>";

	const auto importGraphs = [&](const std::string& graphs, material::MaterialDescription& description)
	{
		material::Report report;
		const std::string text = "<materialx version=\"1.39\" fileprefix=\"library/\">" + graphs + surfaceText;
		REQUIRE(material::ImportMaterialX(text, Catalog(), {}, description, report));
		REQUIRE(FindNode(description, "OpenPbrSurface") != 0xffffffffu);
	};

	material::MaterialDescription different;
	importGraphs
	(
		pictureGraph("a", " fileprefix=\"wood/\"", "", "color.png") +
			pictureGraph("b", " fileprefix=\"metal/\"", "", "color.png"),
		different
	);

	const u32 differentSurface = FindNode(different, "OpenPbrSurface");
	CHECK(ValueIs(different, LinkedFrom(different, differentSurface, 0), 2, 0.0f));
	CHECK(ValueIs(different, LinkedFrom(different, differentSurface, 4), 2, 1.0f));

	material::MaterialDescription same;
	importGraphs
	(
		pictureGraph("a", " fileprefix=\"wood/\"", "", "color.png") +
			pictureGraph("b", " fileprefix=\"metal/\"", " fileprefix=\"\"", "wood/color.png"),
		same
	);

	const u32 sameSurface = FindNode(same, "OpenPbrSurface");
	CHECK(ValueIs(same, LinkedFrom(same, sameSurface, 0), 2, 0.0f));
	CHECK(ValueIs(same, LinkedFrom(same, sameSurface, 4), 2, 0.0f));

	// The file input can have a prefix of its own; the text closes its value and adds the attribute.
	material::MaterialDescription onInput;
	importGraphs
	(
		pictureGraph("a", "", "", "color.png\" fileprefix=\"wood/") +
			pictureGraph("b", "", "", "color.png\" fileprefix=\"metal/"),
		onInput
	);

	const u32 onInputSurface = FindNode(onInput, "OpenPbrSurface");
	CHECK(ValueIs(onInput, LinkedFrom(onInput, onInputSurface, 0), 2, 0.0f));
	CHECK(ValueIs(onInput, LinkedFrom(onInput, onInputSurface, 4), 2, 1.0f));
}

// MaterialX's checkerboard defaults: UV set 0 for the texcoord, color2 in the tile at the origin.
TEST_CASE("ImportReadsTheCheckerboardAsMaterialXDefinesIt")
{
	const auto importChecker = [](const char* inputs, material::MaterialDescription& d, material::Report& report)
	{
		const std::string text = std::string("<materialx version=\"1.39\"><checkerboard name=\"c\" type=\"color3\">") +
			inputs +
			"</checkerboard><open_pbr_surface name=\"s\" type=\"surfaceshader\">"
			"<input name=\"base_color\" type=\"color3\" nodename=\"c\" /></open_pbr_surface></materialx>";

		return material::ImportMaterialX(text, Catalog(), {}, d, report);
	};

	material::MaterialDescription d;
	material::Report bareReport;
	REQUIRE(importChecker("", d, bareReport));
	const u32 checker = FindNode(d, "CheckerTexture");
	const u32 texcoord = FindNode(d, "TextureCoordinate");
	REQUIRE((checker != 0xffffffffu && texcoord != 0xffffffffu));
	CHECK(LinkedFrom(d, checker, 0) == texcoord);
	// white and black
	CHECK(HasMessage(bareReport, material::Severity::WARNING, "checker colours are ignored"));

	material::Report fixedReport;
	REQUIRE(importChecker
	(
		"<input name=\"color1\" type=\"color3\" value=\"0.8, 0.8, 0.8\" />"
		"<input name=\"color2\" type=\"color3\" value=\"0.2, 0.2, 0.2\" />",
		d,
		fixedReport
	));

	CHECK(fixedReport.Count(material::Severity::WARNING) == 0);

	material::Report swappedReport;
	REQUIRE(importChecker
	(
		"<input name=\"color1\" type=\"color3\" value=\"0.2, 0.2, 0.2\" />"
		"<input name=\"color2\" type=\"color3\" value=\"0.8, 0.8, 0.8\" />",
		d,
		swappedReport
	));

	CHECK(HasMessage(swappedReport, material::Severity::WARNING, "checker colours are ignored"));
}

// An input the file leaves out has the default of MaterialX's node definition (stdlib_defs.mtlx), which is not always the
// one of PrismLab's node: a mix without `mix` shows its background, a multiply without `in1` gives 0.
TEST_CASE("ImportGivesInputsLeftOutOfTheFileTheirMaterialXDefaults")
{
	const auto importInto = [](const char* surfaceInput, const char* node, material::MaterialDescription& description)
	{
		const std::string text = std::string("<materialx version=\"1.39\">") + node +
			"<open_pbr_surface name=\"s\" type=\"surfaceshader\">" + surfaceInput + "</open_pbr_surface></materialx>";
		material::Report report;
		REQUIRE(material::ImportMaterialX(text, Catalog(), {}, description, report));
		CHECK(report.Count(material::Severity::WARNING) == 0);
	};

	const char* const colorInput = "<input name=\"base_color\" type=\"color3\" nodename=\"n\" />";
	const char* const floatInput = "<input name=\"base_metalness\" type=\"float\" nodename=\"n\" />";
	material::MaterialDescription description;
	material::MaterialSurface surface;

	importInto
	(
		colorInput,
		"<mix name=\"n\" type=\"color3\"><input name=\"bg\" type=\"color3\" value=\"0.25, 0.5, 0.75\" />"
		"<input name=\"fg\" type=\"color3\" value=\"1, 1, 1\" /></mix>",
		description
	);

	REQUIRE(Evaluate(description, surface));
	CHECK((IsNear(surface.m_BaseColor.x, 0.25f) && IsNear(surface.m_BaseColor.y, 0.5f) && IsNear(surface.m_BaseColor.z, 0.75f))
	);

	importInto(colorInput, "<constant name=\"n\" type=\"color3\" />", description);
	REQUIRE(Evaluate(description, surface));
	CHECK((IsNear(surface.m_BaseColor.x, 0.0f) && IsNear(surface.m_BaseColor.y, 0.0f) && IsNear(surface.m_BaseColor.z, 0.0f)));

	for (const char* const category : { "multiply", "divide", "power" })
	{
		CAPTURE(category);
		const std::string node = std::string("<") + category +
			" name=\"n\" type=\"float\"><input name=\"in2\" type=\"float\" value=\"0.5\" /></" + category + ">";
		importInto(floatInput, node.c_str(), description);
		REQUIRE(Evaluate(description, surface));
		CHECK(IsNear(surface.m_BaseMetalness, 0.0f));
	}

	// `in2` of a multiply is 1 in both
	importInto
	(
		floatInput,
		"<multiply name=\"n\" type=\"float\"><input name=\"in1\" type=\"float\" value=\"0.5\" /></multiply>",
		description
	);

	REQUIRE(Evaluate(description, surface));
	CHECK(IsNear(surface.m_BaseMetalness, 0.5f));
}

TEST_CASE("ImportWarnsOnlyAboutAClampToAnotherRange")
{
	const char* const low = "<input name=\"low\" type=\"float\" value=\"0\" />";
	const char* const high = "<input name=\"high\" type=\"float\" value=\"1\" />";
	const char* const otherLow = "<input name=\"low\" type=\"float\" value=\"0.25\" />";
	const char* const otherHigh = "<input name=\"high\" type=\"float\" value=\"2\" />";

	const auto isWarned = [](const std::string& inputs)
	{
		const std::string text = "<materialx version=\"1.39\"><clamp name=\"n\" type=\"float\">"
								 "<input name=\"in\" type=\"float\" value=\"0.5\" />" +
			inputs +
			"</clamp>"
			"<open_pbr_surface name=\"s\" type=\"surfaceshader\">"
			"<input name=\"base_metalness\" type=\"float\" nodename=\"n\" /></open_pbr_surface></materialx>";
		material::MaterialDescription description;
		material::Report report;
		CHECK(material::ImportMaterialX(text, Catalog(), {}, description, report));

		return HasMessage(report, material::Severity::WARNING, "only clamps to [0, 1]");
	};

	CHECK(!isWarned(""));
	CHECK(!isWarned(low));
	CHECK(!isWarned(high));
	CHECK(!isWarned(std::string(low) + high));
	CHECK(isWarned(otherLow));
	CHECK(isWarned(otherHigh));
	CHECK(isWarned(std::string(low) + otherHigh));
}

// An input that names only an `output` is connected to the <output> of that name at the top level of the document
// (PortElement::getConnectedOutput in MaterialXCore/Interface.cpp), which names a node or a nodegraph itself.
TEST_CASE("ImportFollowsAConnectionToAnOutputOfTheDocument")
{
	const char* const start = R"(<materialx version="1.39">
	<constant name="red" type="color3"><input name="value" type="color3" value="1, 0.5, 0" /></constant>
	<nodegraph name="g">
		<constant name="inner" type="color3"><input name="value" type="color3" value="0, 0.25, 1" /></constant>
		<output name="graph_out" type="color3" nodename="inner" />
	</nodegraph>
	<output name="of_node" type="color3" nodename="red" />
	<output name="of_graph" type="color3" nodegraph="g" output="graph_out" />
	<open_pbr_surface name="s" type="surfaceshader"><input name="base_color" type="color3" output=")";
	const char* const end = "\" /></open_pbr_surface></materialx>";
	material::MaterialDescription description;
	material::MaterialSurface surface;
	material::Report nodeReport;
	REQUIRE(material::ImportMaterialX(std::string(start) + "of_node" + end, Catalog(), {}, description, nodeReport));
	CHECK(nodeReport.Count(material::Severity::WARNING) == 0);
	REQUIRE(Evaluate(description, surface));
	CHECK((IsNear(surface.m_BaseColor.x, 1.0f) && IsNear(surface.m_BaseColor.y, 0.5f) && IsNear(surface.m_BaseColor.z, 0.0f)));

	material::Report graphReport;
	REQUIRE(material::ImportMaterialX(std::string(start) + "of_graph" + end, Catalog(), {}, description, graphReport));
	CHECK(graphReport.Count(material::Severity::WARNING) == 0);
	REQUIRE(Evaluate(description, surface));
	CHECK((IsNear(surface.m_BaseColor.x, 0.0f) && IsNear(surface.m_BaseColor.y, 0.25f) && IsNear(surface.m_BaseColor.z, 1.0f)));

	material::Report missingReport;
	REQUIRE(material::ImportMaterialX(std::string(start) + "nowhere" + end, Catalog(), {}, description, missingReport));
	CHECK(HasMessage(missingReport, material::Severity::WARNING, "'base_color' refers to a node that does not exist"));
}

// Version 1.0.0 of standard_surface has other defaults than 1.0.1, the default version (StandardSurface.mtlx): base 0.8 and
// a white base_color instead of base 1 and 0.8.
TEST_CASE("ImportReadsTheVersionOfAStandardSurface")
{
	const auto importSurface = [](const char* version, const char* input)
	{
		const std::string text =
			std::string("<materialx version=\"1.39\"><standard_surface name=\"s\" type=\"surfaceshader\"") +
			version + ">" +
			input + "</standard_surface></materialx>";
		material::MaterialDescription description;
		material::MaterialSurface surface;
		material::Report report;
		REQUIRE(material::ImportMaterialX(text, Catalog(), {}, description, report));
		REQUIRE(Evaluate(description, surface));

		return surface.m_BaseColor.x;
	};

	const char* const color = "<input name=\"base_color\" type=\"color3\" value=\"0.5, 0, 0\" />";
	const char* const weight = "<input name=\"base\" type=\"float\" value=\"0.5\" />";
	CHECK(IsNear(importSurface(" version=\"1.0.0\"", color), 0.4f));
	CHECK(IsNear(importSurface(" version=\"1.0.0\"", weight), 0.5f));
	CHECK(IsNear(importSurface(" version=\"1.0.0\"", ""), 0.8f));
	CHECK(IsNear(importSurface(" version=\"1.0.1\"", color), 0.5f));
	CHECK(IsNear(importSurface("", color), 0.5f));
	CHECK(IsNear(importSurface("", weight), 0.4f));
}

// MaterialX's viewdirection points from the eye to the surface, PrismLab's ViewDirection the other way; a `normal`
// without a space is in object space. The sample view direction is (0, 0.6, 0.8) in PrismLab's sense.
TEST_CASE("ImportTurnsTheViewDirectionAndNamesUnsupportedSpaces")
{
	const std::string dot = "<dotproduct name=\"d\" type=\"float\"><input name=\"in1\" type=\"vector3\" nodename=\"toDot\" />"
							"<input name=\"in2\" type=\"vector3\" value=\"0, 0, 1\" /></dotproduct>"
							"<open_pbr_surface name=\"s\" type=\"surfaceshader\">"
							"<input name=\"base_metalness\" type=\"float\" nodename=\"d\" /></open_pbr_surface></materialx>";
	{
		const std::string text = "<materialx version=\"1.39\"><viewdirection name=\"toDot\" type=\"vector3\" />" + dot;
		material::MaterialDescription d;
		material::Report report;
		REQUIRE(material::ImportMaterialX(text, Catalog(), {}, d, report));
		CHECK(report.Count(material::Severity::WARNING) == 0); // its default space is world
		CHECK(FindNode(d, "MultiplyColor") != 0xffffffffu);
		material::MaterialSurface surface;
		REQUIRE(Evaluate(d, surface));
		CHECK(IsNear(surface.m_BaseMetalness, -0.8f));
	}
	{
		const std::string text =
			"<materialx version=\"1.39\"><viewdirection name=\"raw\" type=\"vector3\" />"
			"<multiply name=\"toDot\" type=\"vector3\"><input name=\"in1\" type=\"vector3\" nodename=\"raw\" />"
			"<input name=\"in2\" type=\"float\" value=\"-1\" /></multiply>" +
			dot;
		material::MaterialDescription d;
		material::Report report;
		REQUIRE(material::ImportMaterialX(text, Catalog(), {}, d, report));
		CHECK(report.Count(material::Severity::WARNING) == 0);
		CHECK((FindNode(d, "ViewDirection") != 0xffffffffu &&
			FindNode(d, "MultiplyColor") == 0xffffffffu));

		material::MaterialSurface surface;
		REQUIRE(Evaluate(d, surface));
		CHECK(IsNear(surface.m_BaseMetalness, 0.8f));
	}
	{
		const std::string text = "<materialx version=\"1.39\"><normal name=\"toDot\" type=\"vector3\" />" + dot;
		material::MaterialDescription d;
		material::Report report;
		REQUIRE(material::ImportMaterialX(text, Catalog(), {}, d, report));
		CHECK(HasMessage(report, material::Severity::WARNING, "normal 'toDot': no space input"));
	}
}

TEST_CASE("ImportWarnsOnlyOfClampBoundsThatDiffer")
{
	struct ClampCase
	{
		const char* m_Inputs;
		bool m_IsWarned;
	};

	const ClampCase cases[] =
	{
		{ "", false },
		{ "<input name=\"low\" type=\"float\" value=\"0\" />", false }, // high is 1 when it is left out
		{ "<input name=\"high\" type=\"float\" value=\"1\" />", false },
		{ "<input name=\"low\" type=\"float\" value=\"0.5\" />", true },
		{ "<input name=\"high\" type=\"float\" value=\"2\" />", true },
	};

	for (const ClampCase& clampCase : cases)
	{
		CAPTURE(clampCase.m_Inputs);
		const std::string text = std::string("<materialx version=\"1.39\"><clamp name=\"c\" type=\"float\">"
											 "<input name=\"in\" type=\"float\" value=\"0.5\" />") +
			clampCase.m_Inputs +
			"</clamp><open_pbr_surface name=\"s\" type=\"surfaceshader\">"
			"<input name=\"base_metalness\" type=\"float\" nodename=\"c\" /></open_pbr_surface></materialx>";
		material::MaterialDescription description;
		material::Report report;
		REQUIRE(material::ImportMaterialX(text, Catalog(), {}, description, report));
		CHECK(HasMessage(report, material::Severity::WARNING, "Clamp only clamps to [0, 1]") == clampCase.m_IsWarned);
	}
}

TEST_CASE("ImportDecodesColorsWrittenInSRGB")
{
	// on the input, and inherited from the document
	const std::string onInput = FileWithBaseColorConnection("value=\"0.5, 0.5, 0.5\" colorspace=\"srgb_texture\"", "");
	std::string onDocument = FileWithBaseColorConnection("value=\"0.5, 0.5, 0.5\"", "");
	onDocument.insert(onDocument.find('>'), " colorspace=\"srgb_texture\"");

	for (const std::string& text : { onInput, onDocument })
	{
		material::MaterialDescription description;
		material::Report report;
		REQUIRE(material::ImportMaterialX(text, Catalog(), {}, description, report));
		const u32 surface = FindNode(description, "OpenPbrSurface");
		REQUIRE(surface != 0xffffffffu);
		const material::Vec4 color = material::EffectiveValue(description, Catalog(), surface, 0);
		CHECK(color.x == doctest::Approx(0.2140f).epsilon(0.001));
	}
}

TEST_CASE("CatalogueCarriesTheMaterialXMapping")
{
	// The mapping is data of the node records (Nodes/MaterialNodes.meta), read through the reflected catalogue.
	const material::NodeCatalog& c = Catalog();
	const u32 mix = material::FindNodeType(c, "MixColor");
	REQUIRE(mix != material::INVALID_TYPE);
	CHECK
	(
		(c.m_MaterialXCategory[mix] == "mix" &&
			c.m_MaterialXType[mix] == "color3" &&
			c.m_MaterialXForm[mix] == material::MaterialXForm::DIRECT)
	);

	CHECK
	(
		(c.m_Sockets.m_MaterialXName[c.m_InputBegin[mix]] == "mix" &&
			c.m_Sockets.m_MaterialXName[c.m_InputBegin[mix] + 1] == "bg")
	);

	const u32 separate = material::FindNodeType(c, "SeparateXyz");
	CHECK(c.m_Sockets.m_MaterialXName[c.m_OutputBegin[separate] + 2] == "outz");

	// every catalogue kind is mapped, so none is ever skipped on export
	for (u32 nodeType = 0; nodeType < c.Count(); ++nodeType)
	{
		CHECK_MESSAGE(c.m_MaterialXForm[nodeType] != material::MaterialXForm::NONE, c.m_Name[nodeType].c_str());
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
			text += "<input name=\"in1\" type=\"color3\" nodename=\"m" + std::to_string(i - 1) + "\" />";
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
	material::MaterialDescription d;
	material::Report report;
	REQUIRE(material::ImportMaterialX(text, Catalog(), {}, d, report));
	f32 farthest = 0.0f;

	for (const auto& node : d.m_Nodes)
	{
		farthest = std::max(farthest, node.m_Position.x);
	}

	CHECK(d.m_Nodes.size() >= CHAIN_LENGTH);
	CHECK(farthest >= static_cast<f32>(CHAIN_LENGTH - 1) * COLUMN_WIDTH);
}
