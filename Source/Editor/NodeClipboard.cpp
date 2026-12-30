// Source/Editor/NodeClipboard.cpp

#include "Editor/NodeClipboard.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <utility>

#include "imgui.h"

#include "Core/ErrorText.h"
#include "Editor/MockNodeTypes.h"
#include "Editor/NodeSettingsInspector.h"
#include "Editor/Workspace.h"
#include "Reflect/JSON.h"
#include "UI/Canvas.h"

namespace
{
	// What follows the document type in DocumentFile::m_Type of a clipboard text.
	constexpr const char* CLIPBOARD_TYPE_SUFFIX = " nodes";

	// Where a socket of a document's view is in a copy of its nodes.
	struct CopiedSocket
	{
		// index into the copied nodes; ui::INVALID_INDEX: not copied
		u32 m_Node = ui::INVALID_INDEX;
		u32 m_Position = 0; // among the outputs or the inputs of that node
		bool m_IsOutput = false;
	};

	// The numbers of an input's row as a clipboard text holds them (NodeClipboard.h).
	editor::DocumentValue EncodeValue(u32 node, u32 input, const ui::SocketRow& row)
	{
		editor::DocumentValue value;
		value.m_Node = node;
		value.m_Input = input;

		if (row.m_Type == ui::SocketType::COLOR)
		{
			value.m_Value[0] = row.m_Color.r;
			value.m_Value[1] = row.m_Color.g;
			value.m_Value[2] = row.m_Color.b;
			value.m_Value[3] = row.m_Color.a;

			return value;
		}

		for (u32 component = 0; component < ui::ComponentCountOf(row); ++component)
		{
			value.m_Value[component] = ui::SocketComponent(row, component);
		}

		return value;
	}

	// The reverse of EncodeValue, over the declared defaults of the input.
	editor::InsertedValue DecodeValue(const editor::DocumentValue& value, const editor::SocketDeclaration& declaration)
	{
		editor::InsertedValue inserted;
		inserted.m_Input = value.m_Input;
		inserted.m_Value = declaration.m_Value;
		inserted.m_Color = declaration.m_Color;
		inserted.m_Vector = declaration.m_Vector;

		if (declaration.m_Type == ui::SocketType::COLOR)
		{
			inserted.m_Color =
			{
				.r = value.m_Value[0],
				.g = value.m_Value[1],
				.b = value.m_Value[2],
				.a = value.m_Value[3],
			};

			return inserted;
		}

		if (declaration.m_Type == ui::SocketType::VECTOR)
		{
			const u32 componentCount = ui::ComponentCountOf(editor::MakeSocketRow(declaration));

			for (u32 component = 0; component < componentCount; ++component)
			{
				inserted.m_Vector[component] = value.m_Value[component];
			}

			return inserted;
		}

		inserted.m_Value = value.m_Value[0];

		return inserted;
	}

	// True for the first element of an array; for the others, true when a comma is read.
	bool ReadElementSeparator(reflect::JSONReader& reader, bool isFirstElement)
	{
		if (isFirstElement)
		{
			return true;
		}

		return reflect::ExpectJSONCharacter(reader, ',');
	}

	// Reads past one array and gives the number of its elements; false when there is no whole array.
	bool CountJSONElements(reflect::JSONReader& reader, std::size_t& elementCount)
	{
		elementCount = 0;

		if (!reflect::ExpectJSONCharacter(reader, '['))
		{
			return false;
		}

		while (!reflect::PeekJSONCharacter(reader, ']'))
		{
			const bool isSeparated = ReadElementSeparator(reader, elementCount == 0);

			if (!isSeparated)
			{
				return false;
			}

			const bool isSkipped = reflect::SkipJSONValue(reader);

			if (!isSkipped)
			{
				return false;
			}

			++elementCount;
		}

		return reflect::ExpectJSONCharacter(reader, ']');
	}

	// True when the array the reader is at holds exactly one number per element of DocumentValue::m_Value.
	bool HasWholeNumberList(reflect::JSONReader& reader)
	{
		std::size_t elementCount = 0;
		const bool isCounted = CountJSONElements(reader, elementCount);

		if (!isCounted)
		{
			return false;
		}

		return elementCount == std::size(editor::DocumentValue{}.m_Value);
	}

