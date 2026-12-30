// Source/Editor/TourPointer.cpp
// The tour's virtual pointer (Tour.h TourPointer): a pointer command of the shown step becomes a short list of input
// actions (find the widget, glide to it, press, release, type, ...), and each frame plays one of them by queueing events on
// Dear ImGui's own input queue (ImGuiIO), as SelfTestInput.cpp does. The operating system's mouse and keyboard are never used.

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>

#include "imgui.h"

#include "imgui_internal.h"

#include "Core/Log.h"
#include "Editor/Tour.h"
#include "Editor/Workspace.h"
#include "UI/Theme.h"
#include "UI/WidgetTable.h"

namespace
{
	// Glide speed in pixels per second at UI scale 1, stepped at a fixed TOUR_POINTER_FRAMES_PER_SECOND: how many frames a
	// glide takes depends on its distance, not on the frame rate of the machine.
	constexpr f32 TOUR_POINTER_SPEED = 900.0f;
	constexpr f32 TOUR_POINTER_FRAMES_PER_SECOND = 60.0f;
	constexpr u32 MIN_GLIDE_FRAMES = 6; // even a short move is seen
	constexpr u32 MAX_GLIDE_FRAMES = 90;
	// Frames FIND waits for a widget (a menu opens in one or two frames, a scrolled list in a few) before the step fails.
	constexpr u32 FIND_TIMEOUT_FRAMES = 60;
	constexpr u32 EXPECT_TIMEOUT_FRAMES = 4; // a new window measures itself, hidden, before it is shown
	constexpr u32 DRAG_HOLD_FRAMES = 4; // the button is held still before a drag moves, so the widget takes the drag
	constexpr u32 MENU_SETTLE_FRAMES = 3; // after a click that opens a menu or a popup
	constexpr u32 FRAMES_PER_CHARACTER = 3; // TYPE: a character every this many frames
	constexpr u32 FLASH_FRAMES = 18; // the ring drawn where a click landed
	// "node:N": the point is this far below the card's top edge (pixels at UI scale 1), on the title, not on a field
	constexpr f32 NODE_TITLE_OFFSET = 10.0f;
	// The arrow drawn at the pointer, tip at (0, 0), pixels at UI scale 1.
	constexpr ImVec2 ARROW_POINTS[] =
	{
		ImVec2(0.0f, 0.0f),
		ImVec2(0.0f, 16.0f),
		ImVec2(4.0f, 12.5f),
		ImVec2(7.0f, 19.0f),
		ImVec2(9.5f, 18.0f),
		ImVec2(6.5f, 11.5f),
		ImVec2(11.5f, 11.5f),
	};
	constexpr f32 ARROW_OUTLINE_THICKNESS = 1.5f;
	constexpr f32 FLASH_START_RADIUS = 8.0f;
	constexpr f32 FLASH_GROWTH = 14.0f; // pixels the ring grows while it fades
	constexpr f32 FLASH_THICKNESS = 2.0f;
	constexpr int FLASH_SEGMENTS = 24;
	constexpr f32 OPAQUE_ALPHA = 255.0f;
	// UTF-8 lead bytes: below this one byte; the top bits 110 start two bytes, 1110 three, 11110 four.
	constexpr u8 UTF8_SINGLE_BYTE_END = 0x80;
	constexpr u8 UTF8_TWO_BYTE_LEAD = 0x6; // lead >> 5
	constexpr u8 UTF8_THREE_BYTE_LEAD = 0xE; // lead >> 4

	// What one action did this frame.
	enum class ActionResult : u8
	{
		STAY, // the action goes on next frame
		NEXT, // done: the next action starts in this frame
		NEXT_FRAME, // done: the next action starts next frame (input that must land in a frame of its own)
	};

	struct TargetPoint
	{
		ui::Vec2 m_Point;
		bool m_IsFound = false;
		bool m_IsVisible = false;
	};

	const char* StepName(const editor::Workspace& workspace)
	{
		const editor::TourStep* step = editor::ShownTourStep(workspace.m_Tour);

		return step != nullptr ? step->m_Title.c_str() : "";
	}

