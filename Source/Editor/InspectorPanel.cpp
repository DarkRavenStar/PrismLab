// Source/Editor/InspectorPanel.cpp
// The Inspector panel: the settings, inputs and outputs of the selected node, and their resets.

#include <algorithm>
#include <array>
#include <vector>

#include "imgui.h"

#include "imgui_internal.h"

#include "Editor/MockNodeTypes.h"
#include "Editor/NodeSettingsInspector.h"
#include "Editor/Workspace.h"
#include "Editor/WorkspaceParts.h"
#include "UI/ColorSwatch.h"
#include "UI/Inspector.h"
#include "UI/Theme.h"
#include "UI/Tooltip.h"
#include "UI/ValueDrag.h"

namespace
{
	constexpr f32 INSPECTOR_SOCKET_DOT_X = 5.0f; // centre of an inspector row's socket dot, from the row's left edge
	constexpr f32 INSPECTOR_SOCKET_DOT_RADIUS = 4.5f;
	constexpr f32 TITLE_BAND_HEIGHT = 34.0f; // the node settings title band
	constexpr f32 TITLE_BAND_ROUNDING = 7.0f;
	constexpr f32 TITLE_BAND_PADDING_X = 12.0f;
	constexpr f32 TITLE_BAND_TITLE_Y = 8.0f;
	constexpr f32 TITLE_BAND_CATEGORY_Y = 9.0f;
	constexpr f32 TITLE_BAND_SPACE = 38.0f; // band plus gap
	constexpr const char* RESET_BUTTON_LABEL = "Reset";
	// Per component of a vector input: what its Inspector field shows and the menu item that resets it.
	constexpr std::array<const char*, ui::MAX_VECTOR_COMPONENTS> COMPONENT_FIELD_FORMATS =
	{
		"x %.3f",
		"y %.3f",
		"z %.3f",
	};
	// the same for a value that three decimals do not show, such as 0.0004
	constexpr std::array<const char*, ui::MAX_VECTOR_COMPONENTS> COMPONENT_FULL_FORMATS =
	{
		"x %.6g",
		"y %.6g",
		"z %.6g",
	};
	// where the controls of the Inspector's inputs start: a part of the panel's width plus a fixed length
	constexpr f32 INSPECTOR_NAME_FRACTION = 0.42f;
	constexpr f32 INSPECTOR_NAME_PADDING = 20.0f;

	// What the context menu of an Inspector field asked to reset; no socket: nothing.
	struct InspectorReset
	{
		u32 m_Socket = ui::INVALID_INDEX;
		u32 m_Component = 0;
		bool m_IsWholeSocket = false; // every component, not only m_Component
	};

	void CollectSelectedNodes(const ui::CanvasState& canvas, std::vector<u32>& nodes)
	{
		canvas.m_IsNodeSelected.CollectSetBits(nodes);
	}

	void RecordResetButton(editor::Workspace& workspace, u32 socket)
	{
		if (workspace.m_Probe != nullptr)
		{
			workspace.m_Probe->m_ResetButtonRects.push_back
			(
				{
					.m_Socket = socket,
					.m_Rect =
					{
						.min = editor::FromImVec2(ImGui::GetItemRectMin()),
						.max = editor::FromImVec2(ImGui::GetItemRectMax()),
					},
				}
			);
		}
	}

	// Records the Inspector field just drawn: in the widget table under its call and label (`widgetName`,
	// "Workspace/DragFloat/##f") and under the socket's name, "Workspace/Inspector/<socket name>" (a vector component after
	// the first as "Workspace/Inspector/<socket name>:<component>"), and for the probe of a test that asked for this socket.
	void RecordInspectorSocket
	(
		editor::Workspace& workspace,
		const char* widgetName,
		const char* socketName,
		u32 socket,
		u32 component
	)
	{
		ui::RecordWidget(&workspace.m_Widgets, widgetName);

		if (component == 0)
		{
			ui::RecordWidgetFormat(&workspace.m_Widgets, "Workspace/Inspector/%s", socketName);
		}
		else
		{
			ui::RecordWidgetFormat(&workspace.m_Widgets, "Workspace/Inspector/%s:%u", socketName, component);
		}

		if (workspace.m_Probe != nullptr &&
			workspace.m_Probe->m_InspectorSocket == socket &&
			workspace.m_Probe->m_InspectorComponent == component)
		{
			workspace.m_Probe->m_InspectorSocketRect =
			{
				.min = editor::FromImVec2(ImGui::GetItemRectMin()),
				.max = editor::FromImVec2(ImGui::GetItemRectMax()),
			};
		}
	}

