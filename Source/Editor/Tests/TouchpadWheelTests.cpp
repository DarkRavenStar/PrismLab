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
	CHECK(editor::ClassifyWheel(MakeWheelEvent(editor::WheelDevice::MOUSE, 120)) == editor::WheelGesture::MOUSE_WHEEL);
	CHECK(editor::ClassifyWheel(MakeWheelEvent(editor::WheelDevice::TOUCHPAD, 120)) == editor::WheelGesture::TOUCHPAD_PAN);
	CHECK(editor::ClassifyWheel(MakeWheelEvent(editor::WheelDevice::UNKNOWN, 120)) == editor::WheelGesture::MOUSE_WHEEL);
	CHECK(editor::ClassifyWheel(MakeWheelEvent(editor::WheelDevice::UNKNOWN, 37)) == editor::WheelGesture::TOUCHPAD_PAN);

	editor::WheelEvent horizontal = MakeWheelEvent(editor::WheelDevice::UNKNOWN, 120);
	horizontal.m_Message = editor::WheelMessage::HORIZONTAL;
	CHECK(editor::ClassifyWheel(horizontal) == editor::WheelGesture::TOUCHPAD_PAN);

	editor::WheelEvent pinch = MakeWheelEvent(editor::WheelDevice::UNKNOWN, 37);
	pinch.m_HasControlFlag = true;
	CHECK(editor::ClassifyWheel(pinch) == editor::WheelGesture::TOUCHPAD_PINCH);
	pinch.m_IsControlKeyDown = true;
	CHECK(editor::ClassifyWheel(pinch) == editor::WheelGesture::MOUSE_WHEEL);
}

TEST_CASE("EditorATouchpadPanHoldsForAShortTime")
{
	editor::WheelGestureHold hold;
	editor::AddWheelEvent(hold, MakeWheelEvent(editor::WheelDevice::UNKNOWN, 37, 1000));
	CHECK(editor::DoesWheelPan(hold, 1000));
	editor::AddWheelEvent(hold, MakeWheelEvent(editor::WheelDevice::UNKNOWN, 120, 1100));
	CHECK(editor::DoesWheelPan(hold, 1100));
	CHECK_FALSE(editor::DoesWheelPan(hold, 1101 + editor::TOUCHPAD_GESTURE_HOLD_MILLISECONDS));
	editor::AddWheelEvent(hold, MakeWheelEvent(editor::WheelDevice::MOUSE, 120, 1150));
	CHECK_FALSE(editor::DoesWheelPan(hold, 1150));
}

TEST_CASE("EditorWheelTotalsFollowImGuiConsumedEvents")
{
	ImGuiContext* context = ImGui::CreateContext();
	ImGuiIO& io = ImGui::GetIO();
	io.IniFilename = nullptr;
	io.DisplaySize = ImVec2(800.0f, 600.0f);
	u8* pixels = nullptr;
	int width = 0;
	int height = 0;
	io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
	editor::WheelInput input;

	// A pointer move makes ImGui defer both wheel events to the next frame.
	io.AddMousePosEvent(100.0f, 100.0f);
	io.AddMouseWheelEvent(0.0f, 1.0f);
	io.AddMouseWheelEvent(-0.5f, 0.25f);
	editor::RecordWheelPan(input, context->InputEventsQueue.back().EventId);
	ImGui::NewFrame();
	editor::WheelFrameTotals totals = editor::ReadWheelFrame(input);
	CHECK(totals.m_Zoom == 0.0f);
	CHECK(totals.m_PanY == 0.0f);
	ImGui::EndFrame();

	ImGui::NewFrame();
	totals = editor::ReadWheelFrame(input);
	CHECK(totals.m_Zoom == 1.0f);
	CHECK(totals.m_PanX == -0.5f);
	CHECK(totals.m_PanY == 0.25f);
	CHECK(io.MouseWheel == 1.25f);
	CHECK(input.m_PanEventIds.empty());
	ImGui::EndFrame();

	io.AddMouseWheelEvent(0.5f, -0.25f);
	editor::RecordWheelPan(input, context->InputEventsQueue.back().EventId);
	io.AddMouseWheelEvent(0.0f, -1.0f);
	ImGui::NewFrame();
	totals = editor::ReadWheelFrame(input);
	CHECK(totals.m_Zoom == -1.0f);
	CHECK(totals.m_PanX == 0.5f);
	CHECK(totals.m_PanY == -0.25f);
	ImGui::EndFrame();

	io.AddMouseWheelEvent(0.0f, 1.0f);
	editor::RecordWheelPan(input, context->InputEventsQueue.back().EventId);
	io.ClearEventsQueue();
	ImGui::NewFrame();
	totals = editor::ReadWheelFrame(input);
	CHECK(totals.m_Zoom == 0.0f);
	CHECK(totals.m_PanX == 0.0f);
	CHECK(totals.m_PanY == 0.0f);
	CHECK(input.m_PanEventIds.empty());
	ImGui::EndFrame();
	ImGui::DestroyContext(context);
}

TEST_CASE("EditorQueuedWheelEventsAreRecordedAsPans")
{
	ImGuiContext* context = ImGui::CreateContext();
	ImGuiIO& io = ImGui::GetIO();
	io.IniFilename = nullptr;
	io.DisplaySize = ImVec2(800.0f, 600.0f);
	u8* pixels = nullptr;
	int width = 0;
	int height = 0;
	io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
	editor::WheelInput input;

	const int before = editor::QueuedInputEventCount();
	CHECK(before == 0);

	io.AddMouseWheelEvent(0.0f, 1.0f);
	CHECK(editor::RecordQueuedWheelPan(input, before));
	CHECK(input.m_PanEventIds.size() == 1);
	CHECK(input.m_PanEventIds[0] == context->InputEventsQueue.back().EventId);

	CHECK_FALSE(editor::RecordQueuedWheelPan(input, editor::QueuedInputEventCount()));

	const int beforeKey = editor::QueuedInputEventCount();
	io.AddKeyEvent(ImGuiKey_A, true);
	CHECK_FALSE(editor::RecordQueuedWheelPan(input, beforeKey));
	CHECK(input.m_PanEventIds.size() == 1);

	ImGui::DestroyContext(context);
}
