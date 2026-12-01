// Source/Editor/Document.cpp
// Questions about a document that need only the IDocument interface, shared by every implementation and the workspace.
#include "Editor/Document.h"

#include "Editor/MockNodeTypes.h"

namespace editor
{
	const SocketDeclaration* FindInputDefault(const IDocument& document, const ui::GraphView& view, u32 socket)
	{
		for (u32 node = 0; node < view.m_Nodes.size(); ++node)
		{
			const ui::NodeRow& row = view.m_Nodes[node];
			const u32 firstInput = row.m_FirstSocket + row.m_OutputCount;
			if (socket < firstInput || socket >= firstInput + row.m_InputCount || socket >= view.m_Sockets.size())
			{
				continue;
			}
			const u32 typeIndex = document.NodeTypeIndex(node);
			if (typeIndex >= document.NodeTypes().size())
			{
				return nullptr;
			}
			const NodeType& nodeType = document.NodeTypes()[typeIndex];
			const u32 inputOffset = socket - firstInput;
			if (inputOffset >= nodeType.m_Inputs.size())
			{
				return nullptr;
			}
			const SocketDeclaration& declaration = nodeType.m_Inputs[inputOffset];
			const bool hasDefault = declaration.m_HasValue && view.m_Sockets[socket].m_HasValue &&
				declaration.m_Type == view.m_Sockets[socket].m_Type;
			return hasDefault ? &declaration : nullptr;
		}
		return nullptr;
	}

	bool CanResetSocket(const IDocument& document, const ui::GraphView& view, u32 socket)
	{
		const SocketDeclaration* declaration = FindInputDefault(document, view, socket);
		if (declaration == nullptr)
		{
			return false;
		}
		for (const ui::LinkRow& link : view.m_Links)
		{
			if (link.m_ToSocket == socket)
			{
				return false;
			}
		}
		const ui::SocketRow& row = view.m_Sockets[socket];
		return row.m_Type == ui::SocketType::COLOR ? row.m_Color != declaration->m_Color
												   : row.m_Value != declaration->m_Value;
	}
} // namespace editor
