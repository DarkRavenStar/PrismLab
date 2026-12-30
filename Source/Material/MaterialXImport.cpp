// Source/Material/MaterialXImport.cpp
// MaterialX reader: .mtlx text -> MaterialDescription (see MaterialX.h and Docs/Modules/Material.md for the node mapping).
//
// Steps:
//   - The MaterialX library reads the file into the element table (MaterialXDocument.h).
//   - Index every node element (top level and inside plain nodegraphs).
//   - Classify each by category and type, then choose the nodes to import.
//   - Create one description node per mapped element.
//   - Then read inputs, links and values per node.
//
// Unmapped input:
//   - A node, input, output or value that cannot be mapped is reported (WARNING) and left at its default.
//   - Inputs no step reads are listed by ReportUnreadInputs.

#include <algorithm>
#include <cmath>
#include <limits>

#include "Core/FlatMap.h"
#include "Material/MaterialXDocument.h"
#include "Material/MaterialXMapping.h"

namespace
{

	constexpr u32 NONE = 0xffffffffu;
	constexpr u32 TEXTURE_SLOT_LIMIT = 4;
	constexpr f32 LAYOUT_COLUMN_WIDTH = 320.0f;
	constexpr f32 LAYOUT_ROW_HEIGHT = 170.0f; // from one card of a column to the next, at least
	constexpr f32 LAYOUT_CARD_WIDTH = 240.0f; // of a card as the editor makes it
	constexpr f32 LAYOUT_CARD_GAP = 24.0f; // between two cards of a column
	constexpr f32 LAYOUT_SOCKET_HEIGHT = 24.0f; // one row of a card
	constexpr f32 LAYOUT_HEADER_HEIGHT = 42.0f; // of a card without its rows
	constexpr f32 LAYOUT_PREVIEW_HEIGHT = 96.0f; // the picture at the bottom of every card but those of the outputs
	constexpr u64 LAYOUT_PAIR_LIMIT = 1u << 22; // more pairs of cards than this are not compared (4 million: a few ms)
	constexpr f32 VALUE_TOLERANCE = 1e-4f;
	// gltf_pbr's `alpha_mode` numbers (OPAQUE is the default) and its default `alpha_cutoff` (bxdf/gltf_pbr.mtlx).
	constexpr f32 GLTF_ALPHA_OPAQUE = 0.0f;
	constexpr f32 GLTF_ALPHA_MASK = 1.0f;
	constexpr f32 GLTF_ALPHA_CUTOFF = 0.5f;

	enum class ImportRole : u8
	{
		MAPPED, // becomes a description node of the node type in m_Type
		CONVERT, // convert: transparent (PrismLab converts float, colour and vector sockets itself)
		ATTRIBUTE_HELPER, // texcoord / normal / flipped viewdirection written beside a node: stands for the unlinked attribute default
		FLIP_SOURCE, // viewdirection read only by multiplies by -1: those become ViewDirection, this one nothing
		UV_SCALE, // multiply (vector2, float): folded into ImageTexture's scale
		SURFACE, // open_pbr_surface, standard_surface, gltf_pbr -> OpenPbrSurface
		MATERIAL, // surfacematerial -> MaterialOutput
		UNSUPPORTED,
	};

	enum class SurfaceVariant : u8
	{
		OPEN_PBR,
		STANDARD,
		GLTF,
	};

	struct Node
	{
		u32 m_Element = 0;
		std::string m_Name;
		std::string m_Category;
		std::string m_Prefix; // "" at the top level, "<nodegraph>/" inside a nodegraph
		ImportRole m_ImportRole = ImportRole::UNSUPPORTED;
		u32 m_Type = material::INVALID_TYPE; // catalogue row for MAPPED
		SurfaceVariant m_Variant = SurfaceVariant::OPEN_PBR;
		bool m_IsIncluded = false;
		u32 m_Description = NONE; // description node index
		bool m_IsReported = false; // an UNSUPPORTED node is reported once
	};

	// A value or connection read from an input.
	struct Source
	{
		enum class Type : u8
		{
			NONE,
			LINK,
			VALUE,
		};
		Type m_Type = Type::NONE;
		u32 m_Node = NONE; // LINK: description node
		u32 m_Output = 0;
		material::Vec4 m_Value{}; // VALUE
		u32 m_Count = 0; // VALUE: components read
	};

	struct Importer
	{
		const material::NodeCatalog& m_Catalogue;
		material::MaterialDescription& m_Description;
		material::Report& m_Report;
		material::mtlx::Document m_File; // the .mtlx file as the plain element table (MaterialXDocument.h)
		// by element: an <input> some import step looked up; the rest is reported
		std::vector<u8> m_IsInputRead;
		std::vector<Node> m_Nodes;
		// prefix + name -> index in m_Nodes
		core::FlatMap<std::string, u32, core::StringHash> m_NodeByKey;
		// name of a top level <nodegraph> -> its element (the first one when a name repeats); filled once by IndexNodes
		core::FlatMap<std::string, u32, core::StringHash> m_GraphByName;

		// Top level <output> elements by name (ResolveDocumentOutput).
		core::FlatMap<std::string, u32, core::StringHash> m_OutputByName;
		std::vector<u8> m_HasPosition; // by description node
		// by description node: its nodegraph as a place in the order of first use, 0 = the top level
		std::vector<u32> m_GraphOfNode;
		u32 m_GraphCount = 1;
		// foreign file names -> slot
		core::FlatMap<std::string, u32, core::StringHash> m_TextureSlots;
		// by slot: named by a file or given to a foreign file name
		u8 m_IsSlotTaken[TEXTURE_SLOT_LIMIT] = {};
		u32 m_MultiplyColorType = material::INVALID_TYPE;
		u32 m_SeparateType = material::INVALID_TYPE;
	};

	const material::mtlx::Element& ElementOf(const Importer& importer, u32 element)
	{
		return importer.m_File.m_Elements[element];
	}

	std::string Label(const Importer&, const Node& node)
	{
		return node.m_Category + " '" + node.m_Name + "'";
	}

	void Warn(Importer& importer, std::string text)
	{
		importer.m_Report.Add(material::Severity::WARNING, std::move(text));
	}

	// The <input> child named `name`, or NONE. The input counts as read: the step that asked for it uses it or reports it,
	// and ReportUnreadInputs lists every input no step asked for.
	u32 FindInputElement(Importer& importer, u32 element, std::string_view name)
	{
		for (const u32 child : ElementOf(importer, element).m_Children)
		{
			const material::mtlx::Element& candidate = ElementOf(importer, child);

			if (candidate.m_Category == "input" && candidate.m_Name == name)
			{
				importer.m_IsInputRead[child] = 1;

				return child;
			}
		}

		return NONE;
	}

	u32 ComponentsOfTypeName(std::string_view type)
	{
		if (type == "float" || type == "integer" || type == "boolean")
		{
			return 1;
		}

		if (type == "vector2")
		{
			return 2;
		}

		if (type == "vector3" || type == "color3")
		{
			return 3;
		}

		return 0;
	}

	bool IsNodeElement(const material::mtlx::Element& element)
	{
		static const char* const NON_NODES[] =
		{
			"nodedef",
			"nodegraph",
			"output",
			"implementation",
			"typedef",
			"look",
			"materialassign",
			"variantassign",
			"variantset",
			"collection",
			"geominfo",
			"unitdef",
			"unittypedef",
			"attributedef",
			"targetdef",
			"visibility",
			"property",
			"propertyset",
			"input",
			"token",
		};

		if (!material::mtlx::FindAttribute(element, "type"))
		{
			return false;
		}

		for (const char* name : NON_NODES)
		{
			if (element.m_Category == name)
			{
				return false;
			}
		}

		return true;
	}

	// Decides how a node element is imported (role, kind, surface variant).
	void Classify(Importer& importer, Node& node)
	{
		const material::mtlx::Element& element = ElementOf(importer, node.m_Element);
		const std::string_view type = material::mtlx::AttributeOr(element, "type");
		const std::string& category = node.m_Category;
		const bool isHelperName = node.m_Name.find(material::mtlx::HELPER_MARK) != std::string::npos;

		if (category == "convert")
		{
			node.m_ImportRole = ImportRole::CONVERT;

			return;
		}

		bool hasAttributeMark = false;

		if (isHelperName)
		{
			hasAttributeMark = node.m_Name.find("attr_") != std::string::npos;
		}

		if (isHelperName &&
			hasAttributeMark &&
			(category == "texcoord" || category == "normal" || category == "viewdirection" || category == "position"))
		{
			node.m_ImportRole = ImportRole::ATTRIBUTE_HELPER;

			return;
		}

		if (category == "multiply" && type == "vector2")
		{
			const u32 second = FindInputElement(importer, node.m_Element, "in2");
			const std::string_view secondType =
				second != NONE ? material::mtlx::AttributeOr(ElementOf(importer, second), "type") : std::string_view();

			if (secondType == "float")
			{
				node.m_ImportRole = ImportRole::UV_SCALE;

				return;
			}
		}

		const u32 surfaceType = material::mtlx::FindNodeTypeByForm(importer.m_Catalogue, material::mtlx::Form::SURFACE);
		const u32 outputType = material::mtlx::FindNodeTypeByForm(importer.m_Catalogue, material::mtlx::Form::OUTPUT);
		// The catalogue's own surface and output categories, plus the other shaders that map onto the surface kind.
		const bool isOwnSurface =
			surfaceType != material::INVALID_TYPE && category == importer.m_Catalogue.m_MaterialXCategory[surfaceType];

		if (surfaceType != material::INVALID_TYPE &&
			(isOwnSurface || category == "standard_surface" || category == "gltf_pbr"))
		{
			node.m_ImportRole = ImportRole::SURFACE;
			node.m_Variant = isOwnSurface        ? SurfaceVariant::OPEN_PBR
				: category == "standard_surface" ? SurfaceVariant::STANDARD
				: SurfaceVariant::GLTF;
			node.m_Type = surfaceType;

			return;
		}

		if (outputType != material::INVALID_TYPE &&
			category == importer.m_Catalogue.m_MaterialXCategory[outputType])
		{
			node.m_ImportRole = ImportRole::MATERIAL;
			node.m_Type = outputType;

			return;
		}

		for (u32 nodeType = 0; nodeType < importer.m_Catalogue.Count(); ++nodeType)
		{
			const material::mtlx::NodeTypeMapping mapping = material::mtlx::MappingFor(importer.m_Catalogue, nodeType);

			if (mapping.m_Form == material::mtlx::Form::NONE ||
				mapping.m_Form == material::mtlx::Form::SURFACE ||
				mapping.m_Form == material::mtlx::Form::OUTPUT ||
				category != mapping.m_Category)
			{
				continue;
			}

			if (type == mapping.m_Type)
			{
				node.m_ImportRole = ImportRole::MAPPED;
				node.m_Type = nodeType;

				return;
			}
		}

		node.m_ImportRole = ImportRole::UNSUPPORTED;
	}

	material::mtlx::NodeTypeMapping MappingOfNode(const Importer& importer, const Node& node)
	{
		return material::mtlx::MappingFor(importer.m_Catalogue, node.m_Type);
	}

	// Classifies the node element `element` and adds it to the importer's node table under `prefix`.
	void AddNodeElement(Importer& importer, u32 element, const std::string& prefix)
	{
		const material::mtlx::Element& source = ElementOf(importer, element);
		Node node;
		node.m_Element = element;
		node.m_Name = source.m_Name;
		node.m_Category = source.m_Category;
		node.m_Prefix = prefix;
		Classify(importer, node);
		importer.m_NodeByKey.FindOrInsert(prefix + node.m_Name) = static_cast<u32>(importer.m_Nodes.size());

		importer.m_Nodes.push_back(std::move(node));
	}

