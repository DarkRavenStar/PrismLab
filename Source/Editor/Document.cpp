// Source/Editor/Document.cpp
// Questions about a document that need only the IDocument interface, shared by every implementation and the workspace.
#include "Editor/Document.h"

#include "Editor/MockNodeTypes.h"
#include "Ui/Canvas.h"

namespace
{
	// What the type of view node `node` declares for its input number `input`, or nullptr: a socket without a value or a
	// node without a known type.
	const editor::SocketDeclaration* FindDeclaredDefault(
		const editor::IDocument& document,
		const ui::GraphView& view,
		u32 node,
		u32 input
	)
	{
		const ui::NodeRow& row = view.m_Nodes[node];
		const u32 socket = row.m_FirstSocket + row.m_OutputCount + input;
		const u32 typeIndex = document.NodeTypeIndex(node);
		if (typeIndex >= document.NodeTypes().size() || socket >= view.m_Sockets.size())
		{
			return nullptr;
		}
		const editor::NodeType& nodeType = document.NodeTypes()[typeIndex];
		if (input >= nodeType.m_Inputs.size())
		{
			return nullptr;
		}
		const editor::SocketDeclaration& declaration = nodeType.m_Inputs[input];
		const bool hasDefault = declaration.m_HasValue && view.m_Sockets[socket].m_HasValue &&
			declaration.m_Type == view.m_Sockets[socket].m_Type;
		return hasDefault ? &declaration : nullptr;
	}

	bool DiffersFromDefault(const ui::SocketRow& row, const editor::SocketDeclaration& declaration)
	{
		if (row.m_Type == ui::SocketType::COLOR)
		{
			return row.m_Color != declaration.m_Color;
		}

		// A vector may hold other components beside its number (ui::SocketRow::m_Color).
		const bool hasOtherComponents =
			row.m_Type == ui::SocketType::VECTOR && row.m_Color != declaration.m_Color;
		return row.m_Value != declaration.m_Value || hasOtherComponents;
	}
} // namespace

namespace editor
{
	const SocketDeclaration* FindInputDefault(const IDocument& document, const ui::GraphView& view, u32 socket)
	{
		for (u32 node = 0; node < view.m_Nodes.size(); ++node)
		{
			const ui::NodeRow& row = view.m_Nodes[node];
			const u32 firstInput = row.m_FirstSocket + row.m_OutputCount;
			if (socket >= firstInput && socket < firstInput + row.m_InputCount)
			{
				return FindDeclaredDefault(document, view, node, socket - firstInput);
			}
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
		return DiffersFromDefault(view.m_Sockets[socket], *declaration);
	}

	std::vector<u8> FindLinkedInputs(const ui::GraphView& view, u32 node)
	{
		const ui::NodeRow& row = view.m_Nodes[node];
		const u32 firstInput = row.m_FirstSocket + row.m_OutputCount;
		std::vector<u8> linkedInputs(row.m_InputCount, 0);

		for (const ui::LinkRow& link : view.m_Links)
		{
			if (link.m_ToSocket >= firstInput && link.m_ToSocket - firstInput < row.m_InputCount)
			{
				linkedInputs[link.m_ToSocket - firstInput] = 1;
			}
		}
		return linkedInputs;
	}

	std::vector<u32> FindResettableInputs(
		const IDocument& document,
		const ui::GraphView& view,
		u32 node,
		std::span<const u8> linkedInputs
	)
	{
		const ui::NodeRow& row = view.m_Nodes[node];
		std::vector<u32> sockets;

		for (u32 input = 0; input < row.m_InputCount && input < linkedInputs.size(); ++input)
		{
			const SocketDeclaration* declaration =
				linkedInputs[input] != 0 ? nullptr : FindDeclaredDefault(document, view, node, input);
			const u32 socket = row.m_FirstSocket + row.m_OutputCount + input;

			if (declaration != nullptr && DiffersFromDefault(view.m_Sockets[socket], *declaration))
			{
				sockets.push_back(socket);
			}
		}
		return sockets;
	}

	bool FindLinkToNode(const ui::GraphView& view, u32 node, u32 fromSocket, ui::LinkRow& link)
	{
		if (node >= view.m_Nodes.size())
		{
			return false;
		}

		// Which side did the dragged link start on?
		bool isDraggedFound = false;
		bool isFromOutput = false;

		for (u32 other = 0; other < view.m_Nodes.size(); ++other)
		{
			const ui::NodeRow& row = view.m_Nodes[other];
			const u32 socketCount = static_cast<u32>(row.m_OutputCount) + row.m_InputCount;

			if (other != node && fromSocket >= row.m_FirstSocket && fromSocket - row.m_FirstSocket < socketCount)
			{
				isDraggedFound = true;
				isFromOutput = fromSocket - row.m_FirstSocket < row.m_OutputCount;
			}
		}

		if (!isDraggedFound)
		{
			return false;
		}

		const ui::NodeRow& added = view.m_Nodes[node];
		const u32 begin = isFromOutput ? added.m_OutputCount : 0u;
		const u32 end =
			isFromOutput ? static_cast<u32>(added.m_OutputCount) + added.m_InputCount : added.m_OutputCount;

		for (u32 offset = begin; offset < end; ++offset)
		{
			const u32 candidate = added.m_FirstSocket + offset;
			const u32 output = isFromOutput ? fromSocket : candidate;
			const u32 input = isFromOutput ? candidate : fromSocket;

			if (ui::CanConnectSockets(view, output, input))
			{
				link = { output, input };
				return true;
			}
		}
		return false;
	}
} // namespace editor
