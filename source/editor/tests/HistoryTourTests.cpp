// source/editor/tests/HistoryTourTests.cpp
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

#include <editor/Document.h>
#include <editor/DocumentFile.h>
#include <editor/NodeSettingsInspector.h>
#include <editor/Tour.h>
#include <material/NodeCatalog.h>
#include <reflect/Registry.h>
#include <test/TestFramework.h>
#include <undo/UndoHistory.h>

using namespace editor;

namespace
{
constexpr bool BACKENDS[] = { true, false };  // GraphDocument (engine::graph), MockDocument (plain arrays)
constexpr u32 BASICS_STEP_COUNT = 13;
constexpr u32 BASICS_NODE_COUNT = 4;
constexpr u32 BASICS_LINK_COUNT = 3;
constexpr u32 SURFACE_NODE = 2;  // tour node number of the Principled BSDF
constexpr u32 STEP_GLOSSY = 8;  // Roughness 0.15
constexpr u32 STEP_UNDO = 9;
constexpr u32 STEP_BRANCH = 10;  // Roughness 0.8
constexpr u32 STEP_JUMP = 11;  // back to step 8's state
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
    for (u32 i = row.m_FirstSocket + row.m_OutputCount; i < row.m_FirstSocket + row.m_OutputCount + row.m_InputCount; ++i)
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
}  // namespace

TEST_CASE(DocumentsKeepTheUndoneBranchAndJumpAcrossIt)
{
    for (bool useGraph : BACKENDS)
    {
        std::unique_ptr<IDocument> document = MakeSceneWithBackend("empty", useGraph);
        TEST_REQUIRE(document != nullptr && document->History() != nullptr);
        const u32 value = TypeIndex(*document, "Value");
        TEST_REQUIRE(value != ui::INVALID_INDEX);
        const u32 first = document->AddNode(value, { 0.0f, 0.0f });
        document->AddNode(value, { 300.0f, 0.0f });
        const u32 twoNodes = document->History()->m_Current;
        const u32 node = first;
        document->MoveSelection(std::span<const u32>(&node, 1), {}, { 50.0f, 0.0f });
        const u32 moved = document->History()->m_Current;
        const std::vector<ui::Vec2> movedPositions = Positions(*document);
        TEST_REQUIRE(document->Undo());
        TEST_CHECK(document->History()->m_Current == twoNodes);
        document->MoveSelection(std::span<const u32>(&node, 1), {}, { 0.0f, 80.0f });  // a second branch from "two nodes"
        const u32 branch = document->History()->m_Current;
        const std::vector<ui::Vec2> branchPositions = Positions(*document);
        TEST_CHECK(branch != moved);
        TEST_CHECK(undo::ChildCount(*document->History(), twoNodes) == 2);
        TEST_CHECK(!document->CanRedo());

        TEST_REQUIRE(document->JumpToStep(moved));
        TEST_CHECK(SamePositions(Positions(*document), movedPositions));
        TEST_REQUIRE(document->JumpToStep(branch));
        TEST_CHECK(SamePositions(Positions(*document), branchPositions));
        TEST_REQUIRE(document->JumpToStep(undo::ROOT_STEP));
        TEST_CHECK(document->View().m_Nodes.empty());
        TEST_REQUIRE(document->JumpToStep(moved));  // the nodes come back, on the first branch
        TEST_CHECK(SamePositions(Positions(*document), movedPositions));
        TEST_CHECK(!document->JumpToStep(undo::StepCount(*document->History())));
    }
}

TEST_CASE(SavedStateTracksTheTreeNotTheEditCount)
{
    for (bool useGraph : BACKENDS)
    {
        std::unique_ptr<IDocument> document = MakeSceneWithBackend("material", useGraph);
        TEST_REQUIRE(document != nullptr);
        TEST_CHECK(!document->IsModified());  // a built scene starts saved
        const u32 node = 0;
        document->MoveSelection(std::span<const u32>(&node, 1), {}, { 10.0f, 0.0f });
        TEST_CHECK(document->IsModified());
        document->MarkSaved();
        TEST_CHECK(!document->IsModified());
        TEST_REQUIRE(document->Undo());
        TEST_CHECK(document->IsModified());
        TEST_REQUIRE(document->Redo());
        TEST_CHECK(!document->IsModified());
    }
}

TEST_CASE(TourFileReadsAndChecksItsSteps)
{
    const TourFile file = LoadBasicsTour();
    TEST_REQUIRE(file.m_Steps.size() == BASICS_STEP_COUNT);
    TEST_CHECK(file.m_Scene == "empty");
    TEST_CHECK(file.m_Steps[1].m_Command == TourCommand::ADD_NODE);
    TEST_CHECK(file.m_Steps[STEP_JUMP].m_Command == TourCommand::JUMP_TO_STEP && file.m_Steps[STEP_JUMP].m_TourStep == static_cast<i32>(STEP_GLOSSY));
    // A step that names a node no earlier step added is refused with the step in the message.
    TourFile broken = file;
    broken.m_Steps[3].m_ToNode = 9;
    std::string error;
    TEST_CHECK(!ReadTourText(Registry(), WriteTourText(Registry(), broken), broken, &error));
    TEST_CHECK(error.find("step 3") != std::string::npos);
    // The writer and the reader agree: the text written from the file reads back into the same steps.
    TourFile again;
    TEST_REQUIRE(ReadTourText(Registry(), WriteTourText(Registry(), file), again, &error));
    TEST_CHECK(again.m_Steps.size() == file.m_Steps.size() && again.m_Steps[5].m_Input == "Base Color");
}

