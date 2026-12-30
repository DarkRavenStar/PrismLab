// Source/Editor/GraphPanel.cpp
// The Graph panel: the canvas, its context menu, nodes dropped from the Library, and the canvas events applied to the document.

#include <algorithm>
#include <cstring>
#include <vector>

#include "imgui.h"

#include "imgui_internal.h"

#include "Editor/MockNodeTypes.h"
#include "Editor/NodeClipboard.h"
#include "Editor/Workspace.h"
#include "Editor/WorkspaceParts.h"
#include "UI/Theme.h"
#include "UI/Tooltip.h"

namespace
{
	// Where a node of the document stands; the origin for a node it does not have.
	ui::Vec2 NodePosition(const editor::IDocument& document, u32 node)
	{
		const ui::GraphView view = document.View();

		return node < view.m_Nodes.size() ? view.m_Nodes[node].m_Position : ui::Vec2{};
	}

	// ---------------------------------------------------------------------------------------------------------------------
	// Graph panel: canvas, drag and drop, context menu, event handling

	static void ApplyEditedValues(ui::CanvasEvents& events, editor::IDocument& document)
	{
		// Values edited on a card first: their socket indices belong to the view that was drawn.
		if (events.m_EditedValueSocket != ui::INVALID_INDEX)
		{
			document.SetSocketComponent(events.m_EditedValueSocket, events.m_EditedValueComponent, events.m_EditedValue);
		}

		if (events.m_EditedColorSocket != ui::INVALID_INDEX)
		{
			document.SetSocketColor(events.m_EditedColorSocket, events.m_EditedColor);
		}
	}

	static void ApplyMovedLinks(editor::Workspace& workspace, ui::CanvasEvents& events, editor::IDocument& document)
	{
		for (const ui::LinkMove& move : events.m_MovedLinks)
		{
			if (document.MoveLink(move.m_Link, move.m_FromSocket, move.m_ToSocket))
			{
				editor::LogToWorkspace(workspace, editor::LogLevel::INFO, "Moved link");
			}
			else
			{
				editor::LogToWorkspace
				(
					workspace,
					editor::LogLevel::WARN,
					"The link was not moved: the target refused it, the old link stays"
				);
			}
		}
	}

	static void ApplyRequestedCommands(editor::Workspace& workspace, ui::CanvasEvents& events)
	{
		if (events.m_IsDeleteRequested)
		{
			RunCommand(workspace, editor::Command::DELETE_SELECTION);
		}

		if (events.m_IsDeleteAndReconnectRequested)
		{
			RunCommand(workspace, editor::Command::DELETE_AND_RECONNECT);
		}

		if (events.m_IsBypassRequested)
		{
			RunCommand(workspace, editor::Command::BYPASS);
		}

		if (events.m_IsFrameSelectionRequested)
		{
			RunCommand(workspace, editor::Command::FRAME_SELECTION);
		}

		if (events.m_IsCopyRequested)
		{
			RunCommand(workspace, editor::Command::COPY);
		}

		if (events.m_IsCutRequested)
		{
			RunCommand(workspace, editor::Command::CUT);
		}

		if (events.m_IsPasteRequested)
		{
			PasteClipboardNodes(workspace, events.m_IsPointerOnCanvas ? &events.m_ClickWorldPosition : nullptr);
		}

		if (events.m_IsDuplicateRequested)
		{
			RunCommand(workspace, editor::Command::DUPLICATE);
		}
	}