	// Widget `index` of the target path `path` ("A > B > C"); empty when the path is shorter.
	std::string_view PathSegment(std::string_view path, u32 index)
	{
		std::size_t start = 0;

		for (u32 segment = 0; segment < index; ++segment)
		{
			const std::size_t separator = path.find(editor::TOUR_TARGET_PATH_SEPARATOR, start);

			if (separator == std::string_view::npos)
			{
				return {};
			}

			start = separator + editor::TOUR_TARGET_PATH_SEPARATOR.size();
		}

		const std::size_t end = path.find(editor::TOUR_TARGET_PATH_SEPARATOR, start);

		return path.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start);
	}

	u32 PathSegmentCount(std::string_view path)
	{
		u32 count = 1;

		for (std::size_t at = path.find(editor::TOUR_TARGET_PATH_SEPARATOR); at != std::string_view::npos;
			 at = path.find(editor::TOUR_TARGET_PATH_SEPARATOR, at + 1))
		{
			++count;
		}

		return count;
	}

	TargetPoint WindowPoint(std::string_view windowName, bool isCloseButton)
	{
		char name[ui::WIDGET_NAME_CAPACITY];
		const std::size_t length = std::min(windowName.size(), sizeof(name) - 1);
		std::memcpy(name, windowName.data(), length);
		name[length] = '\0';
		const ImGuiWindow* window = ImGui::FindWindowByName(name);

		if (window == nullptr)
		{
			return {};
		}

		// Before ImGui::NewFrame, Active is still the last frame's.
		const bool isShown = window->Active && !window->Hidden;
		const ImRect rect = isCloseButton ? window->TitleBarRect() : window->Rect();
		const ImVec2 padding = ImGui::GetStyle().FramePadding;
		const f32 buttonSize = rect.GetHeight() - padding.y * 2.0f;
		const ImVec2 center = isCloseButton
			? ImVec2(rect.Max.x - padding.x - buttonSize * 0.5f, rect.Min.y + padding.y + buttonSize * 0.5f)
			: rect.GetCenter();

		// A closed window and a tab behind another one are known to Dear ImGui too: no scrolling brings those into view.
		return
		{
			.m_Point = { .x = center.x, .y = center.y },
			.m_IsFound = isShown,
			.m_IsVisible = isShown,
		};
	}

	bool IsOnCanvas(const ui::CanvasState& canvas, ui::Vec2 point)
	{
		const ui::Rect area = ui::MakeRect(canvas.m_ScreenOrigin, canvas.m_ScreenSize);

		return ui::ContainsPoint(area, point);
	}

	// "node:N", "socket:N:name" and "value:N:name": the tour node's title, its socket called `name`, or the value field that
	// socket's row shows on the card.
	TargetPoint NodePoint(const editor::Workspace& workspace, std::string_view target)
	{
		const bool isValue = target.starts_with("value:");
		const bool isSocket = isValue || target.starts_with("socket:");
		const std::size_t prefixLength = target.find(':') + 1;
		const std::string_view rest = target.substr(prefixLength);
		const std::size_t colon = rest.find(':');
		const std::string number(rest.substr(0, colon));
		const i32 tourNode = static_cast<i32>(std::strtol(number.c_str(), nullptr, 10));
		const u32 viewNode = editor::TourNodeViewIndex(workspace.m_Tour, *workspace.m_Document, tourNode);
		const ui::CanvasState& canvas = workspace.m_Canvas;

		if (viewNode >= canvas.m_NodeLayouts.size())
		{
			return {};
		}

		const ui::Rect& card = canvas.m_NodeLayouts[viewNode].m_Rect;
		ui::Vec2 world = { .x = (card.min.x + card.max.x) * 0.5f, .y = card.min.y };

		if (isSocket)
		{
			const std::string_view socketName = colon == std::string_view::npos ? std::string_view{} : rest.substr(colon + 1);
			const ui::GraphView view = workspace.m_Document->View();
			const ui::NodeRow& node = view.m_Nodes[viewNode];
			const u32 end = std::min<u32>
			(
				node.m_FirstSocket + node.m_OutputCount + node.m_InputCount,
				static_cast<u32>(canvas.m_SocketPositions.size())
			);

			u32 found = end;
			// a value field belongs to an input; an output may have the same name
			const u32 first = node.m_FirstSocket + (isValue ? node.m_OutputCount : 0);

			for (u32 socket = first; socket < end && found == end; ++socket)
			{
				found = socketName == view.m_Sockets[socket].m_Name ? socket : end;
			}

			if (found == end)
			{
				return {};
			}

			const bool hasNoField = isValue && !ui::HasValueField(canvas, view, found);

			if (hasNoField)
			{
				return {};
			}

			world = isValue ? ui::RectCenter(ui::ValueFieldRect(canvas, found, 0)) : canvas.m_SocketPositions[found];
		}

		ui::Vec2 point = ui::WorldToScreen(canvas.m_View, canvas.m_ScreenOrigin, world);
		point.y += isSocket ? 0.0f : ui::Scaled(NODE_TITLE_OFFSET);
		// a card zoomed out this far draws no values, and a drag there moves the card
		const bool isSeen = IsOnCanvas(canvas, point);
		const bool isDrawn = !isValue || ui::PixelsPerWorldUnit(canvas.m_View) >= ui::CANVAS_LOD_LOW_ZOOM;

		return
		{
			.m_Point = point,
			.m_IsFound = true,
			.m_IsVisible = isDrawn && isSeen,
		};
	}

	// "frame:N": the middle of the header of the graph's frame number N, where a drag moves the frame.
	TargetPoint FramePoint(const editor::Workspace& workspace, std::string_view number)
	{
		const std::string digits(number);
		const u32 frameIndex = static_cast<u32>(std::strtoul(digits.c_str(), nullptr, 10));
		const ui::GraphView view = workspace.m_Document->View();

		if (frameIndex >= view.m_Frames.size())
		{
			return {};
		}

		const ui::FrameRow& frame = view.m_Frames[frameIndex];
		const ui::Vec2 world =
		{
			.x = frame.m_Position.x + frame.m_Size.x * 0.5f,
			.y = frame.m_Position.y + ui::FRAME_HEADER_HEIGHT * 0.5f,
		};

		const ui::CanvasState& canvas = workspace.m_Canvas;
		const ui::Vec2 point = ui::WorldToScreen(canvas.m_View, canvas.m_ScreenOrigin, world);

		return
		{
			.m_Point = point,
			.m_IsFound = true,
			.m_IsVisible = IsOnCanvas(canvas, point),
		};
	}

	// Where the widget `target` was drawn: a generic target (node, socket, frame, canvas, panel, window, close box) or a
	// name of the widget table; a "<file>/Begin/<title>" or "<file>/BeginPopupModal/<title>" name is the window with that title.
	TargetPoint ResolveTarget(const editor::Workspace& workspace, std::string_view target)
	{
		const bool isNode = target.starts_with("node:");
		const bool isSocket = target.starts_with("socket:") || target.starts_with("value:");

		if (isNode || isSocket)
		{
			return NodePoint(workspace, target);
		}

		if (target.starts_with("frame:"))
		{
			return FramePoint(workspace, target.substr(6));
		}

		if (target == "canvas:centre")
		{
			const ui::CanvasState& canvas = workspace.m_Canvas;
			const ui::Vec2 point = canvas.m_ScreenOrigin + canvas.m_ScreenSize * 0.5f;

			return
			{
				.m_Point = point,
				.m_IsFound = true,
				.m_IsVisible = canvas.m_ScreenSize.x > 0.0f,
			};
		}

		if (target.starts_with("panel:"))
		{
			const editor::TourPanelTarget* panel = editor::FindTourPanelTarget(target.substr(6));

			return panel != nullptr ? WindowPoint(panel->m_WindowName, false) : TargetPoint{};
		}

		const bool isWindow = target.starts_with("window:");
		const bool isClose = target.starts_with("close:");

		if (isWindow || isClose)
		{
			return WindowPoint(target.substr(isClose ? 6 : 7), isClose);
		}

		const std::size_t call = target.find('/');
		const std::size_t label = call == std::string_view::npos ? call : target.find('/', call + 1);
		const std::string_view callName =
			label == std::string_view::npos ? std::string_view{} : target.substr(call + 1, label - call - 1);

		if (callName == "Begin" || callName == "BeginPopupModal")
		{
			return WindowPoint(target.substr(label + 1), false);
		}

		const ui::WidgetRow* row = ui::FindWidgetRow(workspace.m_Widgets, target);

		if (row == nullptr)
		{
			return {};
		}

		return
		{
			.m_Point = ui::RectCenter(row->m_Rect),
			.m_IsFound = true,
			.m_IsVisible = row->m_IsVisible,
		};
	}

	ImGuiKey FindKey(std::string_view name)
	{
		for (int key = ImGuiKey_NamedKey_BEGIN; key < ImGuiKey_NamedKey_END; ++key)
		{
			if (name == ImGui::GetKeyName(static_cast<ImGuiKey>(key)))
			{
				return static_cast<ImGuiKey>(key);
			}
		}

		return ImGuiKey_None;
	}

	void SendModifiers(ImGuiIO& io, u32 modifiers, bool isDown)
	{
		if ((modifiers & editor::TOUR_MODIFIER_CTRL) != 0)
		{
			io.AddKeyEvent(ImGuiMod_Ctrl, isDown);
		}

		if ((modifiers & editor::TOUR_MODIFIER_SHIFT) != 0)
		{
			io.AddKeyEvent(ImGuiMod_Shift, isDown);
		}

		if ((modifiers & editor::TOUR_MODIFIER_ALT) != 0)
		{
			io.AddKeyEvent(ImGuiMod_Alt, isDown);
		}
	}

	// Lets go of every button and key the pointer holds.
	void ReleaseHeld(editor::TourPointer& pointer, ImGuiIO& io)
	{
		if (pointer.m_HeldButton >= 0)
		{
			io.AddMouseButtonEvent(pointer.m_HeldButton, false);
			pointer.m_HeldButton = -1;
		}

		if (pointer.m_HeldKey != 0)
		{
			io.AddKeyEvent(static_cast<ImGuiKey>(pointer.m_HeldKey), false);
			pointer.m_HeldKey = 0;
		}

		SendModifiers(io, pointer.m_HeldModifiers, false);
		pointer.m_HeldModifiers = 0;
	}

	// Adds an action; the rest of its fields are set through the returned row. When the list is full the last row is
	// written again (TOUR_TARGET_PATH_CAPACITY keeps every valid step below the capacity).
	editor::TourPointerAction& Append(editor::TourPointer& pointer, editor::TourPointerOp op)
	{
		const u32 index = std::min(pointer.m_ActionCount, editor::TOUR_POINTER_ACTION_CAPACITY - 1);
		pointer.m_ActionCount = index + 1;
		editor::TourPointerAction& action = pointer.m_Actions[index];
		action = editor::TourPointerAction{};
		action.m_Op = op;

		return action;
	}

	void AppendWait(editor::TourPointer& pointer, u32 frames)
	{
		Append(pointer, editor::TourPointerOp::WAIT).m_Frames = frames;
	}

	void AppendButton(editor::TourPointer& pointer, editor::TourPointerOp op, i8 button)
	{
		Append(pointer, op).m_Button = button;
	}

	void AppendClick(editor::TourPointer& pointer, i8 button)
	{
		AppendButton(pointer, editor::TourPointerOp::BUTTON_DOWN, button);
		AppendButton(pointer, editor::TourPointerOp::BUTTON_UP, button);
	}

	void AppendKeysDown(editor::TourPointer& pointer, u32 modifiers, i32 key)
	{
		editor::TourPointerAction& action = Append(pointer, editor::TourPointerOp::KEYS_DOWN);
		action.m_Modifiers = modifiers;
		action.m_Key = key;
	}

	// Find and glide to widget `segment` of the target path.
	void AppendReach(editor::TourPointer& pointer, u32 segment)
	{
		Append(pointer, editor::TourPointerOp::FIND).m_Segment = static_cast<u8>(segment);
		Append(pointer, editor::TourPointerOp::GLIDE).m_Segment = static_cast<u8>(segment);
	}

	// The command's own actions on the last widget of the target path, between its held keys.
	void AppendCommand(editor::TourPointer& pointer, const editor::TourStep& step, u32 last, bool shouldReach)
	{
		const i8 button = static_cast<i8>(step.m_Button);
		u32 modifiers = 0;
		MARK_UNUSED(editor::ParseTourModifiers(step.m_Modifiers, modifiers));
		const i32 key = static_cast<i32>(FindKey(step.m_Key));

		if (shouldReach)
		{
			AppendReach(pointer, last);
		}

		switch (step.m_Command)
		{
			case editor::TourCommand::CLICK:
			case editor::TourCommand::DOUBLE_CLICK:
				AppendKeysDown(pointer, modifiers, key);
				AppendButton(pointer, editor::TourPointerOp::BUTTON_DOWN, button);
				AppendWait(pointer, step.m_HoldFrames);
				AppendButton(pointer, editor::TourPointerOp::BUTTON_UP, button);

				if (step.m_Command == editor::TourCommand::DOUBLE_CLICK)
				{
					AppendClick(pointer, button);
				}

				Append(pointer, editor::TourPointerOp::KEYS_UP);
				break;
			case editor::TourCommand::DRAG:
				AppendKeysDown(pointer, modifiers, key);
				AppendButton(pointer, editor::TourPointerOp::BUTTON_DOWN, button);
				AppendWait(pointer, DRAG_HOLD_FRAMES);
				Append(pointer, editor::TourPointerOp::GLIDE_DRAG);
				// held at the end: an edge pan goes on while the button stays down
				AppendWait(pointer, std::max(1u, step.m_HoldFrames));
				AppendButton(pointer, editor::TourPointerOp::BUTTON_UP, button);
				Append(pointer, editor::TourPointerOp::KEYS_UP);
				break;
			case editor::TourCommand::WHEEL:
				AppendKeysDown(pointer, modifiers, key);
				Append(pointer, editor::TourPointerOp::WHEEL);
				Append(pointer, editor::TourPointerOp::KEYS_UP);
				break;
			case editor::TourCommand::TYPE_TEXT:
				Append(pointer, editor::TourPointerOp::TYPE).m_Text = step.m_TypedText.c_str();
				break;
			case editor::TourCommand::PRESS_KEY:
				AppendKeysDown(pointer, modifiers, key);
				AppendWait(pointer, step.m_HoldFrames);
				Append(pointer, editor::TourPointerOp::KEYS_UP);
				break;
			case editor::TourCommand::RUN_COMMAND:
				AppendKeysDown(pointer, editor::TOUR_MODIFIER_CTRL, ImGuiKey_P);
				Append(pointer, editor::TourPointerOp::KEYS_UP);
				AppendWait(pointer, MENU_SETTLE_FRAMES);
				Append(pointer, editor::TourPointerOp::TYPE).m_Text = step.m_TypedText.c_str();
				AppendWait(pointer, MENU_SETTLE_FRAMES);
				AppendKeysDown(pointer, 0, ImGuiKey_Enter);
				Append(pointer, editor::TourPointerOp::KEYS_UP);
				break;
			default: break; // MOVE_POINTER only reaches the target
		}
	}

	// The actions of the shown step's pointer command: each widget of the target path but the last is clicked (menus, submenus,
	// a tree to open), then the command acts on the last, then the pause and the check.
	void BuildActions(editor::TourPointer& pointer, const editor::TourStep& step)
	{
		pointer.m_ActionCount = 0;
		const bool hasTarget = !step.m_Target.empty();
		const u32 segmentCount = hasTarget ? std::min(PathSegmentCount(step.m_Target), editor::TOUR_TARGET_PATH_CAPACITY) : 0;
		// TYPE_TEXT and PRESS_KEY click their target too, to give it the keyboard; RUN_COMMAND has none
		const bool clicksLast =
			step.m_Command == editor::TourCommand::TYPE_TEXT || step.m_Command == editor::TourCommand::PRESS_KEY;
		const bool usesTarget = step.m_Command != editor::TourCommand::RUN_COMMAND;
		const u32 lastSegment = segmentCount > 0 ? segmentCount - 1 : 0;
		const u32 clickedCount = clicksLast ? segmentCount : lastSegment;

		for (u32 segment = 0; usesTarget && segment < clickedCount; ++segment)
		{
			AppendReach(pointer, segment);
			AppendClick(pointer, ImGuiMouseButton_Left);
			AppendWait(pointer, MENU_SETTLE_FRAMES);
		}

		const bool shouldReach = usesTarget && hasTarget && !clicksLast;
		AppendCommand(pointer, step, lastSegment, shouldReach);
		AppendWait(pointer, step.m_Pause);

		if (!step.m_Expect.empty())
		{
			Append(pointer, editor::TourPointerOp::EXPECT);
		}
	}

	// The step could not run: say why in the overlay and the Log, let go of everything, skip its remaining actions.
	void FailStep(editor::Workspace& workspace, ImGuiIO& io, const char* reason, std::string_view target)
	{
		editor::TourPointer& pointer = workspace.m_TourPointer;
		char text[256];
		std::snprintf(text, sizeof(text), "%s '%.*s'", reason, static_cast<int>(target.size()), target.data());
		workspace.m_Tour.m_Error = text;
		editor::LogToWorkspace(workspace, editor::LogLevel::WARN, "Tour step '%s': %s", StepName(workspace), text);
		// the program log too (stderr, logcat on Android): a recording reads it
		CORE_LOG_WARNING("tour step '%s': %s", StepName(workspace), text);
		ReleaseHeld(pointer, io);
		pointer.m_ActionIndex = pointer.m_ActionCount;
	}

	// The point a glide ends on: the action's widget, or for GLIDE_DRAG the drag target or the start plus the offset.
	TargetPoint GlideEnd
	(
		const editor::Workspace& workspace,
		const editor::TourPointerAction& action,
		const editor::TourStep& step
	)
	{
		const editor::TourPointer& pointer = workspace.m_TourPointer;

		if (action.m_Op == editor::TourPointerOp::GLIDE)
		{
			return ResolveTarget(workspace, PathSegment(step.m_Target, action.m_Segment));
		}

		if (!step.m_DragTarget.empty())
		{
			const std::string_view dragTarget = step.m_DragTarget;

			return ResolveTarget(workspace, PathSegment(dragTarget, PathSegmentCount(dragTarget) - 1));
		}

		const ui::Vec2 offset = { .x = ui::Scaled(step.m_DragOffset[0]), .y = ui::Scaled(step.m_DragOffset[1]) };

		return
		{
			.m_Point = pointer.m_DragStart + offset,
			.m_IsFound = true,
			.m_IsVisible = true,
		};
	}

	ActionResult PlayGlide
	(
		editor::Workspace& workspace,
		ImGuiIO& io,
		const editor::TourPointerAction& action,
		const editor::TourStep& step
	)
	{
		editor::TourPointer& pointer = workspace.m_TourPointer;
		const TargetPoint end = GlideEnd(workspace, action, step);
		const ui::Vec2 to = end.m_IsFound ? end.m_Point : pointer.m_Position;

		if (pointer.m_ActionFrame == 0)
		{
			pointer.m_From = pointer.m_Position;
			const ui::Vec2 delta = to - pointer.m_From;
			const f32 distance = std::sqrt(delta.x * delta.x + delta.y * delta.y);
			const f32 pixelsPerFrame = ui::Scaled(TOUR_POINTER_SPEED / TOUR_POINTER_FRAMES_PER_SECOND);
			const u32 frames = static_cast<u32>(std::ceil(distance / std::max(pixelsPerFrame, 1.0f)));
			pointer.m_GlideFrameCount = std::clamp(frames, MIN_GLIDE_FRAMES, MAX_GLIDE_FRAMES);
		}

		pointer.m_HasPosition = true;
		const f32 linear = static_cast<f32>(pointer.m_ActionFrame + 1) / static_cast<f32>(pointer.m_GlideFrameCount);
		const f32 eased = linear * linear * (3.0f - 2.0f * linear); // smoothstep: starts and ends gently
		pointer.m_Position = pointer.m_From + (to - pointer.m_From) * eased;

		if (pointer.m_ActionFrame + 1 < pointer.m_GlideFrameCount)
		{
			return ActionResult::STAY;
		}

		// Looked up until the end: some targets are drawn only while the button is down.
		if (!end.m_IsFound && action.m_Op == editor::TourPointerOp::GLIDE_DRAG)
		{
			FailStep(workspace, io, "no widget on screen is called", step.m_DragTarget);

			return ActionResult::STAY;
		}

		return ActionResult::NEXT_FRAME;
	}

	ActionResult PlayFind
	(
		editor::Workspace& workspace,
		ImGuiIO& io,
		const editor::TourPointerAction& action,
		const editor::TourStep& step
	)
	{
		const std::string_view target = PathSegment(step.m_Target, action.m_Segment);
		const TargetPoint point = ResolveTarget(workspace, target);

		if (point.m_IsVisible)
		{
			return ActionResult::NEXT;
		}

		if (point.m_IsFound)
		{
			ui::RequestWidgetScroll(workspace.m_Widgets, target); // drawn but scrolled away: bring it into view
		}

		if (workspace.m_TourPointer.m_ActionFrame + 1 >= FIND_TIMEOUT_FRAMES)
		{
			FailStep(workspace, io, point.m_IsFound ? "the widget is not in view:" : "no widget on screen is called", target);
		}

		return ActionResult::STAY;
	}

	ActionResult PlayKeys(editor::TourPointer& pointer, ImGuiIO& io, const editor::TourPointerAction& action)
	{
		if (action.m_Op == editor::TourPointerOp::KEYS_UP)
		{
			const bool isHolding = pointer.m_HeldKey != 0 || pointer.m_HeldModifiers != 0;
			ReleaseHeld(pointer, io);

			return isHolding ? ActionResult::NEXT_FRAME : ActionResult::NEXT;
		}

		if (action.m_Modifiers == 0 && action.m_Key == 0)
		{
			return ActionResult::NEXT;
		}

		SendModifiers(io, action.m_Modifiers, true);
		pointer.m_HeldModifiers = action.m_Modifiers;

		if (action.m_Key != 0)
		{
			io.AddKeyEvent(static_cast<ImGuiKey>(action.m_Key), true);
			pointer.m_HeldKey = action.m_Key;
		}

		return ActionResult::NEXT_FRAME;
	}

	ActionResult PlayButton(editor::TourPointer& pointer, ImGuiIO& io, const editor::TourPointerAction& action)
	{
		const bool isDown = action.m_Op == editor::TourPointerOp::BUTTON_DOWN;
		io.AddMouseButtonEvent(action.m_Button, isDown);
		pointer.m_HeldButton = isDown ? action.m_Button : -1;

		if (isDown)
		{
			pointer.m_DragStart = pointer.m_Position;
		}
		else
		{
			pointer.m_FlashFrames = FLASH_FRAMES;
			pointer.m_FlashPosition = pointer.m_Position;
		}

		return ActionResult::NEXT_FRAME;
	}

	// Bytes of the UTF-8 character that starts with `lead`.
	u32 UTF8Length(u8 lead)
	{
		if (lead < UTF8_SINGLE_BYTE_END)
		{
			return 1;
		}

		if ((lead >> 5) == UTF8_TWO_BYTE_LEAD)
		{
			return 2;
		}

		return (lead >> 4) == UTF8_THREE_BYTE_LEAD ? 3 : 4;
	}

	// One UTF-8 character of the text every FRAMES_PER_CHARACTER frames.
	ActionResult PlayType(editor::TourPointer& pointer, ImGuiIO& io, const editor::TourPointerAction& action)
	{
		if (pointer.m_ActionFrame == 0)
		{
			pointer.m_TypedBytes = 0;
		}

		const std::string_view text = action.m_Text != nullptr ? action.m_Text : "";

		if (pointer.m_TypedBytes >= text.size())
		{
			return ActionResult::NEXT_FRAME;
		}

		if (pointer.m_ActionFrame % FRAMES_PER_CHARACTER != 0)
		{
			return ActionResult::STAY;
		}

		const u8 lead = static_cast<u8>(text[pointer.m_TypedBytes]);
		const u32 length = UTF8Length(lead);
		char character[5] = {};
		const std::string_view piece = text.substr(pointer.m_TypedBytes, length);
		std::memcpy(character, piece.data(), piece.size());
		io.AddInputCharactersUTF8(character);
		pointer.m_TypedBytes += static_cast<u32>(piece.size());

		return ActionResult::STAY;
	}

	ActionResult PlayExpect(editor::Workspace& workspace, const editor::TourStep& step)
	{
		const std::string_view expect = step.m_Expect;
		const std::string_view widget = PathSegment(expect, PathSegmentCount(expect) - 1);
		const TargetPoint point = ResolveTarget(workspace, widget);

		if (!point.m_IsFound && workspace.m_TourPointer.m_ActionFrame + 1 < EXPECT_TIMEOUT_FRAMES)
		{
			return ActionResult::STAY;
		}

		if (!point.m_IsFound)
		{
			CORE_LOG_WARNING
			(
				"tour step '%s': the expected widget '%.*s' is not on screen",
				StepName(workspace),
				static_cast<int>(widget.size()),
				widget.data()
			);

			editor::LogToWorkspace
			(
				workspace,
				editor::LogLevel::WARN,
				"Tour step '%s': the expected widget '%.*s' is not on screen",
				StepName(workspace),
				static_cast<int>(widget.size()),
				widget.data()
			);
		}

		return ActionResult::NEXT;
	}

	ActionResult PlayAction(editor::Workspace& workspace, ImGuiIO& io, const editor::TourStep& step)
	{
		editor::TourPointer& pointer = workspace.m_TourPointer;
		const editor::TourPointerAction& action = pointer.m_Actions[pointer.m_ActionIndex];

		switch (action.m_Op)
		{
			case editor::TourPointerOp::FIND: return PlayFind(workspace, io, action, step);
			case editor::TourPointerOp::GLIDE:
			case editor::TourPointerOp::GLIDE_DRAG: return PlayGlide(workspace, io, action, step);
			case editor::TourPointerOp::KEYS_DOWN:
			case editor::TourPointerOp::KEYS_UP: return PlayKeys(pointer, io, action);
			case editor::TourPointerOp::BUTTON_DOWN:
			case editor::TourPointerOp::BUTTON_UP: return PlayButton(pointer, io, action);
			case editor::TourPointerOp::WHEEL:
				io.AddMouseWheelEvent(step.m_Wheel[0], step.m_Wheel[1]);
				return ActionResult::NEXT_FRAME;
			case editor::TourPointerOp::TYPE: return PlayType(pointer, io, action);
			case editor::TourPointerOp::WAIT:
				return pointer.m_ActionFrame >= action.m_Frames ? ActionResult::NEXT : ActionResult::STAY;
			case editor::TourPointerOp::EXPECT: return PlayExpect(workspace, step);
		}

		return ActionResult::NEXT;
	}

	// Plays actions until one takes the frame; the pointer's position goes to ImGui every frame, after the platform
	// backend's, so the real mouse does not pull the pointer away while it acts.
	void PlayFrame(editor::Workspace& workspace, ImGuiIO& io, const editor::TourStep& step)
	{
		editor::TourPointer& pointer = workspace.m_TourPointer;

		while (pointer.m_ActionIndex < pointer.m_ActionCount)
		{
			const ActionResult result = PlayAction(workspace, io, step);

			if (result == ActionResult::STAY)
			{
				++pointer.m_ActionFrame;
				break;
			}

			++pointer.m_ActionIndex;
			pointer.m_ActionFrame = 0;

			if (result == ActionResult::NEXT_FRAME)
			{
				break;
			}
		}

		if (pointer.m_HasPosition)
		{
			io.AddMousePosEvent(pointer.m_Position.x, pointer.m_Position.y);
		}

		if (pointer.m_ActionIndex >= pointer.m_ActionCount)
		{
			editor::AcceptTourPointerEdits(workspace.m_Tour, *workspace.m_Document);
		}
	}

	// The TOUR_MODIFIER_* bit of one word of m_Modifiers; 0 for another word.
	u32 ModifierBit(std::string_view word)
	{
		if (word == "Ctrl")
		{
			return editor::TOUR_MODIFIER_CTRL;
		}

		if (word == "Shift")
		{
			return editor::TOUR_MODIFIER_SHIFT;
		}

		return word == "Alt" ? editor::TOUR_MODIFIER_ALT : 0;
	}

	// A new step is shown: let go of the last one's input and list the new one's actions. The pointer starts where the
	// mouse is (or the middle of the screen).
	void StartStep(editor::Workspace& workspace, ImGuiIO& io)
	{
		editor::TourPointer& pointer = workspace.m_TourPointer;
		const editor::TourRun& run = workspace.m_Tour;
		ReleaseHeld(pointer, io);
		pointer.m_ShowSerial = run.m_ShowSerial;
		pointer.m_Step = run.m_ShownStep;
		pointer.m_ActionCount = 0;
		pointer.m_ActionIndex = 0;
		pointer.m_ActionFrame = 0;
		const editor::TourStep* step = editor::ShownTourStep(run);

		if (step == nullptr)
		{
			return;
		}

		const bool isPointerCommand = editor::IsTourPointerCommand(step->m_Command);
		const bool hasEdited = editor::HasTourPointerEdited(run);

		if (!isPointerCommand || hasEdited)
		{
			return;
		}

		BuildActions(pointer, *step);

		if (pointer.m_HasPosition)
		{
			return;
		}

		const bool isMouseKnown = ImGui::IsMousePosValid(&io.MousePos);
		const ImVec2 center(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f);
		const ImVec2 start = isMouseKnown ? io.MousePos : center;
		pointer.m_Position = { .x = start.x, .y = start.y };
	}
} // namespace

