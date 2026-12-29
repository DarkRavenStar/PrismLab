// Source/Material/MaterialX.h
// Guide: Docs/Learn/06-AssetImport.md
// MaterialX (.mtlx, version 1.39) import and export for material graphs (docs: Docs/Modules/Material.md "MaterialX").
//
// Nodes:
//   - The surface node is `open_pbr_surface`, the rest are standard MaterialX nodes.
//   - `standard_surface` and `gltf_pbr` are read and mapped to the OpenPbrSurface subset.
//
// The library:
//   - The official MaterialX library reads, upgrades, validates and writes the files.
//   - It is called only from MaterialXDocument.cpp, which turns its exceptions into ERROR messages (MaterialXDocument.h).
//
// How it works:
//   - Both directions go through MaterialDescription, a flat list of nodes, links and typed values.
//   - So the editor document, a bare engine graph (DescribeGraph / BuildGraph) and the files all share one path.
//   - Every node, input, output name or value of the file that has no equivalent produces a WARNING Message in the Report.
//   - Docs/Modules/Material.md, "MaterialX", lists them.
//
// USAGE:
//   material::MaterialDescription description; material::Report report;
//   if (material::ImportMaterialX(text, catalogue, {}, description, report)) { material::BuildGraph(description, catalogue, graph, defaults); }
//   std::string text; material::ExportMaterialX(description, catalogue, text, report);
//   for (const material::Message& message : report.m_Messages) { ... message.m_Severity, message.m_Text ... }

#pragma once

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "Core/Math.h"
#include "Jobs/JobSystem.h"
#include "Material/Compiler.h"
#include "Material/NodeCatalog.h"

namespace material
{
	using Vec2 = core::Vec2; // x, y

	struct DescriptionNode
	{
		u32 m_Type = INVALID_TYPE; // catalogue row
		// canvas position; carried as xpos / ypos in the file (units of the MaterialX node graph editors)
		Vec2 m_Position{};
	};

	struct DescriptionLink
	{
		u32 m_FromNode = 0; // index into MaterialDescription::m_Nodes
		u32 m_FromOutput = 0; // output position within the node type
		u32 m_ToNode = 0;
		u32 m_ToInput = 0; // input position within the node type
	};

	// A value typed into an unlinked input (only inputs with a plain default take values).
	struct DescriptionValue
	{
		u32 m_Node = 0;
		u32 m_Input = 0;
		Vec4 m_Value{}; // FLOAT: x, VEC2: xy, VEC3 and COLOR: xyz; the other components are ignored
	};

	struct MaterialDescription
	{
		std::vector<DescriptionNode> m_Nodes;
		std::vector<DescriptionLink> m_Links;
		std::vector<DescriptionValue> m_Values;
	};

	enum class Severity : u8
	{
		INFO, // a convention was applied (a default used, a helper node folded)
		WARNING, // something in the file has no equivalent and was left out or approximated
		ERROR, // the operation failed
	};

	struct Message
	{
		Severity m_Severity = Severity::INFO;
		std::string m_Text;
	};

	struct Report
	{
		std::vector<Message> m_Messages;

		void Add(Severity severity, std::string text);

		u32 Count(Severity severity) const;
	};

	struct ImportOptions
	{
		// The surfacematerial to read (in a file without one: the surface shader); empty = the first one, a name the file
		// does not have is an error. With several to choose from only the nodes the chosen one uses are imported.
		std::string m_MaterialName;
	};

	// Rewrites the links of `description` to what the compiler evaluates when nodes are bypassed (Compiler.cpp
	// FindBypassValue): a consumer of a bypassed output takes what feeds the node's first compatible input instead.
	// `isBypassedByNode` follows m_Nodes; a shorter span leaves the remaining nodes as they are.
	// What a file cannot say (a geometry default passed through to another kind of input) is a WARNING in `report`.
	void ApplyBypass
	(
		MaterialDescription& description,
		const NodeCatalog& catalogue,
		std::span<const u8> isBypassedByNode,
		Report& report
	);

	// Writes `description` as a MaterialX 1.39 document. False with an ERROR message when the catalogue is empty, a node type
	// or a link of `description` is invalid, or the MaterialX library refuses the document.
	bool ExportMaterialX
	(
		const MaterialDescription& description,
		const NodeCatalog& catalogue,
		std::string& text,
		Report& report
	);

