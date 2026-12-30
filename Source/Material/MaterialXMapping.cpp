// Source/Material/MaterialXMapping.cpp
// The kind table and value text helpers shared by the MaterialX reader and writer (MaterialXMapping.h), plus the Report
// type, AreEquivalent, DescribeGraph, BuildGraph and the sample material.

#include "Material/MaterialXMapping.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace material
{
	void Report::Add(Severity severity, std::string text)
	{
		m_Messages.push_back({ .m_Severity = severity, .m_Text = std::move(text) });
	}

	u32 Report::Count(Severity severity) const
	{
		u32 count = 0;

		for (const Message& message : m_Messages)
		{
			count += message.m_Severity == severity ? 1u : 0u;
		}

		return count;
	}
} // namespace material

namespace
{

	constexpr int MAX_FLOAT_DIGITS = 9;

	// What one output of a bypassed node stands for: an output further up, a constant, or a geometry attribute.
	struct BypassSource
	{
		enum class Type : u8
		{
			OUTPUT,
			CONSTANT,
			ATTRIBUTE,
		};

		Type m_Type = Type::OUTPUT;
		u32 m_Node = 0; // OUTPUT: the node and output the consumer links to
		u32 m_Output = 0;
		material::Vec4 m_Value{}; // CONSTANT
		bool m_IsScalar = false; // CONSTANT: only x counts and a wider consumer repeats it
		material::Attribute m_Attribute{}; // ATTRIBUTE
	};

	// The link into input `input` of node `node`, null when it has none.
	const material::DescriptionLink* FindInputLink(std::span<const material::DescriptionLink> links, u32 node, u32 input)
	{
		for (const material::DescriptionLink& link : links)
		{
			if (link.m_ToNode == node && link.m_ToInput == input)
			{
				return &link;
			}
		}

		return nullptr;
	}

	// The link into the first linked input of `node` that has the type `valueType`. Without one: null, and
	// `unlinkedInput` is the first input of that type that has a value (INVALID_TYPE when there is none).
	const material::DescriptionLink* FindPassedLink
	(
		std::span<const material::DescriptionLink> links,
		const material::NodeCatalog& catalogue,
		u32 nodeType,
		u32 node,
		material::ValueType valueType,
		u32& unlinkedInput
	)
	{
		unlinkedInput = material::INVALID_TYPE;

		for (u32 input = 0; input < catalogue.m_InputCount[nodeType]; ++input)
		{
			const u32 inputRow = catalogue.m_InputBegin[nodeType] + input;

			if (material::ValueTypeOf(catalogue.m_Sockets.m_Type[inputRow]) != valueType)
			{
				continue;
			}

			if (catalogue.m_Sockets.m_Name[inputRow] == material::BLEND_FACTOR_INPUT)
			{
				continue;
			}

			const material::DescriptionLink* linked = FindInputLink(links, node, input);

			if (linked != nullptr)
			{
				return linked;
			}

			const bool hasValue = catalogue.m_Sockets.m_DefaultType[inputRow] != material::DefaultType::LINK_REQUIRED;

			if (hasValue && unlinkedInput == material::INVALID_TYPE)
			{
				unlinkedInput = input;
			}
		}

		return nullptr;
	}