	// The context menu of one component field: reset the component, or the whole input; what it chooses goes into `reset`.
	void DrawComponentContextMenu
	(
		editor::Workspace& workspace,
		const ui::GraphView& view,
		u32 socketIndex,
		u32 component,
		InspectorReset& reset
	)
	{
		// Recorded before the call: once the popup is open, Dear ImGui's last item is the popup's own window.
		ui::RecordWidget(&workspace.m_Widgets, "Workspace/BeginPopupContextItem/(dynamic)");

		if (!ImGui::BeginPopupContextItem())
		{
			return;
		}

		const editor::IDocument& document = *workspace.m_Document;
		const bool canResetComponent = CanResetSocketComponent(document, view, socketIndex, component);

		if (ImGui::MenuItem(editor::COMPONENT_RESET_LABELS[component], nullptr, false, canResetComponent))
		{
			reset = { .m_Socket = socketIndex, .m_Component = component };
		}

		ui::RecordWidget(&workspace.m_Widgets, "Workspace/MenuItem/(dynamic)");
		ui::RecordWidgetFormat(&workspace.m_Widgets, "Workspace/MenuItem/%s", editor::COMPONENT_RESET_LABELS[component]);
		ui::ItemTooltip("Put this one component back to the node type's default.");

		const bool canResetSocket = CanResetSocket(document, view, socketIndex);

		if (ImGui::MenuItem("Reset to default", nullptr, false, canResetSocket))
		{
			reset = { .m_Socket = socketIndex, .m_IsWholeSocket = true };
		}

		ui::RecordWidget(&workspace.m_Widgets, "Workspace/MenuItem/Reset to default");
		ui::ItemTooltip("Put every component of this input back to the node type's default.");

		ImGui::EndPopup();
	}

	// The fields of an unlinked vector input, one per component under each other. Each has the context menu of a value
	// field on a card; what it chooses goes into `reset`, for after all rows are drawn. The fields are one group, so
	// that what the caller puts beside them stands beside all of them.
	void DrawInspectorVector(editor::Workspace& workspace, const ui::GraphView& view, u32 socketIndex, InspectorReset& reset)
	{
		const ui::SocketRow socket = view.m_Sockets[socketIndex];
		const f32 fieldWidth = ImGui::CalcItemWidth();
		ImGui::BeginGroup();

		for (u32 component = 0; component < ui::ComponentCountOf(socket); ++component)
		{
			ImGui::SetNextItemWidth(fieldWidth);
			ImGui::PushID(static_cast<int>(component));
			f32 value = socket.m_Vector[component];
			const char* format = ui::IsShownByThreeDecimals(static_cast<f64>(value))
				? COMPONENT_FIELD_FORMATS[component]
				: COMPONENT_FULL_FORMATS[component];
			const ui::ValueDragInput dragInput = ui::BeginValueDragWidget();
			const bool isDragged = ImGui::DragFloat("##v", &value, 0.005f, 0.0f, 0.0f, format);

			RecordInspectorSocket(workspace, "Workspace/DragFloat/##v", socket.m_Name, socketIndex, component);
			ui::EndValueDragWidget(dragInput);

			if (isDragged)
			{
				workspace.m_Document->SetSocketComponent(socketIndex, component, value);
			}

			ui::ValueDragTooltip("Component of this unlinked input; drag to change it in steps of 0.005, double-click to type, "
								 "right-click to reset. No range limit.");

			DrawComponentContextMenu(workspace, view, socketIndex, component, reset);
			ImGui::PopID();
		}

		ImGui::EndGroup();
	}