	// True when the DocumentValue object the reader is at holds m_Value with exactly one number per element of the field.
	bool HasWholeValue(reflect::JSONReader& reader)
	{
		if (!reflect::ExpectJSONCharacter(reader, '{'))
		{
			return false;
		}

		bool hasValue = false;
		std::string key;

		for (bool isFirst = true; reflect::AdvanceToNextJSONMember(reader, isFirst); isFirst = false)
		{
			if (!reflect::ReadJSONKey(reader, key))
			{
				return false;
			}

			const bool isValueMember = key == "m_Value";
			const bool isMemberRead = isValueMember ? HasWholeNumberList(reader) : reflect::SkipJSONValue(reader);

			if (!isMemberRead)
			{
				return false;
			}

			hasValue = hasValue || isValueMember;
		}

		return hasValue && reader.m_Error == nullptr;
	}

	// True when the reader is at an array of DocumentValue objects that each list all their numbers; reads past the array.
	bool HasWholeValueList(reflect::JSONReader& reader)
	{
		const bool isListOpen = reflect::ExpectJSONCharacter(reader, '[');

		if (!isListOpen)
		{
			return false;
		}

		for (bool isFirstValue = true; !reflect::PeekJSONCharacter(reader, ']'); isFirstValue = false)
		{
			const bool isSeparated = ReadElementSeparator(reader, isFirstValue);

			if (!isSeparated)
			{
				return false;
			}

			const bool isWhole = HasWholeValue(reader);

			if (!isWhole)
			{
				return false;
			}
		}

		return reflect::ExpectJSONCharacter(reader, ']');
	}

	// True when every value of `text`, a text that ReadDocumentText accepts, lists all its numbers. The reflection reader
	// takes a list of any length (it drops extra numbers and leaves missing ones at 0), so a paste of such a text would
	// set numbers that nothing copied, such as the y and z of a vector.
	bool HasWholeValues(std::string_view text)
	{
		reflect::JSONReader reader;
		reader.m_Text = text;

		if (!reflect::ExpectJSONCharacter(reader, '{'))
		{
			return false;
		}

		std::string key;

		for (bool isFirst = true; reflect::AdvanceToNextJSONMember(reader, isFirst); isFirst = false)
		{
			if (!reflect::ReadJSONKey(reader, key))
			{
				return false;
			}

			const bool isValuesMember = key == "m_Values";
			const bool isMemberRead = isValuesMember ? HasWholeValueList(reader) : reflect::SkipJSONValue(reader);

			if (!isMemberRead)
			{
				return false;
			}
		}

		return reader.m_Error == nullptr;
	}

	// The first problem of a clipboard text that is a document of the expected type, or "".
	std::string FindClipboardProblem(const editor::DocumentFile& file)
	{
		const std::size_t nodeCount = file.m_Nodes.size();

		if (nodeCount == 0 || nodeCount > editor::MAXIMUM_CLIPBOARD_NODE_COUNT)
		{
			return "the text holds " + std::to_string(nodeCount) + " nodes, a paste takes 1 to " +
				std::to_string(editor::MAXIMUM_CLIPBOARD_NODE_COUNT);
		}

		for (const editor::DocumentNode& node : file.m_Nodes)
		{
			// Written so that a NaN fails the test too.
			const f32 distanceX = std::fabs(node.m_Position[0]);
			const f32 distanceY = std::fabs(node.m_Position[1]);
			const bool isNear =
				distanceX <= editor::MAXIMUM_CLIPBOARD_COORDINATE &&
				distanceY <= editor::MAXIMUM_CLIPBOARD_COORDINATE;
			const bool isWidthFinite = std::isfinite(node.m_Settings.m_Width);

			if (!isNear || !isWidthFinite)
			{
				return "a node has a position or width that is out of range";
			}
		}

		std::vector<std::pair<u32, u32>> linkedInputs;

		for (const editor::DocumentLink& link : file.m_Links)
		{
			if (link.m_FromNode >= nodeCount || link.m_ToNode >= nodeCount)
			{
				return "a link names a node that does not exist";
			}

			linkedInputs.emplace_back(link.m_ToNode, link.m_ToInput);
		}

		std::ranges::sort(linkedInputs);

		if (std::ranges::adjacent_find(linkedInputs) != linkedInputs.end())
		{
			return "two links feed one input";
		}

		for (const editor::DocumentValue& value : file.m_Values)
		{
			if (value.m_Node >= nodeCount)
			{
				return "a value names a node that does not exist";
			}

			const auto isFinite = [](f32 number) { return std::isfinite(number); };

			const bool isEveryNumberFinite = std::ranges::all_of(value.m_Value, isFinite);

			if (!isEveryNumberFinite)
			{
				return "a value is not a finite number";
			}
		}

		return "";
	}