	// The same choice as Compiler.cpp FindBypassValue, followed up through every bypassed node: the first linked input of the
	// output's value type, else the first unlinked one that has a value, else the node evaluates normally.
	BypassSource FindBypassSource
	(
		const material::MaterialDescription& description,
		std::span<const material::DescriptionLink> links,
		const material::NodeCatalog& catalogue,
		std::span<const u8> isBypassedByNode,
		u32 node,
		u32 output
	)
	{
		BypassSource source{ .m_Node = node, .m_Output = output };

		// a description from a graph has no cycles; the bound keeps a hand-built one from looping
		for (size_t step = 0; step < description.m_Nodes.size(); ++step)
		{
			const bool isBypassed = source.m_Node < isBypassedByNode.size() && isBypassedByNode[source.m_Node] != 0;

			if (!isBypassed)
			{
				return source;
			}

			const u32 nodeType = description.m_Nodes[source.m_Node].m_Type;
			const u32 outputRow = catalogue.m_OutputBegin[nodeType] + source.m_Output;
			const material::ValueType valueType = material::ValueTypeOf(catalogue.m_Sockets.m_Type[outputRow]);
			u32 unlinkedInput = material::INVALID_TYPE;
			const material::DescriptionLink* linked =
				FindPassedLink(links, catalogue, nodeType, source.m_Node, valueType, unlinkedInput);

			if (linked != nullptr)
			{
				source.m_Node = linked->m_FromNode;
				source.m_Output = linked->m_FromOutput;

				continue;
			}

			if (unlinkedInput == material::INVALID_TYPE)
			{
				return source;
			}

			const u32 inputRow = catalogue.m_InputBegin[nodeType] + unlinkedInput;

			if (catalogue.m_Sockets.m_DefaultType[inputRow] == material::DefaultType::ATTRIBUTE)
			{
				source.m_Type = BypassSource::Type::ATTRIBUTE;
				source.m_Attribute = catalogue.m_Sockets.m_Attribute[inputRow];

				return source;
			}

			source.m_Type = BypassSource::Type::CONSTANT;
			source.m_Value = material::EffectiveValue(description, catalogue, source.m_Node, unlinkedInput);
			source.m_IsScalar = catalogue.m_Sockets.m_Type[inputRow] == material::SocketType::FLOAT;

			return source;
		}

		return source;
	}

} // namespace

namespace
{
	bool IsValueSeparator(char c)
	{
		return c == ' ' || c == ',' || c == '\t' || c == '\n' || c == '\r';
	}

	// The first index from `begin` that is not a value separator (text.size() when there is none).
	size_t SkipValueSeparators(std::string_view text, size_t begin)
	{
		size_t cursor = begin;

		for (;;)
		{
			if (cursor >= text.size())
			{
				return cursor;
			}

			const bool isSeparator = IsValueSeparator(text[cursor]);

			if (!isSeparator)
			{
				return cursor;
			}

			++cursor;
		}
	}

	// The first index from `begin` that is a value separator (text.size() when there is none).
	size_t FindValueEnd(std::string_view text, size_t begin)
	{
		size_t end = begin;

		for (;;)
		{
			if (end >= text.size())
			{
				return end;
			}

			const bool isSeparator = IsValueSeparator(text[end]);

			if (isSeparator)
			{
				return end;
			}

			++end;
		}
	}
} // namespace

namespace material::mtlx
{
	const char* NodeTypeMapping::InputName(u32 index) const
	{
		return m_Catalogue->m_Sockets.m_MaterialXName[m_Catalogue->m_InputBegin[m_NodeType] + index].c_str();
	}

	const char* NodeTypeMapping::OutputName(u32 index) const
	{
		return m_Catalogue->m_Sockets
			.m_MaterialXName[m_Catalogue->m_OutputBegin[m_NodeType] + index]
			.c_str();
	}

	NodeTypeMapping MappingFor(const material::NodeCatalog& catalogue, u32 nodeType)
	{
		NodeTypeMapping mapping;
		mapping.m_Catalogue = &catalogue;
		mapping.m_NodeType = nodeType;

		const u32 typeCount = catalogue.Count();
		bool hasCategory = false;

		if (nodeType < typeCount)
		{
			hasCategory = !catalogue.m_MaterialXCategory[nodeType].empty();
		}

		if (hasCategory)
		{
			mapping.m_Form = catalogue.m_MaterialXForm[nodeType];
			mapping.m_Category = catalogue.m_MaterialXCategory[nodeType].c_str();
			mapping.m_Type = catalogue.m_MaterialXType[nodeType].c_str();
		}

		return mapping;
	}