	static void DrawInspectorColorValue(editor::Workspace& workspace, const ui::SocketRow& socket, u32 socketIndex)
	{
		f32 channels[3] = { socket.m_Color.r, socket.m_Color.g, socket.m_Color.b };
		const ui::ValueDragInput dragInput = ui::BeginValueDragWidget();
		constexpr ImGuiColorEditFlags COLOR_FLAGS =
			ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_NoLabel | ImGuiColorEditFlags_Float;
		const bool isAboveOne = ui::HasChannelAboveOne(socket.m_Color);
		const ImGuiColorEditFlags rangeFlag = isAboveOne ? ImGuiColorEditFlags_HDR : ImGuiColorEditFlags_None;
		const bool isPicked = ImGui::ColorEdit3("##c", channels, COLOR_FLAGS | rangeFlag);

		RecordInspectorSocket(workspace, "Workspace/ColorEdit3/##c", socket.m_Name, socketIndex, 0);
		ui::EndValueDragWidget(dragInput);

		if (isPicked)
		{
			workspace.m_Document->SetSocketColor(socketIndex, ui::PickedColor(channels, 1.0f));
		}

		ui::DrawDisplaySwatch(ui::PickedColor(channels, 1.0f), ui::ColorEditLayout::BUTTON_ONLY);
		ui::ItemTooltip("Colour of this unlinked input; click to open the colour picker.");
	}

	static void DrawInspectorBoolValue(editor::Workspace& workspace, const ui::SocketRow& socket, u32 socketIndex)
	{
		bool isOn = socket.m_Value > 0.5f;
		const bool isChanged = ImGui::Checkbox("##b", &isOn);
		RecordInspectorSocket(workspace, "Workspace/Checkbox/##b", socket.m_Name, socketIndex, 0);

		if (isChanged)
		{
			workspace.m_Document->SetSocketValue(socketIndex, isOn ? 1.0f : 0.0f);
		}

		ui::ItemTooltip("Value of this unlinked input: on or off.");
	}

	static void DrawInspectorIntValue(editor::Workspace& workspace, const ui::SocketRow& socket, u32 socketIndex)
	{
		int value = ui::SocketValueToInteger(socket.m_Value);
		const ui::ValueDragInput dragInput = ui::BeginValueDragWidget();
		const bool isDragged = ImGui::DragInt("##i", &value);
		RecordInspectorSocket(workspace, "Workspace/DragInt/##i", socket.m_Name, socketIndex, 0);
		ui::EndValueDragWidget(dragInput);

		if (isDragged)
		{
			workspace.m_Document->SetSocketValue(socketIndex, static_cast<f32>(value));
		}

		ui::ValueDragTooltip("Whole number of this unlinked input; drag to change it, double-click to type. No range limit.");
	}

	static void DrawInspectorFloatValue(editor::Workspace& workspace, const ui::SocketRow& socket, u32 socketIndex)
	{
		f32 value = socket.m_Value;
		const ui::ValueDragInput dragInput = ui::BeginValueDragWidget();
		const char* const format = ui::IsShownByThreeDecimals(static_cast<f64>(value)) ? "%.3f" : "%.6g";
		const bool isDragged = ImGui::DragFloat("##f", &value, 0.005f, 0.0f, 0.0f, format);

		RecordInspectorSocket(workspace, "Workspace/DragFloat/##f", socket.m_Name, socketIndex, 0);
		ui::EndValueDragWidget(dragInput);

		if (isDragged)
		{
			workspace.m_Document->SetSocketValue(socketIndex, value);
		}

		ui::ValueDragTooltip
		(
			"Value of this unlinked input; drag to change it in steps of 0.005, double-click to type. No range "
			"limit."
		);
	}