TEST_CASE(TourRunsOnAFreshDocumentAndBuildsTheTreeItDescribes)
{
    const TourFile file = LoadBasicsTour();
    TEST_REQUIRE(!file.m_Steps.empty());
    for (bool useGraph : BACKENDS)
    {
        TourRun run;
        TEST_REQUIRE(StartTour(run, file, false) == TourStatus::READY);
        std::unique_ptr<IDocument> document = MakeSceneWithBackend(run.m_File.m_Scene.c_str(), useGraph);
        TEST_REQUIRE(document != nullptr);
        BeginTour(run, *document);
        TEST_CHECK(run.m_Status == TourStatus::RUNNING && ShownTourStep(run) == nullptr);
        for (u32 step = 0; step <= STEP_GLOSSY; ++step)
        {
            TEST_REQUIRE(TourNext(run, *document));
            TEST_CHECK(run.m_ShownStep == step);
        }
        TEST_CHECK(document->View().m_Nodes.size() == BASICS_NODE_COUNT);
        TEST_CHECK(document->View().m_Links.size() == BASICS_LINK_COUNT);
        const u32 surface = run.m_NodeViewIndex[SURFACE_NODE];
        TEST_CHECK(InputValue(*document, surface, "Roughness") == GLOSSY_ROUGHNESS);
        TEST_REQUIRE(TourNext(run, *document));  // UNDO
        TEST_CHECK(InputValue(*document, surface, "Roughness") == DEFAULT_ROUGHNESS);
        TEST_REQUIRE(TourNext(run, *document));  // a new branch
        TEST_CHECK(InputValue(*document, surface, "Roughness") == ROUGH_ROUGHNESS);
        const undo::UndoHistory& history = *document->History();
        TEST_CHECK(undo::ChildCount(history, run.m_StateBefore[STEP_GLOSSY]) == 2);  // two values made from one state
        TEST_REQUIRE(TourNext(run, *document));  // jump to the first branch
        TEST_CHECK(InputValue(*document, surface, "Roughness") == GLOSSY_ROUGHNESS);
        TEST_CHECK(history.m_Current == run.m_StateAfter[STEP_GLOSSY]);
        TEST_REQUIRE(TourNext(run, *document));  // the last step: text only
        TEST_CHECK(run.m_Status == TourStatus::FINISHED);
        TEST_CHECK(!TourNext(run, *document));

        // Back walks the same states in reverse; Next then replays them without new steps.
        const u32 stepCount = undo::StepCount(history);
        TEST_REQUIRE(TourBack(run, *document));  // before "Your turn": still the jumped-to state
        TEST_REQUIRE(TourBack(run, *document));  // before the jump: Roughness 0.8
        TEST_CHECK(InputValue(*document, surface, "Roughness") == ROUGH_ROUGHNESS);
        while (TourBack(run, *document))
        {
        }
        TEST_CHECK(ShownTourStep(run) == nullptr && document->View().m_Nodes.empty());
        for (u32 step = 0; step < BASICS_STEP_COUNT; ++step)
        {
            TEST_REQUIRE(TourNext(run, *document));
        }
        TEST_CHECK(undo::StepCount(history) == stepCount);
        TEST_CHECK(InputValue(*document, run.m_NodeViewIndex[SURFACE_NODE], "Roughness") == GLOSSY_ROUGHNESS);
        TEST_CHECK(run.m_Error.empty());
        MARK_UNUSED(STEP_UNDO);
        MARK_UNUSED(STEP_BRANCH);
    }
}

TEST_CASE(TourAsksBeforeReplacingUnsavedWork)
{
    const TourFile file = LoadBasicsTour();
    std::unique_ptr<IDocument> document = MakeSceneWithBackend("material", true);
    TEST_REQUIRE(document != nullptr);
    TourRun run;
    TEST_CHECK(StartTour(run, file, document->IsModified()) == TourStatus::READY);  // nothing to lose
    const u32 node = 0;
    document->MoveSelection(std::span<const u32>(&node, 1), {}, { 10.0f, 0.0f });
    TEST_REQUIRE(document->IsModified());
    TEST_CHECK(StartTour(run, file, document->IsModified()) == TourStatus::NEEDS_SAVE_DECISION);
    TEST_CHECK(AnswerSaveDecision(run, false) == TourStatus::IDLE);  // cancel: no tour, the document untouched
    TEST_CHECK(document->IsModified());
    TEST_CHECK(StartTour(run, file, document->IsModified()) == TourStatus::NEEDS_SAVE_DECISION);
    document->MarkSaved();  // what a successful save does
    TEST_CHECK(AnswerSaveDecision(run, true) == TourStatus::READY);
    TEST_CHECK(!document->IsModified());
}

TEST_CASE(EditsBetweenTourStepsStayAsABranch)
{
    const TourFile file = LoadBasicsTour();
    TourRun run;
    StartTour(run, file, false);
    std::unique_ptr<IDocument> document = MakeSceneWithBackend(run.m_File.m_Scene.c_str(), true);
    TEST_REQUIRE(document != nullptr);
    BeginTour(run, *document);
    TEST_REQUIRE(TourNext(run, *document));
    TEST_REQUIRE(TourNext(run, *document));  // one node added
    TEST_CHECK(!IsTourOffPath(run, *document));
    const u32 node = run.m_NodeViewIndex[0];
    document->MoveSelection(std::span<const u32>(&node, 1), {}, { 0.0f, 120.0f });  // the user plays with the graph
    const u32 userState = document->History()->m_Current;
    TEST_CHECK(IsTourOffPath(run, *document));
    TEST_REQUIRE(ReturnToTour(run, *document));
    TEST_CHECK(!IsTourOffPath(run, *document));
    TEST_CHECK(document->History()->m_Current != userState && userState < undo::StepCount(*document->History()));  // kept
    TEST_REQUIRE(TourNext(run, *document));
    TEST_CHECK(document->View().m_Nodes.size() == 2);
}