	u32 FindNodeTypeByForm(const material::NodeCatalog& catalogue, Form form)
	{
		for (u32 nodeType = 0; nodeType < catalogue.Count(); ++nodeType)
		{
			const bool hasCategory = catalogue.m_MaterialXCategory[nodeType].size() != 0;

			if (hasCategory && catalogue.m_MaterialXForm[nodeType] == form)
			{
				return nodeType;
			}
		}

		return INVALID_TYPE;
	}

	const char* TypeName(SocketType type)
	{
		switch (type)
		{
			case SocketType::FLOAT: return "float";
			case SocketType::VEC2: return "vector2";
			case SocketType::VEC3: return "vector3";
			case SocketType::COLOR: return "color3";
			case SocketType::SURFACE: return "surfaceshader";
			case SocketType::COUNT:
			default: return "float";
		}
	}

	u32 ComponentCount(SocketType type)
	{
		switch (type)
		{
			case SocketType::FLOAT: return 1;
			case SocketType::VEC2: return 2;
			case SocketType::VEC3:
			case SocketType::COLOR: return 3;
			case SocketType::SURFACE:
			case SocketType::COUNT:
			default: return 0;
		}
	}

	std::string FormatFloat(f32 value)
	{
		if (value == 0.0f)
		{
			return "0"; // also covers -0
		}

		// The shortest text that reads back as the same float (at most 9 significant digits).
		char buffer[32];

		for (int digits = 1; digits <= MAX_FLOAT_DIGITS; ++digits)
		{
			std::snprintf(buffer, sizeof(buffer), "%.*g", digits, static_cast<double>(value));

			if (std::strtof(buffer, nullptr) == value)
			{
				break;
			}
		}

		return buffer;
	}

	std::string FormatValue(const material::Vec4& value, u32 componentCount)
	{
		const f32 components[3] = { value.x, value.y, value.z };
		std::string text;

		for (u32 i = 0; i < componentCount && i < 3; ++i)
		{
			text += (i ? ", " : "") + FormatFloat(components[i]);
		}

		return text;
	}

	bool ParseFiniteFloat(std::string_view token, f32& number)
	{
		// strtof, not std::from_chars: libc++ before 20 (zig and the OHOS NDK) has no floating-point from_chars (same
		// reason as Source/Reflect/JSON.cpp). strtof would also take leading spaces, hex floats, "inf" and "nan", so the
		// token is first limited to the characters of a plain decimal number; the engine never calls setlocale, so the
		// decimal point is '.'. A result that overflows to infinity is refused as well.
		constexpr u32 MAX_NUMBER_LENGTH = 63;

		const size_t tokenLength = token.size();

		if (tokenLength == 0 || tokenLength > MAX_NUMBER_LENGTH)
		{
			return false;
		}

		for (const char character : token)
		{
			const bool isDigit = character >= '0' && character <= '9';
			const bool isSignOrPoint = character == '+' || character == '-' || character == '.';

			if (!isDigit && !isSignOrPoint && character != 'e' && character != 'E')
			{
				return false;
			}
		}

		char buffer[MAX_NUMBER_LENGTH + 1];
		std::memcpy(buffer, token.data(), tokenLength);
		buffer[tokenLength] = '\0';
		char* end = nullptr;
		const f32 parsed = std::strtof(buffer, &end);

		const bool isParsedFinite = std::isfinite(parsed);

		if (end != buffer + tokenLength || !isParsedFinite)
		{
			return false;
		}

		number = parsed;

		return true;
	}

	bool ParseBoolean(std::string_view text, f32& number)
	{
		if (text == "true")
		{
			number = 1.0f;

			return true;
		}

		if (text == "false")
		{
			number = 0.0f;

			return true;
		}

		return false;
	}

