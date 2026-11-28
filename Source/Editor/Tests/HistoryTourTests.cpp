// Source/Editor/Tests/HistoryTourTests.cpp
// Headless tests of the documents' undo tree and of the guided tour.
// History: on both document backends (engine::graph and plain arrays), an edit after an undo keeps the undone branch, a
// jump across branches restores the exact view, and saving marks the state. Tour: the bundled tour runs on a fresh
// document step by step (each Next one undoable step, Back to the state before, Next again replays instead of growing new
// branches), its undo / branch / jump steps leave the tree it describes, the unsaved-work guard asks before a tour, and an
// edit between steps is detected and can be left as a branch.
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "doctest/doctest.h"

#include "Editor/Document.h"
#include "Editor/DocumentFile.h"
#include "Editor/NodeSettingsInspector.h"
#include "Editor/Tour.h"
#include "Editor/Workspace.h"
#include "Material/NodeCatalog.h"
#include "Reflect/Registry.h"
#include "Undo/UndoHistory.h"

using namespace editor;

namespace
{
	constexpr bool BACKENDS[] = { true, false }; // GraphDocument (engine::graph), MockDocument (plain arrays)
	constexpr u32 BASICS_STEP_COUNT = 13;
	constexpr u32 BASICS_NODE_COUNT = 4;
	constexpr u32 BASICS_LINK_COUNT = 3;
	constexpr u32 SURFACE_NODE = 2; // tour node number of the Principled BSDF
	constexpr u32 STEP_GLOSSY = 8; // Roughness 0.15
	constexpr u32 STEP_UNDO = 9;
	constexpr u32 STEP_BRANCH = 10; // Roughness 0.8
	constexpr u32 STEP_JUMP = 11; // back to step 8's state
	constexpr f32 DEFAULT_ROUGHNESS = 0.5f;
	constexpr f32 GLOSSY_ROUGHNESS = 0.15f;
	constexpr f32 ROUGH_ROUGHNESS = 0.8f;

	const reflect::Registry& Registry()
	{
		static reflect::Registry registry = []
		{
			reflect::Registry created = reflect::MakeRegistry();
			RegisterEditorReflection(created);
			material::RegisterNodeRecords(created);
			std::string errors;
			reflect::FinalizeRegistry(created, &errors);
			return created;
		}();
		return registry;
	}

	TourFile LoadBasicsTour()
	{
		TourFile file;
		std::string error;
		const std::string path = std::string(PRISMLAB_TOUR_FOLDER) + "node_editor_basics" + TOUR_FILE_EXTENSION;
		if (!ReadTourFile(Registry(), path.c_str(), file, &error))
		{
			std::fprintf(stderr, "tour: %s\n", error.c_str());
		}
		return file;
	}

	// Value of the input called `name` of view node `node`.
	f32 InputValue(const IDocument& document, u32 node, const char* name)
	{
		const ui::GraphView view = document.View();
		const ui::NodeRow& row = view.m_Nodes[node];
		for (u32 i = row.m_FirstSocket + row.m_OutputCount;
			 i < row.m_FirstSocket + row.m_OutputCount + row.m_InputCount;
			 ++i)
		{
			if (std::strcmp(view.m_Sockets[i].m_Name, name) == 0)
			{
				return view.m_Sockets[i].m_Value;
			}
		}
		return -1.0f;
	}

	u32 TypeIndex(const IDocument& document, const char* name)
	{
		for (u32 i = 0; i < document.NodeTypes().size(); ++i)
		{
			if (std::strcmp(document.NodeTypes()[i].m_Name, name) == 0)
			{
				return i;
			}
		}
		return ui::INVALID_INDEX;
	}

	// Positions of every node: the part of the view the tests compare after jumps.
	std::vector<ui::Vec2> Positions(const IDocument& document)
	{
		std::vector<ui::Vec2> positions;
		for (const ui::NodeRow& row : document.View().m_Nodes)
		{
			positions.push_back(row.m_Position);
		}
		return positions;
	}

	bool SamePositions(const std::vector<ui::Vec2>& a, const std::vector<ui::Vec2>& b)
	{
		if (a.size() != b.size())
		{
			return false;
		}
		for (std::size_t i = 0; i < a.size(); ++i)
		{
			if (a[i].x != b[i].x || a[i].y != b[i].y)
			{
				return false;
			}
		}
		return true;
	}
} // namespace

