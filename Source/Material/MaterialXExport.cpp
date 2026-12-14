// Source/Material/MaterialXExport.cpp
// MaterialX writer: MaterialDescription -> element table (MaterialXDocument.h) -> .mtlx text written by the MaterialX library
// (see MaterialX.h and the README for the node mapping).
#include <algorithm>
#include <cmath>

#include "Material/MaterialXDocument.h"
#include "Material/MaterialXMapping.h"

namespace
{
	using material::Attribute;
	using material::DefaultType;
	using material::DescriptionLink;
	using material::EffectiveValue;
	using material::MaterialDescription;
	using material::NodeCatalog;
	using material::Report;
	using material::Severity;
	using material::SocketType;
	using material::Vec2;
	using material::Vec4;
	using material::mtlx::AddElement;
	using material::mtlx::CHECKER_DARK;
	using material::mtlx::CHECKER_LIGHT;
	using material::mtlx::COMMENT_CATEGORY;
	using material::mtlx::COMMENT_TEXT_ATTRIBUTE;
	using material::mtlx::ComponentCount;
	using material::mtlx::Document;
	using material::mtlx::FindKindByForm;
	using material::mtlx::Form;
	using material::mtlx::FormatFloat;
	using material::mtlx::FormatValue;
	using material::mtlx::FRESNEL_NODEDEF;
	using material::mtlx::FRESNEL_NODEGRAPH;
	using material::mtlx::HELPER_MARK;
	using material::mtlx::IsSameType;
	using material::mtlx::KindMapping;
	using material::mtlx::MakeDocument;
	using material::mtlx::MappingFor;
	using material::mtlx::POSITION_UNIT;
	using material::mtlx::SetAttribute;
	using material::mtlx::TEXTURE_FILE_PREFIX;
	using material::mtlx::TEXTURE_FILE_SUFFIX;
	using material::mtlx::TypeName;
	using material::mtlx::VIEW_DIRECTION_CATEGORY;
	using material::mtlx::VIEW_FLIP;

	constexpr u32 NO_LINK = 0xffffffffu;
	constexpr u32 IMAGE_UV_INPUT = 0;
	constexpr u32 IMAGE_SCALE_INPUT = 1;
	constexpr u32 IMAGE_SLOT_INPUT = 2;
	constexpr u32 CHECKER_UV_INPUT = 0;
	constexpr u32 CHECKER_SCALE_INPUT = 1;
	// texture slots 0..3 (Source/Render/MaterialProgram.h)
	constexpr u32 TEXTURE_SLOT_COUNT_LIMIT = 4;

	struct Writer
	{
		const MaterialDescription& m_Description;
		const NodeCatalog& m_Catalogue;
		Report& m_Report;
		// the file as the plain element table; the MaterialX library writes it (MaterialXDocument.h)
		Document m_Document;
		std::vector<std::string> m_Names; // by node
		std::vector<KindMapping> m_Mapping; // by node, form NONE = not written
		std::vector<u32> m_InputBase; // by node: first entry in m_IncomingLink
		std::vector<u32> m_IncomingLink; // by input base + position: link index or NO_LINK
	};

	const KindMapping& MappingOf(const Writer& writer, u32 node)
	{
		return writer.m_Mapping[node];
	}

	u32 KindOf(const Writer& writer, u32 node)
	{
		return writer.m_Description.m_Nodes[node].m_Type;
	}

	SocketType InputType(const Writer& writer, u32 node, u32 input)
	{
		return writer.m_Catalogue.m_Sockets
			.m_Type[writer.m_Catalogue.m_InputBegin[KindOf(writer, node)] + input];
	}

	SocketType OutputType(const Writer& writer, u32 node, u32 output)
	{
		return writer.m_Catalogue.m_Sockets
			.m_Type[writer.m_Catalogue.m_OutputBegin[KindOf(writer, node)] + output];
	}

	DefaultType InputDefaultKind(const Writer& writer, u32 node, u32 input)
	{
		return writer.m_Catalogue.m_Sockets
			.m_DefaultType[writer.m_Catalogue.m_InputBegin[KindOf(writer, node)] + input];
	}

	u32 IncomingLink(const Writer& writer, u32 node, u32 input)
	{
		return writer.m_IncomingLink[writer.m_InputBase[node] + input];
	}