	// Adds every node element inside the nodegraph `graphElement`, prefixed with the graph's name.
	void AddNodeGraphNodes(Importer& importer, const material::mtlx::Element& graphElement)
	{
		const std::string prefix = graphElement.m_Name + "/";

		for (const u32 inner : graphElement.m_Children)
		{
			if (IsNodeElement(ElementOf(importer, inner)))
			{
				AddNodeElement(importer, inner, prefix);
			}
		}
	}

	// Remembers a top level nodegraph or output by name (m_GraphByName, m_OutputByName). The first element of a name wins.
	void RecordByName(const Importer& importer, u32 element, core::FlatMap<std::string, u32, core::StringHash>& elementByName)
	{
		bool isNew = false;
		u32& stored = elementByName.FindOrInsert(ElementOf(importer, element).m_Name, isNew);

		if (isNew)
		{
			stored = element;
		}
	}

	void IndexNodes(Importer& importer)
	{
		const material::mtlx::Element& root = ElementOf(importer, importer.m_File.m_Root);

		for (const u32 child : root.m_Children)
		{
			const material::mtlx::Element& element = ElementOf(importer, child);

			if (element.m_Category == "nodegraph")
			{
				RecordByName(importer, child, importer.m_GraphByName);
			}
			else if (element.m_Category == "output")
			{
				RecordByName(importer, child, importer.m_OutputByName);
			}

			const bool hasNodeDefinition = material::mtlx::FindAttribute(element, "nodedef") != nullptr;

			if (element.m_Category == "nodegraph" && !hasNodeDefinition)
			{
				AddNodeGraphNodes(importer, element);
			}
			else if (IsNodeElement(element)) // (xi:include never reaches the table: ReadDocument reports it)
			{
				AddNodeElement(importer, child, "");
			}
		}
	}

	// ---- reading inputs ---------------------------------------------------------------------------------------------

	// The node behind the matching output of the nodegraph `graphName`, or NONE. `outputName` selects the output
	// (empty = the first one) and is replaced by that output's own "output" attribute.
	u32 ResolveGraphOutput(const Importer& importer, const std::string& graphName, std::string& outputName)
	{
		const u32* graph = importer.m_GraphByName.Find(graphName);

		if (graph == nullptr)
		{
			return NONE;
		}

		const material::mtlx::Element& graphElement = ElementOf(importer, *graph);

		for (const u32 outputChild : graphElement.m_Children)
		{
			const material::mtlx::Element& output = ElementOf(importer, outputChild);

			const bool hasOutputName = !outputName.empty();

			if (output.m_Category != "output" ||
				(hasOutputName && output.m_Name != outputName))
			{
				continue;
			}

			const std::string_view target = material::mtlx::AttributeOr(output, "nodename");
			const u32* found = importer.m_NodeByKey.Find(graphName + "/" + std::string(target));

			outputName = std::string(material::mtlx::AttributeOr(output, "output"));

			return found == nullptr ? NONE : *found;
		}

		return NONE;
	}

	// Whether an input element is connected: to a node, to a nodegraph, or to an <output> of the document (only `output`).
	bool HasConnection(const material::mtlx::Element& input)
	{
		const bool hasNodeName = material::mtlx::FindAttribute(input, "nodename") != nullptr;
		const bool hasNodeGraph = material::mtlx::FindAttribute(input, "nodegraph") != nullptr;
		const bool hasOutput = material::mtlx::FindAttribute(input, "output") != nullptr;

		return hasNodeName || hasNodeGraph || hasOutput;
	}

	// The node behind the top level <output> named `outputName`, or NONE; `outputName` is replaced by that output's own
	// "output" attribute. An output of the document names a node of the top level or a nodegraph.
	u32 ResolveDocumentOutput(const Importer& importer, std::string& outputName)
	{
		const u32* outputElement = importer.m_OutputByName.Find(outputName);

		if (outputElement == nullptr)
		{
			return NONE;
		}

		const material::mtlx::Element& output = ElementOf(importer, *outputElement);
		outputName = std::string(material::mtlx::AttributeOr(output, "output"));

		if (const std::string* graphName = material::mtlx::FindAttribute(output, "nodegraph"))
		{
			return ResolveGraphOutput(importer, *graphName, outputName);
		}

		const u32* found = importer.m_NodeByKey.Find(std::string(material::mtlx::AttributeOr(output, "nodename")));

		return found == nullptr ? NONE : *found;
	}

	// The node a connection of input element `inputElement` (a child of `consumer`'s element) points to, or NONE.
	// `outputName` receives the "output" attribute (separate3). Handles `nodename`, `nodegraph` + `output`, and `output` alone.
	u32 ResolveConnection(const Importer& importer, const Node& consumer, u32 inputElement, std::string& outputName)
	{
		const material::mtlx::Element& input = ElementOf(importer, inputElement);
		outputName = std::string(material::mtlx::AttributeOr(input, "output"));

		if (const std::string* nodeName = material::mtlx::FindAttribute(input, "nodename"))
		{
			const u32* found = importer.m_NodeByKey.Find(consumer.m_Prefix + *nodeName);

			return found == nullptr ? NONE : *found;
		}

		if (const std::string* graphName = material::mtlx::FindAttribute(input, "nodegraph"))
		{
			return ResolveGraphOutput(importer, *graphName, outputName);
		}

		return outputName.empty() ? NONE : ResolveDocumentOutput(importer, outputName);
	}

	// The outputs of ND_separate3_color3, in order. The mapping holds the names of ND_separate3_vector3, which the export writes.
	constexpr std::string_view COLOR_CHANNEL_OUTPUTS[] = { "outr", "outg", "outb" };

	// Output position of a multioutput node by its MaterialX output name: 0 when the name is absent (the first output),
	// NONE when the node has no output of that name.
	u32 OutputIndexByName(const material::mtlx::NodeTypeMapping& mapping, std::string_view name)
	{
		if (name.empty())
		{
			return 0;
		}

		for (u32 index = 0; index < mapping.m_Catalogue->m_OutputCount[mapping.m_NodeType]; ++index)
		{
			const bool isColorChannel = index < std::size(COLOR_CHANNEL_OUTPUTS) && name == COLOR_CHANNEL_OUTPUTS[index];

			const bool isNamedOutput = name == mapping.OutputName(index);

			if (isNamedOutput || isColorChannel)
			{
				return index;
			}
		}

		return NONE;
	}

	// the sRGB transfer function (IEC 61966-2-1)
	f32 DecodeSRGB(f32 encoded)
	{
		return encoded <= 0.04045f ? encoded / 12.92f : std::pow((encoded + 0.055f) / 1.055f, 2.4f);
	}

	// The `colorspace` of an element or of the nearest parent that names one; empty = none does.
	std::string_view ColorSpaceOf(const Importer& importer, const material::mtlx::Element& element)
	{
		const material::mtlx::Element* current = &element;
		std::string_view space = material::mtlx::AttributeOr(*current, "colorspace");
		bool isNamed = !space.empty();

		while (!isNamed && current->m_Parent != material::mtlx::NO_ELEMENT)
		{
			current = &ElementOf(importer, current->m_Parent);
			space = material::mtlx::AttributeOr(*current, "colorspace");
			isNamed = !space.empty();
		}

		return space;
	}

	// Values here are linear Rec.709: sRGB-encoded colours are decoded; a colour in any other space is used as written, with
	// a warning.
	void DecodeColor
	(
		Importer& importer,
		const Node& consumer,
		std::string_view inputName,
		const material::mtlx::Element& input,
		material::Vec4& value
	)
	{
		const std::string_view space = ColorSpaceOf(importer, input);
		const bool isLinear = space.empty() || space == "none" || space == "lin_rec709" || space == "lin_rec709_scene";

		if (isLinear)
		{
			return;
		}

		if (space == "srgb_texture" || space == "srgb_rec709_scene")
		{
			value.x = DecodeSRGB(value.x);
			value.y = DecodeSRGB(value.y);
			value.z = DecodeSRGB(value.z);

			return;
		}

		Warn
		(
			importer,
			Label(importer, consumer) + ": input '" + std::string(inputName) + "' is in color space '" +
				std::string(space) +
				"', which is read as linear Rec.709"
		);
	}

	Source ReadValue(Importer& importer, const Node& consumer, std::string_view inputName, const material::mtlx::Element& input)
	{
		Source source;
		const std::string_view type = material::mtlx::AttributeOr(input, "type");
		const u32 count = ComponentsOfTypeName(type);
		material::Vec4 value;
		const std::string_view valueText = material::mtlx::AttributeOr(input, "value");
		const bool isRead = type == "boolean"
			? material::mtlx::ParseBoolean(valueText, value.x)
			: material::mtlx::ParseValue(valueText, count, value);

		if (count == 0 || !isRead)
		{
			Warn
			(
				importer,
				Label(importer, consumer) + ": input '" + std::string(inputName) + "' has a value of type '" +
					std::string(type) + "' that cannot be read (" + std::string(material::mtlx::AttributeOr(input, "value")) +
					")"
			);

			return source;
		}

		if (type == "color3" || type == "color4")
		{
			DecodeColor(importer, consumer, inputName, input, value);
		}

		source.m_Type = Source::Type::VALUE;
		source.m_Value = value;
		source.m_Count = count;

		return source;
	}

	Source ReadInputFromElement
	(
		Importer& importer,
		const Node& consumer,
		u32 inputElement,
		std::string_view inputName,
		u32 depth
	);

	// A node with one output calls it "out": another name in the file is a mistake there, and the one output is read.
	void WarnOfUnknownOutput
	(
		Importer& importer,
		const Node& consumer,
		std::string_view inputName,
		const Node& target,
		const std::string& outputName
	)
	{
		const bool isNamed = !outputName.empty();

		if (isNamed && outputName != "out")
		{
			Warn
			(
				importer,
				Label(importer, consumer) + ": input '" + std::string(inputName) + "' reads output '" + outputName + "' of " +
					Label(importer, target) + ", which has no such output (its only output is used)"
			);
		}
	}

	// Follows a resolved connection to what feeds the input: a link to a description node, a value (through a convert), or none.
	Source SourceOfNode
	(
		Importer& importer,
		const Node& consumer,
		std::string_view inputName,
		u32 sourceIndex,
		const std::string& outputName,
		u32 depth
	)
	{
		Source source;
		Node& target = importer.m_Nodes[sourceIndex];

		switch (target.m_ImportRole)
		{
			case ImportRole::MATERIAL:
				// A surfacematerial has no output socket in PrismLab's graph, so nothing can be linked from it.
				Warn
				(
					importer,
					Label(importer, consumer) + ": input '" + std::string(inputName) + "' is connected to " +
						Label(importer, target) + ", which has no output (left at its default)"
				);

				return source;
			case ImportRole::MAPPED:
			case ImportRole::SURFACE:
				source.m_Type = Source::Type::LINK;
				source.m_Node = target.m_Description;

				if (MappingOfNode(importer, target).m_Form == material::mtlx::Form::SEPARATE)
				{
					source.m_Output = OutputIndexByName(MappingOfNode(importer, target), outputName);
				}
				else
				{
					source.m_Output = 0;
					WarnOfUnknownOutput(importer, consumer, inputName, target, outputName);
				}

				if (source.m_Output == NONE)
				{
					Warn
					(
						importer,
						Label(importer, consumer) + ": input '" + std::string(inputName) + "' reads output '" + outputName +
							"' of " + Label(importer, target) + ", which has no such output (left at its default)"
					);

					return Source{};
				}

				if (target.m_Description == NONE)
				{
					source = Source{};
					Warn
					(
						importer,
						Label(importer, consumer) + ": input '" + std::string(inputName) + "' is connected to " +
							Label(importer, target) + ", which is not part of the imported material"
					);
				}

				return source;
			case ImportRole::CONVERT:
			{
				const u32 inner = FindInputElement(importer, target.m_Element, "in");

				WarnOfUnknownOutput(importer, consumer, inputName, target, outputName);

				if (inner == NONE || depth > 64)
				{
					return source;
				}

				return ReadInputFromElement(importer, target, inner, "in", depth + 1);
			}
			case ImportRole::ATTRIBUTE_HELPER:
				// the unlinked default of the consumer's input already is this attribute
				return source;
			case ImportRole::FLIP_SOURCE: // only the multiplies by -1 read it, and they do not come here
			case ImportRole::UV_SCALE:
			case ImportRole::UNSUPPORTED:
			default:
				if (!target.m_IsReported || target.m_ImportRole == ImportRole::UV_SCALE)
				{
					Warn
					(
						importer,
						"unsupported node " + Label(importer, target) + " (type " +
							std::string(material::mtlx::AttributeOr(ElementOf(importer, target.m_Element), "type")) +
							"): " + Label(importer, consumer) + " input '" + std::string(inputName) + "' is left at its default"
					);

					target.m_IsReported = true;
				}

				return source;
		}
	}