	void ApplyCanvasEvents(editor::Workspace& workspace)
	{
		ui::CanvasEvents& events = workspace.m_Events;
		editor::IDocument& document = *workspace.m_Document;
		ui::CanvasState& canvas = workspace.m_Canvas;

		ApplyEditedValues(events, document);

		ApplyNodeMove(workspace, events);
		// One call, so that the links one gesture removes are one undo step.
		document.DisconnectLinks(events.m_RemovedLinks);

		ApplyMovedLinks(workspace, events, document);

		editor::ApplyAddedLinks(workspace, events);

		if (events.m_WasLinkDroppedOnEmpty)
		{
			OpenSearch
			(
				workspace,
				ui::ScreenToWorld(canvas.m_View, canvas.m_ScreenOrigin, editor::FromImVec2(ImGui::GetIO().MousePos)),
				events.m_DroppedLinkSocket
			);
		}

		if (events.m_WasEmptyDoubleClicked)
		{
			OpenSearch(workspace, events.m_ClickWorldPosition, ui::INVALID_INDEX);
		}

		if (events.m_IsAddNodeRequested)
		{
			OpenSearch(workspace, events.m_ClickWorldPosition, ui::INVALID_INDEX);
		}

		if (events.m_NewActiveNode != ui::INVALID_INDEX)
		{
			editor::ApplyNewActiveNode(workspace, events.m_NewActiveNode);
		}

		const u32 revisionBeforeCommands = document.Revision();
		ApplyRequestedCommands(workspace, events);
		// a command of the same frame, a Delete for example, may have given the clicked card's place to another one
		const bool isClickedCardCurrent = document.Revision() == revisionBeforeCommands;

		if (events.m_IsContextMenuRequested && isClickedCardCurrent)
		{
			workspace.m_IsContextMenuOpen = true;
			workspace.m_ContextMenuNode = events.m_ContextMenuNode;
			workspace.m_ContextMenuSocket = events.m_ContextMenuSocket;
			workspace.m_ContextMenuComponent = events.m_ContextMenuComponent;

			if (workspace.m_Probe != nullptr)
			{
				workspace.m_Probe->m_ContextResetRect = {};
			}

			workspace.m_ContextMenuWorldPosition = events.m_ClickWorldPosition;
			workspace.m_ContextMenuRevision = document.Revision();
			ImGui::OpenPopup("##graph_context");
		}
	}

	// Used by DrawResetMenuItems, the context menu of a value field on a card: the Inspector's reset actions, and for a field
	// of a vector input also the reset of its own component.
	void RecordContextItem(editor::Workspace& workspace, const char* label);

	void DrawResetMenuItems(editor::Workspace& workspace, const ui::GraphView& view)
	{
		editor::IDocument& document = *workspace.m_Document;
		const u32 socket = workspace.m_ContextMenuSocket;
		const u32 component = workspace.m_ContextMenuComponent;
		const u32 node = workspace.m_ContextMenuNode;
		RefreshResettableInputs(document, workspace.m_DocumentSerial, view, node, workspace.m_Scratch);
		const std::vector<u32>& changedInputs = workspace.m_Scratch.m_ResettableInputs;

		const bool canReset = std::find(changedInputs.begin(), changedInputs.end(), socket) != changedInputs.end();

		bool isComponentResetChosen = false;

		const std::size_t viewSocketCount = view.m_Sockets.size();
		const bool isVectorSocket = socket < viewSocketCount && view.m_Sockets[socket].m_Type == ui::SocketType::VECTOR;

		if (isVectorSocket && component < ui::MAX_VECTOR_COMPONENTS)
		{
			const bool canResetComponent = CanResetSocketComponent(document, view, socket, component);

			isComponentResetChosen =
				ImGui::MenuItem(editor::COMPONENT_RESET_LABELS[component], nullptr, false, canResetComponent);

			ui::RecordWidget(&workspace.m_Widgets, "Workspace/MenuItem/(dynamic)");
			ui::RecordWidgetFormat(&workspace.m_Widgets, "Workspace/MenuItem/%s", editor::COMPONENT_RESET_LABELS[component]);
			ui::ItemTooltip("Put this component back to the default of its node type.");
		}

		const bool isResetChosen = ImGui::MenuItem("Reset to default", nullptr, false, canReset);

		ui::RecordWidget(&workspace.m_Widgets, "Workspace/MenuItem/Reset to default");

		if (workspace.m_Probe != nullptr)
		{
			workspace.m_Probe->m_ContextResetRect =
			{
				.min = editor::FromImVec2(ImGui::GetItemRectMin()),
				.max = editor::FromImVec2(ImGui::GetItemRectMax()),
			};
		}

		ui::ItemTooltip("Put this value back to the default of its node type.");
		const bool isResetAllChosen = ImGui::MenuItem("Reset all inputs", nullptr, false, !changedInputs.empty());

		RecordContextItem(workspace, "Reset all inputs");
		ui::ItemTooltip("Put every unlinked input of this node back to its default, as one undo step.");

		ImGui::Separator();

		if (isComponentResetChosen)
		{
			document.ResetSocketComponent(socket, component);
		}

		if (isResetChosen)
		{
			document.ResetSocketsToDefault({ &socket, 1 });
		}

		if (isResetAllChosen)
		{
			document.ResetSocketsToDefault(changedInputs);
		}
	}