TEST_CASE("DocumentsKeepTheUndoneBranchAndJumpAcrossIt")
{
	for (bool useGraph : BACKENDS)
	{
		std::unique_ptr<IDocument> document = MakeSceneWithBackend("empty", useGraph);
		REQUIRE((document != nullptr && document->History() != nullptr));
		const u32 value = TypeIndex(*document, "Value");
		REQUIRE(value != ui::INVALID_INDEX);
		const u32 first = document->AddNode(value, { 0.0f, 0.0f });
		document->AddNode(value, { 300.0f, 0.0f });
		const u32 twoNodes = document->History()->m_Current;
		const u32 node = first;
		document->MoveSelection(std::span<const u32>(&node, 1), {}, { 50.0f, 0.0f });
		const u32 moved = document->History()->m_Current;
		const std::vector<ui::Vec2> movedPositions = Positions(*document);
		REQUIRE(document->Undo());
		CHECK(document->History()->m_Current == twoNodes);
		document
			->MoveSelection(std::span<const u32>(&node, 1), {}, { 0.0f, 80.0f }); // a second branch from "two nodes"
		const u32 branch = document->History()->m_Current;
		const std::vector<ui::Vec2> branchPositions = Positions(*document);
		CHECK(branch != moved);
		CHECK(undo::ChildCount(*document->History(), twoNodes) == 2);
		CHECK(!document->CanRedo());

		REQUIRE(document->JumpToStep(moved));
		CHECK(SamePositions(Positions(*document), movedPositions));
		REQUIRE(document->JumpToStep(branch));
		CHECK(SamePositions(Positions(*document), branchPositions));
		REQUIRE(document->JumpToStep(undo::ROOT_STEP));
		CHECK(document->View().m_Nodes.empty());
		REQUIRE(document->JumpToStep(moved)); // the nodes come back, on the first branch
		CHECK(SamePositions(Positions(*document), movedPositions));
		CHECK(!document->JumpToStep(undo::StepCount(*document->History())));
	}
}

TEST_CASE("TheViewNamesTheDocumentRevision")
{
	for (bool useGraph : BACKENDS)
	{
		std::unique_ptr<IDocument> document = MakeSceneWithBackend("material", useGraph);
		REQUIRE(document != nullptr);
		const u32 node = 0;
		document->MoveSelection(std::span<const u32>(&node, 1), {}, { 10.0f, 0.0f });
		const u32 edited = document->View().m_Revision;
		CHECK(edited == document->Revision());
		REQUIRE(document->Undo());
		REQUIRE(document->Redo()); // the same rows and counts, but an index kept across this may not be trusted
		CHECK(document->View().m_Revision != edited);
		CHECK(document->View().m_Revision == document->Revision());
	}
}

TEST_CASE("SavedStateTracksTheTreeNotTheEditCount")
{
	for (bool useGraph : BACKENDS)
	{
		std::unique_ptr<IDocument> document = MakeSceneWithBackend("material", useGraph);
		REQUIRE(document != nullptr);
		CHECK(!document->IsModified()); // a built scene starts saved
		const u32 node = 0;
		document->MoveSelection(std::span<const u32>(&node, 1), {}, { 10.0f, 0.0f });
		CHECK(document->IsModified());
		document->MarkSaved();
		CHECK(!document->IsModified());
		REQUIRE(document->Undo());
		CHECK(document->IsModified());
		REQUIRE(document->Redo());
		CHECK(!document->IsModified());
	}
}

TEST_CASE("TourFileReadsAndChecksItsSteps")
{
	const TourFile file = LoadBasicsTour();
	REQUIRE(file.m_Steps.size() == BASICS_STEP_COUNT);
	CHECK(file.m_Scene == "empty");
	CHECK(file.m_Steps[1].m_Command == TourCommand::ADD_NODE);
	CHECK
	(
		(file.m_Steps[STEP_JUMP].m_Command == TourCommand::JUMP_TO_STEP &&
		 file.m_Steps[STEP_JUMP].m_TourStep == static_cast<i32>(STEP_GLOSSY))
	);
	// A step that names a node no earlier step added is refused with the step in the message.
	TourFile broken = file;
	broken.m_Steps[3].m_ToNode = 9;
	std::string error;
	CHECK(!ReadTourText(Registry(), WriteTourText(Registry(), broken), broken, &error));
	CHECK(error.find("step 3") != std::string::npos);
	// The writer and the reader agree: the text written from the file reads back into the same steps.
	TourFile again;
	REQUIRE(ReadTourText(Registry(), WriteTourText(Registry(), file), again, &error));
	CHECK((again.m_Steps.size() == file.m_Steps.size() && again.m_Steps[5].m_Input == "Base Color"));
}

