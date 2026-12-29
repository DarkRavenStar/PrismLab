// Source/Editor/SelfTestParts.h
// What the .cpp files of the self test share and nothing outside them needs.
//
//   - Contents: the context of a case, the case row, the helpers that script input, and the case functions the table names.
//   - The public interface is SelfTest.h.
//
// Who calls it:
//   - SelfTest.cpp, SelfTestInput.cpp, SelfTestCanvas.cpp.
//   - SelfTestSelection.cpp, SelfTestInspector.cpp, SelfTestOutliner.cpp, SelfTestCommands.cpp.

#pragma once

#include <cstddef>
#include <initializer_list>

#include "imgui.h"

#include "Core/BasicTypes.h"
#include "Editor/SelfTest.h"
#include "UI/Canvas.h"

namespace editor::self_test
{
	// Frame counts that the cases and the case table share.
	constexpr i32 DRAG_STEPS = 6;
	constexpr i32 DRAG_FRAMES = DRAG_STEPS + 4;

	constexpr i32 DOUBLE_CLICK_FRAME = 2;
	constexpr i32 TYPING_FRAME = DOUBLE_CLICK_FRAME + 8;
	constexpr i32 TYPED_CASE_FRAMES = TYPING_FRAME + 8;

	// frames of one command case: the palette needs 9, a new scene or a tour one more frame to load
	constexpr i32 COMMAND_CASE_FRAMES = 16;

	// What a case gets, and one row of the case table.
	struct SceneNodeIndices
	{
		u32 m_Value = ui::INVALID_INDEX;
		u32 m_Principled = ui::INVALID_INDEX;
		u32 m_Mix = ui::INVALID_INDEX;
		u32 m_Output = ui::INVALID_INDEX;
		u32 m_ColorRamp = ui::INVALID_INDEX;
		u32 m_Image = ui::INVALID_INDEX;
		u32 m_NormalMap = ui::INVALID_INDEX;
		u32 m_Reroute = ui::INVALID_INDEX;
		u32 m_TextureCoordinate = ui::INVALID_INDEX;
		u32 m_Mapping = ui::INVALID_INDEX;
	};

	struct TestContext
	{
		editor::Workspace& m_Workspace;
		ImGuiIO& m_Io;
		editor::SelfTestCaseMemory& m_Case; // the memories live in the SelfTest that runs the cases
		editor::SelfTestOutlinerNodes& m_Outliner;
		editor::SelfTestHistoryRouting& m_HistoryRouting;
		const editor::WidgetProbe& m_Probe;
		SceneNodeIndices m_Nodes;
	};

	struct SelfTestCase
	{
		const char* m_Name;
		i32 m_FrameCount;
		void (*m_Pre)(TestContext&, i32);

		bool (*m_Post)(TestContext&);
	};

	// Which variant of a templated case a row of the table runs.
	enum class ViewToggle
	{
		MINIMAP,
		OVERLAYS,
		TOOLTIPS,
	};

	enum class ContextCommand
	{
		BYPASS,
		FRAME,
		PREVIEW,
		CUT,
		COPY,
		PASTE,
		DUPLICATE,
		DELETE_NODE,
		DELETE_AND_RECONNECT,
	};

	enum class InspectorInputCase
	{
		FLOAT,
		INTEGER,
		BOOLEAN,
		VECTOR_X,
		VECTOR_Y,
		VECTOR_Z,
	};

	enum class OutlinerToolbarCase
	{
		UNDO,
		REDO,
		ADD,
		DELETE_NODE,
	};

	// Every palette case enters the complete command name and verifies its document or workspace effect.
	enum class PaletteCase
	{
		UNDO,
		REDO,
		SELECT_ALL,
		DELETE_NODE,
		DUPLICATE,
		BYPASS,
		FRAME,
		MINIMAP,
		ADD_NODE,
		EARLIER,
		LATER,
		DELETE_RECONNECT,
		CUT,
		COPY,
		PASTE,
		SHORTCUTS,
	};

	enum class GraphKeyCase
	{
		CLEAR_SELECTION,
		DELETE_NODE,
		DUPLICATE,
	};