	void DrawInspectorSocket
	(
		editor::Workspace& workspace,
		const ui::GraphView& view,
		u32 socketIndex,
		bool isInput,
		bool isLinked,
		InspectorReset& reset
	)
	{
		const ui::SocketRow& socket = view.m_Sockets[socketIndex];
		const ImVec2 origin = ImGui::GetCursorScreenPos();
		editor::DrawDot
		(
			ImGui::GetWindowDrawList(),
			ImVec2(origin.x + ui::Scaled(INSPECTOR_SOCKET_DOT_X), origin.y + ImGui::GetFrameHeight() * 0.5f),
			ui::Scaled(INSPECTOR_SOCKET_DOT_RADIUS),
			ui::SocketColor(socket.m_Type)
		);

		const f32 columnX = ImGui::GetContentRegionAvail().x * INSPECTOR_NAME_FRACTION + ui::Scaled(INSPECTOR_NAME_PADDING);
		ImGui::Dummy(ImVec2(ui::Scaled(14.0f), 0.0f));
		ImGui::SameLine();
		ui::DrawFieldName(socket.m_Name, columnX);
		// Inputs keep room for the reset button, so a widget does not change width when the button appears.
		const f32 resetWidth = ImGui::CalcTextSize(RESET_BUTTON_LABEL).x + ImGui::GetStyle().FramePadding.x * 2.0f;
		ImGui::SetNextItemWidth(isInput ? -(resetWidth + ImGui::GetStyle().ItemSpacing.x) : -1.0f);

		if (!isInput)
		{
			ImGui::TextDisabled("%s", ui::SocketTypeName(socket.m_Type));
		}
		else if (isLinked)
		{
			ImGui::TextDisabled("linked");
		}
		else if (!socket.m_HasValue)
		{
			ImGui::TextDisabled("%s", ui::SocketTypeName(socket.m_Type));
		}
		else if (socket.m_Type == ui::SocketType::COLOR)
		{
			DrawInspectorColorValue(workspace, socket, socketIndex);
		}
		else if (socket.m_Type == ui::SocketType::BOOL)
		{
			DrawInspectorBoolValue(workspace, socket, socketIndex);
		}
		else if (socket.m_Type == ui::SocketType::INT)
		{
			DrawInspectorIntValue(workspace, socket, socketIndex);
		}
		else if (socket.m_Type == ui::SocketType::VECTOR)
		{
			DrawInspectorVector(workspace, view, socketIndex, reset);
		}
		else
		{
			DrawInspectorFloatValue(workspace, socket, socketIndex);
		}
	}

	static void DrawInspectorEmptyState()
	{
		ImGui::Spacing();
		ImGui::TextDisabled("No node selected");
		ImGui::Spacing();
		ImGui::TextWrapped("Click a node to edit its inputs here. Drag from a socket onto empty canvas to create a connected "
						   "node.");
	}

	static void DrawInspectorTitleBand(const ui::NodeRow& row, const ui::Fonts& fonts)
	{
		const ImVec2 bandOrigin = ImGui::GetCursorScreenPos();
		const f32 w = ImGui::GetContentRegionAvail().x;
		ImDrawList* drawList = ImGui::GetWindowDrawList();
		drawList->AddRectFilled
		(
			bandOrigin,
			ImVec2(bandOrigin.x + w, bandOrigin.y + ui::Scaled(TITLE_BAND_HEIGHT)),
			ui::ScaleBrightness(ui::NodeCategoryColor(row.m_Category), 0.9f),
			ui::Scaled(TITLE_BAND_ROUNDING)
		);

		ImGui::PushFont(fonts.m_Bold, editor::HEADING_FONT_SIZE);
		drawList->AddText
		(
			ImVec2(bandOrigin.x + ui::Scaled(TITLE_BAND_PADDING_X), bandOrigin.y + ui::Scaled(TITLE_BAND_TITLE_Y)),
			ui::ThemeColor(ui::ColorRole::TEXT),
			row.m_Title
		);

		ImGui::PopFont();
		const char* categoryName = ui::NodeCategoryName(row.m_Category);
		drawList->AddText
		(
			ImVec2
			(
				bandOrigin.x + w - ImGui::CalcTextSize(categoryName).x - ui::Scaled(TITLE_BAND_PADDING_X),
				bandOrigin.y + ui::Scaled(TITLE_BAND_CATEGORY_Y)
			),
			ui::WithAlpha(ui::ThemeColor(ui::ColorRole::TEXT), 170),
			categoryName
		);

		ImGui::Dummy(ImVec2(w, ui::Scaled(TITLE_BAND_SPACE)));
	}

