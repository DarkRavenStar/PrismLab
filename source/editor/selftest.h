// source/editor/selftest.h
// Scripted interaction test for the editor (`prismlab_editor --selftest`): drives the canvas through ImGui's own input
// queue (no operating-system input, no window focus needed), so pan, zoom at the cursor, node moves, link drags, box select,
// delete and undo are exercised headless. Each step checks the document or canvas state afterwards.
#pragma once

#include <editor/workspace.h>

namespace editor
{
struct SelfTest
{
    u32 m_TestIndex = 0;
    i32 m_Frame = 0;  // frames since the current test started
    i32 m_Warmup = 0;  // frames of start-up before the first test
    u32 m_Passed = 0;
    u32 m_Failed = 0;
    bool m_Done = false;
};

// Queues this frame's input; call before ImGui::NewFrame.
void SelfTestBeforeFrame(SelfTest& test, Workspace& workspace);
// Checks the state after DrawWorkspace; advances to the next test when the current one is finished.
void SelfTestAfterFrame(SelfTest& test, Workspace& workspace);

// Holds one interaction for a screenshot (`--demo link|box|hover|menu`): input for frame `frame`, called before ImGui::NewFrame.
// The mouse button stays down, so the picture shows the interaction in progress.
void DemoBeforeFrame(const char* demo, i32 frame, Workspace& workspace);
}  // namespace editor
