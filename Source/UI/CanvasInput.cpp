// Source/UI/CanvasInput.cpp
// Mouse and keyboard input of the node canvas: hover, selection, moves, box select, link and value drags, wheel navigation,
// the popup of a typed value or a colour, and the key shortcuts. DrawCanvas (CanvasDraw.cpp) calls these before it draws.

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "imgui.h"

#include "Core/Assert.h"
#include "UI/Canvas.h"
#include "UI/CanvasParts.h"
#include "UI/Tooltip.h"
#include "UI/ValueDrag.h"
#include "UI/WidgetTable.h"

namespace
{
	// screen pixels of one wheel notch of a two-finger scroll
	constexpr f32 TOUCHPAD_PAN_PIXELS_PER_NOTCH = 40.0f;
	constexpr f32 CLICK_THRESHOLD_PIXELS = 4.0f;
	// Extra reach of the link cells, in pixels: covers the rounding of the world to screen round trip, so a cell never misses a link the
	// exact test would take.
	constexpr f32 LINK_GRID_SLACK_PIXELS = 2.0f;
	constexpr f32 SNAP_STEP = ui::GRID_SPACING * 0.5f;
	constexpr const char* VALUE_POPUP_NAME = "##canvas_value";
	constexpr f32 VALUE_INPUT_WIDTH = 110.0f; // pixels
	constexpr f32 VALUE_PICKER_WIDTH = 220.0f; // pixels
	// a socket is hit within at least this many screen pixels of its centre, however far the view is zoomed out
	constexpr f32 MIN_SOCKET_HIT_PIXELS = 9.0f;

	void SelectSingleNode(ui::CanvasState& canvasState, u32 node)
	{
		ui::ClearSelection(canvasState);

		if (node != ui::INVALID_INDEX)
		{
			canvasState.m_IsNodeSelected.Set(node);
		}
	}

	// Select the frame and every node whose rectangle lies inside it, so dragging the frame moves its children.
	void SelectFrameWithChildren(ui::CanvasState& canvasState, const ui::GraphView& graphView, u32 frame)
	{
		const ui::FrameRow& fr = graphView.m_Frames[frame];
		const ui::Rect frameRect = ui::MakeRect(fr.m_Position, fr.m_Size);
		canvasState.m_IsFrameSelected.Set(frame);

		for (u32 i = 0; i < graphView.m_Nodes.size(); ++i)
		{
			if (ui::DoesFrameHold(frameRect, canvasState.m_NodeLayouts[i].m_Rect))
			{
				canvasState.m_IsNodeSelected.Set(i);
			}
		}

		for (u32 f = 0; f < graphView.m_Frames.size(); ++f)
		{
			if (f == frame)
			{
				continue;
			}

			const ui::FrameRow& other = graphView.m_Frames[f];
			const bool isInsideFrame = ui::DoesFrameHold(frameRect, ui::MakeRect(other.m_Position, other.m_Size));

			if (isInsideFrame)
			{
				canvasState.m_IsFrameSelected.Set(f);
			}
		}
	}

	// Decides the (output, input) order of a finished link drag and reports it.
	void FinishLink(ui::CanvasState& canvasState, const ui::GraphView& graphView, u32 targetSocket, ui::CanvasEvents& events)
	{
		const u32 sourceSocket = canvasState.m_LinkSourceSocket;

		if (targetSocket == ui::INVALID_INDEX)
		{
			// Released on empty canvas (not over another node). A picked-up link is only removed; a new one offers to
			// create a node there.
			if (canvasState.m_DetachedLink != ui::INVALID_INDEX)
			{
				events.m_RemovedLinks.push_back(canvasState.m_DetachedLink);
			}
			else
			{
				events.m_WasLinkDroppedOnEmpty = true;
				events.m_DroppedLinkSocket = sourceSocket;
			}

			return;
		}

		if (canvasState.m_DetachedLink != ui::INVALID_INDEX &&
			targetSocket == graphView.m_Links[canvasState.m_DetachedLink].m_ToSocket)
		{
			return; // a picked-up link put back on its own input: nothing changed
		}

		const ui::NodeRow& fromNode = graphView.m_Nodes[canvasState.m_SocketOwnerNodes[sourceSocket]];
		const bool fromIsOutput = (sourceSocket - fromNode.m_FirstSocket) < fromNode.m_OutputCount;
		const ui::NodeRow& toNode = graphView.m_Nodes[canvasState.m_SocketOwnerNodes[targetSocket]];
		const bool toIsOutput = (targetSocket - toNode.m_FirstSocket) < toNode.m_OutputCount;

		if (fromIsOutput == toIsOutput ||
			canvasState.m_SocketOwnerNodes[sourceSocket] == canvasState.m_SocketOwnerNodes[targetSocket])
		{
			return; // same side or same node: the drag is cancelled and a picked-up link stays
		}

		const u32 outputSocket = fromIsOutput ? sourceSocket : targetSocket;
		const u32 inputSocket = fromIsOutput ? targetSocket : sourceSocket;

		if (ui::CanConnectSockets(graphView, outputSocket, inputSocket))
		{
			if (canvasState.m_DetachedLink != ui::INVALID_INDEX)
			{
				events.m_MovedLinks.push_back
				(
					{
						.m_Link = canvasState.m_DetachedLink,
						.m_FromSocket = outputSocket,
						.m_ToSocket = inputSocket,
					}
				);
			}
			else
			{
				events.m_AddedLinks.push_back
				(
					{
						.m_FromSocket = outputSocket,
						.m_ToSocket = inputSocket,
					}
				);
			}
		}
	}

	// How far the pointer moves before a press is a drag, in screen pixels.
	f32 DragThreshold(const ui::CanvasState& canvasState)
	{
		const bool isFinger = ImGui::GetIO().MouseSource == ImGuiMouseSource_TouchScreen;
		const f32 pixels = isFinger ? ui::TOUCH_DRAG_THRESHOLD_PIXELS : CLICK_THRESHOLD_PIXELS;

		return ui::ScaledPixels(canvasState.m_View, pixels);
	}

	bool IsPastClickThreshold(const ui::CanvasState& canvasState, core::Vec2 screenDelta)
	{
		const f32 threshold = DragThreshold(canvasState);

		const f32 distanceX = std::fabs(screenDelta.x);
		const f32 distanceY = std::fabs(screenDelta.y);

		return distanceX > threshold || distanceY > threshold;
	}

	// The socket the dragged link takes on the hovered card's body. A picked-up link over the card it was picked from
	// takes none, so that letting go there does not move it to another input.
	u32 HoveredBodyDropSocket(const ui::CanvasState& canvasState, const ui::GraphView& graphView)
	{
		const u32 node = canvasState.m_HoveredNode;

		if (canvasState.m_DetachedLink < graphView.m_Links.size())
		{
			const u32 pickedFrom = graphView.m_Links[canvasState.m_DetachedLink].m_ToSocket;

			const std::size_t ownerCount = canvasState.m_SocketOwnerNodes.size();

			if (pickedFrom < ownerCount && canvasState.m_SocketOwnerNodes[pickedFrom] == node)
			{
				return ui::INVALID_INDEX;
			}
		}

		return ui::BodyDropSocket(canvasState, graphView, node, canvasState.m_LinkSourceSocket);
	}

	// The link the running move would put its node into: only a node that is moved by itself goes into one.
	// `layoutShift` is what the move added to its offset since the cached layout was computed.
	ui::LinkInsert FindMoveInsert
	(
		const ui::CanvasState& canvasState,
		const ui::GraphView& graphView,
		core::Vec2 layoutShift,
		core::Vec2 mouseWorld
	)
	{
		const u32 node = canvasState.m_PressedNode;

		const u32 selectionSize = canvasState.m_IsNodeSelected.Size();

		if (node >= selectionSize || !canvasState.m_IsNodeSelected[node])
		{
			return {};
		}

		const u32 selectedNodeCount = ui::SelectedNodeCount(canvasState);

		if (selectedNodeCount != 1)
		{
			return {};
		}

		const bool isAnyFrameSelected = canvasState.m_IsFrameSelected.Any();

		if (isAnyFrameSelected)
		{
			return {};
		}

		ui::Rect nodeRect = canvasState.m_NodeLayouts[node].m_Rect;
		nodeRect.min = nodeRect.min + layoutShift;
		nodeRect.max = nodeRect.max + layoutShift;

		return ui::FindLinkInsert(canvasState, graphView, node, nodeRect, mouseWorld);
	}

