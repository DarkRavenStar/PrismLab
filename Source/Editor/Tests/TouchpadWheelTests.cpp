// Source/Editor/Tests/TouchpadWheelTests.cpp
// Wheel message classification.
#include "doctest/doctest.h"
#include "imgui.h"

#include "imgui_internal.h"

#include "Editor/TouchpadWheel.h"

namespace
{
	editor::WheelEvent MakeWheelEvent(editor::WheelDevice device, i32 delta, u64 milliseconds = 1000)
	{
		return
		{
		    .m_Device = device,
		    .m_Delta = delta,
		    .m_Milliseconds = milliseconds,
		};
	}
}  // namespace

TEST_CASE("EditorWheelMessagesAreClassifiedBySource")
{
	using namespace editor;
	CHECK(ClassifyWheel(MakeWheelEvent(WheelDevice::MOUSE, 120)) == WheelGesture::MOUSE_WHEEL);
	CHECK(ClassifyWheel(MakeWheelEvent(WheelDevice::TOUCHPAD, 120)) == WheelGesture::TOUCHPAD_PAN);
	CHECK(ClassifyWheel(MakeWheelEvent(WheelDevice::UNKNOWN, 120)) == WheelGesture::MOUSE_WHEEL);
	CHECK(ClassifyWheel(MakeWheelEvent(WheelDevice::UNKNOWN, 37)) == WheelGesture::TOUCHPAD_PAN);

	WheelEvent horizontal = MakeWheelEvent(WheelDevice::UNKNOWN, 120);
	horizontal.m_Message = WheelMessage::HORIZONTAL;
	CHECK(ClassifyWheel(horizontal) == WheelGesture::TOUCHPAD_PAN);

	WheelEvent pinch = MakeWheelEvent(WheelDevice::UNKNOWN, 37);
	pinch.m_HasControlFlag = true;
	CHECK(ClassifyWheel(pinch) == WheelGesture::TOUCHPAD_PINCH);
	pinch.m_IsControlKeyDown = true;
	CHECK(ClassifyWheel(pinch) == WheelGesture::MOUSE_WHEEL);
}

TEST_CASE("EditorATouchpadPanHoldsForAShortTime")
{
	using namespace editor;
	WheelGestureHold hold;
	AddWheelEvent(hold, MakeWheelEvent(WheelDevice::UNKNOWN, 37, 1000));
	CHECK(DoesWheelPan(hold, 1000));
	AddWheelEvent(hold, MakeWheelEvent(WheelDevice::UNKNOWN, 120, 1100));
	CHECK(DoesWheelPan(hold, 1100));
	CHECK_FALSE(DoesWheelPan(hold, 1101 + TOUCHPAD_GESTURE_HOLD_MILLISECONDS));
	AddWheelEvent(hold, MakeWheelEvent(WheelDevice::MOUSE, 120, 1150));
	CHECK_FALSE(DoesWheelPan(hold, 1150));
}

TEST_CASE("EditorWheelTotalsFollowImGuiConsumedEvents")
{
	using namespace editor;
	ImGuiContext* context = ImGui::CreateContext();
	ImGuiIO& io = ImGui::GetIO();
	io.IniFilename = nullptr;
	io.DisplaySize = ImVec2(800.0f, 600.0f);
	unsigned char* pixels = nullptr;
	int width = 0;
	int height = 0;
	io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
	WheelInput input;

	// A pointer move makes ImGui defer both wheel events to the next frame.
	io.AddMousePosEvent(100.0f, 100.0f);
	io.AddMouseWheelEvent(0.0f, 1.0f);
	io.AddMouseWheelEvent(-0.5f, 0.25f);
	RecordWheelPan(input, context->InputEventsQueue.back().EventId);
	ImGui::NewFrame();
	WheelFrameTotals totals = ReadWheelFrame(input);
	CHECK(totals.m_Zoom == 0.0f);
	CHECK(totals.m_PanY == 0.0f);
	ImGui::EndFrame();

	ImGui::NewFrame();
	totals = ReadWheelFrame(input);
	CHECK(totals.m_Zoom == 1.0f);
	CHECK(totals.m_PanX == -0.5f);
	CHECK(totals.m_PanY == 0.25f);
	CHECK(io.MouseWheel == 1.25f);
	CHECK(input.m_PanEventIds.empty());
	ImGui::EndFrame();

	io.AddMouseWheelEvent(0.5f, -0.25f);
	RecordWheelPan(input, context->InputEventsQueue.back().EventId);
	io.AddMouseWheelEvent(0.0f, -1.0f);
	ImGui::NewFrame();
	totals = ReadWheelFrame(input);
	CHECK(totals.m_Zoom == -1.0f);
	CHECK(totals.m_PanX == 0.5f);
	CHECK(totals.m_PanY == -0.25f);
	ImGui::EndFrame();

	io.AddMouseWheelEvent(0.0f, 1.0f);
	RecordWheelPan(input, context->InputEventsQueue.back().EventId);
	io.ClearEventsQueue();
	ImGui::NewFrame();
	totals = ReadWheelFrame(input);
	CHECK(totals.m_Zoom == 0.0f);
	CHECK(totals.m_PanX == 0.0f);
	CHECK(totals.m_PanY == 0.0f);
	CHECK(input.m_PanEventIds.empty());
	ImGui::EndFrame();
	ImGui::DestroyContext(context);
}