namespace editor
{
	void TourPointerBeforeFrame(Workspace& workspace, ImGuiIO& io)
	{
		TourPointer& pointer = workspace.m_TourPointer;
		const TourRun& run = workspace.m_Tour;
		const bool isPlaying = run.m_Status == TourStatus::RUNNING || run.m_Status == TourStatus::FINISHED;
		// Another tour was asked for. When that is turned down this one goes on, and a step that has played is not played again.
		const bool isInterrupted =
			run.m_Status == TourStatus::NEEDS_SAVE_DECISION && run.m_InterruptedStatus != TourStatus::IDLE;

		if (isInterrupted && pointer.m_ActionIndex >= pointer.m_ActionCount)
		{
			return;
		}

		if (!isPlaying)
		{
			ReleaseHeld(pointer, io);
			pointer = TourPointer{};

			return;
		}

		if (pointer.m_ShowSerial != run.m_ShowSerial)
		{
			StartStep(workspace, io);
		}

		pointer.m_FlashFrames = pointer.m_FlashFrames > 0 ? pointer.m_FlashFrames - 1 : 0;
		const TourStep* step = ShownTourStep(run);

		if (step == nullptr || pointer.m_ActionIndex >= pointer.m_ActionCount)
		{
			return;
		}

		PlayFrame(workspace, io, *step);
	}