	Source ReadInputFromElement
	(
		Importer& importer,
		const Node& consumer,
		u32 inputElement,
		std::string_view inputName,
		u32 depth
	)
	{
		const material::mtlx::Element& input = ElementOf(importer, inputElement);

		if (material::mtlx::FindAttribute(input, "interfacename"))
		{
			Warn
			(
				importer,
				Label(importer, consumer) + ": input '" + std::string(inputName) + "' uses interfacename '" +
					std::string(material::mtlx::AttributeOr(input, "interfacename")) +
					"', which is not supported (left at its default)"
			);

			return Source{};
		}

		if (HasConnection(input))
		{
			std::string outputName;
			const u32 sourceIndex = ResolveConnection(importer, consumer, inputElement, outputName);

			if (sourceIndex == NONE)
			{
				Warn
				(
					importer,
					Label(importer, consumer) + ": input '" + std::string(inputName) +
						"' refers to a node that does not exist (left at its default)"
				);

				return Source{};
			}

			return SourceOfNode(importer, consumer, inputName, sourceIndex, outputName, depth);
		}

		if (material::mtlx::FindAttribute(input, "value"))
		{
			return ReadValue(importer, consumer, inputName, input);
		}

		return Source{};
	}

	Source ReadInput(Importer& importer, const Node& consumer, std::string_view inputName)
	{
		const u32 inputElement = FindInputElement(importer, consumer.m_Element, inputName);

		return inputElement == NONE ? Source{} : ReadInputFromElement(importer, consumer, inputElement, inputName, 0);
	}

	Source ValueSource(f32 x, f32 y = 0.0f, f32 z = 0.0f, u32 count = 1)
	{
		Source source;
		source.m_Type = Source::Type::VALUE;
		source.m_Value =
		{
			.x = x,
			.y = y,
			.z = z,
			.w = 0.0f,
		};

		source.m_Count = count;

		return source;
	}

	// A value as it applies to a socket of `type`: a float is broadcast; a different component count is a mismatch.
	bool FitValue(const Source& source, material::SocketType type, material::Vec4& out)
	{
		const u32 wanted = material::mtlx::ComponentCount(type);

		if (source.m_Count == wanted)
		{
			out = source.m_Value;

			return true;
		}

		if (source.m_Count == 1 && wanted > 1)
		{
			out =
			{
				.x = source.m_Value.x,
				.y = source.m_Value.x,
				.z = source.m_Value.x,
				.w = source.m_Value.x,
			};

			return true;
		}

		return false;
	}

	material::SocketType OutputTypeOf(const Importer& importer, u32 descriptionNode, u32 output)
	{
		const u32 nodeType = importer.m_Description.m_Nodes[descriptionNode].m_Type;

		return importer.m_Catalogue.m_Sockets.m_Type[importer.m_Catalogue.m_OutputBegin[nodeType] + output];
	}

	u32 AddDescriptionNode(Importer& importer, u32 nodeType, material::Vec2 position, bool hasPosition)
	{
		importer.m_Description.m_Nodes.push_back({ .m_Type = nodeType, .m_Position = position });
		importer.m_HasPosition.push_back(hasPosition ? 1 : 0);
		importer.m_GraphOfNode.push_back(0);

		return static_cast<u32>(importer.m_Description.m_Nodes.size() - 1);
	}

	void AddLinkDescription(Importer& importer, u32 fromNode, u32 fromOutput, u32 toNode, u32 toInput)
	{
		importer.m_Description.m_Links.push_back
		(
			{
				.m_FromNode = fromNode,
				.m_FromOutput = fromOutput,
				.m_ToNode = toNode,
				.m_ToInput = toInput,
			}
		);
	}

	// Connects or sets input `input` of description node `toNode` from `source`. `consumerLabel` names the place in messages.
	void Apply(Importer& importer, u32 toNode, u32 input, const Source& source, const std::string& consumerLabel)
	{
		const material::NodeCatalog& catalogue = importer.m_Catalogue;
		const u32 nodeType = importer.m_Description.m_Nodes[toNode].m_Type;
		const u32 socket = catalogue.m_InputBegin[nodeType] + input;
		const material::SocketType type = catalogue.m_Sockets.m_Type[socket];

		if (source.m_Type == Source::Type::VALUE)
		{
			material::Vec4 value;

			if (!FitValue(source, type, value))
			{
				Warn
				(
					importer,
					consumerLabel + ": a value with " + std::to_string(source.m_Count) + " components does not fit input '" +
						catalogue.m_Sockets.m_Name[socket] + "' (left at its default)"
				);

				return;
			}

			importer.m_Description.m_Values.push_back
			(
				{
					.m_Node = toNode,
					.m_Input = input,
					.m_Value = value,
				}
			);

			// such an input has no value of its own here: unlinked, it reads the mesh
			if (catalogue.m_Sockets.m_DefaultType[socket] == material::DefaultType::ATTRIBUTE)
			{
				Warn
				(
					importer,
					consumerLabel + ": a constant on input '" + catalogue.m_Sockets.m_Name[socket] +
						"' is not supported, it reads the mesh attribute"
				);
			}

			return;
		}

		if (source.m_Type != Source::Type::LINK)
		{
			return;
		}

		const material::SocketType from = OutputTypeOf(importer, source.m_Node, source.m_Output);
		const bool isBroadcast = from == material::SocketType::FLOAT &&
			(type == material::SocketType::VEC2 || type == material::SocketType::VEC3 || type == material::SocketType::COLOR);

		const bool isVectorColor = (from == material::SocketType::COLOR && type == material::SocketType::VEC3) ||
			(from == material::SocketType::VEC3 && type == material::SocketType::COLOR);

		if (from == type || isBroadcast || isVectorColor)
		{
			AddLinkDescription(importer, source.m_Node, source.m_Output, toNode, input);
		}
		else if ((from == material::SocketType::COLOR || from == material::SocketType::VEC3) &&
			type == material::SocketType::FLOAT &&
			importer.m_SeparateType != material::INVALID_TYPE)
		{
			// PrismLab has no implicit colour -> float conversion: take the first channel through SeparateXyz.
			const u32 separate = AddDescriptionNode(importer, importer.m_SeparateType, {}, false);

			AddLinkDescription(importer, source.m_Node, source.m_Output, separate, 0);
			AddLinkDescription(importer, separate, 0, toNode, input);
			Warn
			(
				importer,
				consumerLabel + ": input '" + catalogue.m_Sockets.m_Name[socket] +
					"' is a float but is fed by a colour or vector: its first channel is used"
			);
		}
		else
		{
			Warn
			(
				importer,
				consumerLabel + ": a " + material::mtlx::TypeName(from) + " cannot feed input '" +
					catalogue.m_Sockets.m_Name[socket] + "' (" + material::mtlx::TypeName(type) + "), left at its default"
			);
		}
	}

	// ---- per-form import ---------------------------------------------------------------------------------------------

	// True when `value` is the grey `grey` in all three components.
	bool IsGrey(const material::Vec4& value, f32 grey)
	{
		const f32 differenceX = std::fabs(value.x - grey);
		const f32 differenceY = std::fabs(value.y - grey);
		const f32 differenceZ = std::fabs(value.z - grey);

		return differenceX < VALUE_TOLERANCE && differenceY < VALUE_TOLERANCE && differenceZ < VALUE_TOLERANCE;
	}

	// True when input `name` of the node has a value or a connection of any sort.
	bool IsInputSet(Importer& importer, const Node& node, std::string_view name)
	{
		const u32 input = FindInputElement(importer, node.m_Element, name);

		if (input == NONE)
		{
			return false;
		}

		const material::mtlx::Element& element = ElementOf(importer, input);

		const bool hasValue = material::mtlx::FindAttribute(element, "value") != nullptr;

		if (hasValue)
		{
			return true;
		}

		if (HasConnection(element))
		{
			return true;
		}

		const bool hasInterfaceName = material::mtlx::FindAttribute(element, "interfacename") != nullptr;

		return hasInterfaceName;
	}

	// The defaults of MaterialX's node definitions (stdlib_defs.mtlx) that are not 0, for the nodes read input by input.
	struct NodeDefinitionDefault
	{
		std::string_view m_Category;
		std::string_view m_Input;
		f32 m_Value;
	};

	constexpr NodeDefinitionDefault NODE_DEFINITION_DEFAULTS[] =
	{
		{
			.m_Category = "multiply",
			.m_Input = "in2",
			.m_Value = 1.0f,
		},
		{
			.m_Category = "divide",
			.m_Input = "in2",
			.m_Value = 1.0f,
		},
		{
			.m_Category = "power",
			.m_Input = "in2",
			.m_Value = 1.0f,
		},
		{
			.m_Category = "smoothstep",
			.m_Input = "high",
			.m_Value = 1.0f,
		},
		{
			.m_Category = "remap",
			.m_Input = "inhigh",
			.m_Value = 1.0f,
		},
		{
			.m_Category = "remap",
			.m_Input = "outhigh",
			.m_Value = 1.0f,
		},
	};

	f32 NodeDefinitionDefaultOf(std::string_view category, std::string_view input)
	{
		for (const NodeDefinitionDefault& entry : NODE_DEFINITION_DEFAULTS)
		{
			if (entry.m_Category == category && entry.m_Input == input)
			{
				return entry.m_Value;
			}
		}

		return 0.0f;
	}

	// Input `input` of a node whose file does not set it: MaterialX's default.
	void ApplyNodeDefinitionDefault(Importer& importer, const Node& node, u32 input, std::string_view name)
	{
		const material::SocketTable& sockets = importer.m_Catalogue.m_Sockets;
		const u32 socket = importer.m_Catalogue.m_InputBegin[node.m_Type] + input;

		if (sockets.m_DefaultType[socket] != material::DefaultType::VALUE)
		{
			return;
		}

		const f32 value = NodeDefinitionDefaultOf(node.m_Category, name);
		const u32 count = material::mtlx::ComponentCount(sockets.m_Type[socket]);
		const f32 otherValue = count > 1 ? value : 0.0f; // a float keeps y and z at 0, as a value read from the file does
		Apply(importer, node.m_Description, input, ValueSource(value, otherValue, otherValue, count), Label(importer, node));
	}

	void ImportDirect(Importer& importer, const Node& node)
	{
		const material::mtlx::NodeTypeMapping mapping = MappingOfNode(importer, node);
		const u32 inputCount = importer.m_Catalogue.m_InputCount[node.m_Type];
		std::string missing;

		for (u32 input = 0; input < inputCount; ++input)
		{
			const std::string_view name = mapping.InputName(input);

			if (!IsInputSet(importer, node, name))
			{
				missing += (missing.empty() ? "" : ", ") + std::string(name);
				ApplyNodeDefinitionDefault(importer, node, input, name);

				continue;
			}

			Apply(importer, node.m_Description, input, ReadInput(importer, node, name), Label(importer, node));
		}

		if (!missing.empty())
		{
			importer.m_Report.Add
			(
				material::Severity::INFO,
				Label(importer, node) + ": no value for " + missing + " in the file, MaterialX's default is used"
			);
		}
	}