	// The type the MaterialX node declares for this input (the socket type, except the checkerboard's vector2 tiling).
	SocketType DeclaredType(const Writer& writer, u32 node, u32 input)
	{
		if (MappingOf(writer, node).m_Form == Form::CHECKER && input == CHECKER_SCALE_INPUT)
		{
			return SocketType::VEC2;
		}

		return InputType(writer, node, input);
	}

	// <category name type> under `parent`.
	u32 AddTypedElement(
		Writer& writer,
		u32 parent,
		std::string_view category,
		std::string_view name,
		std::string_view type
	)
	{
		const u32 element = AddElement(writer.m_Document, parent, category, name);
		SetAttribute(writer.m_Document, element, "type", type);

		return element;
	}

	// <input name type value/> for a typed constant.
	void AddValueInput(
		Writer& writer,
		u32 parent,
		std::string_view name,
		SocketType type,
		const Vec4& value
	)
	{
		const u32 input = AddTypedElement(writer, parent, "input", name, TypeName(type));
		SetAttribute(writer.m_Document, input, "value", FormatValue(value, ComponentCount(type)));
	}

	void AddFloatInput(Writer& writer, u32 parent, std::string_view name, f32 value)
	{
		AddValueInput
		(
			writer,
			parent,
			name,
			SocketType::FLOAT,
			{
				.x = value,
				.y = 0.0f,
				.z = 0.0f,
				.w = 0.0f,
			}
		);
	}

	// <input name type value/> for an input whose value is text ("space", "uaddressmode", "file", "index").
	void AddTextInput(
		Writer& writer,
		u32 parent,
		std::string_view name,
		std::string_view type,
		std::string_view value
	)
	{
		const u32 input = AddTypedElement(writer, parent, "input", name, type);
		SetAttribute(writer.m_Document, input, "value", value);
	}

	// <input name type nodename/> connected to the element `nodeName`.
	u32 AddLinkedInput(
		Writer& writer,
		u32 parent,
		std::string_view name,
		std::string_view type,
		std::string_view nodeName
	)
	{
		const u32 input = AddTypedElement(writer, parent, "input", name, type);
		SetAttribute(writer.m_Document, input, "nodename", nodeName);

		return input;
	}

	// The `output` attribute a link from a multioutput node needs (nothing for single-output nodes).
	void SetSourceOutput(Writer& writer, u32 input, const DescriptionLink& link)
	{
		if (MappingOf(writer, link.m_FromNode).m_Form == Form::SEPARATE)
		{
			SetAttribute
			(
				writer.m_Document,
				input,
				"output",
				MappingOf(writer, link.m_FromNode).OutputName(link.m_FromOutput)
			);
		}
	}

	std::string ConvertName(const Writer& writer, u32 node, u32 input)
	{
		return writer.m_Names[node] + HELPER_MARK + "convert_" + std::to_string(input);
	}

	// Adds `<convert>` helper nodes for every link whose source type differs from the declared input type: MaterialX
	// connections need identical types where PrismLab's graph broadcasts floats and treats colour and vec3 alike.
	void EmitConversions(Writer& writer, u32 node)
	{
		const u32 kind = KindOf(writer, node);

		for (u32 input = 0; input < writer.m_Catalogue.m_InputCount[kind]; ++input)
		{
			const u32 linkIndex = IncomingLink(writer, node, input);

			if (linkIndex == NO_LINK)
			{
				continue;
			}

			const DescriptionLink& link = writer.m_Description.m_Links[linkIndex];
			const SocketType from = OutputType(writer, link.m_FromNode, link.m_FromOutput);
			const SocketType to = DeclaredType(writer, node, input);

			if (IsSameType(from, to) || to == SocketType::SURFACE)
			{
				continue;
			}

			const u32 convert = AddTypedElement
			(
				writer,
				writer.m_Document.m_Root,
				"convert",
				ConvertName(writer, node, input),
				TypeName(to)
			);

			const u32 in = AddLinkedInput
			(
				writer,
				convert,
				"in",
				TypeName(from),
				writer.m_Names[link.m_FromNode]
			);

			SetSourceOutput(writer, in, link);
		}
	}