	enum class CommandCase
	{
		FIT_ALL,
		FIT_SELECTION,
		SHOW_HISTORY,
		RESET_LAYOUT,
		START_TOUR,
		SCENE_STRESS,
		SCENE_SHOWCASE,
		SCENE_EMPTY,
		SCENE_MATERIAL,
	};

	// SelfTestInput.cpp
	ui::GraphView CurrentGraphView(const TestContext& context);

	ui::Vec2 ToScreen(const TestContext& context, ui::Vec2 world);

	ui::Vec2 NodeHeaderPoint(const TestContext& context, u32 node);

	ui::Vec2 SocketPoint(const TestContext& context, u32 socket);

	ui::Vec2 MousePoint(const TestContext& context);

	ui::Vec2 CanvasCenter(const TestContext& context);

	void MoveMouse(TestContext& context, ui::Vec2 point);

	void Drag(TestContext& context, i32 caseFrame, int button, ui::Vec2 from, ui::Vec2 to);

	ui::Vec2 FindEmptyPoint(const TestContext& context);

	size_t NodeCount(const TestContext& context);

	size_t LinkCount(const TestContext& context);

	bool IsNear(f32 a, f32 b, f32 tolerance);

	void FitViewOnFirstFrame(TestContext& context, i32 caseFrame);

	void ZoomViewOnFirstFrame(TestContext& context, i32 caseFrame);

	void SelectNodes(TestContext& context, std::initializer_list<u32> nodes);

	void Click(TestContext& context, i32 caseFrame, int button, ui::Vec2 point);

	void TapKey(TestContext& context, i32 caseFrame, ImGuiKey key);

	u32 InputSocket(const TestContext& context, u32 node, u32 inputOffset);

	f32 SocketValue(const TestContext& context, u32 socket);

	ui::Vec2 ValueFieldPoint(const TestContext& context, u32 node, u32 inputOffset, f32 widthFraction);

	bool IsAnyPopupOpen();

	bool IsSelectionExactly(const TestContext& context, std::initializer_list<u32> nodes);

	// ---- cases ---------------------------------------------------------------------------------------------------------

	// SelfTestCanvas.cpp
	void PreModelFolder(TestContext& context, i32 caseFrame);

	bool PostModelFolder(TestContext& context);

	void PreViewGridMenu(TestContext& context, i32 caseFrame);

	bool PostViewGridMenu(TestContext& context);

	void PreTourWindowPlacement(TestContext& context, i32 caseFrame);

	bool PostTourWindowPlacement(TestContext& context);

	template <ViewToggle TOGGLE>
	void PreViewToggle(TestContext& context, i32 caseFrame);

	template <ViewToggle TOGGLE>
	bool PostViewToggle(TestContext& context);

	void PreWheel(TestContext& context, i32 caseFrame);

	bool PostWheel(TestContext& context);

	void PrePan(TestContext& context, i32 caseFrame);

	bool PostPan(TestContext& context);

	void PreMoveNode(TestContext& context, i32 caseFrame);

	bool PostMoveNode(TestContext& context);

	void PreConnect(TestContext& context, i32 caseFrame);

	bool PostConnect(TestContext& context);

	void PreRejectIncompatible(TestContext& context, i32 caseFrame);

	bool PostRejectIncompatible(TestContext& context);

	void PreDropOnEmpty(TestContext& context, i32 caseFrame);

	bool PostDropOnEmpty(TestContext& context);

	void PreDropNewLinkOnEmpty(TestContext& context, i32 caseFrame);

	bool PostDropNewLinkOnEmpty(TestContext& context);

	void PreEscape(TestContext& context, i32 caseFrame);

	bool PostEscape(TestContext& context);

	void PreBoxSelect(TestContext& context, i32 caseFrame);

	bool PostBoxSelect(TestContext& context);

	void PreDelete(TestContext& context, i32 caseFrame);

	bool PostDelete(TestContext& context);

	void PreUndoKey(TestContext& context, i32 caseFrame);