	void DrawTourPointer(const TourPointer& pointer)
	{
		if (!pointer.m_HasPosition)
		{
			return;
		}

		ImDrawList* drawList = ImGui::GetForegroundDrawList();
		const f32 scale = ui::Scaled(1.0f);

		if (pointer.m_FlashFrames > 0)
		{
			const f32 left = static_cast<f32>(pointer.m_FlashFrames) / static_cast<f32>(FLASH_FRAMES);
			const u32 ring = ui::WithAlpha(ui::ThemeColor(ui::ColorRole::ACCENT), static_cast<u8>(left * OPAQUE_ALPHA));
			const ImVec2 center(pointer.m_FlashPosition.x, pointer.m_FlashPosition.y);
			const f32 radius = scale * (FLASH_START_RADIUS + FLASH_GROWTH * (1.0f - left));
			drawList->AddCircle(center, radius, ring, FLASH_SEGMENTS, scale * FLASH_THICKNESS);
		}

		ImVec2 points[std::size(ARROW_POINTS)];

		for (std::size_t i = 0; i < std::size(ARROW_POINTS); ++i)
		{
			const f32 x = pointer.m_Position.x + ARROW_POINTS[i].x * scale;
			const f32 y = pointer.m_Position.y + ARROW_POINTS[i].y * scale;
			points[i] = ImVec2(x, y);
		}

		const int count = static_cast<int>(std::size(points));
		drawList->AddConcavePolyFilled(points, count, ui::ThemeColor(ui::ColorRole::TEXT));
		drawList->AddPolyline
		(
			points,
			count,
			ui::ThemeColor(ui::ColorRole::CANVAS_BACKGROUND),
			ImDrawFlags_Closed,
			scale * ARROW_OUTLINE_THICKNESS
		);
	}