	// A checkerboard without a texcoord reads UV set 0 in MaterialX (defaultgeomprop UV0). PrismLab's CheckerTexture has
	// the constant (0, 0) as its default, so a TextureCoordinate node is added and linked.
	void LinkDefaultTexcoord(Importer& importer, u32 toNode, u32 input, const std::string& label)
	{
		const u32 texcoordType = material::mtlx::FindNodeTypeByForm(importer.m_Catalogue, material::mtlx::Form::TEXCOORD);

		if (texcoordType == material::INVALID_TYPE)
		{
			Warn(importer, label +
				": no texcoord, and the catalogue has no texture coordinate node to read UV set 0");

			return;
		}

		const u32 texcoord = AddDescriptionNode(importer, texcoordType, {}, false);
		AddLinkDescription(importer, texcoord, 0, toNode, input);
		importer.m_Report.Add
		(
			material::Severity::INFO,
			label +
				": no texcoord in the file, a TextureCoordinate node was added (MaterialX reads UV set 0)"
		);
	}

	void ImportChecker(Importer& importer, const Node& node)
	{
		const material::mtlx::NodeTypeMapping mapping = MappingOfNode(importer, node);
		const std::string label = Label(importer, node);

		if (IsInputSet(importer, node, mapping.InputName(0)))
		{
			Apply(importer, node.m_Description, 0, ReadInput(importer, node, mapping.InputName(0)), label);
		}
		else
		{
			LinkDefaultTexcoord(importer, node.m_Description, 0, label);
		}

		const Source tiling = ReadInput(importer, node, mapping.InputName(1));

		if (tiling.m_Type == Source::Type::VALUE && tiling.m_Count == 2)
		{
			if (std::fabs(tiling.m_Value.x - tiling.m_Value.y) > VALUE_TOLERANCE)
			{
				Warn(importer, label +
					": uvtiling has different u and v tiling, PrismLab's checker has one scale (u used)");
			}

			Apply(importer, node.m_Description, 1, ValueSource(tiling.m_Value.x), label);
		}
		else
		{
			Apply(importer, node.m_Description, 1, tiling, label);
		}

		// Absent colours are MaterialX's own defaults (white and black), which are not PrismLab's either.
		const Source first = ReadInput(importer, node, "color1");
		const Source second = ReadInput(importer, node, "color2");
		const bool isFirstLight = IsGrey(first.m_Value, material::mtlx::CHECKER_LIGHT);
		const bool isSecondDark = IsGrey(second.m_Value, material::mtlx::CHECKER_DARK);
		const bool isFixedColors =
			first.m_Type == Source::Type::VALUE && second.m_Type == Source::Type::VALUE && isFirstLight && isSecondDark;

		if (!isFixedColors)
		{
			Warn
			(
				importer,
				label +
					": color1 and color2 (1 and 0 when absent) are not PrismLab's fixed 0.8 / 0.2 grey: "
					"the checker colours are ignored"
			);
		}

		const Source offset = ReadInput(importer, node, "uvoffset");
		const f32 offsetSize = std::fabs(offset.m_Value.x) + std::fabs(offset.m_Value.y);

		if (offset.m_Type != Source::Type::NONE &&
			!(offset.m_Type == Source::Type::VALUE && offsetSize < VALUE_TOLERANCE))
		{
			Warn(importer, label + ": uvoffset is not supported and is ignored");
		}
	}

	// True when `file` is "prismlab-slot-<n>...": `slot` receives n (every digit counts; a value past the last slot stays
	// past it).
	bool ParseNamedSlot(std::string_view file, u32& slot)
	{
		const std::string_view prefix = material::mtlx::TEXTURE_FILE_PREFIX;

		const size_t prefixLength = prefix.size();
		const size_t fileLength = file.size();
		const bool hasPrefix = file.substr(0, prefixLength) == prefix;

		if (!hasPrefix || fileLength <= prefixLength)
		{
			return false;
		}

		const char firstDigit = file[prefixLength];

		if (firstDigit < '0' || firstDigit > '9')
		{
			return false;
		}

		slot = 0;

		for (size_t at = prefix.size(); at < file.size() && file[at] >= '0' && file[at] <= '9' && slot < TEXTURE_SLOT_LIMIT;
			 ++at)
		{
			slot = slot * 10 + static_cast<u32>(file[at] - '0');
		}

		return true;
	}

	// The text of an image node's `file` input ("" when it has none).
	std::string_view FileOfImage(Importer& importer, const Node& node)
	{
		const u32 element = FindInputElement(importer, node.m_Element, "file");

		return element == NONE
			? std::string_view()
			: material::mtlx::AttributeOr(ElementOf(importer, element), "value");
	}

	// What stands before the file name of an image node: the `fileprefix` of its `file` input, or of the nearest element around
	// it that has one, also when that is empty (Element::getActiveFilePrefix of MaterialX).
	std::string_view FilePrefixOf(Importer& importer, const Node& node)
	{
		const u32 fileInput = FindInputElement(importer, node.m_Element, "file");

		for (u32 current = fileInput; current != material::mtlx::NO_ELEMENT; current = ElementOf(importer, current).m_Parent)
		{
			const std::string* prefix = material::mtlx::FindAttribute(ElementOf(importer, current), "fileprefix");

			if (prefix != nullptr)
			{
				return *prefix;
			}
		}

		return {};
	}

	// Marks the slots that "prismlab-slot-<n>" files of the imported images name, before any foreign file name gets a
	// slot, so that a foreign name never takes one of them whatever the order of the images in the file.
	void ReserveNamedTextureSlots(Importer& importer)
	{
		for (const Node& node : importer.m_Nodes)
		{
			if (node.m_Description == NONE || node.m_ImportRole != ImportRole::MAPPED)
			{
				continue;
			}

			const material::mtlx::Form form = MappingOfNode(importer, node).m_Form;

			if (form != material::mtlx::Form::IMAGE)
			{
				continue;
			}

			u32 slot = 0;

			if (ParseNamedSlot(FileOfImage(importer, node), slot))
			{
				importer.m_IsSlotTaken[std::min(slot, TEXTURE_SLOT_LIMIT - 1)] = 1;
			}
		}
	}

	u32 TextureSlotOf(Importer& importer, const Node& node, std::string_view file)
	{
		u32 namedSlot = 0;

		if (ParseNamedSlot(file, namedSlot))
		{
			// A slot past the last one is reported, and the last one is used.
			if (namedSlot >= TEXTURE_SLOT_LIMIT)
			{
				Warn
				(
					importer,
					Label(importer, node) + ": file '" + std::string(file) + "' names a texture slot past the last one (" +
						std::to_string(TEXTURE_SLOT_LIMIT - 1) + "): slot " + std::to_string(TEXTURE_SLOT_LIMIT - 1) +
						" is used"
				);
			}

			return std::min(namedSlot, TEXTURE_SLOT_LIMIT - 1);
		}

		if (file.empty())
		{
			// No image to bind: the node needs a slot, but must not take one away from a file that has a name.
			Warn(importer, Label(importer, node) + ": no file name, it reads texture slot 0");

			return 0;
		}

		const std::string key = std::string(FilePrefixOf(importer, node)) + std::string(file);

		if (const u32* found = importer.m_TextureSlots.Find(key))
		{
			return *found;
		}

		u32 slot = 0;

		while (slot < TEXTURE_SLOT_LIMIT && importer.m_IsSlotTaken[slot])
		{
			++slot;
		}

		if (slot == TEXTURE_SLOT_LIMIT)
		{
			slot = TEXTURE_SLOT_LIMIT - 1;
			Warn
			(
				importer,
				Label(importer, node) + ": file '" + key + "' finds no free texture slot (PrismLab has " +
					std::to_string(TEXTURE_SLOT_LIMIT) + "): it shares slot " + std::to_string(slot)
			);
		}
		else
		{
			importer.m_IsSlotTaken[slot] = 1;
			Warn
			(
				importer,
				Label(importer, node) + ": file '" + key + "' is not loaded: the node reads texture slot " +
					std::to_string(slot) + ", which is white in the material preview and holds image " +
					std::to_string(slot) +
					" of the loaded model in the Model Viewer"
			);
		}

		importer.m_TextureSlots.FindOrInsert(key) = slot;

		return slot;
	}

	void ImportImage(Importer& importer, const Node& node)
	{
		const std::string label = Label(importer, node);
		const u32 slot = TextureSlotOf(importer, node, FileOfImage(importer, node));
		Apply(importer, node.m_Description, 2, ValueSource(static_cast<f32>(slot)), label);
		const u32 texcoord = FindInputElement(importer, node.m_Element, MappingOfNode(importer, node).InputName(0));

		if (texcoord != NONE)
		{
			std::string outputName;
			const u32 sourceIndex = ResolveConnection(importer, node, texcoord, outputName);

			if (sourceIndex != NONE && importer.m_Nodes[sourceIndex].m_ImportRole == ImportRole::UV_SCALE)
			{
				const Node& scale = importer.m_Nodes[sourceIndex];
				WarnOfUnknownOutput(importer, node, MappingOfNode(importer, node).InputName(0), scale, outputName);
				Apply(importer, node.m_Description, 0, ReadInput(importer, scale, "in1"), label);

				Apply(importer, node.m_Description, 1, ReadInput(importer, scale, "in2"), label);
			}
			else
			{
				Apply
				(
					importer,
					node.m_Description,
					0,
					ReadInputFromElement(importer, node, texcoord, MappingOfNode(importer, node).InputName(0), 0),
					label
				);
			}
		}

		for (const char* mode : { "uaddressmode", "vaddressmode" })
		{
			const u32 element = FindInputElement(importer, node.m_Element, mode);
			const std::string_view value =
				element == NONE
					? std::string_view()
					: material::mtlx::AttributeOr(ElementOf(importer, element), "value");

			const bool hasValue = !value.empty();

			if (hasValue && value != "periodic")
			{
				Warn
				(
					importer,
					label + ": " + mode + " '" + std::string(value) + "' is not supported, PrismLab's textures repeat"
				);
			}
		}

		const u32 filter = FindInputElement(importer, node.m_Element, "filtertype");
		const std::string_view filterValue =
			filter == NONE
				? std::string_view()
				: material::mtlx::AttributeOr(ElementOf(importer, filter), "value");

		const bool hasFilterValue = !filterValue.empty();

		if (hasFilterValue && filterValue != "linear")
		{
			Warn
			(
				importer,
				label + ": filtertype '" + std::string(filterValue) + "' is not supported, PrismLab's textures are bilinear"
			);
		}
	}

	// color * weight as a Source: folded when both are values or the weight is 0 or 1, else a MultiplyColor node.
	Source Weighted(Importer& importer, const Source& color, const Source& weight, const std::string& label)
	{
		const f32 weightDistanceFromOne = std::fabs(weight.m_Value.x - 1.0f);
		const f32 weightMagnitude = std::fabs(weight.m_Value.x);

		if (weight.m_Type == Source::Type::VALUE && weightDistanceFromOne < VALUE_TOLERANCE)
		{
			return color;
		}

		if (weight.m_Type == Source::Type::VALUE && weightMagnitude < VALUE_TOLERANCE)
		{
			return ValueSource(0.0f, 0.0f, 0.0f, 3);
		}

		if (color.m_Type == Source::Type::VALUE && weight.m_Type == Source::Type::VALUE)
		{
			material::Vec4 base;

			if (!FitValue(color, material::SocketType::COLOR, base))
			{
				return color; // not a colour: Apply says so and leaves the input at its default
			}

			const f32 factor = weight.m_Value.x;

			return ValueSource(base.x * factor, base.y * factor, base.z * factor, 3);
		}

		if (importer.m_MultiplyColorType == material::INVALID_TYPE)
		{
			Warn(importer, label + ": weight input ignored (the catalogue has no MultiplyColor node)");

			return color;
		}

		const u32 multiply = AddDescriptionNode(importer, importer.m_MultiplyColorType, {}, false);

		Apply(importer, multiply, 0, color, label);
		Apply(importer, multiply, 1, weight, label);
		Source result;
		result.m_Type = Source::Type::LINK;
		result.m_Node = multiply;

		return result;
	}