	// The keys that turn a click on a link or a socket into removing it: Alt alone.
	bool IsBreakClickHeld(const ImGuiIO& io)
	{
		return io.KeyAlt && !io.KeyCtrl && !io.KeyShift;
	}

	void ReportSocketLinkRemoval(const ui::GraphView& graphView, u32 socket, ui::CanvasEvents& events)
	{
		for (u32 link = 0; link < graphView.m_Links.size(); ++link)
		{
			if (graphView.m_Links[link].m_FromSocket == socket ||
				graphView.m_Links[link].m_ToSocket == socket)
			{
				events.m_RemovedLinks.push_back(link);
			}
		}
	}

	void PanByScreenDelta(ui::CanvasState& canvasState, core::Vec2 screenDelta)
	{
		canvasState.m_View.m_Pan = canvasState.m_View.m_Pan - screenDelta * (1.0f / ui::PixelsPerWorldUnit(canvasState.m_View));
	}

	// How deep a cursor at `position` is in the edge zones of a canvas side from `low` to `high`: from -1 (at or beyond
	// `low`) through 0 (in neither zone) to 1 (at or beyond `high`).
	f32 EdgeZoneDepth(f32 position, f32 low, f32 high, f32 zone)
	{
		const f32 depthAtLow = std::clamp((low + zone - position) / zone, 0.0f, 1.0f);
		const f32 depthAtHigh = std::clamp((position - high + zone) / zone, 0.0f, 1.0f);

		return depthAtHigh - depthAtLow;
	}

	// The depth one axis pans with: beyond an edge it counts at once, inside an edge zone only after the cursor has stayed
	// there for EDGE_PAN_DELAY_SECONDS. `zoneSeconds` is that stay, which this frame adds to or ends.
	f32 EdgePanDepth(f32 position, f32 low, f32 high, f32 zone, f32 frameSeconds, f32& zoneSeconds)
	{
		const f32 depth = EdgeZoneDepth(position, low, high, zone);
		const bool isBeyond = position < low || position >= high;

		if (depth == 0.0f || isBeyond)
		{
			zoneSeconds = 0.0f;

			return depth;
		}

		zoneSeconds += frameSeconds;

		return zoneSeconds >= ui::EDGE_PAN_DELAY_SECONDS ? depth : 0.0f;
	}

	// A move, box select or link drag held at an edge of the canvas brings what lies beyond that edge into view.
	void PanAtCanvasEdge(ui::CanvasState& canvasState, const ImGuiIO& io, core::Vec2 mouseScreen)
	{
		const ui::DragType type = canvasState.m_DragType;
		const bool isGraphDrag = type == ui::DragType::MOVE || type == ui::DragType::BOX_SELECT || type == ui::DragType::LINK;

		bool canEdgePan = isGraphDrag && canvasState.m_WasDragged;

		if (canEdgePan)
		{
			canEdgePan = ImGui::IsMouseDown(ImGuiMouseButton_Left);
		}

		if (canEdgePan)
		{
			canEdgePan = ImGui::IsMousePosValid();
		}

		if (!canEdgePan)
		{
			canvasState.m_EdgeZoneSeconds = {};

			return;
		}

		const core::Vec2 low = canvasState.m_ScreenOrigin;
		const core::Vec2 high = low + canvasState.m_ScreenSize;
		const f32 seconds = std::min(io.DeltaTime, ui::EDGE_PAN_MAX_FRAME_SECONDS);
		core::Vec2& zoneSeconds = canvasState.m_EdgeZoneSeconds;
		const f32 zone = ui::ScaledPixels(canvasState.m_View, ui::EDGE_PAN_ZONE);
		const core::Vec2 depth =
		{
			.x = EdgePanDepth(mouseScreen.x, low.x, high.x, zone, seconds, zoneSeconds.x),
			.y = EdgePanDepth(mouseScreen.y, low.y, high.y, zone, seconds, zoneSeconds.y),
		};

		// The graph moves away from the edge, so that the view moves toward it.
		const f32 speed = ui::ScaledPixels(canvasState.m_View, ui::EDGE_PAN_SPEED);
		PanByScreenDelta(canvasState, depth * (-speed * seconds));
	}

	// Reports a right click (a right release without a drag) on what is hovered; an unselected node becomes selected.
	void RequestContextMenu(ui::CanvasState& canvasState, core::Vec2 mouseWorld, ui::CanvasEvents& events)
	{
		events.m_IsContextMenuRequested = true;
		events.m_ClickWorldPosition = mouseWorld;
		events.m_ContextMenuNode = canvasState.m_HoveredNode;
		events.m_ContextMenuSocket = canvasState.m_HoveredValueSocket;
		events.m_ContextMenuComponent = canvasState.m_HoveredValueComponent;

		if (canvasState.m_HoveredNode != ui::INVALID_INDEX &&
			!canvasState.m_IsNodeSelected[canvasState.m_HoveredNode])
		{
			SelectSingleNode(canvasState, canvasState.m_HoveredNode);
			events.m_HasSelectionChanged = true;
		}
	}

	// The selection operation a click on a node asks for, from the held modifier keys.
	ui::NodeClickOp NodeClickOpFromKeys(const ImGuiIO& io)
	{
		if (io.KeyCtrl && io.KeyShift)
		{
			return ui::NodeClickOp::SET_ACTIVE;
		}

		if (io.KeyShift)
		{
			return ui::NodeClickOp::ADD;
		}

		return io.KeyCtrl ? ui::NodeClickOp::TOGGLE : ui::NodeClickOp::SELECT_ONLY;
	}

	ui::BoxSelectOp BoxSelectOpFromKeys(const ImGuiIO& io)
	{
		if (io.KeyCtrl)
		{
			return ui::BoxSelectOp::INVERT;
		}

		if (io.KeyShift)
		{
			return ui::BoxSelectOp::ADD;
		}

		return io.KeyAlt ? ui::BoxSelectOp::REMOVE : ui::BoxSelectOp::REPLACE;
	}

	// Whether an item is selected while a box select runs, from what was selected at the press and what the box covers.
	bool IsSelectedByBox(ui::BoxSelectOp op, bool wasSelected, bool isCovered)
	{
		switch (op)
		{
			case ui::BoxSelectOp::ADD: return wasSelected || isCovered;
			case ui::BoxSelectOp::INVERT: return wasSelected != isCovered;
			case ui::BoxSelectOp::REMOVE: return wasSelected && !isCovered;
			default: return isCovered;
		}
	}

	// Starts a drag that holds row indices of the drawn view: CancelStaleDrag compares what is recorded here.
	void BeginGraphDrag(ui::CanvasState& canvasState, const ui::GraphView& graphView, ui::DragType type)
	{
		canvasState.m_DragType = type;
		canvasState.m_DragRevision = graphView.m_Revision;
		canvasState.m_DragSocketCount = static_cast<u32>(graphView.m_Sockets.size());
		canvasState.m_DragLinkCount = static_cast<u32>(graphView.m_Links.size());
		canvasState.m_IsDragChangeExpected = true;
	}

	// The left button went down on the hovered node. A plain or Shift press selects at once; Ctrl waits for the release
	// (toggle) or for a drag (add).
	void PressNode(ui::CanvasState& canvasState, const ui::GraphView& graphView, ui::NodeClickOp op, ui::CanvasEvents& events)
	{
		const u32 node = canvasState.m_HoveredNode;

		if (op == ui::NodeClickOp::SET_ACTIVE)
		{
			events.m_NewActiveNode = node;
			canvasState.m_ActiveNode = node;

			if (!canvasState.m_IsNodeSelected[node])
			{
				// outside the selection the gesture only picks the previewed node: there is nothing to drag
				return;
			}
		}
		else if (op == ui::NodeClickOp::ADD)
		{
			canvasState.m_IsNodeSelected.Set(node);
			events.m_HasSelectionChanged = true;
		}
		else if (op == ui::NodeClickOp::SELECT_ONLY && !canvasState.m_IsNodeSelected[node])
		{
			SelectSingleNode(canvasState, node);
			events.m_HasSelectionChanged = true;
		}

		canvasState.m_NodeClickOp = op;
		canvasState.m_PressedNode = node;
		BeginGraphDrag(canvasState, graphView, ui::DragType::MOVE);
	}

	// The press on a node ended without a drag.
	void ClickNode(ui::CanvasState& canvasState, ui::CanvasEvents& events)
	{
		const u32 node = canvasState.m_PressedNode;

		if (canvasState.m_NodeClickOp == ui::NodeClickOp::SELECT_ONLY)
		{
			// a click on one of several selected nodes keeps just that node
			SelectSingleNode(canvasState, node);

			events.m_HasSelectionChanged = true;
		}
		else if (canvasState.m_NodeClickOp == ui::NodeClickOp::TOGGLE)
		{
			canvasState.m_IsNodeSelected.Toggle(node);
			events.m_HasSelectionChanged = true;
		}
	}

