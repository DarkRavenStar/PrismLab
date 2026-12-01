// Source/Editor/Document.cpp
// Questions about a document that need only the IDocument interface, shared by every implementation and the workspace.
#include "Editor/Document.h"

#include "Editor/MockNodeTypes.h"
#include "Editor/NodeSettingsInspector.h"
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

		if (row.m_Type == ui::SocketType::VECTOR)
		{
			for (u32 component = 0; component < ui::ComponentCountOf(row); ++component)
			{
				if (row.m_Vector[component] != declaration.m_Vector[component])
				{
					return true;
				}
			}
			return false;
		}

		return row.m_Value != declaration.m_Value;
	}

	std::vector<ui::SocketRow> BuildSocketRows(const std::vector<editor::SocketDeclaration>& declarations)
	{
		std::vector<ui::SocketRow> rows;
		for (const editor::SocketDeclaration& declaration : declarations)
		{
			rows.push_back(editor::MakeSocketRow(declaration));
		}
		return rows;
	}
} // namespace

namespace editor
{
	NodeRows BuildNodeRows(const NodeType& nodeType, ui::Vec2 position)
	{
		NodeRows rows;
		rows.m_Node.m_Title = nodeType.m_Name;
		rows.m_Node.m_Category = nodeType.m_Category;
		rows.m_Node.m_Flags = nodeType.m_Flags;
		rows.m_Node.m_Position = position;
		rows.m_Node.m_PreviewColor = nodeType.m_PreviewColor;
		rows.m_Node.m_Badge = nodeType.m_Badge;
		rows.m_Node.m_OutputCount = static_cast<u16>(nodeType.m_Outputs.size());
		rows.m_Node.m_InputCount = static_cast<u16>(nodeType.m_Inputs.size());
		rows.m_Outputs = BuildSocketRows(nodeType.m_Outputs);
		rows.m_Inputs = BuildSocketRows(nodeType.m_Inputs);
		return rows;
	}

	NodeRows BuildRerouteRows(ui::Vec2 position, ui::SocketType type)
	{
		const ui::SocketRow socket{
		    "",
		    type,
		    ui::SocketShape::CIRCLE,
		    false,
		    0.0f,
		    {},
		};
		NodeRows rows;
		rows.m_Node.m_Title = "Reroute";
		rows.m_Node.m_Category = ui::NodeCategory::LAYOUT;
		rows.m_Node.m_Flags = ui::NODE_REROUTE;
		rows.m_Node.m_Position = position;
		rows.m_Node.m_OutputCount = 1;
		rows.m_Node.m_InputCount = 1;
		rows.m_Outputs = { socket };
		rows.m_Inputs = { socket };
		return rows;
	}

	std::vector<NodeRows> BuildInsertedRows(const std::vector<NodeType>& nodeTypes, const NodeInsertion& insertion)
	{
		std::vector<NodeRows> rows;
		for (const InsertedNode& inserted : insertion.m_Nodes)
		{
			rows.push_back
			(
				inserted.m_IsReroute ? BuildRerouteRows(inserted.m_Position, inserted.m_RerouteType)
									 : BuildNodeRows(nodeTypes[inserted.m_NodeTypeIndex], inserted.m_Position)
			);
			WriteNodeSettings(rows.back().m_Node, inserted.m_Settings);
		}

		for (const InsertedValue& value : insertion.m_Values)
		{
			if (value.m_Node < rows.size() && value.m_Input < rows[value.m_Node].m_Inputs.size())
			{
				ui::SocketRow& input = rows[value.m_Node].m_Inputs[value.m_Input];
				input.m_Value = value.m_Value;
				input.m_Color = value.m_Color;
				input.m_Vector = value.m_Vector;
			}
		}
		return rows;
	}

	bool CanInsertNodes(const IDocument& document, const NodeInsertion& insertion)
	{
		for (const InsertedNode& node : insertion.m_Nodes)
		{
			const bool isKnown = node.m_IsReroute ? document.CanAddReroute()
												  : node.m_NodeTypeIndex < document.NodeTypes().size();
			if (!isKnown)
			{
				return false;
			}
		}
		return true;
	}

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

	bool CanResetSocketComponent(const IDocument& document, const ui::GraphView& view, u32 socket, u32 component)
	{
		if (!CanResetSocket(document, view, socket))
		{
			return false;
		}

		const ui::SocketRow& row = view.m_Sockets[socket];
		if (row.m_Type != ui::SocketType::VECTOR)
		{
			return component == 0;
		}

		const SocketDeclaration& declaration = *FindInputDefault(document, view, socket);
		return component < ui::ComponentCountOf(row) && row.m_Vector[component] != declaration.m_Vector[component];
	}

	void ApplyDefaultValue(const SocketDeclaration& declaration, ui::SocketRow& row)
	{
		if (row.m_Type == ui::SocketType::COLOR)
		{
			row.m_Color = declaration.m_Color;
		}
		else if (row.m_Type == ui::SocketType::VECTOR)
		{
			row.m_Vector = declaration.m_Vector;
		}
		else
		{
			row.m_Value = declaration.m_Value;
		}
	}

	void ApplyDefaultComponent(const SocketDeclaration& declaration, u32 component, ui::SocketRow& row)
	{
		if (row.m_Type != ui::SocketType::VECTOR)
		{
			ApplyDefaultValue(declaration, row);
		}
		else if (component < ui::ComponentCountOf(row))
		{
			row.m_Vector[component] = declaration.m_Vector[component];
		}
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
