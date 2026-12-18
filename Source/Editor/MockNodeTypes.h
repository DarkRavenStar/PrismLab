// Source/Editor/MockNodeTypes.h
// Node catalogue: the node types the editor can add (name, category, sockets). A mock until the real node registry
// (Source/Graph + reflection) exists; the library panel, the search popup and the demo scenes read it.

#pragma once

#include <array>
#include <span>
#include <vector>

#include "Core/BasicTypes.h"
#include "UI/GraphView.h"

namespace editor
{
	struct SocketDeclaration
	{
		const char* m_Name = "";
		ui::SocketType m_Type = ui::SocketType::FLOAT;
		f32 m_Value = 0.0f;
		ui::ColorRGBA m_Color = { 0.502f, 0.502f, 0.502f, 1.0f };
		ui::SocketShape m_Shape = ui::SocketShape::CIRCLE;
		bool m_HasValue = true;
		// document type id (graph::SocketTypeID); 0xff = the numeric value of m_Type
		u8 m_TypeId = 0xff;
		// VECTOR default: x, y and z, of which the first m_ComponentCount exist (ui::SocketRow).
		std::array<f32, ui::MAX_VECTOR_COMPONENTS> m_Vector{};
		u8 m_ComponentCount = ui::MAX_VECTOR_COMPONENTS;
	};

	struct NodeType
	{
		const char* m_Name = "";
		ui::NodeCategory m_Category = ui::NodeCategory::UTILITY;
		const char* m_Description = "";
		std::vector<SocketDeclaration> m_Outputs;
		std::vector<SocketDeclaration> m_Inputs;
		u32 m_Flags = 0;
		ui::ColorRGBA m_PreviewColor = { 0.376f, 0.376f, 0.376f, 1.0f };
		const char* m_Badge = nullptr;
	};

	// The socket row of a node that was just added: the declaration's name, type and default value.
	ui::SocketRow MakeSocketRow(const SocketDeclaration& declaration);

	const std::vector<NodeType>& MockNodeTypes();

	// Index of the type with this exact name, or ui::INVALID_INDEX.
	u32 FindNodeType(const char* name);

	// True when the type has a socket on the opposite side that a link from `type` could end on.
	// fromOutput: the dragged link starts at an output, so the new node needs a compatible input.
	// `view` carries the document's type compatibility table; `typeId` is the dragged socket's type id.
	bool TypeAcceptsLink(const NodeType& nodeType, u32 typeId, bool fromOutput, const ui::GraphView& view);

	// The mock documents' rule, kept here (not in Source/UI): same type, number to number, vector to colour, scalar to
	// vector or colour, texture to colour. Documents over Source/Graph use their graph::TypeRules instead.
	bool AreMockSocketTypesCompatible(ui::SocketType from, ui::SocketType to);

	// That rule as the table GraphView::m_TypeCompatibility expects, indexed by the numeric value of ui::SocketType.
	std::span<const u8> MockSocketCompatibilityTable();
	inline constexpr u32 MOCK_SOCKET_TYPE_COUNT = static_cast<u32>(ui::SocketType::COUNT);

	// Case-insensitive substring test; an empty needle matches everything.
	bool ContainsIgnoreCase(const char* haystack, const char* needle);

	// Case-insensitive substring match on name, category and description.
	bool TypeMatches(const NodeType& nodeType, const char* query);
} // namespace editor