TEST_CASE("TourRunsOnAFreshDocumentAndBuildsTheTreeItDescribes")
{
	const TourFile file = LoadBasicsTour();
	REQUIRE(!file.m_Steps.empty());
	for (bool useGraph : BACKENDS)
	{
		TourRun run;
		REQUIRE(StartTour(run, file, false) == TourStatus::READY);
		std::unique_ptr<IDocument> document = MakeSceneWithBackend(run.m_File.m_Scene.c_str(), useGraph);
		REQUIRE(document != nullptr);
		BeginTour(run, *document);
		CHECK((run.m_Status == TourStatus::RUNNING && ShownTourStep(run) == nullptr));
		for (u32 step = 0; step <= STEP_GLOSSY; ++step)
		{
			REQUIRE(TourNext(run, *document));
			CHECK(run.m_ShownStep == step);
		}
		CHECK(document->View().m_Nodes.size() == BASICS_NODE_COUNT);
		CHECK(document->View().m_Links.size() == BASICS_LINK_COUNT);
		const u32 surface = run.m_NodeViewIndex[SURFACE_NODE];
		CHECK(InputValue(*document, surface, "Roughness") == GLOSSY_ROUGHNESS);
		REQUIRE(TourNext(run, *document)); // UNDO
		CHECK(InputValue(*document, surface, "Roughness") == DEFAULT_ROUGHNESS);
		REQUIRE(TourNext(run, *document)); // a new branch
		CHECK(InputValue(*document, surface, "Roughness") == ROUGH_ROUGHNESS);
		const undo::UndoHistory& history = *document->History();
		const u32 beforeGlossy = undo::FindStepById(history, run.m_StateBefore[STEP_GLOSSY]);
		CHECK(undo::ChildCount(history, beforeGlossy) == 2); // two values made from one state
		REQUIRE(TourNext(run, *document)); // jump to the first branch
		CHECK(InputValue(*document, surface, "Roughness") == GLOSSY_ROUGHNESS);
		CHECK(history.m_Current == undo::FindStepById(history, run.m_StateAfter[STEP_GLOSSY]));
		REQUIRE(TourNext(run, *document)); // the last step: text only
		CHECK(run.m_Status == TourStatus::FINISHED);
		CHECK(!TourNext(run, *document));

		// Back walks the same states in reverse; Next then replays them without new steps.
		const u32 stepCount = undo::StepCount(history);
		REQUIRE(TourBack(run, *document)); // before "Your turn": still the jumped-to state
		REQUIRE(TourBack(run, *document)); // before the jump: Roughness 0.8
		CHECK(InputValue(*document, surface, "Roughness") == ROUGH_ROUGHNESS);
		while (TourBack(run, *document))
		{
		}
		CHECK((ShownTourStep(run) == nullptr && document->View().m_Nodes.empty()));
		for (u32 step = 0; step < BASICS_STEP_COUNT; ++step)
		{
			REQUIRE(TourNext(run, *document));
		}
		CHECK(undo::StepCount(history) == stepCount);
		CHECK(InputValue(*document, run.m_NodeViewIndex[SURFACE_NODE], "Roughness") == GLOSSY_ROUGHNESS);
		CHECK(run.m_Error.empty());
		MARK_UNUSED(STEP_UNDO);
		MARK_UNUSED(STEP_BRANCH);
	}
}

TEST_CASE("TourAsksBeforeReplacingUnsavedWork")
{
	const TourFile file = LoadBasicsTour();
	std::unique_ptr<IDocument> document = MakeSceneWithBackend("material", true);
	REQUIRE(document != nullptr);
	TourRun run;
	CHECK(StartTour(run, file, document->IsModified()) == TourStatus::READY); // nothing to lose
	const u32 node = 0;
	document->MoveSelection(std::span<const u32>(&node, 1), {}, { 10.0f, 0.0f });
	REQUIRE(document->IsModified());
	CHECK(StartTour(run, file, document->IsModified()) == TourStatus::NEEDS_SAVE_DECISION);
	CHECK(AnswerSaveDecision(run, false) == TourStatus::IDLE); // cancel: no tour, the document untouched
	CHECK(document->IsModified());
	CHECK(StartTour(run, file, document->IsModified()) == TourStatus::NEEDS_SAVE_DECISION);
	document->MarkSaved(); // what a successful save does
	CHECK(AnswerSaveDecision(run, true) == TourStatus::READY);
	CHECK(!document->IsModified());
}