	static void DrawNodeSettingsSection
	(
		editor::Workspace& workspace,
		const ui::NodeRow& row,
		u32 node,
		editor::PanelScratch& scratch
	)
	{
		if (IsReflectionAvailable(workspace.m_NodeSettingsInspector))
		{
			// Generated from the NodeSettings type table (Source/Reflect): add a tagged field there and it shows up here.
			editor::NodeSettings settings = editor::ReadNodeSettings(row);
			ui::FieldEdits& edits = scratch.m_FieldEdits;
			ui::ClearFieldEdits(edits);
			const bool isNodeSectionOpen = ImGui::CollapsingHeader("Node", ImGuiTreeNodeFlags_DefaultOpen);

			ui::RecordWidget(&workspace.m_Widgets, "Workspace/CollapsingHeader/Node");
			ui::ItemTooltip("Show or hide the settings of the node itself.");

			bool hasNodeEdit = false;

			if (isNodeSectionOpen)
			{
				hasNodeEdit = DrawNodeSettingsInspector(workspace.m_NodeSettingsInspector, settings, edits);
			}

			if (hasNodeEdit)
			{
				// Field-level undo: the document keeps the bytes of each changed field (flags reach the whole selection).
				workspace.m_Document->EditNodeFields(node, workspace.m_Canvas.m_IsNodeSelected, ui::EditsOf(edits));
			}
		}
		else
		{
			bool preview = (row.m_Flags & ui::NODE_SHOW_PREVIEW) != 0;
			bool bypass = (row.m_Flags & ui::NODE_BYPASSED) != 0;
			bool active = (row.m_Flags & ui::NODE_ACTIVE) != 0;

			if (ImGui::Checkbox("Thumbnail", &preview))
			{
				workspace.m_Document->ToggleFlag(workspace.m_Canvas.m_IsNodeSelected, ui::NODE_SHOW_PREVIEW);
			}

			ui::RecordWidget(&workspace.m_Widgets, "Workspace/Checkbox/Thumbnail");
			ui::ItemTooltip("Show a thumbnail inside the card of each selected node.");
			ImGui::SameLine();

			if (ImGui::Checkbox("Bypass", &bypass))
			{
				workspace.m_Document->ToggleFlag(workspace.m_Canvas.m_IsNodeSelected, ui::NODE_BYPASSED);
			}

			ui::RecordWidget(&workspace.m_Widgets, "Workspace/Checkbox/Bypass");
			ui::ItemTooltip(CommandTooltip(editor::Command::BYPASS));
			ImGui::SameLine();

			if (ImGui::Checkbox("Preview this", &active))
			{
				workspace.m_Document->SetActiveNode(active ? node : ui::INVALID_INDEX);
			}

			ui::RecordWidget(&workspace.m_Widgets, "Workspace/Checkbox/Preview this");
			ui::ItemTooltip(editor::PREVIEW_NODE_TOOLTIP);
		}
	}

	// The ids of one socket's widgets: the node's key and the socket's place in the node. An undo or redo that adds or removes
	// another node moves the sockets of the view, and a widget that is held must stay on its input.
	static void PushSocketID(const ui::NodeRow& row, u32 placeInNode)
	{
		ImGui::PushID(static_cast<int>(row.m_Key));
		ImGui::PushID(static_cast<int>(placeInNode));
	}

	static void PopSocketID()
	{
		ImGui::PopID();
		ImGui::PopID();
	}

	static void DrawInspectorInputs
	(
		editor::Workspace& workspace,
		const ui::GraphView& view,
		const ui::NodeRow& row,
		editor::PanelScratch& scratch,
		InspectorReset& fieldReset
	)
	{
		const std::vector<u32>& changedInputs = scratch.m_ResettableInputs;

		if (row.m_InputCount == 0)
		{
			return;
		}

		const bool isOpen = ImGui::CollapsingHeader("Inputs", ImGuiTreeNodeFlags_DefaultOpen);

		ui::RecordWidget(&workspace.m_Widgets, "Workspace/CollapsingHeader/Inputs");
		ui::ItemTooltip("Show or hide the inputs; a linked input takes its value from the link.");

		for (u32 s = 0; isOpen && s < row.m_InputCount; ++s)
		{
			const u32 placeInNode = row.m_OutputCount + s;
			const u32 socket = row.m_FirstSocket + placeInNode;
			PushSocketID(row, placeInNode);
			DrawInspectorSocket(workspace, view, socket, true, scratch.m_LinkedInputs[s] != 0, fieldReset);
			PopSocketID();

			if (std::find(changedInputs.begin(), changedInputs.end(), socket) == changedInputs.end())
			{
				continue;
			}

			// As tall as the widget it resets: one row, or every row of a vector.
			const f32 widgetHeight = ImGui::GetItemRectSize().y;
			ImGui::SameLine();
			PushSocketID(row, placeInNode);

			if (ImGui::Button(RESET_BUTTON_LABEL, ImVec2(0.0f, widgetHeight)))
			{
				scratch.m_SocketsToReset.push_back(socket);
			}

			ui::RecordWidget(&workspace.m_Widgets, "Workspace/Button/Reset");
			ui::RecordWidgetFormat(&workspace.m_Widgets, "Workspace/Button/Reset/%s", view.m_Sockets[socket].m_Name);
			RecordResetButton(workspace, socket);
			ui::ItemTooltip("Reset to default");
			PopSocketID();
		}

		if (isOpen)
		{
			ImGui::BeginDisabled(changedInputs.empty());

			if (ImGui::Button("Reset all inputs"))
			{
				scratch.m_SocketsToReset = changedInputs;
			}

			ui::RecordWidget(&workspace.m_Widgets, "Workspace/Button/Reset all inputs");
			RecordResetButton(workspace, ui::INVALID_INDEX);
			ImGui::EndDisabled();
			ui::ItemTooltip("Put every unlinked input of this node back to its default, as one undo step.");
		}
	}