	// An opacity read as a colour (standard_surface): equal channels become the float, unequal ones their mean with a warning.
	Source OpacityFromColor(Importer& importer, const Source& colorSource, const std::string& label)
	{
		if (colorSource.m_Type != Source::Type::VALUE || colorSource.m_Count != 3)
		{
			return colorSource;
		}

		const material::Vec4& v = colorSource.m_Value;

		const f32 differenceXY = std::fabs(v.x - v.y);
		const f32 differenceXZ = std::fabs(v.x - v.z);

		if (differenceXY > VALUE_TOLERANCE || differenceXZ > VALUE_TOLERANCE)
		{
			Warn(importer, label + ": coloured opacity has different channels, their mean is used");
		}

		return ValueSource((v.x + v.y + v.z) / 3.0f);
	}

	Source OrDefault(const Source& source, const Source& fallback)
	{
		return source.m_Type == Source::Type::NONE ? fallback : source;
	}

	// The opacity gltf_pbr makes of `alpha`, following its node graph: OPAQUE ignores it, MASK compares it with the
	// cutoff, BLEND takes it as it is. PrismLab has no cutoff, so a mask that cannot be decided here keeps alpha.
	Source GLTFOpacity
	(
		Importer& importer,
		const Source& alpha,
		const Source& mode,
		const Source& cutoff,
		const std::string& label
	)
	{
		const bool isModeKnown = mode.m_Type == Source::Type::VALUE;
		const f32 opaqueDistance = std::fabs(mode.m_Value.x - GLTF_ALPHA_OPAQUE);
		const f32 maskDistance = std::fabs(mode.m_Value.x - GLTF_ALPHA_MASK);

		if (isModeKnown && opaqueDistance < VALUE_TOLERANCE)
		{
			const f32 alphaDistanceFromOne = std::fabs(alpha.m_Value.x - 1.0f);
			const bool isOne = alpha.m_Type == Source::Type::VALUE && alphaDistanceFromOne < VALUE_TOLERANCE;

			if (!isOne)
			{
				importer.m_Report.Add
				(
					material::Severity::INFO,
					label + ": alpha is ignored, alpha_mode is OPAQUE (the default of gltf_pbr)"
				);
			}

			return ValueSource(1.0f);
		}

		if (isModeKnown && maskDistance < VALUE_TOLERANCE)
		{
			if (alpha.m_Type == Source::Type::VALUE && cutoff.m_Type == Source::Type::VALUE)
			{
				return ValueSource(alpha.m_Value.x >= cutoff.m_Value.x ? 1.0f : 0.0f);
			}

			Warn(importer, label +
				": alpha_mode MASK has no equivalent for a linked alpha, alpha is the opacity");
		}
		else if (!isModeKnown)
		{
			Warn(importer, label + ": alpha_mode is not a constant, alpha is the opacity");
		}

		return alpha;
	}

	// Our inputs: base_color, base_metalness, specular_roughness, specular_ior, emission_color, geometry_normal, geometry_opacity.
	struct Plan
	{
		const char* m_Color;
		material::Vec4 m_ColorDefault;
		const char* m_ColorWeight; // multiplies the colour (nullptr = none)
		f32 m_ColorWeightDefault;
		const char* m_Metalness;
		f32 m_MetalnessDefault;
		const char* m_Roughness;
		f32 m_RoughnessDefault;
		const char* m_Ior;
		f32 m_IorDefault;
		const char* m_Emission;
		material::Vec4 m_EmissionDefault;
		const char* m_EmissionWeight;
		f32 m_EmissionWeightDefault;
		const char* m_Normal;
		const char* m_Opacity;
		bool m_IsOpacityColor;
	};

	// Our surface inputs for the node's variant, by the names that variant uses.
	Plan SurfacePlanTable(SurfaceVariant variant)
	{
		static const Plan PLANS[] =
		{
			{
				.m_Color = "base_color",
				.m_ColorDefault =
				{
					.x = 0.8f,
					.y = 0.8f,
					.z = 0.8f,
					.w = 0,
				},
				.m_ColorWeight = "base_weight",
				.m_ColorWeightDefault = 1.0f,
				.m_Metalness = "base_metalness",
				.m_MetalnessDefault = 0.0f,
				.m_Roughness = "specular_roughness",
				.m_RoughnessDefault = 0.3f,
				.m_Ior = "specular_ior",
				.m_IorDefault = 1.5f,
				.m_Emission = "emission_color",
				.m_EmissionDefault =
				{
					.x = 1,
					.y = 1,
					.z = 1,
					.w = 0,
				},
				.m_EmissionWeight = "emission_luminance",
				.m_EmissionWeightDefault = 0.0f,
				.m_Normal = "geometry_normal",
				.m_Opacity = "geometry_opacity",
				.m_IsOpacityColor = false,
			},
			{
				.m_Color = "base_color",
				.m_ColorDefault =
				{
					.x = 0.8f,
					.y = 0.8f,
					.z = 0.8f,
					.w = 0,
				},
				.m_ColorWeight = "base",
				.m_ColorWeightDefault = 1.0f,
				.m_Metalness = "metalness",
				.m_MetalnessDefault = 0.0f,
				.m_Roughness = "specular_roughness",
				.m_RoughnessDefault = 0.2f,
				.m_Ior = "specular_IOR",
				.m_IorDefault = 1.5f,
				.m_Emission = "emission_color",
				.m_EmissionDefault =
				{
					.x = 1,
					.y = 1,
					.z = 1,
					.w = 0,
				},
				.m_EmissionWeight = "emission",
				.m_EmissionWeightDefault = 0.0f,
				.m_Normal = "normal",
				.m_Opacity = "opacity",
				.m_IsOpacityColor = true,
			},
			{
				.m_Color = "base_color",
				.m_ColorDefault =
				{
					.x = 1,
					.y = 1,
					.z = 1,
					.w = 0,
				},
				.m_ColorWeight = nullptr,
				.m_ColorWeightDefault = 1.0f,
				.m_Metalness = "metallic",
				.m_MetalnessDefault = 1.0f,
				.m_Roughness = "roughness",
				.m_RoughnessDefault = 1.0f,
				.m_Ior = "ior",
				.m_IorDefault = 1.5f,
				.m_Emission = "emissive",
				.m_EmissionDefault =
				{
					.x = 0,
					.y = 0,
					.z = 0,
					.w = 0,
				},
				.m_EmissionWeight = "emissive_strength",
				.m_EmissionWeightDefault = 1.0f,
				.m_Normal = "normal",
				.m_Opacity = "alpha",
				.m_IsOpacityColor = false,
			},
		};

		return PLANS[static_cast<u32>(variant)];
	}

	// This version of standard_surface has its own defaults of base and base_color (libraries/bxdf/standard_surface.mtlx); a node
	// without a version is the later one, which SurfacePlanTable holds.
	constexpr std::string_view STANDARD_SURFACE_FIRST_VERSION = "1.0.0";

	Plan SurfacePlanOf(Importer& importer, const Node& node)
	{
		Plan plan = SurfacePlanTable(node.m_Variant);

		if (node.m_Variant == SurfaceVariant::OPEN_PBR)
		{
			// The surface kind's own input names come from the catalogue (`mtlx_inputs`), not from this table.
			const material::mtlx::NodeTypeMapping mapping = MappingOfNode(importer, node);
			plan.m_Color = mapping.InputName(0);
			plan.m_Metalness = mapping.InputName(1);
			plan.m_Roughness = mapping.InputName(2);
			plan.m_Ior = mapping.InputName(3);
			plan.m_Emission = mapping.InputName(4);
			plan.m_Normal = mapping.InputName(5);
			plan.m_Opacity = mapping.InputName(6);
		}

		const bool isStandard = node.m_Variant == SurfaceVariant::STANDARD;
		const std::string_view version = material::mtlx::AttributeOr(ElementOf(importer, node.m_Element), "version");

		if (isStandard && version == STANDARD_SURFACE_FIRST_VERSION)
		{
			plan.m_ColorDefault =
			{
				.x = 1.0f,
				.y = 1.0f,
				.z = 1.0f,
				.w = 0,
			};

			plan.m_ColorWeightDefault = 0.8f;
		}

		return plan;
	}

	// Reads input `name` of `node` and records it as used; the inputs left over are reported by WarnUnusedSurfaceInputs.
	Source ReadTracked
	(
		Importer& importer,
		const Node& node,
		std::vector<std::string>& used,
		const char* name,
		const Source& fallback
	)
	{
		used.push_back(name);

		return OrDefault(ReadInput(importer, node, name), fallback);
	}

	Source ColorDefaultSource(const material::Vec4& value)
	{
		return ValueSource(value.x, value.y, value.z, 3);
	}

	void ApplySurfaceOpacity
	(
		Importer& importer,
		const Node& node,
		const Plan& plan,
		const std::string& label,
		std::vector<std::string>& used
	)
	{
		Source defaultOpacity = ValueSource(1.0f);

		if (plan.m_IsOpacityColor)
		{
			defaultOpacity = ColorDefaultSource
			(
				{
					.x = 1,
					.y = 1,
					.z = 1,
					.w = 0,
				}
			);
		}

		Source opacity = ReadTracked(importer, node, used, plan.m_Opacity, defaultOpacity);

		if (node.m_Variant == SurfaceVariant::GLTF)
		{
			const Source mode = ReadTracked(importer, node, used, "alpha_mode", ValueSource(GLTF_ALPHA_OPAQUE));

			const Source cutoff = ReadTracked(importer, node, used, "alpha_cutoff", ValueSource(GLTF_ALPHA_CUTOFF));

			opacity = GLTFOpacity(importer, opacity, mode, cutoff, label);
		}

		Apply
		(
			importer,
			node.m_Description,
			6,
			plan.m_IsOpacityColor ? OpacityFromColor(importer, opacity, label) : opacity,
			label
		);
	}

	// Inputs of the shader that PrismLab's subset does not have: reported unless they are switched off.
	void WarnUnusedSurfaceInputs
	(
		Importer& importer,
		const Node& node,
		const std::string& label,
		const std::vector<std::string>& used
	)
	{
		for (const u32 child : ElementOf(importer, node.m_Element).m_Children)
		{
			const material::mtlx::Element& input = ElementOf(importer, child);
			const std::string& name = input.m_Name;

			if (input.m_Category != "input")
			{
				continue;
			}

			const bool isUsed = std::find(used.begin(), used.end(), name) != used.end();

			if (isUsed)
			{
				continue;
			}

			const std::string_view value = material::mtlx::AttributeOr(input, "value");
			const bool isConnected = HasConnection(input);
			const size_t nameLength = name.size();
			bool hasWeightSuffix = false;

			if (nameLength > 7)
			{
				hasWeightSuffix = name.compare(nameLength - 7, 7, "_weight") == 0;
			}

			// The value at which ignoring this weight changes nothing: 0 for a layer PrismLab does not have, 1 for
			// specular_weight, because PrismLab's surface always has the full specular reflection.
			const bool isSpecular = name == "specular_weight";
			const bool isNeutral = isSpecular ? value == "1" || value == "1.0" : value == "0" || value == "0.0";
			const bool isOff = !isConnected && hasWeightSuffix && isNeutral;
			const bool hasValue = !value.empty();

			if (!isOff && (isConnected || hasValue))
			{
				Warn(importer, label + ": input '" + name + "' is not part of PrismLab's OpenPBR subset and is ignored");
			}
		}
	}