	// A press on a value field selects its node, so that the Inspector shows what is being edited. A selected node keeps
	// the selection as it is; with Shift or Ctrl the node is added to it.
	void SelectPressedValueNode(ui::CanvasState& canvasState, u32 node, bool isAdding, ui::CanvasEvents& events)
	{
		const u32 selectionSize = canvasState.m_IsNodeSelected.Size();

		if (node >= selectionSize || canvasState.m_IsNodeSelected[node])
		{
			return;
		}

		if (!isAdding)
		{
			ui::ClearSelection(canvasState);
		}

		canvasState.m_IsNodeSelected.Set(node);
		events.m_HasSelectionChanged = true;
	}

	// A left press on empty canvas; the caller has set where the drag began.
	void BeginBoxSelect
	(
		ui::CanvasState& canvasState,
		const ui::GraphView& graphView,
		ui::BoxSelectOp op,
		ui::CanvasEvents& events
	)
	{
		canvasState.m_BoxSelectOp = op;
		canvasState.m_BoxBaseNodes = canvasState.m_IsNodeSelected;
		canvasState.m_BoxBaseFrames = canvasState.m_IsFrameSelected;
		canvasState.m_BoxBaseLink = canvasState.m_LinkSelection;
		canvasState.m_PressedLink = canvasState.m_HoveredLink;

		if (op == ui::BoxSelectOp::REPLACE)
		{
			ui::ClearSelection(canvasState);
			events.m_HasSelectionChanged = true;
		}

		BeginGraphDrag(canvasState, graphView, ui::DragType::BOX_SELECT);
	}

	// The value of the field being edited, `socket` its socket.
	void ReportValue(ui::CanvasState& canvasState, u32 socket, f32 value, ui::CanvasEvents& events)
	{
		events.m_EditedValueSocket = socket;
		events.m_EditedValueComponent = canvasState.m_ValueEdit.m_Component;
		events.m_EditedValue = value;
		canvasState.m_ValueEdit.m_IsOwnChangePending = true;
	}

	// Escape or a right click takes the running drag back: nothing moves or connects, a box select gives back the earlier
	// selection and a value drag reports the value it began with.
	void CancelDrag(ui::CanvasState& canvasState, const ui::GraphView& graphView, ui::CanvasEvents& events)
	{
		if (canvasState.m_DragType == ui::DragType::VALUE)
		{
			const ui::ValueFieldEdit& edit = canvasState.m_ValueEdit;

			const std::size_t socketCount = graphView.m_Sockets.size();
			const bool isDragOfKnownSocket = edit.m_Type == ui::ValueEditType::DRAG && edit.m_Socket < socketCount;
			f32 currentValue = edit.m_StartValue;

			if (isDragOfKnownSocket)
			{
				currentValue = ui::SocketComponent(graphView.m_Sockets[edit.m_Socket], edit.m_Component);
			}

			if (isDragOfKnownSocket && currentValue != edit.m_StartValue)
			{
				ReportValue(canvasState, edit.m_Socket, edit.m_StartValue, events);
			}

			ui::EndValueEdit(canvasState);
		}

		if (canvasState.m_DragType == ui::DragType::BOX_SELECT)
		{
			canvasState.m_IsNodeSelected = canvasState.m_BoxBaseNodes;
			canvasState.m_IsFrameSelected = canvasState.m_BoxBaseFrames;
			canvasState.m_LinkSelection = canvasState.m_BoxBaseLink;
			events.m_HasSelectionChanged = true;
		}

		ui::EndDrag(canvasState);
	}

	// The left button is held on a value field: numbers follow the horizontal drag; a release without a drag toggles a
	// bool or opens the colour picker.
	void UpdateValueDrag
	(
		ui::CanvasState& canvasState,
		const ui::GraphView& graphView,
		core::Vec2 mouseScreen,
		ui::CanvasEvents& events
	)
	{
		ui::ValueFieldEdit& edit = canvasState.m_ValueEdit;

		if (edit.m_Type != ui::ValueEditType::DRAG)
		{
			canvasState.m_DragType = ui::DragType::NONE;

			return;
		}

		const u32 socketIndex = edit.m_Socket;
		const ui::SocketRow& socket = graphView.m_Sockets[socketIndex];
		const bool isNumber = ui::IsNumberType(socket.m_Type);
		const core::Vec2 fromStart = mouseScreen - canvasState.m_DragStart;

		if (isNumber
			? std::fabs(fromStart.x) > DragThreshold(canvasState)
			: IsPastClickThreshold(canvasState, fromStart))
		{
			canvasState.m_WasDragged = true;
		}

		if (isNumber && canvasState.m_WasDragged)
		{
			const bool isWholeNumber = socket.m_Type == ui::SocketType::INT;
			const f32 valuePerPixel = isWholeNumber ? ui::INT_VALUE_PER_PIXEL : ui::FLOAT_VALUE_PER_PIXEL;
			edit.m_DragPixels += (mouseScreen.x - edit.m_DragMouseX) * ui::ValueDragSpeedFactor(ImGui::GetIO().KeyShift);

			edit.m_DragMouseX = mouseScreen.x;
			const f32 unrounded = edit.m_StartValue + edit.m_DragPixels * valuePerPixel;
			const f32 value = isWholeNumber ? std::round(unrounded) : unrounded;

			if (value != ui::SocketComponent(socket, edit.m_Component))
			{
				ReportValue(canvasState, socketIndex, value, events);
			}
		}

		ImGui::SetMouseCursor(isNumber ? ImGuiMouseCursor_ResizeEW : ImGuiMouseCursor_Hand);

		if (ImGui::IsMouseDown(ImGuiMouseButton_Left))
		{
			return;
		}

		const bool isClick = !canvasState.m_WasDragged;

		if (isClick && socket.m_Type == ui::SocketType::BOOL)
		{
			ReportValue(canvasState, socketIndex, socket.m_Value > 0.5f ? 0.0f : 1.0f, events);
		}

		ui::EndValueEdit(canvasState);

		if (isClick && socket.m_Type == ui::SocketType::COLOR)
		{
			ui::BeginValueEdit(canvasState, graphView, socketIndex, ui::ValueEditType::COLOR_PICKER);
		}
	}

	void FormatValueText(char* text, std::size_t capacity, const ui::SocketRow& socket, u32 component)
	{
		if (socket.m_Type == ui::SocketType::INT)
		{
			std::snprintf(text, capacity, "%d", ui::SocketValueToInteger(socket.m_Value));
		}
		else
		{
			std::snprintf(text, capacity, "%.7g", static_cast<double>(ui::SocketComponent(socket, component)));
		}
	}

	// Reports the typed text as the socket's value when all of it is a number that differs from what the input started with.
	void ReportTypedValue(ui::CanvasState& canvasState, const ui::SocketRow& socket, ui::CanvasEvents& events)
	{
		const ui::ValueFieldEdit& edit = canvasState.m_ValueEdit;
		char unchangedText[sizeof(edit.m_Text)];
		FormatValueText(unchangedText, sizeof(unchangedText), socket, edit.m_Component);
		char* textEnd = nullptr;
		const f32 parsed = std::strtof(edit.m_Text, &textEnd);
		const bool isParsedFinite = std::isfinite(parsed);
		const bool isTextChanged = std::strcmp(edit.m_Text, unchangedText) != 0;
		// "1/3" or "2*3" is not the number it starts with
		const bool isWholeText = textEnd[std::strspn(textEnd, " ")] == '\0';
		const bool isNewNumber = textEnd != edit.m_Text && isWholeText && isParsedFinite && isTextChanged;

		if (isNewNumber)
		{
			// a whole number is cut to the i32 range, as the field shows it
			const f32 reported =
				socket.m_Type == ui::SocketType::INT ? static_cast<f32>(ui::SocketValueToInteger(std::round(parsed))) : parsed;

			ReportValue(canvasState, edit.m_Socket, reported, events);
		}
	}

