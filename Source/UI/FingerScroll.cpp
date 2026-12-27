// Source/UI/FingerScroll.cpp

#include "FingerScroll.h"

#include <algorithm>
#include <cmath>

#include "imgui.h"

#include "imgui_internal.h"

#include "UI/Canvas.h"
#include "UI/Theme.h"

namespace
{
	// The window a swipe from here scrolls along `axis`: the hovered one, or the first parent of a child window that has more
	// rows (columns) than room.
	ImGuiID FindWindowToScroll(ImGuiAxis axis)
	{
		const ImGuiWindow* window = ImGui::GetCurrentContext()->HoveredWindow;

		// a press on a scrollbar or a title bar is that control's own
		const bool isPressInsideContent = window != nullptr && window->InnerRect.Contains(ImGui::GetIO().MouseClickedPos[0]);

		if (!isPressInsideContent)
		{
			return 0;
		}

		while ((window->Flags & ImGuiWindowFlags_ChildWindow) != 0)
		{
			// a child that keeps the wheel for itself, a canvas, keeps the finger too, also with more rows than room
			if ((window->Flags & ImGuiWindowFlags_NoScrollWithMouse) != 0)
			{
				return 0;
			}

			// a menu or popup scrolls by itself: a swipe over it moves nothing behind it
			const bool isPopup = (window->Flags & ImGuiWindowFlags_Popup) != 0;

			if (window->ScrollMax[axis] > 0.0f || isPopup)
			{
				break;
			}

			window = window->ParentWindow;
		}

		return window->ScrollMax[axis] > 0.0f ? window->ID : 0;
	}

	// True when the press is on no widget, or only on the empty part of a window, which moves the window.
	bool IsPressOnNoWidget()
	{
		const ImGuiContext& context = *ImGui::GetCurrentContext();

		return context.ActiveId == 0 ||
			(context.ActiveIdWindow != nullptr && context.ActiveId == context.ActiveIdWindow->MoveId);
	}

	// True when `held` is the header of an open submenu: its press marks an edit like a value's, but it holds no value.
	bool IsOpenSubmenuHeader(ImGuiID held)
	{
		for (const ImGuiPopupData& popup : ImGui::GetCurrentContext()->OpenPopupStack)
		{
			if (popup.PopupId == held)
			{
				return true;
			}
		}

		return false;
	}

	// True when `held` is a resize grip or edge of this window.
	bool IsResizeControlOf(ImGuiWindow* window, ImGuiID held)
	{
		constexpr int SIDE_COUNT = 4; // corners and edges alike

		for (int side = 0; side < SIDE_COUNT; ++side)
		{
			const ImGuiID corner = ImGui::GetWindowResizeCornerID(window, side);
			const ImGuiID edge = ImGui::GetWindowResizeBorderID(window, static_cast<ImGuiDir>(side));

			if (held == corner || held == edge)
			{
				return true;
			}
		}

		return false;
	}

	// True while `held` is a resize grip or edge of the window or of one around it. The strip of an edge lies inside the
	// window's content, and resizing by it marks nothing as edited.
	bool IsResizeControl(ImGuiWindow* window, ImGuiID held)
	{
		for (ImGuiWindow* around = window; around != nullptr; around = around->ParentWindow)
		{
			if (IsResizeControlOf(around, held))
			{
				return true;
			}
		}

		return false;
	}

	// A press that starts: the windows a swipe from here scrolls, and where the first of them was.
	ui::FingerScroll PressInWindow()
	{
		ui::FingerScroll scroll =
		{
			.m_WindowId = FindWindowToScroll(ImGuiAxis_Y),
			.m_SidewaysWindowId = FindWindowToScroll(ImGuiAxis_X),
		};

		const ImGuiWindow* const pressed =
			ImGui::FindWindowByID(scroll.m_WindowId != 0 ? scroll.m_WindowId : scroll.m_SidewaysWindowId);

		if (pressed != nullptr)
		{
			scroll.m_WindowX = pressed->RootWindowDockTree->Pos.x;
			scroll.m_WindowY = pressed->RootWindowDockTree->Pos.y;
		}

		return scroll;
	}