	u32 FindNodeTypeIndex(const std::vector<editor::NodeType>& nodeTypes, const std::string& name)
	{
		for (u32 i = 0; i < nodeTypes.size(); ++i)
		{
			if (name == nodeTypes[i].m_Name)
			{
				return i;
			}
		}

		return ui::INVALID_INDEX;
	}

	// Records the input sockets of the copied node `copy` (a row of `view`) and, unless it is a reroute, their values.
	void CopyInputs
	(
		editor::DocumentFile& file,
		std::vector<CopiedSocket>& copiedSockets,
		const ui::GraphView& view,
		const ui::NodeRow& row,
		bool isReroute,
		u32 copy
	)
	{
		const u32 firstInput = row.m_FirstSocket + row.m_OutputCount;

		for (u32 input = 0; input < row.m_InputCount; ++input)
		{
			copiedSockets[firstInput + input] =
			{
				.m_Node = copy,
				.m_Position = input,
				.m_IsOutput = false,
			};

			if (!isReroute)
			{
				file.m_Values.push_back(EncodeValue(copy, input, view.m_Sockets[firstInput + input]));
			}
		}
	}

	// Adds `type` to `skippedTypes` when it is not listed yet.
	void AddSkippedType(std::vector<std::string>& skippedTypes, const std::string& type)
	{
		if (std::ranges::find(skippedTypes, type) == skippedTypes.end())
		{
			skippedTypes.push_back(type);
		}
	}

	// Sets the socket type of a reroute from the number a clipboard text holds; a number out of range changes nothing.
	void SetRerouteType(editor::InsertedNode& node, f32 socketType)
	{
		const bool isInRange = socketType >= 0.0f && socketType < static_cast<f32>(ui::SocketType::COUNT);

		if (isInRange)
		{
			node.m_RerouteType = static_cast<ui::SocketType>(static_cast<u8>(socketType));
		}
	}

	// Puts the selected nodes on the clipboard. False, with a log line naming `operation` and the clipboard unchanged,
	// when that is not possible; false without one when no node is selected.
	bool WriteSelectionToClipboard(editor::Workspace& workspace, const char* operation, u32& nodeCount)
	{
		nodeCount = ui::SelectedNodeCount(workspace.m_Canvas);

		if (nodeCount == 0)
		{
			return false;
		}

		const reflect::Registry* registry = workspace.m_Engine.m_Registry;

		if (registry == nullptr)
		{
			LogToWorkspace(workspace, editor::LogLevel::ERR, "%s: the workspace has no reflection registry", operation);

			return false;
		}

		const editor::IDocument& document = *workspace.m_Document;
		const editor::DocumentFile copy = editor::CopyNodes(document, workspace.m_Canvas.m_IsNodeSelected);

		if (copy.m_Nodes.size() != nodeCount)
		{
			LogToWorkspace(workspace, editor::LogLevel::ERR, "%s: a selected node cannot be copied", operation);

			return false;
		}

		// Read back what is about to be written: a cut must not remove nodes that no paste can bring back.
		const std::string text = editor::WriteDocumentText(*registry, copy);
		editor::DocumentFile readBack;
		std::string error;

		if (!editor::ReadClipboardText(*registry, text, copy.m_Type, readBack, &error))
		{
			LogToWorkspace(workspace, editor::LogLevel::ERR, "%s: %s", operation, error.c_str());

			return false;
		}

		ImGui::SetClipboardText(text.c_str());

		return true;
	}

	void SelectNodes(editor::Workspace& workspace, std::span<const u32> nodes)
	{
		ui::ClearSelection(workspace.m_Canvas);
		workspace.m_Canvas.m_IsNodeSelected.Resize(static_cast<u32>(workspace.m_Document->View().m_Nodes.size()));

		for (u32 node : nodes)
		{
			workspace.m_Canvas.m_IsNodeSelected.Set(node);
		}
	}