	// Returns false when the typed input is finished: Enter commits the text, Escape drops it.
	bool DrawValueTextInput(ui::CanvasState& canvasState, const ui::SocketRow& socket, ui::CanvasEvents& events)
	{
		ui::ValueFieldEdit& edit = canvasState.m_ValueEdit;

		if (ImGui::IsWindowAppearing())
		{
			FormatValueText(edit.m_Text, sizeof(edit.m_Text), socket, edit.m_Component);
			ImGui::SetKeyboardFocusHere();
		}

		const bool isWholeNumber = socket.m_Type == ui::SocketType::INT;
		const ImGuiInputTextFlags flags = ImGuiInputTextFlags_EnterReturnsTrue |
			ImGuiInputTextFlags_AutoSelectAll |
			(isWholeNumber ? ImGuiInputTextFlags_CharsDecimal : ImGuiInputTextFlags_CharsScientific);

		ImGui::SetNextItemWidth(ui::ScaledPixels(canvasState.m_View, VALUE_INPUT_WIDTH));
		const bool isEntered = ImGui::InputText("##value", edit.m_Text, sizeof(edit.m_Text), flags);
		ui::RecordWidget(canvasState.m_Widgets, "CanvasDraw/InputText/##value");
		ui::ItemTooltip("Type a value and press Enter to apply it, or Escape to cancel.");

		if (!isEntered)
		{
			return !ImGui::IsKeyPressed(ImGuiKey_Escape, false);
		}

		ReportTypedValue(canvasState, socket, events);

		return false;
	}

	void DrawValueColorPicker(ui::CanvasState& canvasState, const ui::SocketRow& socket, ui::CanvasEvents& events)
	{
		f32 channels[3] = { socket.m_Color.r, socket.m_Color.g, socket.m_Color.b };
		ImGui::SetNextItemWidth(ui::ScaledPixels(canvasState.m_View, VALUE_PICKER_WIDTH));
		const ui::ValueDragInput dragInput = ui::BeginValueDragWidget();
		const bool isAboveOne = ui::HasChannelAboveOne(socket.m_Color);
		const ImGuiColorEditFlags rangeFlag = isAboveOne ? ImGuiColorEditFlags_HDR : ImGuiColorEditFlags_None;
		const bool isPicked = ImGui::ColorPicker3("##color", channels, ImGuiColorEditFlags_Float | rangeFlag);
		ui::RecordWidget(canvasState.m_Widgets, "CanvasDraw/ColorPicker3/##color");
		ui::EndValueDragWidget(dragInput);
		ui::ItemTooltip("Choose a color for this input.");

		if (isPicked)
		{
			events.m_EditedColorSocket = canvasState.m_ValueEdit.m_Socket;
			events.m_EditedColor = ui::PickedColor(channels, socket.m_Color.a);
			canvasState.m_ValueEdit.m_IsOwnChangePending = true;
		}
	}

	// A typed input and a colour picker live in a popup.
	bool IsPopupValueEdit(const ui::ValueFieldEdit& edit)
	{
		return edit.m_Type == ui::ValueEditType::TEXT_INPUT ||
			edit.m_Type == ui::ValueEditType::COLOR_PICKER;
	}

	// A popup edit whose popup was closed from outside, such as by a click elsewhere: only Escape drops what was typed.
	void EndPopupEditClosedFromOutside(ui::CanvasState& canvasState, const ui::GraphView& graphView, ui::CanvasEvents& events)
	{
		const ui::ValueFieldEdit& edit = canvasState.m_ValueEdit;

		if (edit.m_Type == ui::ValueEditType::TEXT_INPUT)
		{
			const bool isEscapePressed = ImGui::IsKeyPressed(ImGuiKey_Escape, false);

			if (!isEscapePressed)
			{
				ReportTypedValue(canvasState, graphView.m_Sockets[edit.m_Socket], events);
			}
		}

		ui::EndValueEdit(canvasState);
	}

	// A left press on a socket: starts a link drag, or picks up the end of the link feeding it.
	void BeginSocketPress(ui::CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;
		CORE_ASSERT(canvasState.m_HoveredSocket < canvasState.m_SocketInputLinks.size());
		BeginGraphDrag(canvasState, frame.m_Graph, ui::DragType::LINK);
		canvasState.m_LinkSourceSocket = canvasState.m_HoveredSocket;
		canvasState.m_DetachedLink = ui::INVALID_INDEX;
		canvasState.m_BreakSocket = IsBreakClickHeld(frame.m_Io) ? canvasState.m_HoveredSocket : ui::INVALID_INDEX;
		const u32 feedingLink = canvasState.m_SocketInputLinks[canvasState.m_HoveredSocket];

		if (feedingLink != ui::INVALID_INDEX) // picking up the end of an existing link: drag its source instead
		{
			canvasState.m_DetachedLink = feedingLink;
			canvasState.m_LinkSourceSocket = frame.m_Graph.m_Links[feedingLink].m_FromSocket;
		}
	}

	// A left press on a value field: selects its node and starts a value drag when it is editable.
	void BeginValueFieldPress(ui::CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;
		const ui::GraphView& graphView = frame.m_Graph;
		// A press on a value field never moves the node and never starts a box select.
		const u32 socket = canvasState.m_HoveredValueSocket;
		CORE_ASSERT(socket < graphView.m_Sockets.size());
		SelectPressedValueNode
		(
			canvasState,
			canvasState.m_SocketOwnerNodes[socket],
			frame.m_Io.KeyShift || frame.m_Io.KeyCtrl,
			frame.m_Events
		);

		if (ui::IsValueFieldEditable(graphView.m_Sockets[socket].m_Type))
		{
			ui::BeginValueEdit(canvasState, graphView, socket, ui::ValueEditType::DRAG, canvasState.m_HoveredValueComponent);

			canvasState.m_ValueEdit.m_DragMouseX = frame.m_MouseScreen.x;
			canvasState.m_DragType = ui::DragType::VALUE;
		}
	}

	// A left press on a frame header: selects the frame with its children and starts moving them.
	void BeginFramePress(ui::CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;

		if (!frame.m_Io.KeyShift && !frame.m_Io.KeyCtrl)
		{
			ui::ClearSelection(canvasState);
		}

		SelectFrameWithChildren(canvasState, frame.m_Graph, canvasState.m_HoveredFrame);
		canvasState.m_PressedNode = ui::INVALID_INDEX;
		canvasState.m_PressedFrame = canvasState.m_HoveredFrame;
		BeginGraphDrag(canvasState, frame.m_Graph, ui::DragType::MOVE);
		frame.m_Events.m_HasSelectionChanged = true;
	}

	// A left press on the canvas: an overlay button, a socket, a value field, a card, a frame or empty canvas.
	void BeginLeftPress(ui::CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;
		canvasState.m_DragStart = frame.m_MouseScreen;
		canvasState.m_DragStartWorld = frame.m_MouseWorld;
		canvasState.m_WasDragged = false;
		canvasState.m_DragDelta = {};

		if (frame.m_IsOverZoomIn || frame.m_IsOverZoomOut)
		{
			canvasState.m_View = ui::ZoomAtCursor
			(
				canvasState.m_View,
				canvasState.m_ScreenOrigin,
				canvasState.m_ScreenOrigin + canvasState.m_ScreenSize * 0.5f,
				frame.m_IsOverZoomIn ? ui::ZOOM_BUTTON_STEPS : -ui::ZOOM_BUTTON_STEPS
			);
		}
		else if (frame.m_IsOverFitButton)
		{
			ui::FitView(canvasState, frame.m_Graph, false);
		}
		else if (frame.m_IsOverMinimap)
		{
			canvasState.m_MinimapWorld =
				ui::MinimapShownWorld(canvasState, ui::VisibleWorldRect(canvasState.m_View, canvasState.m_ScreenSize));

			canvasState.m_DragType = ui::DragType::MINIMAP;
		}
		else if (canvasState.m_HoveredSocket != ui::INVALID_INDEX)
		{
			BeginSocketPress(frame);
		}
		else if (canvasState.m_HoveredValueSocket != ui::INVALID_INDEX)
		{
			BeginValueFieldPress(frame);
		}
		else if (canvasState.m_HoveredNode != ui::INVALID_INDEX)
		{
			PressNode(canvasState, frame.m_Graph, NodeClickOpFromKeys(frame.m_Io), frame.m_Events);
		}
		else if (canvasState.m_HoveredFrame != ui::INVALID_INDEX)
		{
			BeginFramePress(frame);
		}
		else
		{
			BeginBoxSelect(canvasState, frame.m_Graph, BoxSelectOpFromKeys(frame.m_Io), frame.m_Events);
		}
	}

