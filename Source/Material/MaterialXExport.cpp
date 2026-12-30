// Source/Material/MaterialXExport.cpp
// MaterialX writer: MaterialDescription -> element table (MaterialXDocument.h) -> .mtlx text written by the MaterialX library
// (see MaterialX.h and Docs/Modules/Material.md for the node mapping).

#include <algorithm>
#include <cmath>
#include <limits>

#include "Material/MaterialXDocument.h"
#include "Material/MaterialXMapping.h"

namespace
{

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
		const material::MaterialDescription& m_Description;
		const material::NodeCatalog& m_Catalogue;
		material::Report& m_Report;
		// the file as the plain element table; the MaterialX library writes it (MaterialXDocument.h)
		material::mtlx::Document m_Document;
		std::vector<std::string> m_Names; // by node
		std::vector<material::mtlx::NodeTypeMapping> m_Mapping; // by node, form NONE = not written
		std::vector<u32> m_InputBase; // by node: first entry in m_IncomingLink
		std::vector<u32> m_IncomingLink; // by input base + position: link index or NO_LINK
	};

	const material::mtlx::NodeTypeMapping& MappingOf(const Writer& writer, u32 node)
	{
		return writer.m_Mapping[node];
	}

	u32 NodeTypeOf(const Writer& writer, u32 node)
	{
		return writer.m_Description.m_Nodes[node].m_Type;
	}

	material::SocketType InputType(const Writer& writer, u32 node, u32 input)
	{
		const material::NodeCatalog& catalogue = writer.m_Catalogue;
		const u32 row = catalogue.m_InputBegin[NodeTypeOf(writer, node)] + input;

		return catalogue.m_Sockets.m_Type[row];
	}

	material::SocketType OutputType(const Writer& writer, u32 node, u32 output)
	{
		const material::NodeCatalog& catalogue = writer.m_Catalogue;
		const u32 row = catalogue.m_OutputBegin[NodeTypeOf(writer, node)] + output;

		return catalogue.m_Sockets.m_Type[row];
	}

	material::DefaultType InputDefaultType(const Writer& writer, u32 node, u32 input)
	{
		const material::NodeCatalog& catalogue = writer.m_Catalogue;
		const u32 row = catalogue.m_InputBegin[NodeTypeOf(writer, node)] + input;

		return catalogue.m_Sockets.m_DefaultType[row];
	}

	u32 IncomingLink(const Writer& writer, u32 node, u32 input)
	{
		return writer.m_IncomingLink[writer.m_InputBase[node] + input];
	}

	// The type the MaterialX node declares for this input (the socket type, except the checkerboard's vector2 tiling).
	material::SocketType DeclaredType(const Writer& writer, u32 node, u32 input)
	{
		const material::mtlx::Form form = MappingOf(writer, node).m_Form;

		if (form == material::mtlx::Form::CHECKER && input == CHECKER_SCALE_INPUT)
		{
			return material::SocketType::VEC2;
		}

		return InputType(writer, node, input);
	}

	// <category name type> under `parent`.
	u32 AddTypedElement(Writer& writer, u32 parent, std::string_view category, std::string_view name, std::string_view type)
	{
		const u32 element = material::mtlx::AddElement(writer.m_Document, parent, category, name);
		material::mtlx::SetAttribute(writer.m_Document, element, "type", type);

		return element;
	}

	// <input name type value/> for a typed constant.
	void AddValueInput
	(
		Writer& writer,
		u32 parent,
		std::string_view name,
		material::SocketType type,
		const material::Vec4& value
	)
	{
		const u32 input = AddTypedElement(writer, parent, "input", name, material::mtlx::TypeName(type));
		material::mtlx::SetAttribute
		(
			writer.m_Document,
			input,
			"value",
			material::mtlx::FormatValue(value, material::mtlx::ComponentCount(type))
		);
	}

	void AddFloatInput(Writer& writer, u32 parent, std::string_view name, f32 value)
	{
		AddValueInput
		(
			writer,
			parent,
			name,
			material::SocketType::FLOAT,
			{
				.x = value,
				.y = 0.0f,
				.z = 0.0f,
				.w = 0.0f,
			}
		);
	}

	// <input name type value/> for an input whose value is text ("space", "uaddressmode", "file", "index").
	void AddTextInput(Writer& writer, u32 parent, std::string_view name, std::string_view type, std::string_view value)
	{
		const u32 input = AddTypedElement(writer, parent, "input", name, type);
		material::mtlx::SetAttribute(writer.m_Document, input, "value", value);
	}

	// <input name type nodename/> connected to the element `nodeName`.
	u32 AddLinkedInput(Writer& writer, u32 parent, std::string_view name, std::string_view type, std::string_view nodeName)
	{
		const u32 input = AddTypedElement(writer, parent, "input", name, type);
		material::mtlx::SetAttribute(writer.m_Document, input, "nodename", nodeName);

		return input;
	}

	// The `output` attribute a link from a multioutput node needs (nothing for single-output nodes).
	void SetSourceOutput(Writer& writer, u32 input, const material::DescriptionLink& link)
	{
		if (MappingOf(writer, link.m_FromNode).m_Form == material::mtlx::Form::SEPARATE)
		{
			material::mtlx::SetAttribute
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
		return writer.m_Names[node] + material::mtlx::HELPER_MARK + "convert_" + std::to_string(input);
	}

	// Adds `<convert>` helper nodes for every link whose source type differs from the declared input type: MaterialX
	// connections need identical types where PrismLab's graph broadcasts floats and treats colour and vec3 alike.
	void EmitConversions(Writer& writer, u32 node)
	{
		const u32 nodeType = NodeTypeOf(writer, node);

		for (u32 input = 0; input < writer.m_Catalogue.m_InputCount[nodeType]; ++input)
		{
			const u32 linkIndex = IncomingLink(writer, node, input);

			if (linkIndex == NO_LINK)
			{
				continue;
			}

			const material::DescriptionLink& link = writer.m_Description.m_Links[linkIndex];
			const material::SocketType from = OutputType(writer, link.m_FromNode, link.m_FromOutput);
			const material::SocketType to = DeclaredType(writer, node, input);

			const bool isSameType = material::mtlx::IsSameType(from, to);

			if (isSameType || to == material::SocketType::SURFACE)
			{
				continue;
			}

			const u32 convert = AddTypedElement
			(
				writer,
				writer.m_Document.m_Root,
				"convert",
				ConvertName(writer, node, input),
				material::mtlx::TypeName(to)
			);

			const u32 in =
				AddLinkedInput(writer, convert, "in", material::mtlx::TypeName(from), writer.m_Names[link.m_FromNode]);

			SetSourceOutput(writer, in, link);
		}
	}

	// PrismLab's view direction (surface to camera) as the node `name`: MaterialX's viewdirection (eye to surface),
	// written as `sourceName`, multiplied by -1. Returns the element of `name`.
	u32 EmitViewDirection(Writer& writer, std::string_view name, std::string_view sourceName)
	{
		const u32 root = writer.m_Document.m_Root;
		const u32 source = AddTypedElement(writer, root, material::mtlx::VIEW_DIRECTION_CATEGORY, sourceName, "vector3");

		AddTextInput(writer, source, "space", "string", "world");
		const u32 flip = AddTypedElement(writer, root, "multiply", name, "vector3");
		AddLinkedInput(writer, flip, "in1", "vector3", sourceName);
		AddFloatInput(writer, flip, "in2", material::mtlx::VIEW_FLIP);

		return flip;
	}

	void EmitAttributeHelper(Writer& writer, std::string_view name, material::Attribute attribute)
	{
		switch (attribute)
		{
			case material::Attribute::UV: AddTypedElement(writer, writer.m_Document.m_Root, "texcoord", name, "vector2"); break;
			case material::Attribute::VIEW_DIRECTION: EmitViewDirection(writer, name, std::string(name) + "_raw"); break;
			case material::Attribute::NORMAL:
			case material::Attribute::POSITION:
			case material::Attribute::COUNT:
			default:
			{
				const char* category = attribute == material::Attribute::NORMAL ? "normal" : "position";
				const u32 helper = AddTypedElement(writer, writer.m_Document.m_Root, category, name, "vector3");

				AddTextInput(writer, helper, "space", "string", "world");
				break;
			}
		}
	}

	// The <input> element for input `input` of `node`, written under `parent` as MaterialX input `name`:
	// a link (through the convert helper when the types differ), else the stored or default value.
	// Unlinked inputs whose default is a shader attribute write `attributeNode` when given, else nothing.
	void WriteInput(Writer& writer, u32 parent, u32 node, u32 input, std::string_view name, std::string_view attributeNode = {})
	{
		const material::SocketType declared = DeclaredType(writer, node, input);
		const u32 linkIndex = IncomingLink(writer, node, input);

		if (linkIndex != NO_LINK)
		{
			const material::DescriptionLink& link = writer.m_Description.m_Links[linkIndex];
			const material::SocketType from = OutputType(writer, link.m_FromNode, link.m_FromOutput);
			const bool isSameType = material::mtlx::IsSameType(from, declared);
			const bool isConverted = !isSameType && declared != material::SocketType::SURFACE;
			const std::string source = isConverted
				? ConvertName(writer, node, input)
				: writer.m_Names[link.m_FromNode];
			const u32 element = AddLinkedInput(writer, parent, name, material::mtlx::TypeName(declared), source);

			if (!isConverted)
			{
				SetSourceOutput(writer, element, link);
			}

			return;
		}

		if (InputDefaultType(writer, node, input) == material::DefaultType::ATTRIBUTE)
		{
			if (!attributeNode.empty())
			{
				AddLinkedInput(writer, parent, name, material::mtlx::TypeName(declared), attributeNode);
			}

			return;
		}

		if (declared == material::SocketType::SURFACE)
		{
			return;
		}

		material::Vec4 value = material::EffectiveValue(writer.m_Description, writer.m_Catalogue, node, input);

		const material::SocketType inputType = InputType(writer, node, input);

		if (inputType == material::SocketType::FLOAT && declared != material::SocketType::FLOAT)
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

	// The importer rejects "nan" and "inf" and would drop that position, so a non-finite coordinate is written as 0.
	f32 FiniteCanvasCoordinate(f32 coordinate)
	{
		return std::isfinite(coordinate) ? coordinate : 0.0f;
	}

	// The canvas position of `node` on its element (xpos / ypos in MaterialX node graph editor units).
	void SetPosition(Writer& writer, u32 element, u32 node)
	{
		const material::Vec2 position = writer.m_Description.m_Nodes[node].m_Position;
		material::mtlx::SetAttribute
		(
			writer.m_Document,
			element,
			"xpos",
			material::mtlx::FormatFloat(FiniteCanvasCoordinate(position.x) / material::mtlx::POSITION_UNIT)
		);

		material::mtlx::SetAttribute
		(
			writer.m_Document,
			element,
			"ypos",
			material::mtlx::FormatFloat(FiniteCanvasCoordinate(position.y) / material::mtlx::POSITION_UNIT)
		);
	}

	// The node element of `node` with its canvas position (a non-finite one is reported once, here, and written as 0).
	u32 OpenNode(Writer& writer, u32 node, const char* category, const char* type)
	{
		const u32 element = AddTypedElement(writer, writer.m_Document.m_Root, category, writer.m_Names[node], type);
		const material::Vec2 position = writer.m_Description.m_Nodes[node].m_Position;
		const bool isXFinite = std::isfinite(position.x);
		const bool isYFinite = std::isfinite(position.y);

		if (!isXFinite || !isYFinite)
		{
			writer.m_Report.Add
			(
				material::Severity::WARNING,
				writer.m_Names[node] + ": the canvas position is NaN or infinite; it is written as 0"
			);
		}

		SetPosition(writer, element, node);

		return element;
	}

	void WriteImage(Writer& writer, u32 node)
	{
		const f32 slotValue = material::EffectiveValue(writer.m_Description, writer.m_Catalogue, node, IMAGE_SLOT_INPUT).x;

		if (IncomingLink(writer, node, IMAGE_SLOT_INPUT) != NO_LINK)
		{
			writer.m_Report.Add
			(
				material::Severity::WARNING,
				writer.m_Names[node] + ": the texture slot is read at compile time, a link into it is not exported (slot " +
					material::mtlx::FormatFloat(slotValue) + " written)"
			);
		}

		// clamped as a float first: lround of NaN or of a value beyond long is unspecified
		constexpr f32 LAST_SLOT = static_cast<f32>(TEXTURE_SLOT_COUNT_LIMIT - 1);
		const f32 clampedSlot = std::isfinite(slotValue) ? std::clamp(slotValue, 0.0f, LAST_SLOT) : 0.0f;
		const u32 slot = static_cast<u32>(std::lround(clampedSlot));

		const bool isScaleLinked = IncomingLink(writer, node, IMAGE_SCALE_INPUT) != NO_LINK;
		const f32 scale = material::EffectiveValue(writer.m_Description, writer.m_Catalogue, node, IMAGE_SCALE_INPUT).x;
		const bool isScaled = isScaleLinked || scale != 1.0f;
		const bool isUvLinked = IncomingLink(writer, node, IMAGE_UV_INPUT) != NO_LINK;
		const std::string scaleName = writer.m_Names[node] + material::mtlx::HELPER_MARK + "uvscale";
		const std::string uvName = writer.m_Names[node] + material::mtlx::HELPER_MARK + "attr_uv";
		EmitConversions(writer, node);

		if (isScaled)
		{
			if (!isUvLinked)
			{
				EmitAttributeHelper(writer, uvName, material::Attribute::UV);
			}

			const u32 multiply = AddTypedElement(writer, writer.m_Document.m_Root, "multiply", scaleName, "vector2");

			WriteInput(writer, multiply, node, IMAGE_UV_INPUT, "in1", uvName);
			WriteInput(writer, multiply, node, IMAGE_SCALE_INPUT, "in2");
		}

		const material::mtlx::NodeTypeMapping& mapping = MappingOf(writer, node);
		const u32 image = OpenNode(writer, node, mapping.m_Category, mapping.m_Type);
		AddTextInput
		(
			writer,
			image,
			"file",
			"filename",
			material::mtlx::TEXTURE_FILE_PREFIX + std::to_string(slot) + material::mtlx::TEXTURE_FILE_SUFFIX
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

	void WriteGeometryNode(Writer& writer, u32 node, const material::mtlx::NodeTypeMapping& mapping)
	{
		if (std::string_view(mapping.m_Category) == material::mtlx::VIEW_DIRECTION_CATEGORY)
		{
			const std::string sourceName = writer.m_Names[node] + material::mtlx::HELPER_MARK + "raw";
			const u32 flip = EmitViewDirection(writer, writer.m_Names[node], sourceName);
			SetPosition(writer, flip, node);

			return;
		}

		const u32 element = OpenNode(writer, node, mapping.m_Category, mapping.m_Type);
		AddTextInput(writer, element, "space", "string", "world");
	}

	void WriteCheckerNode(Writer& writer, u32 node, const material::mtlx::NodeTypeMapping& mapping)
	{
		// MaterialX paints the tile at the origin (even floor(u) + floor(v)) with color2: the dark one, as in Compiler.cpp.
		EmitConversions(writer, node);
		const u32 element = OpenNode(writer, node, mapping.m_Category, mapping.m_Type);
		AddValueInput
		(
			writer,
			element,
			"color1",
			material::SocketType::COLOR,
			{
				.x = material::mtlx::CHECKER_LIGHT,
				.y = material::mtlx::CHECKER_LIGHT,
				.z = material::mtlx::CHECKER_LIGHT,
				.w = 0.0f,
			}
		);

		AddValueInput
		(
			writer,
			element,
			"color2",
			material::SocketType::COLOR,
			{
				.x = material::mtlx::CHECKER_DARK,
				.y = material::mtlx::CHECKER_DARK,
				.z = material::mtlx::CHECKER_DARK,
				.w = 0.0f,
			}
		);

		WriteInput(writer, element, node, CHECKER_UV_INPUT, mapping.InputName(CHECKER_UV_INPUT));

		WriteInput(writer, element, node, CHECKER_SCALE_INPUT, mapping.InputName(CHECKER_SCALE_INPUT));

		AddValueInput(writer, element, "uvoffset", material::SocketType::VEC2, {});
	}

	void WriteFresnelNode(Writer& writer, u32 node, const material::mtlx::NodeTypeMapping& mapping, u32 nodeType)
	{
		const u32 firstInput = writer.m_Catalogue.m_InputBegin[nodeType];
		const std::string normalName = writer.m_Names[node] + material::mtlx::HELPER_MARK + "attr_normal";
		const std::string viewName = writer.m_Names[node] + material::mtlx::HELPER_MARK + "attr_view";
		const material::SocketTable& sockets = writer.m_Catalogue.m_Sockets;
		const material::Attribute normalAttribute = sockets.m_Attribute[firstInput + 1];
		const material::Attribute viewAttribute = sockets.m_Attribute[firstInput + 2];
		EmitConversions(writer, node);

		if (IncomingLink(writer, node, 1) == NO_LINK)
		{
			EmitAttributeHelper(writer, normalName, normalAttribute);
		}

		if (IncomingLink(writer, node, 2) == NO_LINK)
		{
			EmitAttributeHelper(writer, viewName, viewAttribute);
		}

		const u32 element = OpenNode(writer, node, mapping.m_Category, mapping.m_Type);
		WriteInput(writer, element, node, 0, mapping.InputName(0));
		WriteInput(writer, element, node, 1, mapping.InputName(1), normalName);
		WriteInput(writer, element, node, 2, mapping.InputName(2), viewName);
	}

	void WriteSurfaceNode(Writer& writer, u32 node, const material::mtlx::NodeTypeMapping& mapping)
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
		const material::mtlx::NodeTypeMapping& mapping = MappingOf(writer, node);
		const u32 nodeType = NodeTypeOf(writer, node);

		switch (mapping.m_Form)
		{
			case material::mtlx::Form::CONSTANT:
			{
				EmitConversions(writer, node);
				const u32 element = OpenNode(writer, node, mapping.m_Category, mapping.m_Type);
				WriteInput(writer, element, node, 0, mapping.InputName(0));
				break;
			}
			case material::mtlx::Form::TEXCOORD:
			{
				const u32 element = OpenNode(writer, node, mapping.m_Category, mapping.m_Type);
				AddTextInput(writer, element, "index", "integer", "0");
				break;
			}
			case material::mtlx::Form::GEOMETRY: WriteGeometryNode(writer, node, mapping); break;
			case material::mtlx::Form::DIRECT:
			case material::mtlx::Form::SEPARATE:
			{
				EmitConversions(writer, node);
				const u32 element = OpenNode(writer, node, mapping.m_Category, mapping.m_Type);

				for (u32 input = 0; input < writer.m_Catalogue.m_InputCount[nodeType]; ++input)
				{
					WriteInput(writer, element, node, input, mapping.InputName(input));
				}

				break;
			}
			case material::mtlx::Form::CLAMP:
			{
				EmitConversions(writer, node);
				const u32 element = OpenNode(writer, node, mapping.m_Category, mapping.m_Type);
				WriteInput(writer, element, node, 0, mapping.InputName(0));
				AddFloatInput(writer, element, "low", 0.0f);
				AddFloatInput(writer, element, "high", 1.0f);
				break;
			}
			case material::mtlx::Form::IMAGE: WriteImage(writer, node); break;
			case material::mtlx::Form::CHECKER: WriteCheckerNode(writer, node, mapping); break;
			case material::mtlx::Form::FRESNEL: WriteFresnelNode(writer, node, mapping, nodeType); break;
			case material::mtlx::Form::SURFACE: WriteSurfaceNode(writer, node, mapping); break;
			case material::mtlx::Form::OUTPUT:
			{
				// import refuses a material whose surface is not fed: say so while the graph can still be wired
				if (IncomingLink(writer, node, 0) == NO_LINK)
				{
					writer.m_Report.Add
					(
						material::Severity::WARNING,
						"MaterialX export: nothing is wired to the material output; PrismLab cannot import this file"
					);
				}

				const u32 element = OpenNode(writer, node, mapping.m_Category, mapping.m_Type);
				WriteInput(writer, element, node, 0, mapping.InputName(0));
				break;
			}
			case material::mtlx::Form::NONE:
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
		material::mtlx::Document& document = writer.m_Document;
		const u32 root = document.m_Root;
		const u32 fresnelType = material::mtlx::FindNodeTypeByForm(writer.m_Catalogue, material::mtlx::Form::FRESNEL);
		const u32 comment = material::mtlx::AddElement(document, root, material::mtlx::COMMENT_CATEGORY, "");
		material::mtlx::SetAttribute
		(
			document,
			comment,
			material::mtlx::COMMENT_TEXT_ATTRIBUTE,
			" PrismLab Fresnel (Schlick from the index of refraction) as a nodedef with a standard-node nodegraph "
		);

		const u32 definition = material::mtlx::AddElement(document, root, "nodedef", material::mtlx::FRESNEL_NODEDEF);
		material::mtlx::SetAttribute
		(
			document,
			definition,
			"node",
			material::mtlx::MappingFor(writer.m_Catalogue, fresnelType).m_Category
		);

		AddFloatInput(writer, definition, "ior", 1.5f);
		const u32 normal = AddTypedElement(writer, definition, "input", "normal", "vector3");
		material::mtlx::SetAttribute(document, normal, "defaultgeomprop", "Nworld");
		const u32 view = AddTypedElement(writer, definition, "input", "view", "vector3");
		material::mtlx::SetAttribute(document, view, "value", "0, 0, 1");
		const u32 out = AddTypedElement(writer, definition, "output", "out", "float");
		material::mtlx::SetAttribute(document, out, "default", "0");

		const u32 graph = material::mtlx::AddElement(document, root, "nodegraph", material::mtlx::FRESNEL_NODEGRAPH);
		material::mtlx::SetAttribute(document, graph, "nodedef", material::mtlx::FRESNEL_NODEDEF);

		return graph;
	}

	// nodedef + nodegraph that implement prism_fresnel with standard nodes (the Schlick term of Compiler.cpp):
	//   f0 = ((ior - 1) / (ior + 1))^2;  result = f0 + (1 - f0) * (1 - clamp(dot(normal, view), 0, 1))^5
	void WriteFresnelDefinition(Writer& writer)
	{
		material::mtlx::Document& document = writer.m_Document;

		const u32 graph = AddFresnelDefinitionElements(writer);
		auto addOperand = [&](u32 node, const char* input, const char* type, const Operand& operand)
		{
			if (operand.m_Interface)
			{
				const u32 element = AddTypedElement(writer, node, "input", input, type);
				material::mtlx::SetAttribute(document, element, "interfacename", operand.m_Interface);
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

		auto binary = [&]
		(
			const char* category,
			const char* name,
			const Operand& first,
			const Operand& second,
			const char* operandType = "float"
		)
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
		binary("dotproduct", "cosine_raw", interfaceName("normal"), interfaceName("view"), "vector3");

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
		material::mtlx::SetAttribute(document, output, "nodename", "result");
	}

	// Names, mappings and incoming links of the description; false (reported) when a node kind or a link is invalid.
	bool IndexWriter(Writer& writer)
	{
		const material::MaterialDescription& description = writer.m_Description;
		const material::NodeCatalog& catalogue = writer.m_Catalogue;
		material::Report& report = writer.m_Report;

		const u32 nodeCount = static_cast<u32>(description.m_Nodes.size());
		writer.m_Names.resize(nodeCount);
		writer.m_Mapping.resize(nodeCount);
		writer.m_InputBase.resize(nodeCount);
		u32 inputTotal = 0;

		for (u32 node = 0; node < nodeCount; ++node)
		{
			const u32 nodeType = description.m_Nodes[node].m_Type;

			if (nodeType >= catalogue.Count())
			{
				report.Add
				(
					material::Severity::ERROR,
					"MaterialX export: node " + std::to_string(node) + " has an invalid kind"
				);

				return false;
			}

			writer.m_Names[node] = catalogue.m_Name[nodeType] + "_" + std::to_string(node);
			writer.m_Mapping[node] = material::mtlx::MappingFor(catalogue, nodeType);
			writer.m_InputBase[node] = inputTotal;
			inputTotal += catalogue.m_InputCount[nodeType];

			if (writer.m_Mapping[node].m_Form == material::mtlx::Form::NONE)
			{
				report.Add
				(
					material::Severity::WARNING,
					"node " + writer.m_Names[node] + " (" + catalogue.m_Name[nodeType] +
						") has no MaterialX equivalent: not exported, links through it are cut"
				);
			}
		}

		writer.m_IncomingLink.assign(inputTotal, NO_LINK);

		for (u32 i = 0; i < description.m_Links.size(); ++i)
		{
			const material::DescriptionLink& link = description.m_Links[i];

			if (link.m_FromNode >= nodeCount ||
				link.m_ToNode >= nodeCount ||
				link.m_FromOutput >= catalogue.m_OutputCount[description.m_Nodes[link.m_FromNode].m_Type] ||
				link.m_ToInput >= catalogue.m_InputCount[description.m_Nodes[link.m_ToNode].m_Type])
			{
				report.Add
				(
					material::Severity::ERROR,
					"MaterialX export: link " + std::to_string(i) + " refers to a node or socket that does not exist"
				);

				return false;
			}

			if (writer.m_Mapping[link.m_FromNode].m_Form == material::mtlx::Form::NONE ||
				writer.m_Mapping[link.m_ToNode].m_Form == material::mtlx::Form::NONE)
			{
				continue; // already reported with the node
			}

			writer.m_IncomingLink[writer.m_InputBase[link.m_ToNode] + link.m_ToInput] = i;
		}

		return true;
	}

	// The importer rejects "nan" and "inf", so a non-finite typed value would write a file PrismLab cannot read back.
	// NaN becomes 0 and an infinity the largest float; each one is reported.
	void ReplaceNonFiniteComponent(f32& component, const material::DescriptionValue& value, material::Report& report)
	{
		if (std::isfinite(component))
		{
			return;
		}

		const f32 largest = std::numeric_limits<f32>::max();
		component = std::isnan(component) ? 0.0f : std::copysign(largest, component);

		report.Add
		(
			material::Severity::WARNING,
			"MaterialX export: input " + std::to_string(value.m_Input) + " of node " +
				std::to_string(value.m_Node) +
				" holds a value that is NaN or infinite; " +
				"it is written as " + material::mtlx::FormatFloat(component)
		);
	}

	void ReplaceNonFiniteValues(material::MaterialDescription& description, material::Report& report)
	{
		for (material::DescriptionValue& value : description.m_Values)
		{
			f32* const components[] = { &value.m_Value.x, &value.m_Value.y, &value.m_Value.z, &value.m_Value.w };

			for (f32* component : components)
			{
				ReplaceNonFiniteComponent(*component, value, report);
			}
		}
	}

	bool HasNonFiniteValue(const material::MaterialDescription& description)
	{
		return std::any_of
		(
			description.m_Values.begin(),
			description.m_Values.end(),
			[](const material::DescriptionValue& value)
			{
				const bool isXFinite = std::isfinite(value.m_Value.x);
				const bool isYFinite = std::isfinite(value.m_Value.y);
				const bool isZFinite = std::isfinite(value.m_Value.z);
				const bool isWFinite = std::isfinite(value.m_Value.w);

				return !(isXFinite && isYFinite && isZFinite && isWFinite);
			}
		);
	}
} // namespace

namespace material
{

	bool ExportMaterialX
	(
		const material::MaterialDescription& description,
		const material::NodeCatalog& catalogue,
		std::string& text,
		material::Report& report
	)
	{
		text.clear();

		if (catalogue.Count() == 0)
		{
			report.Add(material::Severity::ERROR, "MaterialX export: the node catalogue is empty");

			return false;
		}

		// a copy only when a value has to change; the writer keeps a reference to the one it is given
		material::MaterialDescription finiteDescription;
		const bool hasNonFinite = HasNonFiniteValue(description);

		if (hasNonFinite)
		{
			finiteDescription = description;
			ReplaceNonFiniteValues(finiteDescription, report);
		}

		Writer writer
		{
			.m_Description = hasNonFinite ? finiteDescription : description,
			.m_Catalogue = catalogue,
			.m_Report = report,
			.m_Document = material::mtlx::MakeDocument(),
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

		material::mtlx::SetAttribute(writer.m_Document, writer.m_Document.m_Root, "colorspace", "lin_rec709");
		const bool hasFresnel = std::any_of
		(
			writer.m_Mapping.begin(),
			writer.m_Mapping.end(),
			[](const material::mtlx::NodeTypeMapping& mapping)
			{
				return mapping.m_Form == material::mtlx::Form::FRESNEL;
			}
		);

		if (hasFresnel)
		{
			WriteFresnelDefinition(writer);
		}

		// import needs a surface, or an output fed by one; WriteNode warns about an output that is not wired
		const bool hasSurface = std::any_of
		(
			writer.m_Mapping.begin(),
			writer.m_Mapping.end(),
			[](const material::mtlx::NodeTypeMapping& mapping)
			{
				return mapping.m_Form == material::mtlx::Form::SURFACE || mapping.m_Form == material::mtlx::Form::OUTPUT;
			}
		);

		if (!hasSurface)
		{
			report.Add
			(
				material::Severity::WARNING,
				"MaterialX export: the graph has no surface; PrismLab cannot import this file"
			);
		}

		for (u32 node = 0; node < nodeCount; ++node)
		{
			if (writer.m_Mapping[node].m_Form != material::mtlx::Form::NONE)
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