TEST_CASE("ReplacingTheDocumentStopsABegunTour")
{
	const std::unique_ptr<Workspace> workspace = std::make_unique<Workspace>();
	LoadScene(*workspace, "empty");
	constexpr TourStatus BEGUN[] = { TourStatus::RUNNING, TourStatus::FINISHED, TourStatus::NEEDS_SAVE_DECISION };
	for (const TourStatus status : BEGUN)
	{
		workspace->m_Tour.m_Status = status;
		workspace->m_IsTourWaitingForSave = true;
		LoadScene(*workspace, "showcase");
		CHECK(workspace->m_Tour.m_Status == TourStatus::IDLE);
		CHECK(!workspace->m_IsTourWaitingForSave);
	}
	workspace->m_Tour.m_Status = TourStatus::READY; // not begun: the load is the tour's own fresh document
	LoadScene(*workspace, "empty");
	CHECK(workspace->m_Tour.m_Status == TourStatus::READY);
}

TEST_CASE("ModifiedDocumentAsksBeforeItIsDiscarded")
{
	const std::unique_ptr<Workspace> workspace = std::make_unique<Workspace>();
	REQUIRE(LoadScene(*workspace, "showcase"));
	// Nothing unsaved: every request runs at once.
	CHECK(RequestDiscard(*workspace, DiscardAction::QUIT, ""));
	CHECK(workspace->m_IsQuitRequested);
	workspace->m_IsQuitRequested = false;

	const u32 node = 0;
	workspace->m_Document->MoveSelection(std::span<const u32>(&node, 1), {}, { 10.0f, 0.0f });
	const IDocument* const edited = workspace->m_Document.get();
	const u32 editedRevision = edited->Revision();
	// Unsaved changes: the request waits and nothing else changes, also after Cancel.
	CHECK(!RequestDiscard(*workspace, DiscardAction::QUIT, ""));
	CHECK(!RequestDiscard(*workspace, DiscardAction::OPEN_DOCUMENT, ""));
	CHECK(!RequestDiscard(*workspace, DiscardAction::IMPORT_MATERIALX, ""));
	CHECK(!RequestDiscard(*workspace, DiscardAction::NEW_SCENE, "empty"));
	CHECK(workspace->m_PendingDiscard == DiscardAction::NEW_SCENE);
	AnswerDiscardQuestion(*workspace, DiscardAnswer::CANCEL);
	CHECK(workspace->m_PendingDiscard == DiscardAction::NONE);
	CHECK(!workspace->m_IsQuitRequested);
	CHECK(workspace->m_PendingScene.empty());
	CHECK(workspace->m_FileRequest == FileRequest::NONE);
	CHECK(workspace->m_Document.get() == edited);
	CHECK((edited->Revision() == editedRevision && edited->IsModified()));
	// A showcase scene cannot be saved: Save does nothing and the question stays.
	CHECK(!RequestDiscard(*workspace, DiscardAction::NEW_SCENE, "empty"));
	AnswerDiscardQuestion(*workspace, DiscardAnswer::SAVE);
	CHECK((workspace->m_PendingDiscard == DiscardAction::NEW_SCENE && !workspace->m_IsDiscardWaitingForSave));
	AnswerDiscardQuestion(*workspace, DiscardAnswer::DISCARD);
	CHECK(workspace->m_PendingScene == "empty");
	CHECK(workspace->m_PendingDiscard == DiscardAction::NONE);
	// The allowed request holds for the state it was allowed for, not for a later edit made while a dialog is open.
	CHECK(IsReplacementStillAllowed(*workspace, DiscardAction::OPEN_DOCUMENT));
	workspace->m_Document->MoveSelection(std::span<const u32>(&node, 1), {}, { 0.0f, 10.0f });
	CHECK(!IsReplacementStillAllowed(*workspace, DiscardAction::OPEN_DOCUMENT));
	CHECK(workspace->m_PendingDiscard == DiscardAction::OPEN_DOCUMENT);
	// A saved document needs no answer any more.
	workspace->m_IsDiscardWaitingForSave = true;
	FinishDiscardAfterSave(*workspace);
	CHECK(workspace->m_PendingDiscard == DiscardAction::OPEN_DOCUMENT); // still unsaved
	workspace->m_Document->MarkSaved();
	FinishDiscardAfterSave(*workspace);
	CHECK(workspace->m_PendingDiscard == DiscardAction::NONE);
	CHECK(workspace->m_FileRequest == FileRequest::OPEN_DOCUMENT);
}