	bool ParseValue(std::string_view text, u32 componentCount, material::Vec4& value)
	{
		f32 components[4] = {};
		u32 count = 0;
		size_t cursor = 0;

		while (cursor < text.size())
		{
			cursor = SkipValueSeparators(text, cursor);

			if (cursor >= text.size())
			{
				break;
			}

			const size_t end = FindValueEnd(text, cursor);

			if (count >= 4)
			{
				return false;
			}

			const bool isParsed = ParseFiniteFloat(text.substr(cursor, end - cursor), components[count]);

			if (!isParsed)
			{
				return false;
			}

			++count;
			cursor = end;
		}

		if (count != componentCount)
		{
			return false;
		}

		value =
		{
			.x = components[0],
			.y = components[1],
			.z = components[2],
			.w = components[3],
		};

		return true;
	}

	bool IsSameType(SocketType from, SocketType to)
	{
		return from == to;
	}
} // namespace material::mtlx

namespace material
{
	material::Vec4 EffectiveValue
	(
		const material::MaterialDescription& description,
		const material::NodeCatalog& catalogue,
		u32 node,
		u32 input
	)
	{
		// the last of several values for one input wins, as when BuildGraph applies them in order
		for (auto value = description.m_Values.rbegin(); value != description.m_Values.rend(); ++value)
		{
			if (value->m_Node == node && value->m_Input == input)
			{
				return value->m_Value;
			}
		}

		// a node, type or input that does not exist has no value: zero, not an out-of-range read
		const u64 nodeCount = description.m_Nodes.size();

		if (node >= nodeCount)
		{
			return {};
		}

		const u32 type = description.m_Nodes[node].m_Type;
		const u64 typeCount = catalogue.Count();

		if (type >= typeCount)
		{
			return {};
		}

		if (input >= catalogue.m_InputCount[type])
		{
			return {};
		}

		const u32 nodeType = description.m_Nodes[node].m_Type;

		return catalogue.m_Sockets.m_Default[catalogue.m_InputBegin[nodeType] + input];
	}

} // namespace material

namespace
{
	// Whether input `input` of node `node` has the same effective value in both descriptions, within `tolerance`
	// per component (only the components of the socket's type are compared).
	bool AreInputValuesEqual
	(
		const material::MaterialDescription& first,
		const material::MaterialDescription& second,
		const material::NodeCatalog& catalogue,
		u32 node,
		u32 input,
		f32 tolerance
	)
	{
		const u32 nodeType = first.m_Nodes[node].m_Type;
		const u32 socket = catalogue.m_InputBegin[nodeType] + input;
		const material::Vec4 a = material::EffectiveValue(first, catalogue, node, input);
		const material::Vec4 b = material::EffectiveValue(second, catalogue, node, input);
		const f32 componentsA[3] = { a.x, a.y, a.z };
		const f32 componentsB[3] = { b.x, b.y, b.z };

		for (u32 c = 0; c < material::mtlx::ComponentCount(catalogue.m_Sockets.m_Type[socket]); ++c)
		{
			if (std::fabs(componentsA[c] - componentsB[c]) > tolerance)
			{
				return false;
			}
		}

		return true;
	}

	std::vector<material::DescriptionLink> SortedLinks(const material::MaterialDescription& description)
	{
		std::vector<material::DescriptionLink> links = description.m_Links;
		std::sort
		(
			links.begin(),
			links.end(),
			[](const material::DescriptionLink& a, const material::DescriptionLink& b)
			{
				return std::tie(a.m_ToNode, a.m_ToInput, a.m_FromNode, a.m_FromOutput) <
					std::tie(b.m_ToNode, b.m_ToInput, b.m_FromNode, b.m_FromOutput);
			}
		);

		return links;
	}

	// Empty when the two sorted link lists are equal, else a description of the first difference.
	std::string FindLinkDifference
	(
		const std::vector<material::DescriptionLink>& linksA,
		const std::vector<material::DescriptionLink>& linksB
	)
	{
		if (linksA.size() != linksB.size())
		{
			return std::string("link count " + std::to_string(linksA.size()) + " vs " + std::to_string(linksB.size()));
		}

		for (size_t i = 0; i < linksA.size(); ++i)
		{
			if (std::tie(linksA[i].m_ToNode, linksA[i].m_ToInput, linksA[i].m_FromNode, linksA[i].m_FromOutput) !=
				std::tie(linksB[i].m_ToNode, linksB[i].m_ToInput, linksB[i].m_FromNode, linksB[i].m_FromOutput))
			{
				return std::string
				(
					"link into node " + std::to_string(linksA[i].m_ToNode) + " input " + std::to_string(linksA[i].m_ToInput) +
					" differs"
				);
			}
		}

		return std::string();
	}