	// PrismLab's view direction (surface to camera) as the node `name`: MaterialX's viewdirection (eye to surface),
	// written as `sourceName`, multiplied by -1. Returns the element of `name`.
	u32 EmitViewDirection(Writer& writer, std::string_view name, std::string_view sourceName)
	{
		const u32 root = writer.m_Document.m_Root;
		const u32 source =
			AddTypedElement(writer, root, VIEW_DIRECTION_CATEGORY, sourceName, "vector3");

		AddTextInput(writer, source, "space", "string", "world");
		const u32 flip = AddTypedElement(writer, root, "multiply", name, "vector3");
		AddLinkedInput(writer, flip, "in1", "vector3", sourceName);
		AddFloatInput(writer, flip, "in2", VIEW_FLIP);

		return flip;
	}

	void EmitAttributeHelper(Writer& writer, std::string_view name, Attribute attribute)
	{
		switch (attribute)
		{
		case Attribute::UV:
			AddTypedElement(writer, writer.m_Document.m_Root, "texcoord", name, "vector2");
			break;
		case Attribute::VIEW_DIRECTION:
			EmitViewDirection(writer, name, std::string(name) + "_raw");
			break;
		case Attribute::NORMAL:
		case Attribute::POSITION:
		case Attribute::COUNT:
		default:
		{
			const char* category = attribute == Attribute::NORMAL ? "normal" : "position";
			const u32 helper =
				AddTypedElement(writer, writer.m_Document.m_Root, category, name, "vector3");

			AddTextInput(writer, helper, "space", "string", "world");
			break;
		}
		}
	}

	// The <input> element for input `input` of `node`, written under `parent` as MaterialX input `name`:
	// a link (through the convert helper when the types differ), else the stored or default value.
	// Unlinked inputs whose default is a shader attribute write `attributeNode` when given, else nothing.
	void WriteInput(
		Writer& writer,
		u32 parent,
		u32 node,
		u32 input,
		std::string_view name,
		std::string_view attributeNode = {}
	)
	{
		const SocketType declared = DeclaredType(writer, node, input);
		const u32 linkIndex = IncomingLink(writer, node, input);

		if (linkIndex != NO_LINK)
		{
			const DescriptionLink& link = writer.m_Description.m_Links[linkIndex];
			const SocketType from = OutputType(writer, link.m_FromNode, link.m_FromOutput);
			const bool isConverted = !IsSameType(from, declared) && declared != SocketType::SURFACE;
			const std::string source =
				isConverted ? ConvertName(writer, node, input)
				: writer.m_Names[link.m_FromNode];
			const u32 element = AddLinkedInput(writer, parent, name, TypeName(declared), source);

			if (!isConverted)
			{
				SetSourceOutput(writer, element, link);
			}

			return;
		}

		if (InputDefaultKind(writer, node, input) == DefaultType::ATTRIBUTE)
		{
			if (!attributeNode.empty())
			{
				AddLinkedInput(writer, parent, name, TypeName(declared), attributeNode);
			}

			return;
		}

		if (declared == SocketType::SURFACE)
		{
			return;
		}

		Vec4 value = EffectiveValue(writer.m_Description, writer.m_Catalogue, node, input);

		if (InputType(writer, node, input) == SocketType::FLOAT &&
			declared != SocketType::FLOAT)
		{
			// PrismLab broadcasts a float into vectors and colours
			value =
			{
				.x = value.x,
				.y = value.x,
				.z = value.x,
				.w = value.x,
			};
		}

		AddValueInput(writer, parent, name, declared, value);
	}

	// The canvas position of `node` on its element (xpos / ypos in MaterialX node graph editor units).
	void SetPosition(Writer& writer, u32 element, u32 node)
	{
		const Vec2 position = writer.m_Description.m_Nodes[node].m_Position;
		SetAttribute(writer.m_Document, element, "xpos", FormatFloat(position.x / POSITION_UNIT));

		SetAttribute(writer.m_Document, element, "ypos", FormatFloat(position.y / POSITION_UNIT));
	}

	// The node element of `node` with its canvas position.
	u32 OpenNode(Writer& writer, u32 node, const char* category, const char* type)
	{
		const u32 element =
			AddTypedElement(writer, writer.m_Document.m_Root, category, writer.m_Names[node], type);

		SetPosition(writer, element, node);

		return element;
	}

