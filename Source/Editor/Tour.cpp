// Source/Editor/Tour.cpp
#include "Editor/Tour.h"

#include <cstdio>
#include <cstring>
#include <utility>

#include "Editor/Document.h"
#include "Editor/MockNodeTypes.h"
#include "Reflect/Json.h"
#include "Reflect/Registry.h"
#include "UI/Canvas.h"
#include "Undo/UndoHistory.h"

namespace editor
{
	namespace
	{
		constexpr const char* TOUR_FILE_TYPE_NAME = "editor::TourFile";

		const reflect::TypeInfo* TourFileType(const reflect::Registry& registry)
		{
			return reflect::FindType(registry, TOUR_FILE_TYPE_NAME);
		}

		// The id of the undo-tree state the document is in.
		u32 CurrentState(const IDocument& document)
		{
			const undo::UndoHistory* history = document.History();

			return history != nullptr ? history->m_Steps[history->m_Current].m_Id : 0;
		}

		bool Fail(TourRun& run, const char* format, const char* detail)
		{
			char text[256];
			std::snprintf(text, sizeof(text), format, detail);
			run.m_Error = text;

			return false;
		}

		// Jumps to the state with this id. False with m_Error: the history no longer holds it, or the jump failed
		// (`jumpError`).
		bool JumpToState(TourRun& run, IDocument& document, u32 state, const char* jumpError)
		{
			const undo::UndoHistory* history = document.History();
			const u32 step =
				history != nullptr ? undo::FindStepById(*history, state) : undo::NO_STEP;

			if (step == undo::NO_STEP)
			{
				return Fail(run, "%s", "the tour state is gone (the history was cleared)");
			}

			return document.JumpToStep(step) || Fail(run, "%s", jumpError);
		}

		// Index of the socket called `name` among the outputs (or inputs) of view node `viewNode`, as a view socket index.
		u32 FindSocket(
			const IDocument& document,
			u32 viewNode,
			const std::string& name,
			bool isInput
		)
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
			case TourCommand::NONE: return true;
			case TourCommand::ADD_NODE:
			{
				const u32 type = FindNodeType(document, step.m_NodeType);

				if (type == NO_TOUR_INDEX)
				{
					return Fail(run, "unknown node type '%s'", step.m_NodeType.c_str());
				}

				const u32 node = document.AddNode
				(
					type,
					ui::Vec2{ .x = step.m_Position[0], .y = step.m_Position[1] }
				);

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

				if (run.m_NodeKeys.size() <= number)
				{
					run.m_NodeKeys.resize(number + 1, 0);
				}

				run.m_NodeKeys[number] = document.View().m_Nodes[node].m_Key;

				return true;
			}
			case TourCommand::CONNECT:
			{
				const u32 from = FindSocket
				(
					document,
					TourNodeViewIndex(run, document, step.m_Node),
					step.m_Output,
					false
				);

				const u32 to = FindSocket
				(
					document,
					TourNodeViewIndex(run, document, step.m_ToNode),
					step.m_Input,
					true
				);

				if (from == NO_TOUR_INDEX || to == NO_TOUR_INDEX)
				{
					return Fail
					(
						run,
						"no socket '%s' to connect",
						from == NO_TOUR_INDEX ? step.m_Output.c_str() : step.m_Input.c_str()
					);
				}

				return document.Connect(from, to) ||
					Fail(run, "the document refused the link into '%s'", step.m_Input.c_str());
			}
			case TourCommand::SET_VALUE:
			{
				const u32 socket = FindSocket
				(
					document,
					TourNodeViewIndex(run, document, step.m_Node),
					step.m_Input,
					true
				);

				if (socket == NO_TOUR_INDEX)
				{
					return Fail(run, "no input '%s'", step.m_Input.c_str());
				}

				document.SetSocketValue(socket, step.m_Value);
				// a tour value is a step of its own, never merged with the next one
				document.EndCoalescing();

				return true;
			}
			case TourCommand::MOVE_NODE:
			{
				const u32 node = TourNodeViewIndex(run, document, step.m_Node);

				if (node == NO_TOUR_INDEX)
				{
					return Fail(run, "no tour node %s", std::to_string(step.m_Node).c_str());
				}

				document.MoveSelection
				(
					std::span<const u32>(&node, 1),
					{},
					ui::Vec2{ .x = step.m_Position[0], .y = step.m_Position[1] }
				);

				return true;
			}
			case TourCommand::SET_ACTIVE:
			{
				const u32 node = TourNodeViewIndex(run, document, step.m_Node);

				if (node == NO_TOUR_INDEX)
				{
					return Fail(run, "no tour node %s", std::to_string(step.m_Node).c_str());
				}

				document.SetActiveNode(node);

				return true;
			}
			case TourCommand::UNDO: return document.Undo() || Fail(run, "%s", "nothing to undo");
			case TourCommand::REDO: return document.Redo() || Fail(run, "%s", "nothing to redo");
			case TourCommand::JUMP_TO_STEP:
			{
				const i32 target = step.m_TourStep;

				if (target < 0 || static_cast<u32>(target) >= run.m_StateAfter.size() ||
					run.m_StateAfter[static_cast<u32>(target)] == NO_TOUR_INDEX)
				{
					return Fail
					(
						run,
						"tour step %s has not been applied",
						std::to_string(target).c_str()
					);
				}

				return JumpToState
				(
					run,
					document,
					run.m_StateAfter[static_cast<u32>(target)],
					"the jump failed"
				);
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
				return fail
				(
					"the tour was written by a newer version (" + std::to_string(file.m_Version) +
					")"
				);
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
				const bool needsNode = step.m_Command == TourCommand::CONNECT ||
					step.m_Command == TourCommand::SET_VALUE ||
					step.m_Command == TourCommand::MOVE_NODE ||
					step.m_Command == TourCommand::SET_ACTIVE;

				if (needsNode && (step.m_Node < 0 || step.m_Node >= nodeCount))
				{
					return fail(where + "m_Node names a node no earlier step added");
				}

				if (step.m_Command == TourCommand::CONNECT &&
					(step.m_ToNode < 0 || step.m_ToNode >= nodeCount))
				{
					return fail(where + "m_ToNode names a node no earlier step added");
				}

				if (step.m_Command == TourCommand::JUMP_TO_STEP &&
					(step.m_TourStep < 0 || static_cast<std::size_t>(step.m_TourStep) >= i))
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
	} // namespace