	// `firstDelta`, moved on by PASTE_OFFSET down and right in steps while a node of `insertion` would land exactly on one of
	// `existingNodes`.
	ui::Vec2 StepOffNodes
	(
		const editor::NodeInsertion& insertion,
		ui::Vec2 firstDelta,
		std::span<const ui::NodeRow> existingNodes
	)
	{
		std::vector<std::pair<f32, f32>> takenPositions;

		for (const ui::NodeRow& row : existingNodes)
		{
			takenPositions.emplace_back(row.m_Position.x, row.m_Position.y);
		}

		std::ranges::sort(takenPositions);

		ui::Vec2 delta = firstDelta;

		for (u32 step = 0; step < editor::MAXIMUM_PASTE_STEP_COUNT; ++step)
		{
			const f32 distance = editor::PASTE_OFFSET * static_cast<f32>(step);
			delta = firstDelta + ui::Vec2{ .x = distance, .y = distance };
			const bool isOnNode = std::ranges::any_of
			(
				insertion.m_Nodes,
				[&](const editor::InsertedNode& node)
				{
					const ui::Vec2 moved = node.m_Position + delta;

					return std::ranges::binary_search(takenPositions, std::pair<f32, f32>(moved.x, moved.y));
				}
			);

			if (!isOnNode)
			{
				break;
			}
		}

		return delta;
	}

	// True when a node of `insertion`, moved by `delta`, starts in the visible part of the graph; also before the canvas has a
	// size.
	bool IsInsertionInView(const ui::CanvasState& canvas, const editor::NodeInsertion& insertion, ui::Vec2 delta)
	{
		if (canvas.m_ScreenSize.x <= 0.0f)
		{
			return true;
		}

		const ui::Rect visible = ui::VisibleWorldRect(canvas.m_View, canvas.m_ScreenSize);

		return std::ranges::any_of
		(
			insertion.m_Nodes,
			[&](const editor::InsertedNode& node)
			{
				return ui::ContainsPoint(visible, node.m_Position + delta);
			}
		);
	}

	// How far a copy moves: to the cursor, or beside its originals. A paste beside originals that are out of view goes to the
	// middle of the view, where the user sees it.
	ui::Vec2 ChooseCopyDelta
	(
		const editor::Workspace& workspace,
		const editor::NodeInsertion& insertion,
		const ui::Vec2* cursorWorld,
		bool isKeptInView
	)
	{
		const std::span<const ui::NodeRow> existingNodes = workspace.m_Document->View().m_Nodes;
		const ui::Vec2 delta = editor::ChoosePasteDelta(insertion, cursorWorld, existingNodes);
		const bool isInView = IsInsertionInView(workspace.m_Canvas, insertion, delta);

		if (cursorWorld != nullptr || !isKeptInView || isInView)
		{
			return delta;
		}

		const ui::Vec2 center =
			ui::RectCenter(ui::VisibleWorldRect(workspace.m_Canvas.m_View, workspace.m_Canvas.m_ScreenSize));

		const ui::Vec2 freeCenter = editor::ChooseFreePosition(center, existingNodes);
		const ui::Vec2 toCenter = editor::ChoosePasteDelta(insertion, &freeCenter, existingNodes);

		// the corner of several nodes may be the place of none of them: compare the nodes of the copy too
		return StepOffNodes(insertion, toCenter, existingNodes);
	}

	// Adds the nodes of `copy` to the open document as one undo step `operation` (a string literal) and selects them.
	void InsertCopy
	(
		editor::Workspace& workspace,
		const editor::DocumentFile& copy,
		const ui::Vec2* cursorWorld,
		bool isKeptInView,
		const char* operation
	)
	{
		editor::IDocument& document = *workspace.m_Document;
		std::vector<std::string> skippedTypes;
		editor::NodeInsertion insertion =
			editor::PlanNodeInsertion(copy, document.NodeTypes(), document.CanAddReroute(), skippedTypes);

		for (const std::string& type : skippedTypes)
		{
			LogToWorkspace
			(
				workspace,
				editor::LogLevel::WARN,
				"%s: skipped the node type \"%s\", which this document does not have",
				operation,
				type.c_str()
			);
		}

		if (insertion.m_Nodes.empty())
		{
			LogToWorkspace(workspace, editor::LogLevel::WARN, "%s: no node to add", operation);

			return;
		}

		editor::MoveInsertion(insertion, ChooseCopyDelta(workspace, insertion, cursorWorld, isKeptInView));

		const editor::InsertionResult result = document.InsertNodes(insertion, operation);

		if (result.m_Nodes.empty())
		{
			LogToWorkspace(workspace, editor::LogLevel::ERR, "%s: the document did not take the nodes", operation);

			return;
		}

		SelectNodes(workspace, result.m_Nodes);

		if (result.m_RefusedLinkCount > 0)
		{
			LogToWorkspace
			(
				workspace,
				editor::LogLevel::WARN,
				"%s: %u link(s) the document refuses were left out",
				operation,
				static_cast<u32>(result.m_RefusedLinkCount)
			);
		}

		LogToWorkspace
		(
			workspace,
			editor::LogLevel::INFO,
			"%s: added %u node(s)",
			operation,
			static_cast<u32>(result.m_Nodes.size())
		);
	}
} // namespace

