// source/editor/MockNodeTypes.h
// Node catalogue: the node kinds the editor can add (name, category, sockets). A mock until the real node registry
// (engine/graph + reflection) exists; the library panel, the search popup and the demo scenes read it.
#pragma once

#include <vector>

#include <core/BasicTypes.h>
#include <ui/GraphView.h>

namespace editor
{
struct SocketDeclaration
{
    const char* m_Name = "";
    ui::SocketType m_Type = ui::SocketType::FLOAT;
    f32 m_Value = 0.0f;
    ui::ColorRgba m_Color = { 0.502f, 0.502f, 0.502f, 1.0f };
    ui::SocketShape m_Shape = ui::SocketShape::CIRCLE;
    bool m_HasValue = true;
    u8 m_TypeId = 0xff;  // document type id (graph::SocketTypeId); 0xff = the numeric value of m_Type
};

struct NodeType
{
    const char* m_Name = "";
    ui::NodeCategory m_Category = ui::NodeCategory::UTILITY;
    const char* m_Description = "";
    std::vector<SocketDeclaration> m_Outputs;
    std::vector<SocketDeclaration> m_Inputs;
    u32 m_Flags = 0;
    ui::ColorRgba m_PreviewColor = { 0.376f, 0.376f, 0.376f, 1.0f };
    const char* m_Badge = nullptr;
};

const std::vector<NodeType>& MockNodeTypes();

    // Index of the kind with this exact name, or ui::NONE.
u32 FindNodeType(const char* name);

    // True when the kind has a socket on the opposite side that a link from `type` could end on.
    // fromOutput: the dragged link starts at an output, so the new node needs a compatible input.
bool TypeAcceptsLink(const NodeType& kind, ui::SocketType type, bool fromOutput);

    // Case-insensitive substring test; an empty needle matches everything.
bool ContainsIgnoreCase(const char* haystack, const char* needle);
    // Case-insensitive substring match on name, category and description.
bool TypeMatches(const NodeType& kind, const char* query);
}  // namespace editor