	// Records the menu item just drawn under "Workspace/MenuItem/<label>" and for the probe of a test that asked for it.
	void RecordContextItem(editor::Workspace& workspace, const char* label)
	{
		ui::RecordWidgetFormat(&workspace.m_Widgets, "Workspace/MenuItem/%s", label);

		if (workspace.m_Probe == nullptr)
		{
			return;
		}

		const char* const probedLabel = workspace.m_Probe->m_ContextItemLabel;

		if (probedLabel == nullptr)
		{
			return;
		}

		const bool isProbed = std::strcmp(probedLabel, label) == 0;

		if (isProbed)
		{
			workspace.m_Probe->m_ContextItemRect =
			{
				.min = editor::FromImVec2(ImGui::GetItemRectMin()),
				.max = editor::FromImVec2(ImGui::GetItemRectMax()),
			};
		}
	}

	static void AcceptNodeTypeDrop(editor::Workspace& workspace)
	{
		if (ImGui::BeginDragDropTarget())
		{
			const ImGuiPayload* payload = ImGui::AcceptDragDropPayload("NODE_TYPE");
			// the payload comes from the Library of the document that was open at the start of the drag
			const int payloadBytes = static_cast<int>(sizeof(u32));
			const bool isPayloadWhole = payload != nullptr && payload->DataSize == payloadBytes;
			u32 nodeType = ui::INVALID_INDEX;

			if (isPayloadWhole)
			{
				std::memcpy(&nodeType, payload->Data, sizeof(nodeType));
			}

			if (nodeType < workspace.m_Document->NodeTypes().size())
			{
				const ui::Vec2 world = ScreenToWorld
				(
					workspace.m_Canvas.m_View,
					workspace.m_Canvas.m_ScreenOrigin,
					editor::FromImVec2(ImGui::GetIO().MousePos)
				);

				const u32 node = workspace.m_Document->AddNode(nodeType, world);
				SelectOnly(workspace, node);
				editor::LogToWorkspace
				(
					workspace,
					editor::LogLevel::INFO,
					"Added %s",
					workspace.m_Document->NodeTypes()[nodeType].m_Name
				);
			}

			ImGui::EndDragDropTarget();
		}
	}

	static void DrawContextNodeItems(editor::Workspace& workspace, bool isOnNode)
	{
		if (ImGui::MenuItem("Add node...", "Shift+A"))
		{
			OpenSearch(workspace, workspace.m_ContextMenuWorldPosition, ui::INVALID_INDEX);
		}

		ui::RecordWidget(&workspace.m_Widgets, "Workspace/MenuItem/Add node...");

		if (workspace.m_Probe != nullptr)
		{
			workspace.m_Probe->m_ContextAddRect =
			{
				.min = editor::FromImVec2(ImGui::GetItemRectMin()),
				.max = editor::FromImVec2(ImGui::GetItemRectMax()),
			};
		}

		ui::ItemTooltip(CommandTooltip(editor::Command::ADD_NODE));
		ImGui::Separator();

		if (ImGui::MenuItem("Bypass", "M", false, isOnNode))
		{
			RunCommand(workspace, editor::Command::BYPASS);
		}

		RecordContextItem(workspace, "Bypass");
		ui::ItemTooltip(CommandTooltip(editor::Command::BYPASS));

		if (ImGui::MenuItem("Frame selection", "Ctrl+J", false, isOnNode))
		{
			RunCommand(workspace, editor::Command::FRAME_SELECTION);
		}

		RecordContextItem(workspace, "Frame selection");
		ui::ItemTooltip(CommandTooltip(editor::Command::FRAME_SELECTION));

		if (ImGui::MenuItem("Preview this node", nullptr, false, isOnNode))
		{
			workspace.m_Document->SetActiveNode(workspace.m_ContextMenuNode);
		}

		RecordContextItem(workspace, "Preview this node");
		ui::ItemTooltip(editor::PREVIEW_NODE_TOOLTIP);
		ImGui::Separator();
	}

	static void DrawContextEditItems(editor::Workspace& workspace, bool isOnNode)
	{
		if (ImGui::MenuItem("Cut", "Ctrl+X", false, isOnNode))
		{
			RunCommand(workspace, editor::Command::CUT);
		}

		RecordContextItem(workspace, "Cut");
		ui::ItemTooltip(CommandTooltip(editor::Command::CUT));

		if (ImGui::MenuItem("Copy", "Ctrl+C", false, isOnNode))
		{
			RunCommand(workspace, editor::Command::COPY);
		}

		RecordContextItem(workspace, "Copy");
		ui::ItemTooltip(CommandTooltip(editor::Command::COPY));

		if (ImGui::MenuItem("Paste", "Ctrl+V"))
		{
			PasteClipboardNodes(workspace, &workspace.m_ContextMenuWorldPosition);
		}

		RecordContextItem(workspace, "Paste");
		ui::ItemTooltip(CommandTooltip(editor::Command::PASTE));

		if (ImGui::MenuItem("Duplicate", "Shift+D", false, isOnNode))
		{
			RunCommand(workspace, editor::Command::DUPLICATE);
		}

		RecordContextItem(workspace, "Duplicate");
		ui::ItemTooltip(CommandTooltip(editor::Command::DUPLICATE));

		if (ImGui::MenuItem("Delete", "X", false, isOnNode))
		{
			RunCommand(workspace, editor::Command::DELETE_SELECTION);
		}

		RecordContextItem(workspace, "Delete");
		ui::ItemTooltip(CommandTooltip(editor::Command::DELETE_SELECTION));

		if (ImGui::MenuItem("Delete and reconnect", "Ctrl+Delete", false, isOnNode))
		{
			RunCommand(workspace, editor::Command::DELETE_AND_RECONNECT);
		}

		RecordContextItem(workspace, "Delete and reconnect");
		ui::ItemTooltip(CommandTooltip(editor::Command::DELETE_AND_RECONNECT));
	}