	bool IsTourPointerIdle(const TourPointer& pointer, const TourRun& run)
	{
		const bool isPlaying = run.m_Status == TourStatus::RUNNING || run.m_Status == TourStatus::FINISHED;
		const TourStep* step = ShownTourStep(run);

		if (!isPlaying || step == nullptr)
		{
			return true;
		}

		if (!IsTourPointerCommand(step->m_Command))
		{
			return true;
		}

		if (pointer.m_ShowSerial != run.m_ShowSerial)
		{
			return false; // the command starts in the next frame
		}

		return pointer.m_ActionIndex >= pointer.m_ActionCount;
	}

	bool IsTourKeyName(std::string_view name)
	{
		if (name.empty())
		{
			return false;
		}

		return FindKey(name) != ImGuiKey_None;
	}

	bool ParseTourModifiers(std::string_view text, u32& modifiers)
	{
		modifiers = 0;

		while (!text.empty())
		{
			const std::size_t plus = text.find('+');
			const std::string_view word = text.substr(0, plus);
			const u32 bit = ModifierBit(word);

			if (bit == 0)
			{
				return false;
			}

			modifiers |= bit;
			text = plus == std::string_view::npos ? std::string_view{} : text.substr(plus + 1);
		}

		return true;
	}
} // namespace editor