	// Empty when every unlinked value input of node `node` is equal within `tolerance`, else a description of the first
	// difference.
	std::string FindNodeValueDifference
	(
		const material::MaterialDescription& first,
		const material::MaterialDescription& second,
		const material::NodeCatalog& catalogue,
		const std::vector<material::DescriptionLink>& linksA,
		u32 node,
		f32 tolerance
	)
	{
		const u32 nodeType = first.m_Nodes[node].m_Type;

		for (u32 input = 0; input < catalogue.m_InputCount[nodeType]; ++input)
		{
			const u32 socket = catalogue.m_InputBegin[nodeType] + input;

			if (catalogue.m_Sockets.m_DefaultType[socket] != material::DefaultType::VALUE)
			{
				continue;
			}

			const bool isLinked = std::any_of
			(
				linksA.begin(),
				linksA.end(),
				[&](const material::DescriptionLink& link)
				{
					return link.m_ToNode == node && link.m_ToInput == input;
				}
			);

			if (isLinked)
			{
				continue;
			}

			const bool isEqual = AreInputValuesEqual(first, second, catalogue, node, input, tolerance);

			if (!isEqual)
			{
				return std::string("value of node " + std::to_string(node) + " input " + std::to_string(input) + " differs");
			}
		}

		return std::string();
	}

	// Empty when every unlinked value input is equal within `tolerance`, else a description of the first difference.
	std::string FindValueDifference
	(
		const material::MaterialDescription& first,
		const material::MaterialDescription& second,
		const material::NodeCatalog& catalogue,
		const std::vector<material::DescriptionLink>& linksA,
		f32 tolerance
	)
	{
		for (u32 node = 0; node < first.m_Nodes.size(); ++node)
		{
			const std::string difference = FindNodeValueDifference(first, second, catalogue, linksA, node, tolerance);

			if (!difference.empty())
			{
				return difference;
			}
		}

		return std::string();
	}
} // namespace

namespace material
{

	void ApplyBypass
	(
		material::MaterialDescription& description,
		const material::NodeCatalog& catalogue,
		std::span<const u8> isBypassedByNode,
		material::Report& report
	)
	{
		const std::vector<material::DescriptionLink> links = std::move(description.m_Links);
		description.m_Links.clear();

		for (const material::DescriptionLink& link : links)
		{
			const BypassSource source =
				FindBypassSource(description, links, catalogue, isBypassedByNode, link.m_FromNode, link.m_FromOutput);

			if (source.m_Type == BypassSource::Type::OUTPUT)
			{
				description.m_Links.push_back
				(
					{
						.m_FromNode = source.m_Node,
						.m_FromOutput = source.m_Output,
						.m_ToNode = link.m_ToNode,
						.m_ToInput = link.m_ToInput,
					}
				);

				continue;
			}

			const u32 consumerType = description.m_Nodes[link.m_ToNode].m_Type;
			const u32 consumerRow = catalogue.m_InputBegin[consumerType] + link.m_ToInput;
			const material::DefaultType consumerDefault = catalogue.m_Sockets.m_DefaultType[consumerRow];

			if (source.m_Type == BypassSource::Type::CONSTANT && consumerDefault == material::DefaultType::VALUE)
			{
				const material::Vec4 passed = source.m_Value;
				const material::Vec4 repeated{ passed.x, passed.x, passed.x, passed.x };

				// the passed value takes the place of what the linked input had stored: one value per input
				std::erase_if
				(
					description.m_Values,
					[&link](const material::DescriptionValue& value)
					{
						return value.m_Node == link.m_ToNode && value.m_Input == link.m_ToInput;
					}
				);

				description.m_Values.push_back
				(
					{
						.m_Node = link.m_ToNode,
						.m_Input = link.m_ToInput,
						.m_Value = source.m_IsScalar ? repeated : passed,
					}
				);

				continue;
			}

			// an unlinked input reads its own geometry default, so the same attribute needs no link
			const bool isSameAttribute = source.m_Type == BypassSource::Type::ATTRIBUTE &&
				consumerDefault == material::DefaultType::ATTRIBUTE &&
				catalogue.m_Sockets.m_Attribute[consumerRow] == source.m_Attribute;

			if (!isSameAttribute)
			{
				report.Add
				(
					material::Severity::WARNING,
					"bypass: " + catalogue.m_Name[consumerType] + "." + catalogue.m_Sockets.m_Name[consumerRow] +
						" cannot take the value passed through a bypassed node; it is left unlinked"
				);
			}
		}
	}