	// The double clicks of the left button: empty canvas reports a click position, a number field starts typing.
	void HandleLeftDoubleClick(ui::CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;
		const ui::GraphView& graphView = frame.m_Graph;

		const bool isOnNothing = canvasState.m_HoveredNode == ui::INVALID_INDEX &&
			canvasState.m_HoveredSocket == ui::INVALID_INDEX &&
			canvasState.m_HoveredFrame == ui::INVALID_INDEX &&
			canvasState.m_HoveredLink == ui::INVALID_INDEX;

		// With Space held the button pans.
		if (frame.m_IsLeftDoubleClicked && isOnNothing && !frame.m_IsOverOverlay && !frame.m_IsSpaceHeld)
		{
			frame.m_Events.m_WasEmptyDoubleClicked = true;
			frame.m_Events.m_ClickWorldPosition = frame.m_MouseWorld;
		}

		const bool hasDoubleClickedValueField =
			frame.m_IsLeftDoubleClicked && !frame.m_IsSpaceHeld && canvasState.m_HoveredValueSocket != ui::INVALID_INDEX;

		if (!hasDoubleClickedValueField)
		{
			return;
		}

		const bool isNumberField = ui::IsNumberType(graphView.m_Sockets[canvasState.m_HoveredValueSocket].m_Type);

		if (isNumberField)
		{
			ui::EndValueEdit(canvasState);
			ui::BeginValueEdit
			(
				canvasState,
				graphView,
				canvasState.m_HoveredValueSocket,
				ui::ValueEditType::TEXT_INPUT,
				canvasState.m_HoveredValueComponent
			);
		}
	}

	// A pan with the middle button or Space and the left button.
	void UpdatePanDrag(ui::CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;
		PanByScreenDelta(canvasState, ui::FromImVec2(frame.m_Io.MouseDelta));
		ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);

		const bool isMiddleDown = ImGui::IsMouseDown(ImGuiMouseButton_Middle);

