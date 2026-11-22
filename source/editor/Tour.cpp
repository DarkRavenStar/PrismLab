// source/editor/Tour.cpp
#include "editor/Tour.h"

#include <cstdio>
#include <cstring>

#include "editor/Document.h"
#include "editor/MockNodeTypes.h"
#include "reflect/Json.h"
#include "reflect/Registry.h"
#include "ui/Canvas.h"
#include "undo/UndoHistory.h"

namespace editor
{
namespace
{
constexpr const char* TOUR_FILE_TYPE_NAME = "editor::TourFile";

const reflect::TypeInfo* TourFileType(const reflect::Registry& registry)
{
    return reflect::FindType(registry, TOUR_FILE_TYPE_NAME);
}

u32 CurrentState(const IDocument& document)
{
    const undo::UndoHistory* history = document.History();
    return history != nullptr ? history->m_Current : 0;
}

bool Fail(TourRun& run, const char* format, const char* detail)
{
    char text[256];
    std::snprintf(text, sizeof(text), format, detail);
    run.m_Error = text;
    return false;
}

// View index of the tour node `node`, or NO_TOUR_INDEX.
u32 NodeView(const TourRun& run, i32 node)
{
    return node >= 0 && static_cast<u32>(node) < run.m_NodeViewIndex.size() ? run.m_NodeViewIndex[static_cast<u32>(node)] : NO_TOUR_INDEX;
}

// Index of the socket called `name` among the outputs (or inputs) of view node `viewNode`, as a view socket index.
u32 FindSocket(const IDocument& document, u32 viewNode, const std::string& name, bool isInput)
{
    const ui::GraphView view = document.View();
    if (viewNode >= view.m_Nodes.size())
    {
        return NO_TOUR_INDEX;
    }
    const ui::NodeRow& node = view.m_Nodes[viewNode];
    const u32 first = node.m_FirstSocket + (isInput ? node.m_OutputCount : 0);
    const u32 count = isInput ? node.m_InputCount : node.m_OutputCount;
    for (u32 i = first; i < first + count; ++i)
    {
        if (view.m_Sockets[i].m_Name != nullptr && name == view.m_Sockets[i].m_Name)
        {
            return i;
        }
    }
    return NO_TOUR_INDEX;
}

u32 FindNodeType(const IDocument& document, const std::string& name)
{
    const std::vector<NodeType>& types = document.NodeTypes();
    for (u32 i = 0; i < types.size(); ++i)
    {
        if (name == types[i].m_Name)
        {
            return i;
        }
    }
    return NO_TOUR_INDEX;
}

// Runs one step's command. False (with run.m_Error) when an argument does not resolve; nothing is changed then.
bool ApplyTourCommand(TourRun& run, IDocument& document, u32 stepIndex)
{
    const TourStep& step = run.m_File.m_Steps[stepIndex];
    switch (step.m_Command)
    {
        case TourCommand::NONE:
            return true;
        case TourCommand::ADD_NODE:
        {
            const u32 type = FindNodeType(document, step.m_NodeType);
            if (type == NO_TOUR_INDEX)
            {
                return Fail(run, "unknown node type '%s'", step.m_NodeType.c_str());
            }
            const u32 node = document.AddNode(type, ui::Vec2{ step.m_Position[0], step.m_Position[1] });
            if (node == ui::INVALID_INDEX)
            {
                return Fail(run, "the document refused to add '%s'", step.m_NodeType.c_str());
            }
            // The tour node number is the count of ADD_NODE steps before this one, whichever branch the run is on.
            u32 number = 0;
            for (u32 i = 0; i < stepIndex; ++i)
            {
                number += run.m_File.m_Steps[i].m_Command == TourCommand::ADD_NODE ? 1 : 0;
            }
            if (run.m_NodeViewIndex.size() <= number)
            {
                run.m_NodeViewIndex.resize(number + 1, NO_TOUR_INDEX);
            }
            run.m_NodeViewIndex[number] = node;
            return true;
        }
        case TourCommand::CONNECT:
        {
            const u32 from = FindSocket(document, NodeView(run, step.m_Node), step.m_Output, false);
            const u32 to = FindSocket(document, NodeView(run, step.m_ToNode), step.m_Input, true);
            if (from == NO_TOUR_INDEX || to == NO_TOUR_INDEX)
            {
                return Fail(run, "no socket '%s' to connect", from == NO_TOUR_INDEX ? step.m_Output.c_str() : step.m_Input.c_str());
            }
            return document.Connect(from, to) || Fail(run, "the document refused the link into '%s'", step.m_Input.c_str());
        }
        case TourCommand::SET_VALUE:
        {
            const u32 socket = FindSocket(document, NodeView(run, step.m_Node), step.m_Input, true);
            if (socket == NO_TOUR_INDEX)
            {
                return Fail(run, "no input '%s'", step.m_Input.c_str());
            }
            document.SetSocketValue(socket, step.m_Value);
            document.EndCoalescing();  // a tour value is a step of its own, never merged with the next one
            return true;
        }
        case TourCommand::MOVE_NODE:
        {
            const u32 node = NodeView(run, step.m_Node);
            if (node == NO_TOUR_INDEX)
            {
                return Fail(run, "no tour node %s", std::to_string(step.m_Node).c_str());
            }
            document.MoveSelection(std::span<const u32>(&node, 1), {}, ui::Vec2{ step.m_Position[0], step.m_Position[1] });
            return true;
        }
        case TourCommand::SET_ACTIVE:
        {
            const u32 node = NodeView(run, step.m_Node);
            if (node == NO_TOUR_INDEX)
            {
                return Fail(run, "no tour node %s", std::to_string(step.m_Node).c_str());
            }
            document.SetActiveNode(node);
            return true;
        }
        case TourCommand::UNDO:
            return document.Undo() || Fail(run, "%s", "nothing to undo");
        case TourCommand::REDO:
            return document.Redo() || Fail(run, "%s", "nothing to redo");
        case TourCommand::JUMP_TO_STEP:
        {
            const i32 target = step.m_TourStep;
            if (target < 0 || static_cast<u32>(target) >= run.m_StateAfter.size() || run.m_StateAfter[static_cast<u32>(target)] == NO_TOUR_INDEX)
            {
                return Fail(run, "tour step %s has not been applied", std::to_string(target).c_str());
            }
            return document.JumpToStep(run.m_StateAfter[static_cast<u32>(target)]) || Fail(run, "%s", "the jump failed");
        }
    }
    return Fail(run, "%s", "unknown command");
}

bool CheckTourFile(const TourFile& file, std::string* error)
{
    auto fail = [error](const std::string& text)
    {
        if (error != nullptr)
        {
            *error = text;
        }
        return false;
    };
    if (file.m_Version > TOUR_FILE_VERSION)
    {
        return fail("the tour was written by a newer version (" + std::to_string(file.m_Version) + ")");
    }
    if (file.m_Steps.empty())
    {
        return fail("the tour has no steps");
    }
    i32 nodeCount = 0;
    for (std::size_t i = 0; i < file.m_Steps.size(); ++i)
    {
        const TourStep& step = file.m_Steps[i];
        const std::string where = "step " + std::to_string(i) + " (" + step.m_Title + "): ";
        const bool needsNode = step.m_Command == TourCommand::CONNECT || step.m_Command == TourCommand::SET_VALUE ||
                               step.m_Command == TourCommand::MOVE_NODE || step.m_Command == TourCommand::SET_ACTIVE;
        if (needsNode && (step.m_Node < 0 || step.m_Node >= nodeCount))
        {
            return fail(where + "m_Node names a node no earlier step added");
        }
        if (step.m_Command == TourCommand::CONNECT && (step.m_ToNode < 0 || step.m_ToNode >= nodeCount))
        {
            return fail(where + "m_ToNode names a node no earlier step added");
        }
        if (step.m_Command == TourCommand::JUMP_TO_STEP && (step.m_TourStep < 0 || static_cast<std::size_t>(step.m_TourStep) >= i))
        {
            return fail(where + "m_TourStep must name an earlier step");
        }
        if (step.m_Command == TourCommand::ADD_NODE)
        {
            ++nodeCount;
        }
    }
    return true;
}
}  // namespace

bool ReadTourText(const reflect::Registry& registry, std::string_view text, TourFile& file, std::string* error)
{
    const reflect::TypeInfo* type = TourFileType(registry);
    if (type == nullptr)
    {
        if (error != nullptr)
        {
            *error = "this build has no reflection for editor::TourFile";
        }
        return false;
    }
    file = TourFile{};
    const reflect::JsonResult result = reflect::ReadJson(text, &file, *type);
    if (!result.m_IsOk)
    {
        if (error != nullptr)
        {
            *error = result.m_Message + " at offset " + std::to_string(result.m_Offset);
        }
        return false;
    }
    return CheckTourFile(file, error);
}

bool ReadTourFile(const reflect::Registry& registry, const char* path, TourFile& file, std::string* error)
{
    std::FILE* stream = std::fopen(path, "rb");
    if (stream == nullptr)
    {
        if (error != nullptr)
        {
            *error = std::string("cannot open ") + path;
        }
        return false;
    }
    std::string text;
    char buffer[4096];
    std::size_t count = 0;
    while ((count = std::fread(buffer, 1, sizeof(buffer), stream)) > 0)
    {
        text.append(buffer, count);
    }
    const bool hasReadError = std::ferror(stream) != 0;
    std::fclose(stream);
    if (hasReadError)
    {
        if (error != nullptr)
        {
            *error = std::string("cannot read ") + path;
        }
        return false;
    }
    return ReadTourText(registry, text, file, error);
}

std::string WriteTourText(const reflect::Registry& registry, const TourFile& file)
{
    std::string text;
    if (const reflect::TypeInfo* type = TourFileType(registry))
    {
        reflect::WriteJson(text, &file, *type, { .m_UsePrettyPrint = true });
    }
    return text;
}

TourStatus StartTour(TourRun& run, const TourFile& file, bool isDocumentModified)
{
    run = TourRun{};
    run.m_File = file;
    run.m_Status = isDocumentModified ? TourStatus::NEEDS_SAVE_DECISION : TourStatus::READY;
    return run.m_Status;
}

TourStatus AnswerSaveDecision(TourRun& run, bool shouldStart)
{
    if (run.m_Status != TourStatus::NEEDS_SAVE_DECISION)
    {
        return run.m_Status;
    }
    run.m_Status = shouldStart ? TourStatus::READY : TourStatus::IDLE;
    return run.m_Status;
}

void BeginTour(TourRun& run, IDocument& document)
{
    const std::size_t stepCount = run.m_File.m_Steps.size();
    run.m_Status = TourStatus::RUNNING;
    run.m_ShownStep = NO_TOUR_INDEX;
    run.m_StateBefore.assign(stepCount, NO_TOUR_INDEX);
    run.m_StateAfter.assign(stepCount, NO_TOUR_INDEX);
    run.m_NodeViewIndex.clear();
    run.m_ExpectedState = CurrentState(document);
    run.m_Error.clear();
}

bool TourNext(TourRun& run, IDocument& document)
{
    if (run.m_Status != TourStatus::RUNNING)
    {
        return false;
    }
    const u32 next = run.m_ShownStep == NO_TOUR_INDEX ? 0 : run.m_ShownStep + 1;
    if (next >= run.m_File.m_Steps.size())
    {
        run.m_Status = TourStatus::FINISHED;
        return false;
    }
    const u32 before = CurrentState(document);
    // A step applied before and gone back from: redo it (jump to its state) instead of running the command again, so
    // Back and Next walk one branch of the undo tree instead of growing a new branch each time.
    const bool canReplay = run.m_StateBefore[next] == before && run.m_StateAfter[next] != NO_TOUR_INDEX;
    if (canReplay)
    {
        if (!document.JumpToStep(run.m_StateAfter[next]))
        {
            return Fail(run, "%s", "the redo of this step failed");
        }
    }
    else
    {
        if (!ApplyTourCommand(run, document, next))
        {
            return false;
        }
        run.m_StateBefore[next] = before;
        run.m_StateAfter[next] = CurrentState(document);
        // Later steps were applied on another branch: forget them, so they run again from here.
        for (u32 later = next + 1; later < run.m_StateAfter.size(); ++later)
        {
            run.m_StateBefore[later] = NO_TOUR_INDEX;
            run.m_StateAfter[later] = NO_TOUR_INDEX;
        }
    }
    run.m_Error.clear();
    run.m_ShownStep = next;
    run.m_ExpectedState = CurrentState(document);
    if (next + 1 == run.m_File.m_Steps.size())
    {
        run.m_Status = TourStatus::FINISHED;
    }
    return true;
}

bool TourBack(TourRun& run, IDocument& document)
{
    if ((run.m_Status != TourStatus::RUNNING && run.m_Status != TourStatus::FINISHED) || run.m_ShownStep == NO_TOUR_INDEX)
    {
        return false;
    }
    const u32 shown = run.m_ShownStep;
    if (!document.JumpToStep(run.m_StateBefore[shown]))
    {
        return Fail(run, "%s", "going back failed");
    }
    run.m_Status = TourStatus::RUNNING;
    run.m_ShownStep = shown == 0 ? NO_TOUR_INDEX : shown - 1;
    run.m_ExpectedState = CurrentState(document);
    run.m_Error.clear();
    return true;
}

bool IsTourOffPath(const TourRun& run, const IDocument& document)
{
    return (run.m_Status == TourStatus::RUNNING || run.m_Status == TourStatus::FINISHED) && CurrentState(document) != run.m_ExpectedState;
}

bool ReturnToTour(TourRun& run, IDocument& document)
{
    return document.JumpToStep(run.m_ExpectedState) || Fail(run, "%s", "the tour state is gone (the history was cleared)");
}

void StopTour(TourRun& run)
{
    run = TourRun{};
}

const TourStep* ShownTourStep(const TourRun& run)
{
    return run.m_ShownStep < run.m_File.m_Steps.size() ? &run.m_File.m_Steps[run.m_ShownStep] : nullptr;
}
}  // namespace editor