	bool AreEquivalent
	(
		const material::MaterialDescription& first,
		const material::MaterialDescription& second,
		const material::NodeCatalog& catalogue,
		f32 tolerance,
		std::string* difference
	)
	{
		auto fail = [&](std::string text)
		{
			if (difference)
			{
				*difference = std::move(text);
			}

			return false;
		};

		if (first.m_Nodes.size() != second.m_Nodes.size())
		{
			return fail("node count " + std::to_string(first.m_Nodes.size()) + " vs " + std::to_string(second.m_Nodes.size()));
		}

		for (size_t i = 0; i < first.m_Nodes.size(); ++i)
		{
			if (first.m_Nodes[i].m_Type != second.m_Nodes[i].m_Type)
			{
				return fail("node " + std::to_string(i) + " has a different kind");
			}

			if (first.m_Nodes[i].m_Type >= catalogue.Count())
			{
				return fail("node " + std::to_string(i) + " has a kind outside the catalogue");
			}
		}

		const std::vector<material::DescriptionLink> linksA = SortedLinks(first);
		const std::vector<material::DescriptionLink> linksB = SortedLinks(second);

		std::string text = FindLinkDifference(linksA, linksB);

		if (!text.empty())
		{
			return fail(text);
		}

		text = FindValueDifference(first, second, catalogue, linksA, tolerance);

		if (!text.empty())
		{
			return fail(text);
		}

		return true;
	}

	// The values `defaults` holds for the inputs of node `handle`, as description values of description node `nodeIndex`.
	static void AddNodeValues
	(
		const graph::Graph& graph,
		const material::NodeCatalog& catalogue,
		const SocketDefaults& defaults,
		graph::NodeHandle handle,
		u32 nodeType,
		u32 nodeIndex,
		material::MaterialDescription& description
	)
	{
		const size_t defaultCount = defaults.m_IsSet.size();

		for (u32 input = 0; input < catalogue.m_InputCount[nodeType]; ++input)
		{
			const graph::SocketHandle socket = graph::FindSocket(graph, handle, graph::Direction::INPUT, input);

			if (socket.m_Index < defaultCount && defaults.m_IsSet[socket.m_Index])
			{
				description.m_Values.push_back
				(
					{
						.m_Node = nodeIndex,
						.m_Input = input,
						.m_Value = defaults.m_Value[socket.m_Index],
					}
				);
			}
		}
	}