		if (!isMiddleDown && !frame.m_IsLeftButtonDown)
		{
			canvasState.m_DragType = ui::DragType::NONE;
		}
	}

	// A right-button press: a pan once it passes the click threshold, else a context menu on release.
	void UpdateRightButtonDrag(ui::CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;
		const core::Vec2 fromStart = frame.m_MouseScreen - canvasState.m_DragStart;
		core::Vec2 panDelta = ui::FromImVec2(frame.m_Io.MouseDelta);

		const bool isPastClickThreshold = IsPastClickThreshold(canvasState, fromStart);

		if (!canvasState.m_WasDragged && isPastClickThreshold)
		{
			canvasState.m_WasDragged = true;
			panDelta = fromStart; // nothing moved below the threshold: catch up with the cursor
		}

		if (canvasState.m_WasDragged)
		{
			PanByScreenDelta(canvasState, panDelta);
			ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
		}

		if (!ImGui::IsMouseDown(ImGuiMouseButton_Right))
		{
			if (!canvasState.m_WasDragged && frame.m_Hovered && !frame.m_IsOverOverlay)
			{
				RequestContextMenu(canvasState, frame.m_MouseWorld, frame.m_Events);
			}

			canvasState.m_DragType = ui::DragType::NONE;
		}
	}

	// The corner that a snapped move puts on the grid, before the move: of the pressed node, else of the pressed frame.
	core::Vec2 SnapCorner(const ui::CanvasFrame& frame)
	{
		const ui::CanvasState& canvasState = frame.m_State;
		const ui::GraphView& graphView = frame.m_Graph;

		if (canvasState.m_PressedNode < graphView.m_Nodes.size())
		{
			return graphView.m_Nodes[canvasState.m_PressedNode].m_Position;
		}

		if (canvasState.m_PressedFrame < graphView.m_Frames.size())
		{
			return graphView.m_Frames[canvasState.m_PressedFrame].m_Position;
		}

		return {};
	}

	// While a move drags: marks the pressed node, snaps the shift and finds a link to insert into.
	void UpdateMoveDelta(ui::CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;
		const ImGuiIO& io = frame.m_Io;
		core::Vec2 delta = frame.m_MouseWorld - canvasState.m_DragStartWorld;

		// A click is judged on the screen: zooming under a still cursor does not turn a press into a drag.
		if (IsPastClickThreshold(canvasState, frame.m_MouseScreen - canvasState.m_DragStart))
		{
			canvasState.m_WasDragged = true;
		}

		if (canvasState.m_WasDragged)
		{
			// A press that did not select its node (Ctrl) adds it once it becomes a drag.
			const u32 pressedNode = canvasState.m_PressedNode;
			const u32 selectionSize = canvasState.m_IsNodeSelected.Size();

			if (pressedNode < selectionSize && !canvasState.m_IsNodeSelected[pressedNode])
			{
				canvasState.m_IsNodeSelected.Set(pressedNode);
				frame.m_Events.m_HasSelectionChanged = true;
			}

			if (io.KeyCtrl)
			{
				// the card under the cursor lands on the grid, and the rest of the selection keeps its place beside it
				const core::Vec2 corner = SnapCorner(frame);
				const core::Vec2 target = corner + delta;
				delta =
				{
					.x = std::round(target.x / SNAP_STEP) * SNAP_STEP - corner.x,
					.y = std::round(target.y / SNAP_STEP) * SNAP_STEP - corner.y,
				};
			}

			const core::Vec2 layoutShift = delta - canvasState.m_DragDelta;
			canvasState.m_DragDelta = delta;
			// Nothing is put into a link by a release outside the canvas, on an overlay, or with Alt held. Alt pressed
			// during the move does nothing else: the keys of the press decide about links and the selection.
			canvasState.m_InsertTarget = frame.m_Hovered && !frame.m_IsOverOverlay && !io.KeyAlt
				? FindMoveInsert(canvasState, frame.m_Graph, layoutShift, frame.m_MouseWorld)
				: ui::LinkInsert{};
		}
	}

	// Releasing a move: reports the moved nodes and frames, or a click on the pressed node.
	void ReleaseMoveDrag(ui::CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;
		ui::CanvasEvents& events = frame.m_Events;

		if (canvasState.m_WasDragged)
		{
			events.m_NodeInsert = canvasState.m_InsertTarget;

			canvasState.m_IsNodeSelected.CollectSetBits(events.m_MovedNodes);
			canvasState.m_IsFrameSelected.CollectSetBits(events.m_MovedFrames);

			events.m_MoveDelta = canvasState.m_DragDelta;
		}
		else if (canvasState.m_PressedNode < canvasState.m_IsNodeSelected.Size())
		{
			ClickNode(canvasState, events);
		}

		canvasState.m_DragType = ui::DragType::NONE;
		canvasState.m_DragDelta = {};
		canvasState.m_InsertTarget = {};
		canvasState.m_PressedNode = ui::INVALID_INDEX;
		canvasState.m_PressedFrame = ui::INVALID_INDEX;
	}

	// Moves the selection while the left button drags, and reports it on release.
	void UpdateMoveDrag(ui::CanvasFrame& frame)
	{
		UpdateMoveDelta(frame);

		if (!frame.m_IsLeftButtonDown)
		{
			ReleaseMoveDrag(frame);
		}
	}

	// Applies the box select to the nodes and frames the box covers.
	void UpdateBoxSelection(ui::CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;
		const ui::GraphView& graphView = frame.m_Graph;
		const ui::Rect box = ui::MakeRectFromCorners(canvasState.m_DragStartWorld, frame.m_MouseWorld);
		CORE_ASSERT(canvasState.m_NodeLayouts.size() >= canvasState.m_IsNodeSelected.Size());

		for (u32 i = 0; i < canvasState.m_IsNodeSelected.Size(); ++i)
		{
			const bool isCovered = ui::DoRectsOverlap(box, canvasState.m_NodeLayouts[i].m_Rect);
			canvasState.m_IsNodeSelected.Set
			(
				i,
				IsSelectedByBox(canvasState.m_BoxSelectOp, canvasState.m_BoxBaseNodes.Test(i), isCovered)
			);
		}

		for (u32 f = 0; f < canvasState.m_IsFrameSelected.Size(); ++f)
		{
			const ui::Rect frameRect = ui::MakeRect(graphView.m_Frames[f].m_Position, graphView.m_Frames[f].m_Size);

			const bool isCovered = ui::ContainsRect(box, frameRect);
			canvasState.m_IsFrameSelected.Set
			(
				f,
				IsSelectedByBox(canvasState.m_BoxSelectOp, canvasState.m_BoxBaseFrames.Test(f), isCovered)
			);
		}
	}

	// A click on a link selects it, or removes it with Alt; the same press with a drag was a box select.
	void ApplyBoxSelectLinkClick(ui::CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;
		const ui::GraphView& graphView = frame.m_Graph;
		const std::size_t linkCount = graphView.m_Links.size();

		if (canvasState.m_WasDragged || canvasState.m_PressedLink >= linkCount)
		{
			return;
		}

		if (canvasState.m_BoxSelectOp == ui::BoxSelectOp::REPLACE)
		{
			ui::SelectLink(canvasState, graphView, canvasState.m_PressedLink);
		}
		else if (canvasState.m_BoxSelectOp == ui::BoxSelectOp::REMOVE)
		{
			frame.m_Events.m_RemovedLinks.push_back(canvasState.m_PressedLink);
		}
	}

	// A box select: updates the selection while dragging, and on release handles a click on a link.
	void UpdateBoxSelectDrag(ui::CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;

		if (IsPastClickThreshold(canvasState, frame.m_MouseScreen - canvasState.m_DragStart))
		{
			canvasState.m_WasDragged = true;
		}

		UpdateBoxSelection(frame);

		if (!frame.m_IsLeftButtonDown)
		{
			ApplyBoxSelectLinkClick(frame);
			frame.m_Events.m_HasSelectionChanged = true;
			canvasState.m_DragType = ui::DragType::NONE;
			canvasState.m_PressedLink = ui::INVALID_INDEX;
		}
	}

	// A link drag: on release it connects, removes or drops the link.
	void UpdateLinkDrag(ui::CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;
		ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);

		if (IsPastClickThreshold(canvasState, frame.m_MouseScreen - canvasState.m_DragStart))
		{
			canvasState.m_WasDragged = true;
		}

		if (!frame.m_IsLeftButtonDown)
		{
			const u32 targetSocket = canvasState.m_HoveredSocket;
			// Nothing is hovered outside the canvas, under another window or on an overlay either: a release there
			// leaves the graph as it was.
			const bool isOverEmptyCanvas =
				frame.m_Hovered && !frame.m_IsOverOverlay && canvasState.m_HoveredNode == ui::INVALID_INDEX;

			if (!canvasState.m_WasDragged && canvasState.m_BreakSocket != ui::INVALID_INDEX)
			{
				ReportSocketLinkRemoval(frame.m_Graph, canvasState.m_BreakSocket, frame.m_Events);
			}
			else if (targetSocket != ui::INVALID_INDEX || isOverEmptyCanvas)
			{
				FinishLink(canvasState, frame.m_Graph, targetSocket, frame.m_Events);
			}

			canvasState.m_DragType = ui::DragType::NONE;
			canvasState.m_LinkSourceSocket = ui::INVALID_INDEX;
			canvasState.m_DetachedLink = ui::INVALID_INDEX;
			canvasState.m_BreakSocket = ui::INVALID_INDEX;
		}
	}

	// Keys that fit the view, select, delete, add, bypass or frame the selection.
	void HandleSelectionKeys(ui::CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;
		ui::CanvasEvents& events = frame.m_Events;
		const ImGuiIO& io = frame.m_Io;

		if (ImGui::IsKeyPressed(ImGuiKey_Home, false))
		{
			ui::FitView(canvasState, frame.m_Graph, false);
		}

		if (ImGui::IsKeyPressed(ImGuiKey_Period, false))
		{
			ui::FitView(canvasState, frame.m_Graph, true);
		}

		// The keys below select, delete or edit: during a drag they would move the whole selection with it, or end it.
		if (canvasState.m_DragType != ui::DragType::NONE)
		{
			return;
		}

		const bool isAPressed = ImGui::IsKeyPressed(ImGuiKey_A, false);

		if (!io.KeyAlt && !io.KeyShift && isAPressed) // A or Ctrl+A
		{
			ui::SelectAll(canvasState, frame.m_Graph);
			events.m_HasSelectionChanged = true;
		}
		if (io.KeyAlt && !io.KeyShift && isAPressed)
		{
			ui::ClearSelection(canvasState);
			events.m_HasSelectionChanged = true;
		}

		// With Ctrl or Alt held the keys are other chords (Ctrl+X cuts, Ctrl+Delete reconnects) and delete nothing.
		const bool isDeletePressed = !frame.m_Options.m_IsDeleteKeyTaken && ImGui::IsKeyPressed(ImGuiKey_Delete, false);
		const bool isXPressed = !frame.m_Options.m_IsDeleteKeyTaken && ImGui::IsKeyPressed(ImGuiKey_X, false);
		// A drag that ended in this frame may have moved a link: the move names it by its index, which a removal would shift.
		const bool hasMovedLink = !events.m_MovedLinks.empty();
		const bool isDeleteKey = !io.KeyCtrl && !io.KeyAlt && !hasMovedLink && (isDeletePressed || isXPressed);

		if (isDeleteKey)
		{
			const u32 selectedLink = ui::SelectedLink(canvasState, frame.m_Graph);

			if (selectedLink != ui::INVALID_INDEX)
			{
				events.m_RemovedLinks.push_back(selectedLink);
				canvasState.m_LinkSelection = {};
			}
			else
			{
				events.m_IsDeleteRequested = true;
			}
		}

		if (io.KeyShift && !io.KeyAlt && isAPressed)
		{
			events.m_IsAddNodeRequested = true;
			// With the pointer on another panel, the minimap or a canvas button, the node is added at the middle of the view:
			// at the pointer it would be out of sight.
			const bool isPointerOnGraph = frame.m_Hovered && !frame.m_IsOverOverlay;
			const ui::Vec2 middle = canvasState.m_ScreenOrigin + canvasState.m_ScreenSize * 0.5f;
			events.m_ClickWorldPosition = isPointerOnGraph
				? frame.m_MouseWorld
				: ui::ScreenToWorld(canvasState.m_View, canvasState.m_ScreenOrigin, middle);
		}

		// Bypass and framing wait for a drag to end, as the clipboard keys do: the change would end it and lose what it did.
		const bool isDragIdle = canvasState.m_DragType == ui::DragType::NONE;
		const bool isMPressed = ImGui::IsKeyPressed(ImGuiKey_M, false);

		if (isDragIdle && !io.KeyCtrl && isMPressed)
		{
			events.m_IsBypassRequested = true;
		}

		const bool isJPressed = ImGui::IsKeyPressed(ImGuiKey_J, false);

		if (isDragIdle && io.KeyCtrl && isJPressed)
		{
			events.m_IsFrameSelectionRequested = true;
		}
	}

	// The clipboard, delete-and-reconnect and duplicate chords.
	void HandleClipboardKeys(ui::CanvasFrame& frame)
	{
		ui::CanvasEvents& events = frame.m_Events;
		const ImGuiIO& io = frame.m_Io;
		// The clipboard keys and "delete and reconnect" wait for a drag to end: the nodes they add or remove would end it
		// and lose what it did.
		const bool isDragIdle = frame.m_State.m_DragType == ui::DragType::NONE;
		// Ctrl+Alt is AltGr on some keyboards, which types a character.
		const bool isControlChord = isDragIdle && io.KeyCtrl && !io.KeyAlt && !io.KeyShift;

		const bool isCPressed = ImGui::IsKeyPressed(ImGuiKey_C, false);
		const bool isXPressed = ImGui::IsKeyPressed(ImGuiKey_X, false);
		const bool isVPressed = ImGui::IsKeyPressed(ImGuiKey_V, false);

		if (isControlChord && isCPressed)
		{
			events.m_IsCopyRequested = true;
		}

		if (isControlChord && isXPressed)
		{
			events.m_IsCutRequested = true;
		}

		if (isControlChord && isVPressed)
		{
			events.m_IsPasteRequested = true;
			events.m_IsPointerOnCanvas = frame.m_Hovered && !frame.m_IsOverOverlay;
			events.m_ClickWorldPosition = frame.m_MouseWorld;
		}

		const bool isDeletePressed = ImGui::IsKeyPressed(ImGuiKey_Delete, false);
		const bool isBackspacePressed = ImGui::IsKeyPressed(ImGuiKey_Backspace, false);
		const bool isReconnectKeyPressed = isDeletePressed || isBackspacePressed;

		if (isControlChord && isReconnectKeyPressed)
		{
			events.m_IsDeleteAndReconnectRequested = true;
		}

		// Shift+D or Ctrl+D
		const bool isDuplicateChord = isDragIdle && !io.KeyAlt && io.KeyCtrl != io.KeyShift;

		const bool isDPressed = ImGui::IsKeyPressed(ImGuiKey_D, false);

		if (isDuplicateChord && isDPressed)
		{
			events.m_IsDuplicateRequested = true;
		}
	}
} // namespace