	void WriteImage(Writer& writer, u32 node)
	{
		const f32 slotValue =
			EffectiveValue(writer.m_Description, writer.m_Catalogue, node, IMAGE_SLOT_INPUT).x;

		if (IncomingLink(writer, node, IMAGE_SLOT_INPUT) != NO_LINK)
		{
			writer.m_Report.Add
			(
				Severity::WARNING,
				writer.m_Names[node] +
					": the texture slot is read at compile time, a link into it is not exported (slot " +
					FormatFloat(slotValue) + " written)"
			);
		}

		const u32 slot = static_cast<u32>
		(
			std::clamp(std::lround(slotValue), 0l, static_cast<long>(TEXTURE_SLOT_COUNT_LIMIT - 1))
		);

		const bool isScaleLinked = IncomingLink(writer, node, IMAGE_SCALE_INPUT) != NO_LINK;
		const f32 scale =
			EffectiveValue(writer.m_Description, writer.m_Catalogue, node, IMAGE_SCALE_INPUT).x;
		const bool isScaled = isScaleLinked || scale != 1.0f;
		const bool isUvLinked = IncomingLink(writer, node, IMAGE_UV_INPUT) != NO_LINK;
		const std::string scaleName = writer.m_Names[node] + HELPER_MARK + "uvscale";
		const std::string uvName = writer.m_Names[node] + HELPER_MARK + "attr_uv";
		EmitConversions(writer, node);

		if (isScaled)
		{
			if (!isUvLinked)
			{
				EmitAttributeHelper(writer, uvName, Attribute::UV);
			}

			const u32 multiply =
				AddTypedElement(writer, writer.m_Document.m_Root, "multiply", scaleName, "vector2");

			WriteInput(writer, multiply, node, IMAGE_UV_INPUT, "in1", uvName);
			WriteInput(writer, multiply, node, IMAGE_SCALE_INPUT, "in2");
		}

		const KindMapping& mapping = MappingOf(writer, node);
		const u32 image = OpenNode(writer, node, mapping.m_Category, mapping.m_Type);
		AddTextInput
		(
			writer,
			image,
			"file",
			"filename",
			TEXTURE_FILE_PREFIX + std::to_string(slot) + TEXTURE_FILE_SUFFIX
		);

		if (isScaled)
		{
			AddLinkedInput(writer, image, "texcoord", "vector2", scaleName);
		}
		else if (isUvLinked)
		{
			WriteInput(writer, image, node, IMAGE_UV_INPUT, mapping.InputName(IMAGE_UV_INPUT));
		}

		AddTextInput(writer, image, "uaddressmode", "string", "periodic");
		AddTextInput(writer, image, "vaddressmode", "string", "periodic");
		AddTextInput(writer, image, "filtertype", "string", "linear");
	}

	void WriteGeometryNode(Writer& writer, u32 node, const KindMapping& mapping)
	{
		if (std::string_view(mapping.m_Category) == VIEW_DIRECTION_CATEGORY)
		{
			const std::string sourceName = writer.m_Names[node] + HELPER_MARK + "raw";
			const u32 flip = EmitViewDirection(writer, writer.m_Names[node], sourceName);
			SetPosition(writer, flip, node);

			return;
		}

		const u32 element = OpenNode(writer, node, mapping.m_Category, mapping.m_Type);
		AddTextInput(writer, element, "space", "string", "world");
	}

	void WriteCheckerNode(Writer& writer, u32 node, const KindMapping& mapping)
	{
		// MaterialX paints the tile at the origin (even floor(u) + floor(v)) with color2: the dark one, as in Compiler.cpp.
		EmitConversions(writer, node);
		const u32 element = OpenNode(writer, node, mapping.m_Category, mapping.m_Type);
		AddValueInput
		(
			writer,
			element,
			"color1",
			SocketType::COLOR,
			{
				.x = CHECKER_LIGHT,
				.y = CHECKER_LIGHT,
				.z = CHECKER_LIGHT,
				.w = 0.0f,
			}
		);

		AddValueInput
		(
			writer,
			element,
			"color2",
			SocketType::COLOR,
			{
				.x = CHECKER_DARK,
				.y = CHECKER_DARK,
				.z = CHECKER_DARK,
				.w = 0.0f,
			}
		);

		WriteInput(writer, element, node, CHECKER_UV_INPUT, mapping.InputName(CHECKER_UV_INPUT));

		WriteInput
		(
			writer,
			element,
			node,
			CHECKER_SCALE_INPUT,
			mapping.InputName(CHECKER_SCALE_INPUT)
		);

		AddValueInput(writer, element, "uvoffset", SocketType::VEC2, {});
	}