	material::MaterialDescription DescribeGraph
	(
		const graph::Graph& graph,
		const material::NodeCatalog& catalogue,
		const SocketDefaults& defaults,
		std::span<const Vec2> positions
	)
	{
		material::MaterialDescription description;
		std::vector<graph::NodeHandle> nodes;
		graph::ListNodes(graph, nodes);
		std::vector<u32> indexBySlot(graph.m_Nodes.m_Pool.m_Slots.m_Capacity, 0xffffffffu);
		const u32 typeCount = catalogue.Count();

		for (graph::NodeHandle handle : nodes)
		{
			graph::NodeRecord record;
			const bool hasRecord = graph::FindNodeRecord(graph, handle, &record) == graph::Error::NONE;

			if (!hasRecord)
			{
				continue;
			}

			if (record.m_Type >= typeCount)
			{
				continue;
			}

			indexBySlot[handle.m_Index] = static_cast<u32>(description.m_Nodes.size());
			description.m_Nodes.push_back
			(
				{
					.m_Type = record.m_Type,
					.m_Position = handle.m_Index < positions.size()
						? positions[handle.m_Index]
						: Vec2{},
				}
			);

			AddNodeValues(graph, catalogue, defaults, handle, record.m_Type, indexBySlot[handle.m_Index], description);
		}

		std::vector<graph::LinkHandle> links;
		graph::ListLinks(graph, links);

		for (graph::LinkHandle handle : links)
		{
			graph::LinkRecord link;
			graph::SocketRecord from;
			graph::SocketRecord to;

			const bool hasLink = graph::FindLinkRecord(graph, handle, &link) == graph::Error::NONE;

			if (!hasLink)
			{
				continue;
			}

			const bool hasFromSocket = graph::FindSocketRecord(graph, link.m_FromSocket, &from) == graph::Error::NONE;

			if (!hasFromSocket)
			{
				continue;
			}

			const bool hasToSocket = graph::FindSocketRecord(graph, link.m_ToSocket, &to) == graph::Error::NONE;

			if (!hasToSocket)
			{
				continue;
			}

			const u32 fromNode = indexBySlot[from.m_Node.m_Index];
			const u32 toNode = indexBySlot[to.m_Node.m_Index];

			if (fromNode != 0xffffffffu && toNode != 0xffffffffu)
			{
				description.m_Links.push_back
				(
					{
						.m_FromNode = fromNode,
						.m_FromOutput = from.m_Position,
						.m_ToNode = toNode,
						.m_ToInput = to.m_Position,
					}
				);
			}
		}

		return description;
	}

	// Adds the link described by `link` between the graph nodes `handles`; INVALID_ARGUMENT for a node outside the description.
	static graph::Error AddDescriptionLink
	(
		const material::DescriptionLink& link,
		const std::vector<graph::NodeHandle>& handles,
		graph::Graph& graph
	)
	{
		const size_t handleCount = handles.size();

		if (link.m_FromNode >= handleCount || link.m_ToNode >= handleCount)
		{
			return graph::Error::INVALID_ARGUMENT;
		}

		return graph::AddLink
		(
			graph,
			graph::FindSocket(graph, handles[link.m_FromNode], graph::Direction::OUTPUT, link.m_FromOutput),
			graph::FindSocket(graph, handles[link.m_ToNode], graph::Direction::INPUT, link.m_ToInput),
			nullptr
		);
	}

	graph::Error BuildGraph
	(
		const material::MaterialDescription& description,
		const material::NodeCatalog& catalogue,
		graph::Graph& graph,
		SocketDefaults& defaults,
		u32* failedLink
	)
	{
		if (failedLink)
		{
			*failedLink = NO_FAILED_LINK;
		}

		std::vector<graph::NodeHandle> handles;

		for (const DescriptionNode& node : description.m_Nodes)
		{
			graph::NodeHandle handle;
			const graph::Error error = AddMaterialNode(graph, catalogue, node.m_Type, &handle);

			if (error != graph::Error::NONE)
			{
				return error;
			}

			handles.push_back(handle);
		}

		for (u32 linkIndex = 0; linkIndex < description.m_Links.size(); ++linkIndex)
		{
			const graph::Error error = AddDescriptionLink(description.m_Links[linkIndex], handles, graph);

			if (error == graph::Error::NONE)
			{
				continue;
			}

			if (failedLink)
			{
				*failedLink = linkIndex;
			}

			return error;
		}

		for (const DescriptionValue& value : description.m_Values)
		{
			// The input index is checked as well: FindSocket asks for a socket of the node, not for a catalogue row.
			const size_t handleCount = handles.size();

			if (value.m_Node >= handleCount)
			{
				return graph::Error::INVALID_ARGUMENT;
			}

			const u32 valueNodeType = description.m_Nodes[value.m_Node].m_Type;

			if (value.m_Input >= catalogue.m_InputCount[valueNodeType])
			{
				return graph::Error::INVALID_ARGUMENT;
			}

			SetDefault
			(
				defaults,
				graph::FindSocket(graph, handles[value.m_Node], graph::Direction::INPUT, value.m_Input),
				value.m_Value
			);
		}

		return graph::Error::NONE;
	}