	void ImportSurface(Importer& importer, const Node& node)
	{
		const std::string label = Label(importer, node);
		const u32 target = node.m_Description;
		const Plan plan = SurfacePlanOf(importer, node);

		std::vector<std::string> used;
		auto read = [&](const char* name, const Source& fallback)
		{
			return ReadTracked(importer, node, used, name, fallback);
		};

		Source baseColor = read(plan.m_Color, ColorDefaultSource(plan.m_ColorDefault));

		if (plan.m_ColorWeight)
		{
			baseColor = Weighted(importer, baseColor, read(plan.m_ColorWeight, ValueSource(plan.m_ColorWeightDefault)), label);
		}

		Apply(importer, target, 0, baseColor, label);
		Apply(importer, target, 1, read(plan.m_Metalness, ValueSource(plan.m_MetalnessDefault)), label);

		Apply(importer, target, 2, read(plan.m_Roughness, ValueSource(plan.m_RoughnessDefault)), label);

		Apply(importer, target, 3, read(plan.m_Ior, ValueSource(plan.m_IorDefault)), label);
		const Source emission = read(plan.m_Emission, ColorDefaultSource(plan.m_EmissionDefault));
		Apply
		(
			importer,
			target,
			4,
			Weighted(importer, emission, read(plan.m_EmissionWeight, ValueSource(plan.m_EmissionWeightDefault)), label),
			label
		);

		Apply(importer, target, 5, read(plan.m_Normal, Source{}), label);

		ApplySurfaceOpacity(importer, node, plan, label, used);
		WarnUnusedSurfaceInputs(importer, node, label, used);
	}

	// PrismLab's geometric vectors are in world space. A `normal` without a `space` input is in object space in MaterialX
	// (stdlib_defs.mtlx), a `viewdirection` in world space.
	void WarnUnsupportedSpace(Importer& importer, const Node& node)
	{
		const u32 space = FindInputElement(importer, node.m_Element, "space");
		const std::string_view value =
			space == NONE
				? std::string_view()
				: material::mtlx::AttributeOr(ElementOf(importer, space), "value");

		const bool isValueEmpty = value.empty();

		if (isValueEmpty && node.m_Category == "normal")
		{
			Warn
			(
				importer,
				Label(importer, node) +
					": no space input, MaterialX's default 'object' is not supported, the world space vector is used"
			);
		}
		else if (!isValueEmpty && value != "world")
		{
			Warn
			(
				importer,
				Label(importer, node) + ": space '" + std::string(value) + "' is not supported, the world space vector is used"
			);
		}
	}

	void WarnTexcoordIndex(Importer& importer, const Node& node, const std::string& label)
	{
		const u32 index = FindInputElement(importer, node.m_Element, "index");

		if (index == NONE)
		{
			return;
		}

		const std::string_view indexValue = material::mtlx::AttributeOr(ElementOf(importer, index), "value");

		if (indexValue != "0")
		{
			Warn(importer, label + ": only UV set 0 is available, index " + std::string(indexValue) + " reads set 0");
		}
	}

	void ImportClamp
	(
		Importer& importer,
		const Node& node,
		const material::mtlx::NodeTypeMapping& mapping,
		const std::string& label
	)
	{
		Apply(importer, node.m_Description, 0, ReadInput(importer, node, mapping.InputName(0)), label);

		// an input the file leaves out has MaterialX's default: low 0, high 1
		const Source low = ReadInput(importer, node, "low");
		const Source high = ReadInput(importer, node, "high");
		const f32 lowMagnitude = std::fabs(low.m_Value.x);
		const f32 highDistanceFromOne = std::fabs(high.m_Value.x - 1.0f);
		const bool isLowZero =
			low.m_Type == Source::Type::NONE || (low.m_Type == Source::Type::VALUE && lowMagnitude < VALUE_TOLERANCE);

		const bool isHighOne =
			high.m_Type == Source::Type::NONE ||
			(high.m_Type == Source::Type::VALUE && highDistanceFromOne < VALUE_TOLERANCE);

		if (!isLowZero || !isHighOne)
		{
			Warn(importer, label +
				": PrismLab's Clamp only clamps to [0, 1], the low and high inputs are ignored");
		}
	}

	void ImportNodeLinks(Importer& importer, const Node& node)
	{
		const material::mtlx::NodeTypeMapping mapping = MappingOfNode(importer, node);
		const std::string label = Label(importer, node);

		if (node.m_ImportRole == ImportRole::SURFACE)
		{
			ImportSurface(importer, node);

			return;
		}

		if (node.m_ImportRole == ImportRole::MATERIAL)
		{
			Apply(importer, node.m_Description, 0, ReadInput(importer, node, mapping.InputName(0)), label);

			return;
		}

		const material::mtlx::Form form = mapping.m_Form;

		switch (form)
		{
			case material::mtlx::Form::TEXCOORD: WarnTexcoordIndex(importer, node, label); break;
			case material::mtlx::Form::GEOMETRY: WarnUnsupportedSpace(importer, node); break;
			case material::mtlx::Form::CONSTANT:
			case material::mtlx::Form::DIRECT:
			case material::mtlx::Form::SEPARATE: ImportDirect(importer, node); break;
			case material::mtlx::Form::CLAMP: ImportClamp(importer, node, mapping, label); break;
			case material::mtlx::Form::IMAGE: ImportImage(importer, node); break;
			case material::mtlx::Form::CHECKER: ImportChecker(importer, node); break;
			case material::mtlx::Form::FRESNEL:
				Apply(importer, node.m_Description, 0, ReadInput(importer, node, mapping.InputName(0)), label);

				Apply(importer, node.m_Description, 1, ReadInput(importer, node, mapping.InputName(1)), label);

				Apply(importer, node.m_Description, 2, ReadInput(importer, node, mapping.InputName(2)), label);

				break;
			case material::mtlx::Form::SURFACE:
			case material::mtlx::Form::OUTPUT:
			case material::mtlx::Form::NONE:
			default: break;
		}
	}

	// ---- selection and layout ----------------------------------------------------------------------------------------

	// Queues the nodes that the input connections of `node` point to.
	void PushConnectedSources(Importer& importer, const Node& node, std::vector<u32>& stack)
	{
		for (const u32 child : ElementOf(importer, node.m_Element).m_Children)
		{
			if (ElementOf(importer, child).m_Category != "input")
			{
				continue;
			}

			std::string outputName;
			const u32 source = ResolveConnection(importer, node, child, outputName);

			if (source != NONE)
			{
				stack.push_back(source);
			}
		}
	}

	// Marks the nodes reachable from `start` (through any connection) as included.
	void IncludeReachable(Importer& importer, u32 start)
	{
		std::vector<u32> stack{ start };

		while (!stack.empty())
		{
			const u32 index = stack.back();
			stack.pop_back();

			if (importer.m_Nodes[index].m_IsIncluded)
			{
				continue;
			}

			importer.m_Nodes[index].m_IsIncluded = true;
			const Node& node = importer.m_Nodes[index];
			PushConnectedSources(importer, node, stack);
		}
	}

	// Gives the targets of the links leaving `from` their depth and queues those whose last incoming link was this one.
	void ReleaseOutgoingLinks
	(
		u32 from,
		u32 count,
		const std::vector<u32>& firstOut,
		const std::vector<u32>& outTargets,
		std::vector<u32>& depth,
		std::vector<u32>& inDegree,
		std::vector<u32>& ready
	)
	{
		for (u32 edge = firstOut[from]; edge < firstOut[from + 1]; ++edge)
		{
			const u32 to = outTargets[edge];
			depth[to] = std::max(depth[to], std::min(depth[from] + 1, count));

			if (--inDegree[to] == 0)
			{
				ready.push_back(to);
			}
		}
	}

	// A node's card with the height the editor gives it (ui::NodeCardHeight).
	struct PlacedCard
	{
		material::Vec2 m_Position{};
		f32 m_Height = 0.0f;
	};

	// The rows of an input nothing is linked to: a vector with a value has one for each of its numbers.
	u32 CountUnlinkedRows(const material::SocketTable& sockets, u32 socket)
	{
		if (sockets.m_DefaultType[socket] != material::DefaultType::VALUE)
		{
			return 1;
		}

		switch (sockets.m_Type[socket])
		{
			case material::SocketType::VEC2: return 2;
			case material::SocketType::VEC3: return 3;
			default: return 1;
		}
	}

	// The height of each node's card. A linked input has one row, whatever its type.
	std::vector<f32> ComputeCardHeights(const Importer& importer)
	{
		const material::NodeCatalog& catalogue = importer.m_Catalogue;
		std::vector<f32> heights;
		heights.reserve(importer.m_Description.m_Nodes.size());

		for (const material::DescriptionNode& node : importer.m_Description.m_Nodes)
		{
			const u32 firstInput = catalogue.m_InputBegin[node.m_Type];
			u32 rowCount = catalogue.m_OutputCount[node.m_Type];

			for (u32 input = 0; input < catalogue.m_InputCount[node.m_Type]; ++input)
			{
				rowCount += CountUnlinkedRows(catalogue.m_Sockets, firstInput + input);
			}

			const f32 previewHeight = catalogue.m_Category[node.m_Type] == "Output" ? 0.0f : LAYOUT_PREVIEW_HEIGHT;
			heights.push_back(LAYOUT_HEADER_HEIGHT + static_cast<f32>(rowCount) * LAYOUT_SOCKET_HEIGHT + previewHeight);
		}

		for (const material::DescriptionLink& link : importer.m_Description.m_Links)
		{
			const u32 type = importer.m_Description.m_Nodes[link.m_ToNode].m_Type;
			const u32 rowCount = CountUnlinkedRows(catalogue.m_Sockets, catalogue.m_InputBegin[type] + link.m_ToInput);
			heights[link.m_ToNode] -= static_cast<f32>(rowCount - 1) * LAYOUT_SOCKET_HEIGHT;
		}

		return heights;
	}

	// True when one of `cards` lies on one of `others`. `pairsLeft` bounds the work of one import; with none left the answer is
	// yes.
	bool IsAnyCardOnOthers(const std::vector<PlacedCard>& cards, const std::vector<PlacedCard>& others, u64& pairsLeft)
	{
		const u64 pairCount = static_cast<u64>(cards.size()) * others.size();

		if (pairCount > pairsLeft)
		{
			pairsLeft = 0; // this graph and the ones after it move without a comparison

			return true;
		}

		pairsLeft -= pairCount;

		for (const PlacedCard& card : cards)
		{
			const auto isCovered = [&card](const PlacedCard& other)
			{
				const bool isSameColumn = std::abs(card.m_Position.x - other.m_Position.x) < LAYOUT_CARD_WIDTH;
				const bool isAbove = card.m_Position.y + card.m_Height <= other.m_Position.y;
				const bool isBelow = card.m_Position.y >= other.m_Position.y + other.m_Height;

				return isSameColumn && !isAbove && !isBelow;
			};

			if (std::any_of(others.begin(), others.end(), isCovered))
			{
				return true;
			}
		}

		return false;
	}

	PlacedCard MakePlacedCard(const Importer& importer, const std::vector<f32>& heights, size_t node)
	{
		return
		{
			.m_Position = importer.m_Description.m_Nodes[node].m_Position,
			.m_Height = std::max(LAYOUT_ROW_HEIGHT, heights[node]),
		};
	}

	// True when a card without a position, laid out from 0, would cover one that the file placed.
	bool IsPlacedCardCovered(const Importer& importer, const std::vector<f32>& heights)
	{
		std::vector<PlacedCard> placed;
		std::vector<PlacedCard> added;

		for (size_t node = 0; node < importer.m_HasPosition.size(); ++node)
		{
			std::vector<PlacedCard>& cards = importer.m_HasPosition[node] ? placed : added;
			cards.push_back(MakePlacedCard(importer, heights, node));
		}

		u64 pairsLeft = LAYOUT_PAIR_LIMIT;

		return IsAnyCardOnOthers(added, placed, pairsLeft);
	}