	bool PostUndoKey(TestContext& context);

	void PreShiftA(TestContext& context, i32 caseFrame);

	bool PostShiftA(TestContext& context);

	void PreViewportHover(TestContext& context, i32 caseFrame);

	bool PostViewportHover(TestContext& context);

	void PreRightPan(TestContext& context, i32 caseFrame);

	bool PostRightPan(TestContext& context);

	void PreRightClick(TestContext& context, i32 caseFrame);

	bool PostRightClick(TestContext& context);

	void PreContextEscape(TestContext& context, i32 caseFrame);

	bool PostNoPopup(TestContext& context);

	void PreContextAdd(TestContext& context, i32 caseFrame);

	bool PostContextAdd(TestContext& context);

	template <ContextCommand COMMAND>
	void PreContextCommand(TestContext& context, i32 caseFrame);

	bool ClipboardHoldsOneNode(TestContext& context);

	bool IsDeleteReconnectDone(TestContext& context, bool hasEffect);

	template <ContextCommand COMMAND>
	bool PostContextCommand(TestContext& context);

	// SelfTestSelection.cpp
	void PreBoxReplace(TestContext& context, i32 caseFrame);

	bool PostBoxReplace(TestContext& context);

	void PreBoxInFrame(TestContext& context, i32 caseFrame);

	bool PostBoxInFrame(TestContext& context);

	void PreShiftBox(TestContext& context, i32 caseFrame);

	bool PostShiftBox(TestContext& context);

	void PreCtrlBox(TestContext& context, i32 caseFrame);

	bool PostCtrlBox(TestContext& context);

	void PreAltBox(TestContext& context, i32 caseFrame);

	bool PostAltBox(TestContext& context);

	void PreEmptyClick(TestContext& context, i32 caseFrame);

	bool PostEmptyClick(TestContext& context);

	void PreShiftClick(TestContext& context, i32 caseFrame);

	bool PostShiftClick(TestContext& context);

	void PreCtrlClick(TestContext& context, i32 caseFrame);

	bool PostCtrlClick(TestContext& context);

	bool IsOneMoveOfTwoNodes(TestContext& context);

	void PreMoveSelection(TestContext& context, i32 caseFrame);

	void PreCtrlMoveSelected(TestContext& context, i32 caseFrame);

	void PreCtrlMoveUnselected(TestContext& context, i32 caseFrame);

	void PreShiftMoveUnselected(TestContext& context, i32 caseFrame);

	void PrePlainMoveUnselected(TestContext& context, i32 caseFrame);

	bool PostPlainMoveUnselected(TestContext& context);

	void PreClickOneOfSelected(TestContext& context, i32 caseFrame);

	bool PostClickOneOfSelected(TestContext& context);

	void PreMakeActive(TestContext& context, i32 caseFrame);

	bool PostMakeActive(TestContext& context);

	void PreSelectAllKeys(TestContext& context, i32 caseFrame);

	bool PostSelectAllKeys(TestContext& context);

	void PreBoxUnderMenu(TestContext& context, i32 caseFrame);

	bool PostBoxUnderMenu(TestContext& context);

	void PreBoxWhileTyping(TestContext& context, i32 caseFrame);

	bool PostBoxWhileTyping(TestContext& context);

	void PreUndoValueSelection(TestContext& context, i32 caseFrame);

	bool PostUndoValueSelection(TestContext& context);

	void PreUndoAddedNodeSelection(TestContext& context, i32 caseFrame);

	bool PostUndoAddedNodeSelection(TestContext& context);

	// SelfTestInspector.cpp
	void PreFieldDrag(TestContext& context, i32 caseFrame);

	bool PostFieldDrag(TestContext& context);

	void PreFineFieldDrag(TestContext& context, i32 caseFrame);

	bool PostFineFieldDrag(TestContext& context);

	void PreTypedValue(TestContext& context, i32 caseFrame);

	bool PostTypedValue(TestContext& context);

	void PreBoolClick(TestContext& context, i32 caseFrame);

	bool PostBoolClick(TestContext& context);

