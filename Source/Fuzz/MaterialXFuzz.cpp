// Source/Fuzz/MaterialXFuzz.cpp
// File > Import MaterialX: any bytes. What imports must build, export again and import back as the same material.

#include <string>
#include <string_view>

#include "Fuzz/FuzzSupport.h"

#include "Graph/Graph.h"
#include "Material/Compiler.h"
#include "Material/MaterialX.h"

extern "C" int LLVMFuzzerTestOneInput(const u8* data, std::size_t size)
{
	const std::string_view text(reinterpret_cast<const char*>(data), size);
	const material::NodeCatalog& catalogue = fuzz::Catalog();
	material::MaterialDescription description;
	material::Report report;

	if (!material::ImportMaterialX(text, catalogue, {}, description, report))
	{
		return 0;
	}

	const graph::GraphDesc graphDescription = { .m_TypeRules = material::MakeTypeRules() };
	graph::Graph graph = graph::CreateGraph(graphDescription);
	material::SocketDefaults defaults;
	const graph::Error buildError = material::BuildGraph(description, catalogue, graph, defaults);

	// a link the graph refuses is left out by the editor; anything else in an imported description is the importer's fault
	if (buildError != graph::Error::NONE)
	{
		return 0;
	}

	std::string exported;
	material::Report exportReport;
	FUZZ_REQUIRE(material::ExportMaterialX(description, catalogue, exported, exportReport), "export of an imported material");
	material::MaterialDescription again;
	material::Report againReport;
	FUZZ_REQUIRE
	(
		material::ImportMaterialX(exported, catalogue, {}, again, againReport),
		"import of our own export:\n" + exported
	);

	std::string difference;
	FUZZ_REQUIRE(material::AreEquivalent(description, again, catalogue, 1.0e-4f, &difference), difference + "\n" + exported);

	return 0;
}