	// The first position below every card that the file placed, at the left edge of them.
	material::Vec2 FindStartBelowPlaced(const Importer& importer, const std::vector<f32>& heights)
	{
		material::Vec2 start = {};
		bool hasPlacedNode = false;

		for (size_t node = 0; node < importer.m_HasPosition.size(); ++node)
		{
			if (!importer.m_HasPosition[node])
			{
				continue;
			}

			const material::Vec2 placed = importer.m_Description.m_Nodes[node].m_Position;
			const f32 below = placed.y + heights[node] + LAYOUT_CARD_GAP;
			start.x = hasPlacedNode ? std::min(start.x, placed.x) : placed.x;
			start.y = hasPlacedNode ? std::max(start.y, below) : below;
			hasPlacedNode = true;
		}

		return start;
	}

	void MoveUnpositioned(Importer& importer, material::Vec2 offset)
	{
		for (size_t node = 0; node < importer.m_HasPosition.size(); ++node)
		{
			if (!importer.m_HasPosition[node])
			{
				material::Vec2& position = importer.m_Description.m_Nodes[node].m_Position;
				position.x += offset.x;
				position.y += offset.y;
			}
		}
	}

	// How far the cards of `graph` move in x so that they end one column left of the card at `left`; 0 when that is out of range.
	f32 ComputeShiftLeftOf(const std::vector<PlacedCard>& graph, f32 left)
	{
		const auto isFurtherLeft = [](const PlacedCard& first, const PlacedCard& second)
		{
			return first.m_Position.x < second.m_Position.x;
		};

		const f32 right = std::max_element(graph.begin(), graph.end(), isFurtherLeft)->m_Position.x;

		const f32 shift = left - LAYOUT_COLUMN_WIDTH - right;
		const f32 furthest = std::min_element(graph.begin(), graph.end(), isFurtherLeft)->m_Position.x + shift;

		return std::isfinite(furthest) ? shift : 0.0f;
	}

	// A file counts the positions inside each nodegraph from an origin of its own, but the editor shows all nodes on one
	// canvas. When a card of a nodegraph covers a card of an earlier graph, the whole nodegraph moves to the left of all
	// earlier ones, so that it stands before the nodes it feeds.
	void SeparateNodegraphs(Importer& importer, const std::vector<f32>& heights)
	{
		std::vector<material::DescriptionNode>& nodes = importer.m_Description.m_Nodes;
		std::vector<std::vector<PlacedCard>> cards(importer.m_GraphCount);

		for (size_t node = 0; node < nodes.size(); ++node)
		{
			if (importer.m_HasPosition[node])
			{
				cards[importer.m_GraphOfNode[node]].push_back(MakePlacedCard(importer, heights, node));
			}
		}

		std::vector<f32> shifts(importer.m_GraphCount, 0.0f);
		std::vector<PlacedCard> settled;
		f32 settledLeft = std::numeric_limits<f32>::max(); // smallest x in `settled`, updated with every card
		u64 pairsLeft = LAYOUT_PAIR_LIMIT;

		// graph 0, the top level, comes first and stays: nothing is settled before it
		for (u32 graph = 0; graph < importer.m_GraphCount; ++graph)
		{
			// false when one of the two has no card
			const bool isOnCards = IsAnyCardOnOthers(cards[graph], settled, pairsLeft);

			if (isOnCards)
			{
				shifts[graph] = ComputeShiftLeftOf(cards[graph], settledLeft);
			}

			for (PlacedCard card : cards[graph])
			{
				card.m_Position.x += shifts[graph];
				settled.push_back(card);
				settledLeft = std::min(settledLeft, card.m_Position.x);
			}
		}

		for (size_t node = 0; node < nodes.size(); ++node)
		{
			if (importer.m_HasPosition[node])
			{
				nodes[node].m_Position.x += shifts[importer.m_GraphOfNode[node]];
			}
		}
	}

	// Positions for nodes the file gave none: columns by depth (longest path from a source), rows in order.
	void LayoutUnpositioned(Importer& importer, const std::vector<f32>& heights)
	{
		material::MaterialDescription& description = importer.m_Description;
		const u32 count = static_cast<u32>(description.m_Nodes.size());

		if (std::all_of
		(
			importer.m_HasPosition.begin(),
			importer.m_HasPosition.end(),
			[](auto isSet) { return isSet; }
		))
		{
			return; // the file placed every node: nothing to compute
		}

		// Longest-path depth in O(V + E): Kahn's order over the links (a CSR of the outgoing links per node). Nodes on
		// a cycle never reach in-degree 0; they keep the depth their processed predecessors gave them.
		std::vector<u32> depth(count, 0);
		std::vector<u32> inDegree(count, 0);
		std::vector<u32> firstOut(count + 1, 0);

		for (const material::DescriptionLink& link : description.m_Links)
		{
			++inDegree[link.m_ToNode];
			++firstOut[link.m_FromNode + 1];
		}

		for (u32 node = 0; node < count; ++node)
		{
			firstOut[node + 1] += firstOut[node];
		}

		std::vector<u32> outTargets(description.m_Links.size());
		std::vector<u32> fill(firstOut.begin(), firstOut.end() - 1);

		for (const material::DescriptionLink& link : description.m_Links)
		{
			outTargets[fill[link.m_FromNode]++] = link.m_ToNode;
		}

		std::vector<u32> ready;

		for (u32 node = 0; node < count; ++node)
		{
			if (inDegree[node] == 0)
			{
				ready.push_back(node);
			}
		}

		while (!ready.empty())
		{
			const u32 from = ready.back();
			ready.pop_back();
			ReleaseOutgoingLinks(from, count, firstOut, outTargets, depth, inDegree, ready);
		}

		std::vector<f32> nextOfColumn(count + 1, 0.0f);

		for (u32 node = 0; node < count; ++node)
		{
			if (!importer.m_HasPosition[node])
			{
				f32& next = nextOfColumn[depth[node]];
				description.m_Nodes[node].m_Position =
				{
					.x = static_cast<f32>(depth[node]) * LAYOUT_COLUMN_WIDTH,
					.y = next,
				};

				next += std::max(LAYOUT_ROW_HEIGHT, heights[node] + LAYOUT_CARD_GAP);
			}
		}

		if (IsPlacedCardCovered(importer, heights))
		{
			MoveUnpositioned(importer, FindStartBelowPlaced(importer, heights));
		}
	}

	// True when the input element carries a value or a connection of any sort.
	bool HasValueOrConnection(const material::mtlx::Element& input)
	{
		const bool hasValue = material::mtlx::FindAttribute(input, "value") != nullptr;
		const bool isConnected = HasConnection(input);
		const bool hasInterfaceName = material::mtlx::FindAttribute(input, "interfacename") != nullptr;

		return hasValue || isConnected || hasInterfaceName;
	}

	// Reports the inputs of `node` that no import step read and that hold a value or a connection.
	void ReportUnreadInputsOfNode(Importer& importer, const Node& node)
	{
		for (const u32 child : ElementOf(importer, node.m_Element).m_Children)
		{
			const material::mtlx::Element& input = ElementOf(importer, child);
			const bool isSet = HasValueOrConnection(input);

			if (input.m_Category != "input" || importer.m_IsInputRead[child] || !isSet)
			{
				continue;
			}

			Warn
			(
				importer,
				Label(importer, node) + ": input '" + input.m_Name + "' has no equivalent in PrismLab and is ignored"
			);
		}
	}

	// Every <input> of an imported node that no import step asked for: an input PrismLab has no equivalent for (an image's
	// `default` or `layer`, an extra input on a math node, a surfacematerial's `displacementshader`). Surface shaders report
	// their own leftovers (ImportSurface), so they are skipped here. An input with neither a value nor a connection says
	// nothing and is not reported.
	void ReportUnreadInputs(Importer& importer)
	{
		for (const Node& node : importer.m_Nodes)
		{
			if (node.m_Description == NONE || node.m_ImportRole == ImportRole::SURFACE)
			{
				continue;
			}

			ReportUnreadInputsOfNode(importer, node);
		}
	}

	bool ParseFloat(std::string_view text, f32& out)
	{
		material::Vec4 value;

		if (!material::mtlx::ParseValue(text, 1, value))
		{
			return false;
		}

		out = value.x;

		return true;
	}

	// ---- view direction ----------------------------------------------------------------------------------------------
	// MaterialX's viewdirection points from the eye to the surface, PrismLab's ViewDirection from the surface to the
	// camera. A multiply by -1 over a viewdirection is therefore PrismLab's node itself (what the exporter writes), and a
	// viewdirection read in any other way gets a multiply by -1 added.

	// The node index of the viewdirection that `node` multiplies by -1 (in1 = the node, in2 = -1), or NONE.
	u32 FlippedViewSource(Importer& importer, const Node& node)
	{
		const std::string_view nodeType = material::mtlx::AttributeOr(ElementOf(importer, node.m_Element), "type");

		if (node.m_Category != "multiply" || nodeType != "vector3")
		{
			return NONE;
		}

		const u32 first = FindInputElement(importer, node.m_Element, "in1");
		const u32 second = FindInputElement(importer, node.m_Element, "in2");

		if (first == NONE || second == NONE)
		{
			return NONE;
		}

		const material::mtlx::Element& factor = ElementOf(importer, second);
		const u32 count = ComponentsOfTypeName(material::mtlx::AttributeOr(factor, "type"));
		material::Vec4 value;

		if (count != 1 && count != 3)
		{
			return NONE;
		}

		const bool isValueParsed = material::mtlx::ParseValue(material::mtlx::AttributeOr(factor, "value"), count, value);

		if (!isValueParsed)
		{
			return NONE;
		}

		const bool isViewFlip = count == 1
			? std::fabs(value.x - material::mtlx::VIEW_FLIP) < VALUE_TOLERANCE
			: IsGrey(value, material::mtlx::VIEW_FLIP);

		if (!isViewFlip)
		{
			return NONE;
		}

		std::string outputName;
		const u32 source = ResolveConnection(importer, node, first, outputName);

		return source != NONE && importer.m_Nodes[source].m_Category == material::mtlx::VIEW_DIRECTION_CATEGORY
			? source
			: NONE;
	}

	// The catalogue row mapped to MaterialX's viewdirection, or INVALID_TYPE.
	u32 FindViewDirectionType(const material::NodeCatalog& catalogue)
	{
		for (u32 type = 0; type < catalogue.Count(); ++type)
		{
			if (std::string_view(material::mtlx::MappingFor(catalogue, type).m_Category) ==
				material::mtlx::VIEW_DIRECTION_CATEGORY)
			{
				return type;
			}
		}

		return material::INVALID_TYPE;
	}

	// True when `name` is the name of an attribute helper node (the helper mark and "attr_").
	bool IsAttributeHelperName(const std::string& name)
	{
		if (name.find(material::mtlx::HELPER_MARK) == std::string::npos)
		{
			return false;
		}

		return name.find("attr_") != std::string::npos;
	}

	// Marks the nodes that the input connections of `node` read as they are.
	void MarkReadAsItIs(Importer& importer, const Node& node, std::vector<u8>& isReadAsItIs)
	{
		for (const u32 child : ElementOf(importer, node.m_Element).m_Children)
		{
			if (ElementOf(importer, child).m_Category != "input")
			{
				continue;
			}

			std::string outputName;
			const u32 read = ResolveConnection(importer, node, child, outputName);

			if (read != NONE)
			{
				isReadAsItIs[read] = 1;
			}
		}
	}