	void WriteFresnelNode(Writer& writer, u32 node, const KindMapping& mapping, u32 kind)
	{
		const u32 firstOutput = writer.m_Catalogue.m_InputBegin[kind];
		const std::string normalName = writer.m_Names[node] + HELPER_MARK + "attr_normal";
		const std::string viewName = writer.m_Names[node] + HELPER_MARK + "attr_view";
		EmitConversions(writer, node);

		if (IncomingLink(writer, node, 1) == NO_LINK)
		{
			EmitAttributeHelper
			(
				writer,
				normalName,
				writer.m_Catalogue.m_Sockets.m_Attribute[firstOutput + 1]
			);
		}

		if (IncomingLink(writer, node, 2) == NO_LINK)
		{
			EmitAttributeHelper
			(
				writer,
				viewName,
				writer.m_Catalogue.m_Sockets.m_Attribute[firstOutput + 2]
			);
		}

		const u32 element = OpenNode(writer, node, mapping.m_Category, mapping.m_Type);
		WriteInput(writer, element, node, 0, mapping.InputName(0));
		WriteInput(writer, element, node, 1, mapping.InputName(1), normalName);
		WriteInput(writer, element, node, 2, mapping.InputName(2), viewName);
	}

	void WriteSurfaceNode(Writer& writer, u32 node, const KindMapping& mapping)
	{
		// OpenPBR: emission = emission_luminance * emission_color, and the nodedef default for the luminance is 0,
		// so it is always written as 1 (PrismLab's emission_color is the radiance itself).
		EmitConversions(writer, node);
		const u32 element = OpenNode(writer, node, mapping.m_Category, mapping.m_Type);
		WriteInput(writer, element, node, 0, mapping.InputName(0));
		WriteInput(writer, element, node, 1, mapping.InputName(1));
		WriteInput(writer, element, node, 2, mapping.InputName(2));
		WriteInput(writer, element, node, 3, mapping.InputName(3));
		AddFloatInput(writer, element, "emission_luminance", 1.0f);
		WriteInput(writer, element, node, 4, mapping.InputName(4));
		WriteInput(writer, element, node, 6, mapping.InputName(6));
		WriteInput(writer, element, node, 5, mapping.InputName(5));
	}

	void WriteNode(Writer& writer, u32 node)
	{
		const KindMapping& mapping = MappingOf(writer, node);
		const u32 kind = KindOf(writer, node);

		switch (mapping.m_Form)
		{
		case Form::CONSTANT:
		{
			EmitConversions(writer, node);
			const u32 element = OpenNode(writer, node, mapping.m_Category, mapping.m_Type);
			WriteInput(writer, element, node, 0, mapping.InputName(0));
			break;
		}
		case Form::TEXCOORD:
		{
			const u32 element = OpenNode(writer, node, mapping.m_Category, mapping.m_Type);
			AddTextInput(writer, element, "index", "integer", "0");
			break;
		}
		case Form::GEOMETRY: WriteGeometryNode(writer, node, mapping); break;
		case Form::DIRECT:
		case Form::SEPARATE:
		{
			EmitConversions(writer, node);
			const u32 element = OpenNode(writer, node, mapping.m_Category, mapping.m_Type);

			for (u32 input = 0; input < writer.m_Catalogue.m_InputCount[kind]; ++input)
			{
				WriteInput(writer, element, node, input, mapping.InputName(input));
			}

			break;
		}
		case Form::CLAMP:
		{
			EmitConversions(writer, node);
			const u32 element = OpenNode(writer, node, mapping.m_Category, mapping.m_Type);
			WriteInput(writer, element, node, 0, mapping.InputName(0));
			AddFloatInput(writer, element, "low", 0.0f);
			AddFloatInput(writer, element, "high", 1.0f);
			break;
		}
		case Form::IMAGE: WriteImage(writer, node); break;
		case Form::CHECKER: WriteCheckerNode(writer, node, mapping); break;
		case Form::FRESNEL: WriteFresnelNode(writer, node, mapping, kind); break;
		case Form::SURFACE: WriteSurfaceNode(writer, node, mapping); break;
		case Form::OUTPUT:
		{
			const u32 element = OpenNode(writer, node, mapping.m_Category, mapping.m_Type);
			WriteInput(writer, element, node, 0, mapping.InputName(0));
			break;
		}
		case Form::NONE:
		default: break;
		}
	}

	// One graph node; each operand is an interface name, a node name or a constant.
	struct Operand
	{
		const char* m_Interface = nullptr;
		const char* m_Node = nullptr;
		f32 m_Value = 0.0f;
	};