	// uv -> checker.uv; checker -> mix.a; tint -> mix.b; fresnel -> metalness; mix -> base colour; roughness value; surface -> output.
	static std::vector<material::DescriptionLink> SampleLinks()
	{
		return
		{
			{
				.m_FromNode = 0,
				.m_FromOutput = 0,
				.m_ToNode = 1,
				.m_ToInput = 0,
			},
			{
				.m_FromNode = 1,
				.m_FromOutput = 0,
				.m_ToNode = 4,
				.m_ToInput = 1,
			},
			{
				.m_FromNode = 2,
				.m_FromOutput = 0,
				.m_ToNode = 4,
				.m_ToInput = 2,
			},
			{
				.m_FromNode = 3,
				.m_FromOutput = 0,
				.m_ToNode = 6,
				.m_ToInput = 1,
			},
			{
				.m_FromNode = 4,
				.m_FromOutput = 0,
				.m_ToNode = 6,
				.m_ToInput = 0,
			},
			{
				.m_FromNode = 5,
				.m_FromOutput = 0,
				.m_ToNode = 6,
				.m_ToInput = 2,
			},
			{
				.m_FromNode = 6,
				.m_FromOutput = 0,
				.m_ToNode = 7,
				.m_ToInput = 0,
			},
		};
	}

	static std::vector<DescriptionValue> SampleValues()
	{
		return
		{
			{
				.m_Node = 1,
				.m_Input = 1,
				.m_Value =
				{
					.x = 6.0f,
					.y = 0,
					.z = 0,
					.w = 0,
				},
			},
			{
				.m_Node = 2,
				.m_Input = 0,
				.m_Value =
				{
					.x = 0.851f,
					.y = 0.451f,
					.z = 0.227f,
					.w = 1.0f,
				},
			},
			{
				.m_Node = 4,
				.m_Input = 0,
				.m_Value =
				{
					.x = 0.35f,
					.y = 0,
					.z = 0,
					.w = 0,
				},
			},
			{
				.m_Node = 5,
				.m_Input = 0,
				.m_Value =
				{
					.x = 0.35f,
					.y = 0,
					.z = 0,
					.w = 0,
				},
			},
		};
	}

	material::MaterialDescription MakeSampleDescription(const material::NodeCatalog& catalogue, std::string_view name)
	{
		material::MaterialDescription description;

		if (name != "copper")
		{
			return description;
		}

		const char* nodeTypeNames[] =
		{
			"TextureCoordinate",
			"CheckerTexture",
			"RGB",
			"Fresnel",
			"MixColor",
			"Value",
			"OpenPbrSurface",
			"MaterialOutput",
		};

		const Vec2 positions[] =
		{
			{ 0, 60 },
			{ 300, -10 },
			{ 300, 290 },
			{ 300, 540 },
			{ 620, 40 },
			{ 620, 330 },
			{ 940, -30 },
			{ 1260, 120 },
		};

		for (u32 i = 0; i < 8; ++i)
		{
			const u32 nodeType = FindNodeType(catalogue, nodeTypeNames[i]);

			if (nodeType == INVALID_TYPE)
			{
				return material::MaterialDescription{};
			}

			description.m_Nodes.push_back({ .m_Type = nodeType, .m_Position = positions[i] });
		}

		description.m_Links = SampleLinks();
		description.m_Values = SampleValues();

		return description;
	}
} // namespace material