	// Turns each included multiply by -1 over a viewdirection into PrismLab's ViewDirection (or into the helper of an unlinked
	// view input), and leaves out the viewdirection nodes that nothing else reads.
	void ResolveViewDirectionFlips(Importer& importer)
	{
		const u32 viewType = FindViewDirectionType(importer.m_Catalogue);

		if (viewType == material::INVALID_TYPE)
		{
			return;
		}

		std::vector<u8> isFlipSource(importer.m_Nodes.size(), 0);
		std::vector<u8> isReadAsItIs(importer.m_Nodes.size(), 0);

		for (Node& node : importer.m_Nodes)
		{
			if (!node.m_IsIncluded)
			{
				continue;
			}

			const u32 source = FlippedViewSource(importer, node);

			if (source != NONE)
			{
				const bool isHelper = IsAttributeHelperName(node.m_Name);
				node.m_ImportRole = isHelper ? ImportRole::ATTRIBUTE_HELPER : ImportRole::MAPPED;
				node.m_Type = viewType;
				isFlipSource[source] = 1;
				continue;
			}

			MarkReadAsItIs(importer, node, isReadAsItIs);
		}

		for (u32 i = 0; i < importer.m_Nodes.size(); ++i)
		{
			Node& node = importer.m_Nodes[i];

			if (node.m_ImportRole == ImportRole::MAPPED && isFlipSource[i] && !isReadAsItIs[i])
			{
				WarnUnsupportedSpace(importer, node);
				node.m_ImportRole = ImportRole::FLIP_SOURCE;
			}
		}
	}

	// A viewdirection read as it is: adds the multiply by -1 behind description node `view` and returns it (what the
	// consumers link to), or `view` when the catalogue cannot express it.
	u32 AddViewFlip(Importer& importer, const Node& node, u32 view)
	{
		if (importer.m_MultiplyColorType == material::INVALID_TYPE)
		{
			Warn(importer, Label(importer, node) +
				": the direction stays reversed (the catalogue has no MultiplyColor node)");

			return view;
		}

		const u32 flip = AddDescriptionNode(importer, importer.m_MultiplyColorType, {}, false);
		AddLinkDescription(importer, view, 0, flip, 0);
		Apply
		(
			importer,
			flip,
			1,
			ValueSource(material::mtlx::VIEW_FLIP, material::mtlx::VIEW_FLIP, material::mtlx::VIEW_FLIP, 3),
			Label(importer, node)
		);

		importer.m_Report.Add
		(
			material::Severity::INFO,
			Label(importer, node) +
				": MaterialX points it from the eye to the surface and PrismLab's ViewDirection "
				"from the surface to the camera, a MultiplyColor by -1 was added"
		);

		return flip;
	}

	// ---- selection ---------------------------------------------------------------------------------------------------

	// True when a surface shader feeds a MaterialOutput: without that the graph cannot be compiled.
	bool IsSurfaceConnected(const Importer& importer)
	{
		const u32 surfaceType = material::mtlx::FindNodeTypeByForm(importer.m_Catalogue, material::mtlx::Form::SURFACE);
		const u32 outputType = material::mtlx::FindNodeTypeByForm(importer.m_Catalogue, material::mtlx::Form::OUTPUT);
		const material::MaterialDescription& description = importer.m_Description;

		for (const material::DescriptionLink& link : description.m_Links)
		{
			if (description.m_Nodes[link.m_FromNode].m_Type == surfaceType &&
				description.m_Nodes[link.m_ToNode].m_Type == outputType)
			{
				return true;
			}
		}

		return false;
	}

	void WarnVersion(Importer& importer)
	{
		const material::mtlx::Element& root = ElementOf(importer, importer.m_File.m_Root);
		const std::string_view version = material::mtlx::AttributeOr(root, "version");

		if (version.empty())
		{
			Warn(importer, "the <materialx> element has no version attribute");
		}
		else if (version.substr(0, 2) != "1.")
		{
			Warn(importer, "MaterialX version " + std::string(version) + " is not 1.x: the file may not read correctly");
		}
	}

	// Fills `materials` and picks the material to import (`chosen`); false when the file has none or not the named one.
	bool SelectMaterial(Importer& importer, const material::ImportOptions& options, std::vector<u32>& materials, u32& chosen)
	{
		std::vector<u32> shaders;

		for (u32 i = 0; i < importer.m_Nodes.size(); ++i)
		{
			if (importer.m_Nodes[i].m_ImportRole == ImportRole::MATERIAL)
			{
				materials.push_back(i);
			}
			else if (importer.m_Nodes[i].m_ImportRole == ImportRole::SURFACE)
			{
				shaders.push_back(i);
			}
		}

		const bool hasMaterials = !materials.empty();
		const bool hasShaders = !shaders.empty();

		if (!hasMaterials && !hasShaders)
		{
			importer.m_Report.Add
			(
				material::Severity::ERROR,
				"MaterialX import: the file has no surface shader (open_pbr_surface, standard_surface or gltf_pbr) and no "
				"surfacematerial"
			);

			return false;
		}

		// The material to import: the named one, else the first. A file without a surfacematerial offers its shaders.
		const std::vector<u32>& candidates = materials.empty() ? shaders : materials;
		chosen = options.m_MaterialName.empty() ? candidates[0] : NONE;

		const bool hasMaterialName = !options.m_MaterialName.empty();

		for (const u32 candidate : candidates)
		{
			if (hasMaterialName && importer.m_Nodes[candidate].m_Name == options.m_MaterialName)
			{
				chosen = candidate;
			}
		}

		if (chosen == NONE)
		{
			importer.m_Report.Add
			(
				material::Severity::ERROR,
				"MaterialX import: no material named '" + options.m_MaterialName + "'"
			);

			return false;
		}

		if (candidates.size() <= 1)
		{
			for (u32 i = 0; i < importer.m_Nodes.size(); ++i)
			{
				importer.m_Nodes[i].m_IsIncluded = true;
			}

			return true;
		}

		IncludeReachable(importer, chosen);
		std::string others;

		for (const u32 candidate : candidates)
		{
			if (candidate == chosen)
			{
				continue;
			}

			others += (others.empty() ? "" : ", ") + importer.m_Nodes[candidate].m_Name;
		}

		importer.m_Report.Add
		(
			material::Severity::INFO,
			"the file has " + std::to_string(candidates.size()) + " materials: '" + importer.m_Nodes[chosen].m_Name +
				"' imported, not imported: " + others
		);

		return true;
	}

	void CreateDescriptionNodes(Importer& importer, u32 chosen)
	{
		core::FlatMap<std::string, u32, core::StringHash> graphs;
		graphs.FindOrInsert("") = 0;

		for (u32 index = 0; index < importer.m_Nodes.size(); ++index)
		{
			Node& node = importer.m_Nodes[index];
			// Another material that a (faulty) connection reaches must not add a second MaterialOutput.
			const bool isImported = node.m_ImportRole == ImportRole::MAPPED ||
				node.m_ImportRole == ImportRole::SURFACE ||
				(node.m_ImportRole == ImportRole::MATERIAL && index == chosen);

			if (!node.m_IsIncluded || !isImported)
			{
				continue;
			}

			const material::mtlx::Element& element = ElementOf(importer, node.m_Element);
			f32 x = 0.0f;
			f32 y = 0.0f;
			bool hasPosition = ParseFloat(material::mtlx::AttributeOr(element, "xpos"), x);

			if (hasPosition)
			{
				hasPosition = ParseFloat(material::mtlx::AttributeOr(element, "ypos"), y);
			}

			material::Vec2 position{ x * material::mtlx::POSITION_UNIT, y * material::mtlx::POSITION_UNIT };
			const bool isPositionFinite = std::isfinite(position.x) && std::isfinite(position.y);

			// a huge xpos or ypos overflows here: the node is placed like one without a position
			if (!hasPosition || !isPositionFinite)
			{
				position = {};
				hasPosition = false;
			}

			bool isNewGraph = false;
			u32& graphEntry = graphs.FindOrInsert(node.m_Prefix, isNewGraph);

			if (isNewGraph)
			{
				graphEntry = importer.m_GraphCount++;
			}

			const u32 graph = graphEntry;
			node.m_Description = AddDescriptionNode(importer, node.m_Type, position, hasPosition);
			importer.m_GraphOfNode.back() = graph;

			if (node.m_Category == material::mtlx::VIEW_DIRECTION_CATEGORY)
			{
				node.m_Description = AddViewFlip(importer, node, node.m_Description);
				importer.m_GraphOfNode.back() = graph;
			}
		}
	}

	void AddOutputForBareShader(Importer& importer, u32 chosen)
	{
		const u32 outputType = material::mtlx::FindNodeTypeByForm(importer.m_Catalogue, material::mtlx::Form::OUTPUT);
		const Node& shader = importer.m_Nodes[chosen];

		if (outputType != material::INVALID_TYPE && shader.m_Description != NONE)
		{
			const u32 output = AddDescriptionNode(importer, outputType, {}, false);
			AddLinkDescription(importer, shader.m_Description, 0, output, 0);
			importer.m_Report.Add
			(
				material::Severity::INFO,
				"the file has no surfacematerial: a MaterialOutput was added for " +
					Label(importer, shader)
			);
		}
	}

	void ReportUnsupportedNodes(Importer& importer)
	{
		for (Node& node : importer.m_Nodes)
		{
			if (node.m_IsIncluded && node.m_ImportRole == ImportRole::UNSUPPORTED && !node.m_IsReported)
			{
				Warn
				(
					importer,
					"unsupported node " + Label(importer, node) + " (type " +
						std::string(material::mtlx::AttributeOr(ElementOf(importer, node.m_Element), "type")) +
						") is not imported"
				);

				node.m_IsReported = true;
			}
		}
	}
} // namespace

namespace material
{

	bool ImportMaterialX
	(
		std::string_view text,
		const material::NodeCatalog& catalogue,
		const ImportOptions& options,
		material::MaterialDescription& description,
		material::Report& report
	)
	{
		description = material::MaterialDescription{};
		Importer importer
		{
			.m_Catalogue = catalogue,
			.m_Description = description,
			.m_Report = report,
			.m_File = {},
			.m_IsInputRead = {},
			.m_Nodes = {},
			.m_NodeByKey = {},
			.m_GraphByName = {},
			.m_OutputByName = {},
			.m_HasPosition = {},
			.m_GraphOfNode = {},
			.m_TextureSlots = {},
			.m_IsSlotTaken = {},
			.m_MultiplyColorType = material::INVALID_TYPE,
			.m_SeparateType = material::INVALID_TYPE,
		};

		// The MaterialX library parses, upgrades older versions to 1.39 and validates; it reports a non-XML file, a root
		// other than <materialx> and what it skips (MaterialXDocument.h).
		if (!ReadDocument(text, importer.m_File, report))
		{
			return false;
		}

		importer.m_IsInputRead.assign(importer.m_File.m_Elements.size(), 0);
		WarnVersion(importer);

		// the one kind the weights and conversions insert
		importer.m_MultiplyColorType = FindNodeType(catalogue, "MultiplyColor");
		importer.m_SeparateType = material::mtlx::FindNodeTypeByForm(catalogue, material::mtlx::Form::SEPARATE);
		IndexNodes(importer);

		// Which nodes to import: everything, or what the chosen material uses when the file has several.
		std::vector<u32> materials;
		u32 chosen = NONE;

		if (!SelectMaterial(importer, options, materials, chosen))
		{
			return false;
		}

		ResolveViewDirectionFlips(importer);

		// One description node per mapped and shader node and for the chosen material, in document order.
		CreateDescriptionNodes(importer, chosen);

		ReserveNamedTextureSlots(importer);

		for (const Node& node : importer.m_Nodes)
		{
			if (node.m_Description != NONE)
			{
				ImportNodeLinks(importer, node);
			}
		}

		// A shader without a material gets an output node.
		if (materials.empty())
		{
			AddOutputForBareShader(importer, chosen);
		}

		// Unsupported nodes that nothing reached are still listed, so the report covers the whole file.
		ReportUnsupportedNodes(importer);

		ReportUnreadInputs(importer);

		if (!IsSurfaceConnected(importer))
		{
			report.Add
			(
				material::Severity::ERROR,
				"MaterialX import: no surface shader could be mapped, the material's surfaceshader input must be fed by "
				"open_pbr_surface, standard_surface or gltf_pbr"
			);

			description = material::MaterialDescription{};

			return false;
		}

		const std::vector<f32> cardHeights = ComputeCardHeights(importer);
		SeparateNodegraphs(importer, cardHeights);
		LayoutUnpositioned(importer, cardHeights);

		return true;
	}
} // namespace material