	bool ReadTourText(
		const reflect::Registry& registry,
		std::string_view text,
		TourFile& file,
		std::string* error
	)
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

	bool ReadTourFile(
		const reflect::Registry& registry,
		const char* path,
		TourFile& file,
		std::string* error
	)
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
		// A second request while the question is open still has the first run behind it.
		const TourStatus playing = run.m_Status == TourStatus::NEEDS_SAVE_DECISION
			? run.m_InterruptedStatus
			: run.m_Status;

		if (isDocumentModified &&
			(playing == TourStatus::RUNNING || playing == TourStatus::FINISHED))
		{
			run.m_PendingFile = file;
			run.m_InterruptedStatus = playing;
			run.m_Status = TourStatus::NEEDS_SAVE_DECISION;

			return run.m_Status;
		}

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

		if (run.m_InterruptedStatus == TourStatus::IDLE)
		{
			run.m_Status = shouldStart ? TourStatus::READY : TourStatus::IDLE;
		}
		else if (shouldStart)
		{
			TourFile file = std::move(run.m_PendingFile);
			run = TourRun{};
			run.m_File = std::move(file);
			run.m_Status = TourStatus::READY;
		}
		else
		{
			run.m_Status = run.m_InterruptedStatus;
			run.m_InterruptedStatus = TourStatus::IDLE;
			run.m_PendingFile = TourFile{};
		}

		return run.m_Status;
	}

	void BeginTour(TourRun& run, IDocument& document)
	{
		const std::size_t stepCount = run.m_File.m_Steps.size();
		run.m_Status = TourStatus::RUNNING;
		run.m_ShownStep = NO_TOUR_INDEX;
		run.m_StateBefore.assign(stepCount, NO_TOUR_INDEX);
		run.m_StateAfter.assign(stepCount, NO_TOUR_INDEX);
		run.m_NodeKeys.clear();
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
		const bool canReplay =
			run.m_StateBefore[next] == before && run.m_StateAfter[next] != NO_TOUR_INDEX;

		if (canReplay)
		{
			if (!JumpToState(run, document, run.m_StateAfter[next], "the redo of this step failed"))
			{
				return false;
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
		if ((run.m_Status != TourStatus::RUNNING && run.m_Status != TourStatus::FINISHED) ||
			run.m_ShownStep == NO_TOUR_INDEX)
		{
			return false;
		}

		const u32 shown = run.m_ShownStep;

		if (!JumpToState(run, document, run.m_StateBefore[shown], "going back failed"))
		{
			return false;
		}

		run.m_Status = TourStatus::RUNNING;
		run.m_ShownStep = shown == 0 ? NO_TOUR_INDEX : shown - 1;
		run.m_ExpectedState = CurrentState(document);
		run.m_Error.clear();

		return true;
	}

	bool IsTourOffPath(const TourRun& run, const IDocument& document)
	{
		return (run.m_Status == TourStatus::RUNNING || run.m_Status == TourStatus::FINISHED) &&
			CurrentState(document) != run.m_ExpectedState;
	}

	bool ReturnToTour(TourRun& run, IDocument& document)
	{
		return JumpToState(run, document, run.m_ExpectedState, "the return to the tour failed");
	}

	void StopTour(TourRun& run)
	{
		run = TourRun{};
	}

	u32 TourNodeViewIndex(const TourRun& run, const IDocument& document, i32 node)
	{
		if (node < 0 || static_cast<u32>(node) >= run.m_NodeKeys.size() ||
			run.m_NodeKeys[static_cast<u32>(node)] == 0)
		{
			return NO_TOUR_INDEX;
		}

		const u32 key = run.m_NodeKeys[static_cast<u32>(node)];
		const ui::GraphView view = document.View();

		for (u32 index = 0; index < view.m_Nodes.size(); ++index)
		{
			if (view.m_Nodes[index].m_Key == key)
			{
				return index;
			}
		}

		return NO_TOUR_INDEX;
	}

	const TourStep* ShownTourStep(const TourRun& run)
	{
		return run.m_ShownStep < run.m_File.m_Steps.size() ? &run.m_File.m_Steps[run.m_ShownStep]
														   : nullptr;
	}
} // namespace editor