namespace ui
{
	void DrawValuePopup(ui::CanvasState& canvasState, const ui::GraphView& graphView, ui::CanvasEvents& events)
	{
		ui::ValueFieldEdit& edit = canvasState.m_ValueEdit;
		bool isPopupEdit = IsPopupValueEdit(edit);
		bool hasValueField = false;

		if (isPopupEdit)
		{
			hasValueField = ui::HasValueField(canvasState, graphView, edit.m_Socket);
		}

		if (isPopupEdit && !hasValueField)
		{
			ui::EndValueEdit(canvasState);
			isPopupEdit = false;
		}

		if (isPopupEdit && edit.m_IsPopupOpenRequested)
		{
			const ui::Rect field = ui::ValueFieldRect(canvasState, edit.m_Socket, edit.m_Component);
			ImGui::SetNextWindowPos(ToImVec2
			(
				ui::WorldToScreen(canvasState.m_View, canvasState.m_ScreenOrigin, { .x = field.min.x, .y = field.max.y })
			));

			ImGui::OpenPopup(VALUE_POPUP_NAME);
			edit.m_IsPopupOpenRequested = false;
		}

		if (!ImGui::BeginPopup(VALUE_POPUP_NAME))
		{
			if (isPopupEdit)
			{
				EndPopupEditClosedFromOutside(canvasState, graphView, events);
			}

			return;
		}

		bool isOpen = isPopupEdit;

		if (edit.m_Type == ui::ValueEditType::TEXT_INPUT)
		{
			isOpen = DrawValueTextInput(canvasState, graphView.m_Sockets[edit.m_Socket], events);
		}
		else if (edit.m_Type == ui::ValueEditType::COLOR_PICKER)
		{
			DrawValueColorPicker(canvasState, graphView.m_Sockets[edit.m_Socket], events);
		}

		if (!isOpen)
		{
			ImGui::CloseCurrentPopup();

			if (isPopupEdit)
			{
				ui::EndValueEdit(canvasState);
			}
		}

		ImGui::EndPopup();
	}

	void ComputeOverlayHits(CanvasFrame& frame)
	{
		const ui::CanvasOptions& options = frame.m_Options;

		// Without a mouse position (the window lost focus, and Dear ImGui released the buttons too) a drag ends where the
		// cursor was last seen, not at the -FLT_MAX that stands for none.
		if (ImGui::IsMousePosValid())
		{
			frame.m_State.m_LastMouseScreen = FromImVec2(frame.m_Io.MousePos);
		}

		frame.m_MouseScreen = frame.m_State.m_LastMouseScreen;
		frame.m_Overlays = ComputeOverlayRects(frame.m_State, options);
		const OverlayRects& overlays = frame.m_Overlays;
		const core::Vec2 mouseScreen = frame.m_MouseScreen;
		frame.m_IsOverMinimap = options.m_ShowMinimap && ui::ContainsPoint(overlays.m_Minimap, mouseScreen);

		frame.m_IsOverZoomIn = options.m_ShowOverlays && ui::ContainsPoint(overlays.m_ZoomInButton, mouseScreen);

		frame.m_IsOverZoomOut = options.m_ShowOverlays && ui::ContainsPoint(overlays.m_ZoomOutButton, mouseScreen);

		frame.m_IsOverFitButton = options.m_ShowOverlays && ui::ContainsPoint(overlays.m_FitButton, mouseScreen);

		frame.m_IsOverOverlay =
			frame.m_IsOverMinimap || frame.m_IsOverZoomIn || frame.m_IsOverZoomOut || frame.m_IsOverFitButton;
	}

	void ApplyWheelNavigation(CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;
		const ImGuiIO& io = frame.m_Io;
		const core::Vec2 mouseScreen = frame.m_MouseScreen;
		// --- touchpad pan -----------------------------------------------------------------------------------------
		core::Vec2 wheelPan = canvasState.m_WheelPan;
		f32 wheelZoom = canvasState.m_WheelZoom;

		if (!canvasState.m_HasWheelFrameTotals)
		{
			wheelPan = canvasState.m_DoesWheelPan ? core::Vec2{ .x = io.MouseWheelH, .y = io.MouseWheel } : core::Vec2{};
			wheelZoom = canvasState.m_DoesWheelPan ? 0.0f : io.MouseWheel;
		}

		const bool hasWheelPan = wheelPan.x != 0.0f || wheelPan.y != 0.0f;

		if (frame.m_Hovered && hasWheelPan && !frame.m_IsOverMinimap)
		{
			// Dear ImGui counts both axes so that the content follows the sign of the wheel.
			PanByScreenDelta(canvasState, wheelPan * ScaledPixels(canvasState.m_View, TOUCHPAD_PAN_PIXELS_PER_NOTCH));
		}

		// --- zoom -------------------------------------------------------------------------------------------------
		if (frame.m_Hovered && wheelZoom != 0.0f && !frame.m_IsOverMinimap)
		{
			canvasState.m_View = ui::ZoomAtCursor(canvasState.m_View, canvasState.m_ScreenOrigin, mouseScreen, wheelZoom);
		}

		// Before the cursor's world position is read, so that what is being dragged stays with the cursor.
		PanAtCanvasEdge(canvasState, frame.m_Io, mouseScreen);

		// Bounded before the frame reads it, whoever set it (the caller, a fit, the wheel, an edge pan).
		canvasState.m_View = ui::ClampViewPan(canvasState.m_View);
	}

	void ComputePointerWorld(CanvasFrame& frame)
	{
		const ui::CanvasState& canvasState = frame.m_State;
		frame.m_MouseWorld = ui::ScreenToWorld(canvasState.m_View, canvasState.m_ScreenOrigin, frame.m_MouseScreen);

		frame.m_IsIdle = canvasState.m_DragType == ui::DragType::NONE ||
			canvasState.m_DragType == ui::DragType::LINK ||
			(canvasState.m_DragType == ui::DragType::RIGHT_BUTTON && !canvasState.m_WasDragged);
	}

	void UpdateHover(CanvasFrame& frame, const Painter& painter)
	{
		ui::CanvasState& canvasState = frame.m_State;
		const ui::GraphView& graphView = frame.m_Graph;
		const core::Vec2 mouseWorld = frame.m_MouseWorld;
		const core::Vec2 mouseScreen = frame.m_MouseScreen;
		// --- hover ------------------------------------------------------------------------------------------------
		canvasState.m_HoveredNode = ui::INVALID_INDEX;
		canvasState.m_HoveredSocket = ui::INVALID_INDEX;
		canvasState.m_HoveredLink = ui::INVALID_INDEX;
		canvasState.m_HoveredFrame = ui::INVALID_INDEX;
		canvasState.m_HoveredValueSocket = ui::INVALID_INDEX;
		canvasState.m_HoveredValueComponent = 0;

		if (!(frame.m_Hovered && frame.m_IsIdle && !frame.m_IsOverOverlay))
		{
			return;
		}

		const f32 socketRadius = std::max(ui::SOCKET_HIT_RADIUS * 0.8f, painter.Px(MIN_SOCKET_HIT_PIXELS) / painter.m_Zoom);

		if (frame.m_Options.m_IsHitGridEnabled)
		{
			// cards, frames and (on the first link test) links of the part of the canvas on screen, for the tests below
			ui::BuildHitGrid
			(
				canvasState,
				graphView,
				painter.m_VisibleWorldRect,
				socketRadius,
				(painter.Px(LINK_HOVER_DISTANCE) + LINK_GRID_SLACK_PIXELS) / painter.m_Zoom
			);
		}
		else
		{
			// no stale entries of an earlier frame: the tests below fall back to brute force
			ui::InvalidateHitGrid(canvasState.m_HitGrid);
		}

		canvasState.m_HoveredSocket = ui::HitTestSocket(canvasState, graphView, mouseWorld, socketRadius);

		canvasState.m_HoveredNode = ui::HitTestNode(canvasState, graphView, mouseWorld);

		if (canvasState.m_DragType == ui::DragType::LINK)
		{
			canvasState.m_HoveredSocket =
				ui::LinkTargetSocket(canvasState, graphView, canvasState.m_HoveredSocket, canvasState.m_LinkSourceSocket);
		}

		const bool isDragPastClickThreshold = IsPastClickThreshold(canvasState, mouseScreen - canvasState.m_DragStart);

		if (canvasState.m_HoveredSocket != ui::INVALID_INDEX)
		{
			canvasState.m_HoveredNode = canvasState.m_SocketOwnerNodes[canvasState.m_HoveredSocket];
		}
		else if (canvasState.m_DragType != ui::DragType::LINK)
		{
			// At low zoom the values are not drawn, so they are not hit-tested: a drag there moves the card.
			if (!painter.m_IsLowZoomLod)
			{
				canvasState.m_HoveredValueSocket =
					ui::HitTestValueField(canvasState, graphView, mouseWorld, &canvasState.m_HoveredValueComponent);
			}
		}
		else if (canvasState.m_WasDragged || isDragPastClickThreshold)
		{
			// Over a card's body the live link snaps to the socket a release connects.
			canvasState.m_HoveredSocket = HoveredBodyDropSocket(canvasState, graphView);
		}

		if (canvasState.m_HoveredNode == ui::INVALID_INDEX)
		{
			canvasState.m_HoveredFrame = ui::HitTestFrameHeader(canvasState, graphView, mouseWorld);

			if (canvasState.m_HoveredFrame == ui::INVALID_INDEX &&
				canvasState.m_DragType == ui::DragType::NONE)
			{
				canvasState.m_HoveredLink = FindHoveredLink(painter, canvasState, mouseWorld);
			}
		}
	}