	// The Fresnel nodedef and the nodegraph element that holds its standard nodes; returns the nodegraph element.
	u32 AddFresnelDefinitionElements(Writer& writer)
	{
		Document& document = writer.m_Document;
		const u32 root = document.m_Root;
		const u32 fresnelKind = FindKindByForm(writer.m_Catalogue, Form::FRESNEL);
		const u32 comment = AddElement(document, root, COMMENT_CATEGORY, "");
		SetAttribute
		(
			document,
			comment,
			COMMENT_TEXT_ATTRIBUTE,
			" PrismLab Fresnel (Schlick from the index of refraction) as a nodedef with a standard-node nodegraph "
		);

		const u32 definition = AddElement(document, root, "nodedef", FRESNEL_NODEDEF);
		SetAttribute
		(
			document,
			definition,
			"node",
			MappingFor(writer.m_Catalogue, fresnelKind).m_Category
		);

		AddFloatInput(writer, definition, "ior", 1.5f);
		const u32 normal = AddTypedElement(writer, definition, "input", "normal", "vector3");
		SetAttribute(document, normal, "defaultgeomprop", "Nworld");
		const u32 view = AddTypedElement(writer, definition, "input", "view", "vector3");
		SetAttribute(document, view, "value", "0, 0, 1");
		const u32 out = AddTypedElement(writer, definition, "output", "out", "float");
		SetAttribute(document, out, "default", "0");

		const u32 graph = AddElement(document, root, "nodegraph", FRESNEL_NODEGRAPH);
		SetAttribute(document, graph, "nodedef", FRESNEL_NODEDEF);

		return graph;
	}

	// nodedef + nodegraph that implement prism_fresnel with standard nodes (the Schlick term of Compiler.cpp):
	//   f0 = ((ior - 1) / (ior + 1))^2;  result = f0 + (1 - f0) * (1 - clamp(dot(normal, view), 0, 1))^5
	void WriteFresnelDefinition(Writer& writer)
	{
		Document& document = writer.m_Document;

		const u32 graph = AddFresnelDefinitionElements(writer);
		auto addOperand = [&](u32 node, const char* input, const char* type, const Operand& operand)
		{
			if (operand.m_Interface)
			{
				const u32 element = AddTypedElement(writer, node, "input", input, type);
				SetAttribute(document, element, "interfacename", operand.m_Interface);
			}
			else if (operand.m_Node)
			{
				AddLinkedInput(writer, node, input, type, operand.m_Node);
			}
			else
			{
				AddFloatInput(writer, node, input, operand.m_Value);
			}
		};

		auto binary = [&](const char* category,
						  const char* name,
						  const Operand& first,
						  const Operand& second,
						  const char* operandType = "float")
		{
			const u32 node = AddTypedElement(writer, graph, category, name, "float");
			addOperand(node, "in1", operandType, first);
			addOperand(node, "in2", operandType, second);
		};

		auto interfaceName = [](const char* name)
		{
			return Operand{ .m_Interface = name };
		};

		auto nodeName = [](const char* name)
		{
			return Operand{ .m_Node = name };
		};

		auto constant = [](f32 value)
		{
			return Operand{ .m_Value = value };
		};

		binary("subtract", "ior_minus_one", interfaceName("ior"), constant(1.0f));
		binary("add", "ior_plus_one", interfaceName("ior"), constant(1.0f));
		binary("divide", "ratio", nodeName("ior_minus_one"), nodeName("ior_plus_one"));
		binary("multiply", "f0", nodeName("ratio"), nodeName("ratio"));
		binary
		(
			"dotproduct",
			"cosine_raw",
			interfaceName("normal"),
			interfaceName("view"),
			"vector3"
		);

		const u32 clamp = AddTypedElement(writer, graph, "clamp", "cosine", "float");
		AddLinkedInput(writer, clamp, "in", "float", "cosine_raw");
		AddFloatInput(writer, clamp, "low", 0.0f);
		AddFloatInput(writer, clamp, "high", 1.0f);
		binary("subtract", "one_minus_cosine", constant(1.0f), nodeName("cosine"));
		binary("power", "fifth_power", nodeName("one_minus_cosine"), constant(5.0f));
		binary("subtract", "one_minus_f0", constant(1.0f), nodeName("f0"));
		binary("multiply", "scaled", nodeName("one_minus_f0"), nodeName("fifth_power"));
		binary("add", "result", nodeName("f0"), nodeName("scaled"));
		const u32 output = AddTypedElement(writer, graph, "output", "out", "float");
		SetAttribute(document, output, "nodename", "result");
	}