	// Lets go of the widget or the window the press holds, so that the swipe scrolls `window`. False when the press stays
	// its holder's own: sideways over a widget, on a widget that changed its value on the press (a slider, a colour square),
	// or on the edge of a window being resized.
	bool TakePressForScroll(ui::FingerScroll& scroll, ImGuiWindow* window)
	{
		const ImGuiContext& context = *ImGui::GetCurrentContext();
		const bool isSidewaysOverWidget = scroll.m_IsSideways && !IsPressOnNoWidget();
		const bool isResizing = IsResizeControl(window, context.ActiveId);
		const bool isHeldValueChanged = context.ActiveIdHasBeenEditedBefore && !IsOpenSubmenuHeader(context.ActiveId);

		if (isSidewaysOverWidget || isResizing || isHeldValueChanged)
		{
			return false;
		}

		scroll.m_IsScrolling = true;
		scroll.m_HeldTravelSquared = 0.0f;

		// the press also took hold of a floating window by its empty part: put it back before letting go
		if (context.MovingWindow != nullptr && (window->RootWindowDockTree->Flags & ImGuiWindowFlags_NoMove) == 0)
		{
			ImGui::SetWindowPos(window->RootWindowDockTree, ImVec2(scroll.m_WindowX, scroll.m_WindowY), ImGuiCond_Always);
		}

		ImGui::ClearActiveID();

		return true;
	}
} // namespace

namespace ui
{
	void UpdateFingerScroll(FingerScroll& scroll, bool isViewHeld)
	{
		ImGuiIO& io = ImGui::GetIO();

		if (!io.MouseDown[0] || io.MouseSource != ImGuiMouseSource_TouchScreen)
		{
			if (scroll.m_IsScrolling)
			{
				// the release of a swipe is no click: a menu item runs on any release over it
				io.MouseReleased[0] = false;
			}

			if (scroll.m_HeldTravelSquared > 0.0f)
			{
				// the press ended as a tap or a small movement: restore the travel hidden from the widgets before one reads it
				io.MouseDragMaxDistanceSqr[0] = scroll.m_HeldTravelSquared;
			}

			scroll = {};

			return;
		}

		if (io.MouseClicked[0])
		{
			scroll = PressInWindow();

			return;
		}

		if (scroll.m_WindowId == 0 && scroll.m_SidewaysWindowId == 0)
		{
			return;
		}

		if (isViewHeld)
		{
			scroll = {};

			return;
		}

		ImVec2 moved = io.MouseDelta;

		if (!scroll.m_IsScrolling)
		{
			const f32 x = io.MousePos.x - io.MouseClickedPos[0].x;
			const f32 y = io.MousePos.y - io.MouseClickedPos[0].y;
			const f32 limit = Scaled(TOUCH_DRAG_THRESHOLD_PIXELS);

			if (x * x + y * y < limit * limit)
			{
				// the direction is not known yet: hide the travel, or a value field would start its drag after a few pixels
				scroll.m_HeldTravelSquared = std::max(scroll.m_HeldTravelSquared, x * x + y * y);
				io.MouseDragMaxDistanceSqr[0] = 0.0f;

				return;
			}

			scroll.m_IsSideways = std::fabs(x) >= std::fabs(y);
			moved = ImVec2(x, y);
		}

		ImGuiWindow* const window = ImGui::FindWindowByID(scroll.m_IsSideways ? scroll.m_SidewaysWindowId : scroll.m_WindowId);

		if (window == nullptr)
		{
			scroll = {};

			return;
		}

		if (!scroll.m_IsScrolling)
		{
			const bool isStarted = TakePressForScroll(scroll, window);

			if (!isStarted)
			{
				scroll = {};

				return;
			}
		}

		if (scroll.m_IsSideways)
		{
			ImGui::SetScrollX(window, window->Scroll.x - moved.x);
		}
		else
		{
			ImGui::SetScrollY(window, window->Scroll.y - moved.y);
		}
	}

	bool IsFingerSwipeOverWindow()
	{
		const ImGuiIO& io = ImGui::GetIO();

		if (io.MouseSource != ImGuiMouseSource_TouchScreen)
		{
			return false;
		}

		const bool isFromWindow = ImGui::GetCurrentWindowRead()->InnerRect.Contains(io.MouseClickedPos[0]);
		const bool isSwipe = io.MouseDragMaxDistanceSqr[0] >= io.MouseDragThreshold * io.MouseDragThreshold;

		return isFromWindow && isSwipe;
	}
} // namespace ui