	// Reads a MaterialX document. False with an ERROR message when the text is not XML, is not a MaterialX document, has no
	// material of the requested name, or no surface shader could be mapped into the material's output. On success
	// `description` is the graph and `report` lists what was approximated or skipped.
	bool ImportMaterialX
	(
		std::string_view text,
		const NodeCatalog& catalogue,
		const ImportOptions& options,
		MaterialDescription& description,
		Report& report
	);

	// The value of input `input` of node `node` in `description`: the stored value, else the catalogue default.
	// With several stored values for one input the last wins (the order BuildGraph applies them in);
	// a stored value is returned as it is, even when its node or input does not exist in `description` or `catalogue`;
	// with no stored value, zero for a node, type or input that does not exist.
	Vec4 EffectiveValue(const MaterialDescription& description, const NodeCatalog& catalogue, u32 node, u32 input);

	// True when both describe the same graph: same node kinds in the same order, same links, same effective values in every
	// unlinked input (positions are ignored, values compare the components that matter for the socket type, within `tolerance`).
	// A node kind outside the catalogue makes them differ.
	// On a difference `difference` (optional) names the first one.
	bool AreEquivalent
	(
		const MaterialDescription& first,
		const MaterialDescription& second,
		const NodeCatalog& catalogue,
		f32 tolerance,
		std::string* difference
	);

	// Many files at once (a folder import, tests, tools). Each item is independent, so the items run as chunks of the caller's
	// job system; `jobs` null runs them one after the other here. The material code never creates threads of its own.
	struct ImportBatchItem
	{
		std::string_view m_Text; // input
		ImportOptions m_Options; // input
		MaterialDescription m_Description; // output
		Report m_Report; // output
		bool m_IsOk = false; // output
	};

	// Requires items.size() <= UINT32_MAX; a null job system processes items serially. Results are ready on return.
	void ImportMaterialXBatch(std::span<ImportBatchItem> items, const NodeCatalog& catalogue, jobs::JobSystem* jobs);

	struct ExportBatchItem
	{
		const MaterialDescription* m_Description = nullptr; // input
		std::string m_Text; // output
		Report m_Report; // output
		bool m_IsOk = false; // output
	};

	// Requires items.size() <= UINT32_MAX; a null description fails its item. A null job system processes items serially;
	// results are ready on return.
	void ExportMaterialXBatch(std::span<ExportBatchItem> items, const NodeCatalog& catalogue, jobs::JobSystem* jobs);

	// Graph <-> description. `positions` (by node slot, optional) become DescriptionNode::m_Position.
	MaterialDescription DescribeGraph
	(
		const graph::Graph& graph,
		const NodeCatalog& catalogue,
		const SocketDefaults& defaults,
		std::span<const Vec2> positions = {}
	);
	inline constexpr u32 NO_FAILED_LINK = 0xffffffffu;
	// A caller that reads a .mtlx file refuses a larger one before it is read into memory.
	inline constexpr u64 MAXIMUM_MATERIALX_FILE_BYTES = 64ull << 20;
	// Adds the nodes, links and values of `description` to `graph` (created with MakeTypeRules()); node i of the description
	// becomes the i-th node added, so on an empty graph slot i = node i. Values land in `defaults`.
	// A link or value that names a node outside the description, or a socket the node does not have, is an error
	// (INVALID_ARGUMENT or the graph's own error) and never an out-of-range read. `failedLink`, when given, receives the index
	// of the link that failed, or NO_FAILED_LINK when the failure was not a link (a node, a value, or success).
	graph::Error BuildGraph
	(
		const MaterialDescription& description,
		const NodeCatalog& catalogue,
		graph::Graph& graph,
		SocketDefaults& defaults,
		u32* failedLink = nullptr
	);

	// A small sample material ("copper": checker and tint mixed into the base colour, Fresnel into metalness, a roughness
	// value) for the command line tool and tests. Empty description when `name` is unknown or the catalogue lacks a kind.
	MaterialDescription MakeSampleDescription(const NodeCatalog& catalogue, std::string_view name);
} // namespace material