TEST_CASE("QuitAsksAboutUnsavedOutlinerEdits")
{
	constexpr const char* SCENE_PATH = "quit_tests_scene.json";
	const std::unique_ptr<Workspace> workspace = std::make_unique<Workspace>();
	REQUIRE(LoadScene(*workspace, "showcase"));
	OutlinerPanel& outliner = workspace->m_OutlinerPanel;
	outliner.m_Registry = &Registry();
	std::snprintf(outliner.m_ScenePath, sizeof(outliner.m_ScenePath), "%s", SCENE_PATH);
	OutlinerAddNode(outliner, {}, "unsaved");
	REQUIRE(!workspace->m_Document->IsModified());
	// A new document leaves the Outliner scene alone: nothing to ask.
	CHECK(RequestDiscard(*workspace, DiscardAction::NEW_SCENE, "empty"));
	// A quit loses it: the question comes, and Cancel keeps everything.
	CHECK(!RequestDiscard(*workspace, DiscardAction::QUIT, ""));
	CHECK(!workspace->m_IsQuitRequested);
	AnswerDiscardQuestion(*workspace, DiscardAnswer::CANCEL);
	CHECK(outliner.m_HasUnsavedEdits);
	// Save writes the scene without a file dialog, and then the quit runs.
	CHECK(!RequestDiscard(*workspace, DiscardAction::QUIT, ""));
	AnswerDiscardQuestion(*workspace, DiscardAnswer::SAVE);
	CHECK(!outliner.m_HasUnsavedEdits);
	CHECK(workspace->m_FileRequest == FileRequest::NONE);
	FinishDiscardAfterSave(*workspace);
	CHECK(workspace->m_IsQuitRequested);
	workspace->m_IsQuitRequested = false;
	// With an unsaved document that cannot be saved too, Save writes the scene and the question stays.
	OutlinerAddNode(outliner, {}, "again");
	const u32 node = 0;
	workspace->m_Document->MoveSelection(std::span<const u32>(&node, 1), {}, { 10.0f, 0.0f });
	CHECK(!RequestDiscard(*workspace, DiscardAction::QUIT, ""));
	AnswerDiscardQuestion(*workspace, DiscardAnswer::SAVE);
	FinishDiscardAfterSave(*workspace);
	CHECK(!outliner.m_HasUnsavedEdits);
	CHECK(workspace->m_PendingDiscard == DiscardAction::QUIT);
	CHECK(!workspace->m_IsQuitRequested);
	std::remove(SCENE_PATH);
}

TEST_CASE("ALateSaveDialogAnswerDoesNotWriteAnotherDocument")
{
	const std::unique_ptr<Workspace> workspace = std::make_unique<Workspace>();
	REQUIRE(LoadScene(*workspace, "empty"));
	const u32 serial = workspace->m_DocumentSerial;
	CHECK(IsSaveStillAllowed(*workspace, serial));
	// A request made while a dialog is open waits for it.
	workspace->m_FileRequest = FileRequest::OPEN_DOCUMENT;
	CHECK(TakeFileRequest(*workspace, true) == FileRequest::NONE);
	CHECK(workspace->m_FileRequest == FileRequest::OPEN_DOCUMENT);
	CHECK(TakeFileRequest(*workspace, false) == FileRequest::OPEN_DOCUMENT);
	CHECK(workspace->m_FileRequest == FileRequest::NONE);
	// Another document: a waiting save is dropped, and the open dialog's answer writes nothing.
	workspace->m_FileRequest = FileRequest::SAVE_DOCUMENT;
	REQUIRE(LoadScene(*workspace, "showcase"));
	CHECK(workspace->m_FileRequest == FileRequest::NONE);
	CHECK(!IsSaveStillAllowed(*workspace, serial));
}