namespace editor
{
	std::string ClipboardType(const IDocument& document)
	{
		return std::string(document.TypeName()) + CLIPBOARD_TYPE_SUFFIX;
	}

	DocumentFile CopyNodes(const IDocument& document, const ui::SelectionBitset& selection)
	{
		const ui::GraphView view = document.View();
		const std::vector<NodeType>& nodeTypes = document.NodeTypes();
		DocumentFile file;
		file.m_Type = ClipboardType(document);
		std::vector<CopiedSocket> copiedSockets(view.m_Sockets.size());

		for (u32 node = 0; node < view.m_Nodes.size() && node < selection.Size(); ++node)
		{
			if (selection[node] == 0)
			{
				continue;
			}

			const ui::NodeRow& row = view.m_Nodes[node];
			const bool isReroute = (row.m_Flags & ui::NODE_REROUTE) != 0;
			const u32 typeIndex = document.NodeTypeIndex(node);
			const u32 socketCount = static_cast<u32>(row.m_OutputCount) + row.m_InputCount;
			const bool hasType = isReroute ? socketCount > 0 : typeIndex < nodeTypes.size();
			const std::size_t viewSocketCount = view.m_Sockets.size();

			if (!hasType || row.m_FirstSocket + socketCount > viewSocketCount)
			{
				continue;
			}

			const u32 copy = static_cast<u32>(file.m_Nodes.size());
			DocumentNode& saved = file.m_Nodes.emplace_back();
			saved.m_Type = isReroute ? REROUTE_CLIPBOARD_NAME : nodeTypes[typeIndex].m_Name;
			saved.m_Position[0] = row.m_Position.x;
			saved.m_Position[1] = row.m_Position.y;
			saved.m_Settings = ReadStoredNodeSettings(row);

			for (u32 output = 0; output < row.m_OutputCount; ++output)
			{
				copiedSockets[row.m_FirstSocket + output] =
				{
					.m_Node = copy,
					.m_Position = output,
					.m_IsOutput = true,
				};
			}

			CopyInputs(file, copiedSockets, view, row, isReroute, copy);

			if (isReroute)
			{
				const f32 socketType = static_cast<f32>(view.m_Sockets[row.m_FirstSocket].m_Type);
				file.m_Values.push_back
				(
					{
						.m_Node = copy,
						.m_Input = 0,
						.m_Value = { socketType, 0.0f, 0.0f, 0.0f },
					}
				);
			}
		}

		const std::size_t copiedSocketCount = copiedSockets.size();

		for (const ui::LinkRow& link : view.m_Links)
		{
			if (link.m_FromSocket >= copiedSocketCount ||
				link.m_ToSocket >= copiedSocketCount)
			{
				continue;
			}

			const CopiedSocket& from = copiedSockets[link.m_FromSocket];
			const CopiedSocket& to = copiedSockets[link.m_ToSocket];
			const bool isCopied = from.m_Node != ui::INVALID_INDEX && to.m_Node != ui::INVALID_INDEX;

			if (isCopied && from.m_IsOutput && !to.m_IsOutput)
			{
				file.m_Links.push_back
				(
					{
						.m_FromNode = from.m_Node,
						.m_FromOutput = from.m_Position,
						.m_ToNode = to.m_Node,
						.m_ToInput = to.m_Position,
					}
				);
			}
		}

		return file;
	}

