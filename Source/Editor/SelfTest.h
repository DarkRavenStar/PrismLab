// Source/Editor/SelfTest.h
// Scripted interaction test for the editor (`prismlab_editor --selftest`): drives the canvas through ImGui's own input
// queue (no operating-system input, no window focus needed), so pan, zoom at the cursor, node moves, link drags, box select,
// delete and undo are exercised headless. Each step checks the document or canvas state afterwards.

#pragma once

#include <string>

#include "Editor/Workspace.h"

namespace editor
{
	// What a canvas test remembers between its input frames and its check.
	struct SelfTestCaseMemory
	{
		// drag endpoints, fixed when the drag starts (a dragged node moves its own header)
		ui::Vec2 m_From;
		ui::Vec2 m_To;
		ui::Vec2 m_WorldPoint;
		ui::Vec2 m_Pan;
		ui::Vec2 m_NodePosition;
		// ui::PixelsPerWorldUnit when the case started: screen pixels per world unit, the UI scale included
		f32 m_PixelsPerWorldUnit = 1.0f;
		size_t m_LinkCount = 0;
		size_t m_NodeCount = 0;
		u32 m_SelectedCount = 0;
		bool m_HasLinkDragStarted = false;
		// The value edit and reset cases: the node and input under test and what they held before.
		u32 m_Node = 0;
		u32 m_Socket = 0;
		f32 m_Value = 0.0f;
		f32 m_OtherValue = 0.0f;
		ui::ColorRGBA m_Color;
		bool m_HasSeenPopup = false;
		// The selection cases: whether the start (or the step in between) was as intended, and a second node's position.
		bool m_IsStartRight = false;
		ui::Vec2 m_OtherPosition;
		// The system clipboard before a copy, cut or paste case overwrote it; the case's check puts it back.
		std::string m_SavedClipboard;
	};

	// The scene the outliner tests share: Rig(Arm(Hand), Leg) and Prop. The handles are kept so the checks name nodes, not rows.
	struct SelfTestOutlinerNodes
	{
		scene::NodeHandle m_Rig;
		scene::NodeHandle m_Arm;
		scene::NodeHandle m_Hand;
		scene::NodeHandle m_Leg;
		scene::NodeHandle m_Prop;
		ui::Vec2 m_DragFrom;
		ui::Vec2 m_DragTo;
	};

	// Both histories as they were just before the Ctrl+Z that must undo the scene only.
	struct SelfTestHistoryRouting
	{
		std::string m_UndoLabel;
		bool m_CanRedo = false;
		u32 m_Revision = 0; // of the graph document: any undo or redo of it moves this
		u32 m_SceneUndoCount = 0;
	};

	struct SelfTest
	{
		u32 m_CaseIndex = 0;
		i32 m_FrameInTest = 0; // frames since the current test started
		i32 m_WarmupFrames = 0; // frames of start-up before the first test
		u32 m_PassedCount = 0;
		u32 m_FailedCount = 0;
		bool m_IsDone = false;
		SelfTestCaseMemory m_Case;
		SelfTestOutlinerNodes m_Outliner;
		SelfTestHistoryRouting m_HistoryRouting;
		WidgetProbe m_Probe; // the workspace fills it while the test runs
	};

	struct SelfTestFrameInfo
	{
		const char* m_Name = nullptr;
		i32 m_Frame = 0;
		i32 m_FrameCount = 0;
	};

	// The case about to run, or an empty name during warmup or after the test.
	SelfTestFrameInfo GetSelfTestFrameInfo(const SelfTest& test);

	// Queues this frame's input; call before ImGui::NewFrame.
	void SelfTestBeforeFrame(SelfTest& test, Workspace& workspace);

	// Checks the state after DrawWorkspace; advances to the next test when the current one is finished.
	void SelfTestAfterFrame(SelfTest& test, Workspace& workspace);

	// Whether DemoBeforeFrame knows the name. The demos, like the self test, address the nodes of the material scene by
	// index: run them on no other scene.
	bool IsDemoName(const char* demoName);

	// Holds one interaction for a screenshot (`--demo link|box|hover|menu`): input for frame `frame`, called before ImGui::NewFrame.
	// The mouse button stays down, so the picture shows the interaction in progress.
	void DemoBeforeFrame(const char* demoName, i32 frame, Workspace& workspace);
} // namespace editor