	static void DrawInspectorOutputs
	(
		editor::Workspace& workspace,
		const ui::GraphView& view,
		const ui::NodeRow& row,
		InspectorReset& fieldReset
	)
	{
		if (row.m_OutputCount > 0)
		{
			const bool isOpen = ImGui::CollapsingHeader("Outputs", ImGuiTreeNodeFlags_DefaultOpen);

			ui::RecordWidget(&workspace.m_Widgets, "Workspace/CollapsingHeader/Outputs");
			ui::ItemTooltip("Show or hide the output sockets and their types.");

			for (u32 s = 0; isOpen && s < row.m_OutputCount; ++s)
			{
				PushSocketID(row, s);
				DrawInspectorSocket(workspace, view, row.m_FirstSocket + s, false, false, fieldReset);
				PopSocketID();
			}
		}
	}

	static void ApplyInspectorResets(editor::Workspace& workspace, editor::PanelScratch& scratch, InspectorReset& fieldReset)
	{
		if (!scratch.m_SocketsToReset.empty())
		{
			workspace.m_Document->ResetSocketsToDefault(scratch.m_SocketsToReset);
		}

		if (fieldReset.m_Socket != ui::INVALID_INDEX)
		{
			if (fieldReset.m_IsWholeSocket)
			{
				workspace.m_Document->ResetSocketsToDefault({ &fieldReset.m_Socket, 1 });
			}
			else
			{
				workspace.m_Document->ResetSocketComponent(fieldReset.m_Socket, fieldReset.m_Component);
			}
		}
	}

	// The node the Inspector shows: the first selected one, INVALID_INDEX for none. While a typed value waits for its widget
	// it stays the node of the last frame.
	u32 FindInspectedNode(editor::Workspace& workspace, const ui::GraphView& view)
	{
		editor::PanelScratch& scratch = workspace.m_Scratch;
		const bool isSameDocument = scratch.m_InspectedDocumentSerial == workspace.m_DocumentSerial;
		const bool isTextUnapplied = ui::HasUnappliedText();

		if (isSameDocument && isTextUnapplied && scratch.m_InspectedNodeKey != 0)
		{
			const auto inspected = std::ranges::find(view.m_Nodes, scratch.m_InspectedNodeKey, &ui::NodeRow::m_Key);

			if (inspected != view.m_Nodes.end())
			{
				return static_cast<u32>(inspected - view.m_Nodes.begin());
			}
		}

		// The selection is sized by the canvas: with the Graph panel hidden it can still name nodes that are gone.
		const u32 selected = scratch.m_SelectedNodes.empty() ? ui::INVALID_INDEX : scratch.m_SelectedNodes.front();
		const bool isSelectionValid = selected < view.m_Nodes.size();
		scratch.m_InspectedNodeKey = isSelectionValid ? view.m_Nodes[selected].m_Key : 0;
		scratch.m_InspectedDocumentSerial = workspace.m_DocumentSerial;

		return isSelectionValid ? selected : ui::INVALID_INDEX;
	}