	bool ReadClipboardText
	(
		const reflect::Registry& registry,
		std::string_view text,
		std::string_view type,
		DocumentFile& file,
		std::string* error
	)
	{
		if (text.size() > MAXIMUM_CLIPBOARD_BYTE_COUNT)
		{
			core::SetErrorText(error, "the text is too long to be copied nodes");

			return false;
		}

		DocumentFile parsed;

		if (!ReadDocumentText(registry, text, parsed, error))
		{
			return false;
		}

		if (parsed.m_Version > DOCUMENT_FILE_VERSION)
		{
			core::SetErrorText
			(
				error,
				"the text is version " + std::to_string(parsed.m_Version) + ", this build reads up to " +
					std::to_string(DOCUMENT_FILE_VERSION)
			);

			return false;
		}

		if (parsed.m_Type != type)
		{
			core::SetErrorText(error, "the text holds \"" + parsed.m_Type + "\", not \"" + std::string(type) + "\"");

			return false;
		}

		const std::string problem = FindClipboardProblem(parsed);

		if (!problem.empty())
		{
			core::SetErrorText(error, problem);

			return false;
		}

		if (!HasWholeValues(text))
		{
			core::SetErrorText
			(
				error,
				"a value does not hold " + std::to_string(std::size(DocumentValue{}.m_Value)) + " numbers"
			);

			return false;
		}

		file = std::move(parsed);

		return true;
	}

	NodeInsertion PlanNodeInsertion
	(
		const DocumentFile& file,
		const std::vector<NodeType>& nodeTypes,
		bool canAddReroute,
		std::vector<std::string>& skippedTypes
	)
	{
		NodeInsertion insertion;
		// Per node of the file: its index among the nodes to insert, or ui::INVALID_INDEX.
		std::vector<u32> insertedNodes(file.m_Nodes.size(), ui::INVALID_INDEX);
		const std::size_t insertedNodeCount = insertedNodes.size();

		for (u32 i = 0; i < file.m_Nodes.size(); ++i)
		{
			const DocumentNode& saved = file.m_Nodes[i];
			InsertedNode node;
			node.m_IsReroute = saved.m_Type == REROUTE_CLIPBOARD_NAME;
			node.m_NodeTypeIndex = FindNodeTypeIndex(nodeTypes, saved.m_Type);
			const bool isKnown = node.m_IsReroute ? canAddReroute : node.m_NodeTypeIndex != ui::INVALID_INDEX;

			if (!isKnown)
			{
				AddSkippedType(skippedTypes, saved.m_Type);

				continue;
			}

			node.m_Position = { .x = saved.m_Position[0], .y = saved.m_Position[1] };
			node.m_Settings = saved.m_Settings;
			node.m_Settings.m_Width = ClampStoredNodeWidth(saved.m_Settings.m_Width);
			node.m_Settings.m_IsActive = false; // the preview stays on the node it shows
			insertedNodes[i] = static_cast<u32>(insertion.m_Nodes.size());
			insertion.m_Nodes.push_back(node);
		}

		for (const DocumentValue& value : file.m_Values)
		{
			if (value.m_Node >= insertedNodeCount)
			{
				continue;
			}

			const u32 insertedIndex = insertedNodes[value.m_Node];

			if (insertedIndex == ui::INVALID_INDEX)
			{
				continue;
			}

			InsertedNode& node = insertion.m_Nodes[insertedIndex];

			if (node.m_IsReroute)
			{
				SetRerouteType(node, value.m_Value[0]);

				continue;
			}

			const NodeType& nodeType = nodeTypes[node.m_NodeTypeIndex];

			if (value.m_Input < nodeType.m_Inputs.size())
			{
				InsertedValue inserted = DecodeValue(value, nodeType.m_Inputs[value.m_Input]);
				inserted.m_Node = insertedIndex;
				insertion.m_Values.push_back(inserted);
			}
		}

		for (const DocumentLink& link : file.m_Links)
		{
			if (link.m_FromNode >= insertedNodeCount || link.m_ToNode >= insertedNodeCount)
			{
				continue;
			}

			const u32 from = insertedNodes[link.m_FromNode];
			const u32 to = insertedNodes[link.m_ToNode];

			if (from != ui::INVALID_INDEX && to != ui::INVALID_INDEX)
			{
				insertion.m_Links.push_back
				(
					{
						.m_FromNode = from,
						.m_FromOutput = link.m_FromOutput,
						.m_ToNode = to,
						.m_ToInput = link.m_ToInput,
					}
				);
			}
		}

		return insertion;
	}