	void UpdateDragCancel(CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;
		// --- cancel -----------------------------------------------------------------------------------------------
		// A requested cancel lasts while the left button is still down, and for the frames its queued events need.
		frame.m_IsCancelRequested = canvasState.m_DragCancelFrame != ui::NO_DRAG_CANCEL &&
			(ImGui::IsMouseDown(ImGuiMouseButton_Left) ||
				ImGui::GetFrameCount() - canvasState.m_DragCancelFrame <= ui::DRAG_CANCEL_SETTLE_FRAMES);

		if (!frame.m_IsCancelRequested)
		{
			canvasState.m_DragCancelFrame = ui::NO_DRAG_CANCEL;
		}

		// The right button of a right drag is that drag itself, so only Escape cancels it. A request leaves a pan alone:
		// the gesture that asked for it pans with the middle button.
		frame.m_IsDragCancelled = canvasState.m_DragType != ui::DragType::NONE &&
			((frame.m_IsCancelRequested &&
				canvasState.m_DragType != ui::DragType::PAN &&
				canvasState.m_DragType != ui::DragType::RIGHT_BUTTON) ||
				ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
				(canvasState.m_DragType != ui::DragType::RIGHT_BUTTON &&
					ImGui::IsMouseClicked(ImGuiMouseButton_Right)));

		if (frame.m_IsDragCancelled)
		{
			CancelDrag(canvasState, frame.m_Graph, frame.m_Events);
			// the cards of a cancelled move are drawn where they were
			ui::ComputeLayout(canvasState, frame.m_Graph);
		}
	}

	void HandleMousePress(CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;
		// --- mouse press ------------------------------------------------------------------------------------------
		frame.m_IsSpaceHeld = ImGui::IsKeyDown(ImGuiKey_Space);
		frame.m_IsLeftPressed = !frame.m_IsCancelRequested && ImGui::IsMouseClicked(ImGuiMouseButton_Left);

		frame.m_IsLeftDoubleClicked = !frame.m_IsCancelRequested && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);

		if (frame.m_Hovered && canvasState.m_DragType == ui::DragType::NONE)
		{
			const bool isMiddleClicked = ImGui::IsMouseClicked(ImGuiMouseButton_Middle);

			if (isMiddleClicked || (frame.m_IsLeftPressed && frame.m_IsSpaceHeld))
			{
				canvasState.m_DragType = ui::DragType::PAN;
			}
			else if (frame.m_IsLeftPressed)
			{
				BeginLeftPress(frame);
			}

			HandleLeftDoubleClick(frame);
		}
	}

	void HandlePressUnderPopup(CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;
		const ui::GraphView& graphView = frame.m_Graph;

		// A left press that closes a popup (a menu, the add-node search) does not count as hovering the canvas. On empty
		// canvas it still starts a box select; nothing is hit-tested for hover under a popup, so it is tested here. The
		// press that closes the popup of a value only ends that edit: the selection stays.
		bool shouldStartBoxSelect = !frame.m_Hovered &&
			frame.m_IsHoveredBelowPopup &&
			canvasState.m_DragType == ui::DragType::NONE &&
			!frame.m_IsOverOverlay &&
			!frame.m_IsSpaceHeld;

		if (shouldStartBoxSelect)
		{
			const bool isPopupValueEdit = IsPopupValueEdit(canvasState.m_ValueEdit);
			shouldStartBoxSelect = !isPopupValueEdit && frame.m_IsLeftPressed;
		}

		if (shouldStartBoxSelect)
		{
			shouldStartBoxSelect = ui::HitTestNode(canvasState, graphView, frame.m_MouseWorld) == ui::INVALID_INDEX;
		}

		if (shouldStartBoxSelect)
		{
			shouldStartBoxSelect = ui::HitTestFrameHeader(canvasState, graphView, frame.m_MouseWorld) == ui::INVALID_INDEX;
		}

		if (shouldStartBoxSelect)
		{
			canvasState.m_DragStart = frame.m_MouseScreen;
			canvasState.m_DragStartWorld = frame.m_MouseWorld;
			canvasState.m_WasDragged = false;
			BeginBoxSelect(canvasState, graphView, BoxSelectOpFromKeys(frame.m_Io), frame.m_Events);
		}

		// A physical right click that cancelled a drag starts nothing. A requested cancel can accompany a touch click.
		const bool isRightClicked = ImGui::IsMouseClicked(ImGuiMouseButton_Right);

		if ((!frame.m_IsDragCancelled || frame.m_IsCancelRequested) &&
			canvasState.m_DragType == ui::DragType::NONE &&
			frame.m_IsHoveredBelowPopup &&
			!frame.m_IsOverOverlay &&
			isRightClicked)
		{
			canvasState.m_DragType = ui::DragType::RIGHT_BUTTON;
			canvasState.m_DragStart = frame.m_MouseScreen;
			canvasState.m_WasDragged = false;
		}
	}

	void UpdateDrag(CanvasFrame& frame)
	{
		ui::CanvasState& canvasState = frame.m_State;
		// --- drag update and release ------------------------------------------------------------------------------
		frame.m_IsLeftButtonDown = ImGui::IsMouseDown(ImGuiMouseButton_Left);

		// A press that a focus loss cuts off before any drag is no click: it must not remove a link or switch a value.
		const bool isCutOff = !ImGui::IsMousePosValid() && !canvasState.m_WasDragged;

		if (isCutOff && canvasState.m_DragType != ui::DragType::NONE)
		{
			ui::EndValueEdit(canvasState);
			ui::EndDrag(canvasState);
		}

		switch (canvasState.m_DragType)
		{
			case ui::DragType::PAN: UpdatePanDrag(frame); break;
			case ui::DragType::RIGHT_BUTTON: UpdateRightButtonDrag(frame); break;
			case ui::DragType::VALUE: UpdateValueDrag(canvasState, frame.m_Graph, frame.m_MouseScreen, frame.m_Events); break;
			case ui::DragType::MOVE: UpdateMoveDrag(frame); break;
			case ui::DragType::BOX_SELECT: UpdateBoxSelectDrag(frame); break;
			case ui::DragType::LINK: UpdateLinkDrag(frame); break;
			case ui::DragType::MINIMAP: UpdateMinimapDrag(frame); break;
			case ui::DragType::NONE:
			default: break;
		}
	}

	void HandleKeys(CanvasFrame& frame)
	{
		// --- keys ---------------------------------------------------------------------------------------------------
		const bool isPopupEdit = IsPopupValueEdit(frame.m_State.m_ValueEdit);

		if (frame.m_IsFocused && !frame.m_Io.WantTextInput && !isPopupEdit)
		{
			HandleSelectionKeys(frame);
			HandleClipboardKeys(frame);
		}
	}

	void RequestDragCancel(CanvasState& state)
	{
		state.m_DragCancelFrame = ImGui::GetFrameCount();
	}

	void EndHiddenCanvasEdit(CanvasState& canvasState, const GraphView& graphView, CanvasEvents& events)
	{
		ClearCanvasEvents(events);
		CancelStaleDrag(canvasState, graphView);

		const ValueFieldEdit& edit = canvasState.m_ValueEdit;
		const bool isPopupEdit = IsPopupValueEdit(edit);
		const bool hasValueField = HasValueField(canvasState, graphView, edit.m_Socket);

		if (isPopupEdit && hasValueField)
		{
			EndPopupEditClosedFromOutside(canvasState, graphView, events);
		}

		EndValueEdit(canvasState);
		EndDrag(canvasState);
	}
} // namespace ui