	// Whether another panel is a tab of the Graph: a layout file can hold that.
	bool IsGraphShared()
	{
		const ImGuiWindow* graph = ImGui::FindWindowByName("Graph");

		return graph != nullptr && graph->DockNode != nullptr && graph->DockNode->Windows.Size > 1;
	}

	// True when a key of the canvas asked for a change of the graph, or for the search that makes one.
	bool HasKeyEdit(const ui::CanvasEvents& events)
	{
		const bool hasRemovedLink = !events.m_RemovedLinks.empty();
		const bool isRemoving =
			hasRemovedLink ||
			events.m_IsDeleteRequested ||
			events.m_IsDeleteAndReconnectRequested ||
			events.m_IsCutRequested;

		const bool isAdding = events.m_IsAddNodeRequested || events.m_IsPasteRequested || events.m_IsDuplicateRequested;

		return isRemoving || isAdding || events.m_IsBypassRequested || events.m_IsFrameSelectionRequested;
	}
} // namespace

namespace editor
{
	void DrawGraph(editor::Workspace& workspace)
	{
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
		ImGui::PushStyleColor(ImGuiCol_WindowBg, ToImVec4(ui::ThemeColor(ui::ColorRole::CANVAS_BACKGROUND)));

		// The Graph stays in the middle of the layout: it cannot be undocked, and no other panel can become a tab of it,
		// because such a tab could not be taken out again. Set in every frame, because the layout file does not keep these
		// flags. The flags hold for every tab of the dock node, so a Graph that already shares its node goes without them
		// until it is alone.
		ImGuiWindowClass windowClass;

		if (!IsGraphShared())
		{
			windowClass.DockNodeFlagsOverrideSet =
				static_cast<int>(ImGuiDockNodeFlags_NoUndocking) | static_cast<int>(ImGuiDockNodeFlags_NoDockingOverMe);
		}

		ImGui::SetNextWindowClass(&windowClass);

		const bool isOpen = ImGui::Begin
		(
			"Graph",
			nullptr,
			ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoNavInputs
		);

		ImGui::PopStyleColor();
		ImGui::PopStyleVar();

		if (!isOpen)
		{
			// The canvas would not see the button go up and go on with the drag when it is shown again, and a number typed on a
			// card would never arrive.
			const bool isDragging = workspace.m_Canvas.m_DragType != ui::DragType::NONE;
			const bool isEditingValue = workspace.m_Canvas.m_ValueEdit.m_Type != ui::ValueEditType::NONE;

			if (isDragging || isEditingValue)
			{
				ui::EndHiddenCanvasEdit(workspace.m_Canvas, workspace.m_Document->View(), workspace.m_Events);
				ApplyEditedValues(workspace.m_Events, *workspace.m_Document);
			}

			ImGui::End();

			return;
		}

		const ui::GraphView view = workspace.m_Document->View();
		// the Outliner draws later, so this is what it saw in the last frame
		workspace.m_CanvasOptions.m_IsDeleteKeyTaken = workspace.m_OutlinerPanel.m_TakesDeleteKey;
		ui::DrawCanvas(workspace.m_Canvas, view, workspace.m_CanvasOptions, workspace.m_Events);
		workspace.m_GraphCenterWorld = ScreenToWorld
		(
			workspace.m_Canvas.m_View,
			workspace.m_Canvas.m_ScreenOrigin,
			workspace.m_Canvas.m_ScreenOrigin + workspace.m_Canvas.m_ScreenSize * 0.5f
		);

		// The graph takes its keys while the pointer is over it, without the keyboard focus. An edit by key also gives it the
		// focus, so that the next Ctrl+Z takes back that edit and not one of the Outliner, which takes the undo keys while it
		// has the focus.
		if (HasKeyEdit(workspace.m_Events))
		{
			ImGui::SetWindowFocus();
		}

		AcceptNodeTypeDrop(workspace);

		if (ImGui::BeginPopup("##graph_context"))
		{
			// An undo by key under the open menu can put another node behind the same index.
			const bool isCurrent = IsContextMenuCurrent(workspace);

			if (!isCurrent)
			{
				ImGui::CloseCurrentPopup();
			}

			const bool isOnNode = isCurrent && workspace.m_ContextMenuNode != ui::INVALID_INDEX;

			if (isOnNode && workspace.m_ContextMenuSocket != ui::INVALID_INDEX)
			{
				DrawResetMenuItems(workspace, view);
			}

			DrawContextNodeItems(workspace, isOnNode);

			DrawContextEditItems(workspace, isOnNode);
			ImGui::EndPopup();
		}

		ApplyCanvasEvents(workspace);
		ImGui::End();
	}