TEST_CASE("AnAllowedReplacementDoesNotCoverAnotherDocument")
{
	const std::unique_ptr<Workspace> workspace = std::make_unique<Workspace>();
	REQUIRE(LoadScene(*workspace, "showcase"));
	const u32 node = 0;
	workspace->m_Document->MoveSelection(std::span<const u32>(&node, 1), {}, { 10.0f, 0.0f });
	CHECK(!RequestDiscard(*workspace, DiscardAction::OPEN_DOCUMENT, ""));
	AnswerDiscardQuestion(*workspace, DiscardAnswer::DISCARD);
	CHECK(IsReplacementStillAllowed(*workspace, DiscardAction::OPEN_DOCUMENT));
	// While the dialog is open another document arrives, and the same edit brings it to the allowed revision.
	REQUIRE(LoadScene(*workspace, "showcase"));
	workspace->m_Document->MoveSelection(std::span<const u32>(&node, 1), {}, { 10.0f, 0.0f });
	REQUIRE(workspace->m_Document->IsModified());
	REQUIRE(workspace->m_Document->Revision() == workspace->m_DiscardAllowedRevision);
	CHECK(!IsReplacementStillAllowed(*workspace, DiscardAction::OPEN_DOCUMENT));
	CHECK(workspace->m_PendingDiscard == DiscardAction::OPEN_DOCUMENT);
}

TEST_CASE("ScriptedRunsNeverAskBeforeDiscarding")
{
	const std::unique_ptr<Workspace> workspace = std::make_unique<Workspace>();
	workspace->m_Options.m_IsScripted = true;
	REQUIRE(LoadScene(*workspace, "showcase"));
	const u32 node = 0;
	workspace->m_Document->MoveSelection(std::span<const u32>(&node, 1), {}, { 10.0f, 0.0f });
	REQUIRE(workspace->m_Document->IsModified());
	CHECK(RequestDiscard(*workspace, DiscardAction::QUIT, ""));
	CHECK(workspace->m_IsQuitRequested);
	CHECK(workspace->m_PendingDiscard == DiscardAction::NONE);
}

TEST_CASE("TheContextMenuGoesStaleWhenTheDocumentChanges")
{
	const std::unique_ptr<Workspace> workspace = std::make_unique<Workspace>();
	REQUIRE(LoadScene(*workspace, "showcase"));
	const u32 node = 0;
	workspace->m_Document->MoveSelection(std::span<const u32>(&node, 1), {}, { 10.0f, 0.0f });
	workspace->m_ContextMenuRevision = workspace->m_Document->Revision(); // what opening the menu stores
	CHECK(IsContextMenuCurrent(*workspace));
	REQUIRE(workspace->m_Document->Undo());
	CHECK(!IsContextMenuCurrent(*workspace));
}

TEST_CASE("LoadingAnUnknownSceneKeepsTheDocument")
{
	const std::unique_ptr<Workspace> workspace = std::make_unique<Workspace>();
	REQUIRE(LoadScene(*workspace, "empty"));
	const IDocument* const before = workspace->m_Document.get();
	CHECK(!LoadScene(*workspace, "no-such-scene"));
	CHECK(workspace->m_Document.get() == before);
}

TEST_CASE("EditsBetweenTourStepsStayAsABranch")
{
	const TourFile file = LoadBasicsTour();
	TourRun run;
	StartTour(run, file, false);
	std::unique_ptr<IDocument> document = MakeSceneWithBackend(run.m_File.m_Scene.c_str(), true);
	REQUIRE(document != nullptr);
	BeginTour(run, *document);
	REQUIRE(TourNext(run, *document));
	REQUIRE(TourNext(run, *document)); // one node added
	CHECK(!IsTourOffPath(run, *document));
	const u32 node = run.m_NodeViewIndex[0];
	document->MoveSelection(std::span<const u32>(&node, 1), {}, { 0.0f, 120.0f }); // the user plays with the graph
	const u32 userState = document->History()->m_Current;
	CHECK(IsTourOffPath(run, *document));
	REQUIRE(ReturnToTour(run, *document));
	CHECK(!IsTourOffPath(run, *document));
	CHECK((document->History()->m_Current != userState && userState < undo::StepCount(*document->History()))); // kept
	REQUIRE(TourNext(run, *document));
	CHECK(document->View().m_Nodes.size() == 2);
}