	// Names, mappings and incoming links of the description; false (reported) when a node kind or a link is invalid.
	bool IndexWriter(Writer& writer)
	{
		const MaterialDescription& description = writer.m_Description;
		const NodeCatalog& catalogue = writer.m_Catalogue;
		Report& report = writer.m_Report;

		const u32 nodeCount = static_cast<u32>(description.m_Nodes.size());
		writer.m_Names.resize(nodeCount);
		writer.m_Mapping.resize(nodeCount);
		writer.m_InputBase.resize(nodeCount);
		u32 inputTotal = 0;

		for (u32 node = 0; node < nodeCount; ++node)
		{
			const u32 kind = description.m_Nodes[node].m_Type;

			if (kind >= catalogue.Count())
			{
				report.Add
				(
					Severity::ERROR,
					"MaterialX export: node " + std::to_string(node) + " has an invalid kind"
				);

				return false;
			}

			writer.m_Names[node] = catalogue.m_Name[kind] + "_" + std::to_string(node);
			writer.m_Mapping[node] = MappingFor(catalogue, kind);
			writer.m_InputBase[node] = inputTotal;
			inputTotal += catalogue.m_InputCount[kind];

			if (writer.m_Mapping[node].m_Form == Form::NONE)
			{
				report.Add
				(
					Severity::WARNING,
					"node " + writer.m_Names[node] + " (" + catalogue.m_Name[kind] +
						") has no MaterialX equivalent: not exported, links through it are cut"
				);
			}
		}

		writer.m_IncomingLink.assign(inputTotal, NO_LINK);

		for (u32 i = 0; i < description.m_Links.size(); ++i)
		{
			const DescriptionLink& link = description.m_Links[i];

			if (link.m_FromNode >= nodeCount || link.m_ToNode >= nodeCount ||
				link.m_FromOutput >=
					catalogue.m_OutputCount[description.m_Nodes[link.m_FromNode].m_Type] ||
				link.m_ToInput >= catalogue.m_InputCount[description.m_Nodes[link.m_ToNode].m_Type])
			{
				report.Add
				(
					Severity::ERROR,
					"MaterialX export: link " + std::to_string(i) +
						" refers to a node or socket that does not exist"
				);

				return false;
			}

			if (writer.m_Mapping[link.m_FromNode].m_Form == Form::NONE ||
				writer.m_Mapping[link.m_ToNode].m_Form == Form::NONE)
			{
				continue; // already reported with the node
			}

			writer.m_IncomingLink[writer.m_InputBase[link.m_ToNode] + link.m_ToInput] = i;
		}

		return true;
	}
} // namespace

namespace material
{

	bool ExportMaterialX(
		const MaterialDescription& description,
		const NodeCatalog& catalogue,
		std::string& text,
		Report& report
	)
	{
		text.clear();

		if (catalogue.Count() == 0)
		{
			report.Add(Severity::ERROR, "MaterialX export: the node catalogue is empty");

			return false;
		}

		Writer writer{
			.m_Description = description,
			.m_Catalogue = catalogue,
			.m_Report = report,
			.m_Document = MakeDocument(),
			.m_Names = {},
			.m_Mapping = {},
			.m_InputBase = {},
			.m_IncomingLink = {},
		};

		const u32 nodeCount = static_cast<u32>(description.m_Nodes.size());

		if (!IndexWriter(writer))
		{
			return false;
		}

		SetAttribute(writer.m_Document, writer.m_Document.m_Root, "colorspace", "lin_rec709");
		const bool hasFresnel = std::any_of
		(
			writer.m_Mapping.begin(),
			writer.m_Mapping.end(),
			[](const KindMapping& mapping)
			{
				return mapping.m_Form == Form::FRESNEL;
			}
		);

		if (hasFresnel)
		{
			WriteFresnelDefinition(writer);
		}

		for (u32 node = 0; node < nodeCount; ++node)
		{
			if (writer.m_Mapping[node].m_Form != Form::NONE)
			{
				WriteNode(writer, node);
			}
		}

		// The MaterialX library writes the text (escaping, indentation, XML declaration) and validates the document.
		if (!WriteDocument(writer.m_Document, text, report))
		{
			return false;
		}

		return true;
	}
} // namespace material