	void ApplyAddedLinks(editor::Workspace& workspace, const ui::CanvasEvents& events)
	{
		editor::IDocument& document = *workspace.m_Document;

		for (const ui::LinkRow& connection : events.m_AddedLinks)
		{
			// A fresh view for every link: the edits before it (moves, removed links, earlier links) changed the document.
			const ui::GraphView view = document.View();
			const std::size_t socketCount = view.m_Sockets.size();

			if (connection.m_FromSocket >= socketCount || connection.m_ToSocket >= socketCount)
			{
				editor::LogToWorkspace(workspace, editor::LogLevel::WARN, "Connection refused: a socket is gone");

				continue;
			}

			// The names are read before Connect, which rebuilds the view.
			const char* const fromName = ui::SocketTypeName(view.m_Sockets[connection.m_FromSocket].m_Type);
			const char* const toName = ui::SocketTypeName(view.m_Sockets[connection.m_ToSocket].m_Type);

			// Sockets that fit are refused for one reason only: the link would close a loop.
			const bool areSocketsFitting = ui::CanConnectSockets(view, connection.m_FromSocket, connection.m_ToSocket);

			if (!document.Connect(connection.m_FromSocket, connection.m_ToSocket))
			{
				const char* const reason = areSocketsFitting ? "it would close a loop" : "the sockets do not fit";
				editor::LogToWorkspace(workspace, editor::LogLevel::WARN, "Connection refused: %s", reason);

				continue;
			}

			editor::LogToWorkspace(workspace, editor::LogLevel::INFO, "Connected %s -> %s", fromName, toName);
		}
	}

	void ApplyNewActiveNode(editor::Workspace& workspace, u32 node)
	{
		editor::IDocument& document = *workspace.m_Document;
		// A fresh view: the edits before it changed the document, so the view of the draw may be gone.
		// A node index that no longer exists is dropped before it reaches the document, where an
		// out-of-range index would only clear the active flag (and record an undo step for it).
		const ui::GraphView view = document.View();

		if (node >= view.m_Nodes.size())
		{
			return;
		}

		document.SetActiveNode(node);
		const char* const activeTitle = document.View().m_Nodes[node].m_Title;
		editor::LogToWorkspace(workspace, editor::LogLevel::INFO, "Preview shows %s", activeTitle);
	}

	void ApplyNodeMove(editor::Workspace& workspace, const ui::CanvasEvents& events)
	{
		const bool hasMovedNodes = !events.m_MovedNodes.empty();
		const bool hasMovedFrames = !events.m_MovedFrames.empty();

		if (!hasMovedNodes && !hasMovedFrames)
		{
			return;
		}

		editor::IDocument& document = *workspace.m_Document;

		if (events.m_NodeInsert.m_Link != ui::INVALID_INDEX)
		{
			const ui::Vec2 positionBefore = NodePosition(document, events.m_NodeInsert.m_Node);

			if (document.InsertNodeInLink(events.m_NodeInsert, events.m_MoveDelta))
			{
				return;
			}

			editor::LogToWorkspace
			(
				workspace,
				editor::LogLevel::WARN,
				"The node was not put into the link: the document refused it"
			);

			if (NodePosition(document, events.m_NodeInsert.m_Node) != positionBefore)
			{
				return;
			}
		}

		document.MoveSelection(events.m_MovedNodes, events.m_MovedFrames, events.m_MoveDelta);
	}

	bool IsContextMenuCurrent(const editor::Workspace& workspace)
	{
		return workspace.m_Document->Revision() == workspace.m_ContextMenuRevision;
	}
} // namespace editor