	// Returns FindInspectedNode, and releases a widget that is still held for the node shown before: an undo by key during a
	// drag can select another node, and the widget would go on editing that one. Called inside the Inspector window, whose
	// popups (the colour picker) count as part of it.
	static u32 FindShownNode(editor::Workspace& workspace, const ui::GraphView& view)
	{
		const editor::PanelScratch& scratch = workspace.m_Scratch;
		const u32 previousKey = scratch.m_InspectedNodeKey;
		const u32 previousSerial = scratch.m_InspectedDocumentSerial;
		const u32 node = FindInspectedNode(workspace, view);
		const bool isOtherNode =
			scratch.m_InspectedNodeKey != previousKey || scratch.m_InspectedDocumentSerial != previousSerial;
		const ImGuiWindow* const heldIn = ImGui::GetCurrentContext()->ActiveIdWindow;
		const ImGuiWindow* const heldRoot = heldIn == nullptr ? nullptr : heldIn->RootWindow->RootWindowPopupTree->RootWindow;
		const bool isHeldHere = heldRoot == ImGui::GetCurrentWindow()->RootWindow;

		if (isOtherNode && isHeldHere)
		{
			ImGui::ClearActiveID();
		}

		return node;
	}
} // namespace

namespace editor
{
	void DrawInspector(editor::Workspace& workspace)
	{
		if (workspace.m_Probe != nullptr)
		{
			workspace.m_Probe->m_ResetButtonRects.clear();
		}

		if (!ImGui::Begin("Inspector"))
		{
			ImGui::End();

			return;
		}

		const ui::GraphView view = workspace.m_Document->View();
		std::vector<u32>& selectedNodes = workspace.m_Scratch.m_SelectedNodes;
		CollectSelectedNodes(workspace.m_Canvas, selectedNodes);

		const u32 node = FindShownNode(workspace, view);

		if (node == ui::INVALID_INDEX)
		{
			DrawInspectorEmptyState();

			ImGui::End();

			return;
		}

		const ui::NodeRow& row = view.m_Nodes[node];
		// Asked before any widget below can edit the document.
		editor::PanelScratch& scratch = workspace.m_Scratch;
		RefreshResettableInputs(*workspace.m_Document, workspace.m_DocumentSerial, view, node, scratch);
		InspectorReset fieldReset;
		const ui::Fonts& fonts = ui::GetFonts();
		// Title band in the category colour.
		DrawInspectorTitleBand(row, fonts);

		if (selectedNodes.size() > 1)
		{
			ImGui::TextDisabled("+ %u more selected", static_cast<u32>(selectedNodes.size() - 1));
		}

		if (const char* message = workspace.m_Document->NodeDiagnostic(node))
		{
			ImGui::PushStyleColor(ImGuiCol_Text, ui::ThemeColor(ui::ColorRole::STATUS_ERROR));
			ImGui::TextWrapped("%s", message);
			ImGui::PopStyleColor();
		}

		const u32 nodeType = workspace.m_Document->NodeTypeIndex(node);

		if (nodeType != ui::INVALID_INDEX)
		{
			ImGui::TextDisabled("%s", workspace.m_Document->NodeTypes()[nodeType].m_Description);
		}

		ImGui::Spacing();

		DrawNodeSettingsSection(workspace, row, node, scratch);

		ImGui::Spacing();

		DrawInspectorInputs(workspace, view, row, scratch, fieldReset);

		DrawInspectorOutputs(workspace, view, row, fieldReset);

		ApplyInspectorResets(workspace, scratch, fieldReset);

		ImGui::End();
	}

	void RefreshResettableInputs
	(
		const editor::IDocument& document,
		u32 documentSerial,
		const ui::GraphView& view,
		u32 node,
		editor::PanelScratch& scratch
	)
	{
		// Every edit, undo and redo moves the revision, and a replaced document moves the serial.
		// The address too: a document swapped in without a serial bump (a test helper) must not reuse the lists.
		const bool isSameDocument =
			scratch.m_ResettableDocumentSerial == documentSerial && scratch.m_ResettableDocument == &document;
		const bool isSameRevision = scratch.m_ResettableRevision == document.Revision();
		const bool isSameNode = scratch.m_ResettableNode == node;
		const bool isCached = scratch.m_HasResettableInputs && isSameDocument && isSameRevision && isSameNode;

		if (!isCached)
		{
			editor::FindLinkedInputs(view, node, scratch.m_LinkedInputs);
			editor::FindResettableInputs(document, view, node, scratch.m_LinkedInputs, scratch.m_ResettableInputs);
			scratch.m_HasResettableInputs = true;
			scratch.m_ResettableDocumentSerial = documentSerial;
			scratch.m_ResettableDocument = &document;
			scratch.m_ResettableRevision = document.Revision();
			scratch.m_ResettableNode = node;
		}

		scratch.m_SocketsToReset.clear();
	}
} // namespace editor