	ui::Vec2 ChoosePasteDelta
	(
		const NodeInsertion& insertion,
		const ui::Vec2* cursorWorld,
		std::span<const ui::NodeRow> existingNodes
	)
	{
		if (insertion.m_Nodes.empty())
		{
			return {};
		}

		if (cursorWorld != nullptr)
		{
			ui::Vec2 corner = insertion.m_Nodes.front().m_Position;

			for (const InsertedNode& node : insertion.m_Nodes)
			{
				corner.x = std::min(corner.x, node.m_Position.x);
				corner.y = std::min(corner.y, node.m_Position.y);
			}

			return *cursorWorld - corner;
		}

		return StepOffNodes(insertion, { .x = PASTE_OFFSET, .y = PASTE_OFFSET }, existingNodes);
	}

	ui::Vec2 ChooseFreePosition(ui::Vec2 position, std::span<const ui::NodeRow> existingNodes)
	{
		constexpr f32 NEAR_DISTANCE = PASTE_OFFSET * 0.5f;

		for (u32 step = 0; step < MAXIMUM_PASTE_STEP_COUNT; ++step)
		{
			const bool isTaken = std::ranges::any_of
			(
				existingNodes,
				[&](const ui::NodeRow& row)
				{
					const f32 distanceX = std::fabs(row.m_Position.x - position.x);
					const f32 distanceY = std::fabs(row.m_Position.y - position.y);

					return distanceX < NEAR_DISTANCE && distanceY < NEAR_DISTANCE;
				}
			);

			if (!isTaken)
			{
				break;
			}

			position = position + ui::Vec2{ .x = PASTE_OFFSET, .y = PASTE_OFFSET };
		}

		return position;
	}

	void MoveInsertion(NodeInsertion& insertion, ui::Vec2 delta)
	{
		for (InsertedNode& node : insertion.m_Nodes)
		{
			node.m_Position = node.m_Position + delta;
		}
	}

	bool CopySelectedNodes(Workspace& workspace)
	{
		u32 nodeCount = 0;

		if (!WriteSelectionToClipboard(workspace, "Copy", nodeCount))
		{
			return false;
		}

		LogToWorkspace(workspace, LogLevel::INFO, "Copied %u node(s)", static_cast<u32>(nodeCount));

		return true;
	}

	void CutSelectedNodes(Workspace& workspace)
	{
		u32 nodeCount = 0;

		if (!WriteSelectionToClipboard(workspace, CUT_STEP_LABEL, nodeCount))
		{
			return;
		}

		workspace.m_Document->RemoveSelection(workspace.m_Canvas.m_IsNodeSelected, {}, CUT_STEP_LABEL);

		ui::ClearSelection(workspace.m_Canvas);
		LogToWorkspace(workspace, LogLevel::INFO, "Cut %u node(s)", static_cast<u32>(nodeCount));
	}

	void PasteClipboardNodes(Workspace& workspace, const ui::Vec2* cursorWorld)
	{
		const reflect::Registry* registry = workspace.m_Engine.m_Registry;

		if (registry == nullptr)
		{
			LogToWorkspace(workspace, LogLevel::ERR, "Paste: the workspace has no reflection registry");

			return;
		}

		const char* text = ImGui::GetClipboardText();

		if (text == nullptr || text[0] == '\0')
		{
			LogToWorkspace(workspace, LogLevel::INFO, "Paste: the clipboard holds no text");

			return;
		}

		DocumentFile copy;
		std::string error;

		if (!ReadClipboardText(*registry, text, ClipboardType(*workspace.m_Document), copy, &error))
		{
			LogToWorkspace(workspace, LogLevel::WARN, "Paste: %s", error.c_str());

			return;
		}

		InsertCopy(workspace, copy, cursorWorld, true, PASTE_STEP_LABEL);
	}

	void DuplicateSelectedNodes(Workspace& workspace)
	{
		if (ui::SelectedNodeCount(workspace.m_Canvas) == 0)
		{
			return;
		}

		const DocumentFile copy = CopyNodes(*workspace.m_Document, workspace.m_Canvas.m_IsNodeSelected);

		InsertCopy(workspace, copy, nullptr, false, DUPLICATE_STEP_LABEL);
	}
} // namespace editor