	void PreTypedEscape(TestContext& context, i32 caseFrame);

	bool PostTypedEscape(TestContext& context);

	void PreColorPick(TestContext& context, i32 caseFrame);

	bool PostColorPick(TestContext& context);

	template <InspectorInputCase CASE>
	void PreInspectorInput(TestContext& context, i32 caseFrame);

	template <InspectorInputCase CASE>
	bool PostInspectorInput(TestContext& context);

	const editor::ResetButtonRect* FindResetButton(const TestContext& context, u32 socket);

	void ChangeMixFactor(TestContext& context);

	void PreInspectorReset(TestContext& context, i32 caseFrame);

	bool PostInspectorReset(TestContext& context);

	void PreResetAll(TestContext& context, i32 caseFrame);

	bool PostResetAll(TestContext& context);

	void PreMenuReset(TestContext& context, i32 caseFrame);

	bool PostMenuReset(TestContext& context);

	void PreMenuResetAll(TestContext& context, i32 caseFrame);

	bool PostMenuResetAll(TestContext& context);

	// SelfTestOutliner.cpp
	void PreOutlinerSetup(TestContext& context, i32 caseFrame);

	bool PostOutlinerSetup(TestContext& context);

	template <OutlinerToolbarCase CASE>
	void PreOutlinerToolbar(TestContext& context, i32 caseFrame);

	template <OutlinerToolbarCase CASE>
	bool PostOutlinerToolbar(TestContext& context);

	void PreOutlinerVisibility(TestContext& context, i32 caseFrame);

	bool PostOutlinerVisibility(TestContext& context);

	void PreOutlinerClick(TestContext& context, i32 caseFrame);

	bool PostOutlinerClick(TestContext& context);

	void PreOutlinerCtrlClick(TestContext& context, i32 caseFrame);

	bool PostOutlinerCtrlClick(TestContext& context);

	void PreOutlinerRename(TestContext& context, i32 caseFrame);

	bool PostOutlinerRename(TestContext& context);

	void PreOutlinerDrag(TestContext& context, i32 caseFrame);

	bool PostOutlinerDrag(TestContext& context);

	void PreOutlinerUndo(TestContext& context, i32 caseFrame);

	bool PostOutlinerUndo(TestContext& context);

	void PreOutlinerUndoKey(TestContext& context, i32 caseFrame);

	bool PostOutlinerUndoKey(TestContext& context);

	template <bool USE_SHIFT_Z>
	void PreOutlinerRedoKey(TestContext& context, i32 caseFrame);

	bool PostOutlinerRedoKey(TestContext& context);

	void PreOutlinerPropagate(TestContext& context, i32 caseFrame);

	bool PostOutlinerPropagate(TestContext& context);

	void PreOutlinerJSON(TestContext& context, i32 caseFrame);

	bool PostOutlinerJSON(TestContext& context);

	// SelfTestCommands.cpp
	void PreSearchAddNode(TestContext& context, i32 caseFrame);

	bool PostSearchAddNode(TestContext& context);

	void PrePaletteToggleGrid(TestContext& context, i32 caseFrame);

	bool PostPaletteToggleGrid(TestContext& context);

	template <PaletteCase CASE>
	void PrePaletteCommand(TestContext& context, i32 caseFrame);

	template <PaletteCase CASE>
	bool PostPaletteCommand(TestContext& context);

	template <PaletteCase CASE>
	void PreMainMenuCommand(TestContext& context, i32 caseFrame);

	template <PaletteCase CASE>
	bool PostMainMenuCommand(TestContext& context);

	template <GraphKeyCase CASE>
	void PreGraphKey(TestContext& context, i32 caseFrame);

	template <GraphKeyCase CASE>
	bool PostGraphKey(TestContext& context);

	template <CommandCase CASE>
	void PreCommand(TestContext& context, i32 caseFrame);

	template <CommandCase CASE>
	bool PostCommand(TestContext& context);

	void PreFramesPerSecondChoice(TestContext&, i32);

	bool PostFramesPerSecondChoice(TestContext& context);
} // namespace editor::self_test
