// Source/Editor/Tour.cpp

#include "Editor/Tour.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <utility>

#include "Core/ErrorText.h"
#include "Editor/BundledFile.h"
#include "Editor/Document.h"
#include "Editor/MockNodeTypes.h"
#include "Reflect/JSON.h"
#include "Reflect/Registry.h"
#include "UI/Canvas.h"
#include "Undo/UndoHistory.h"

namespace
{

	constexpr const char* TOUR_FILE_TYPE_NAME = "editor::TourFile";

	const reflect::TypeInfo* TourFileType(const reflect::Registry& registry)
	{
		return reflect::FindType(registry, TOUR_FILE_TYPE_NAME);
	}

	// The id of the undo-tree state the document is in.
	u32 CurrentState(const editor::IDocument& document)
	{
		const undo::UndoHistory* history = document.History();

		return history != nullptr ? history->m_Steps[history->m_Current].m_Id : 0;
	}

	bool Fail(editor::TourRun& run, const char* format, const char* detail)
	{
		char text[256];
		std::snprintf(text, sizeof(text), format, detail);
		run.m_Error = text;

		return false;
	}

	// Jumps to the state with this id. False with m_Error: the history no longer holds it, or the jump failed
	// (`jumpError`).
	bool JumpToState(editor::TourRun& run, editor::IDocument& document, u32 state, const char* jumpError)
	{
		const undo::UndoHistory* history = document.History();
		const u32 step = history != nullptr ? undo::FindStepByID(*history, state) : undo::NO_STEP;

		if (step == undo::NO_STEP)
		{
			return Fail(run, "%s", "the tour state is gone (the history was cleared)");
		}

		const bool isJumped = document.JumpToStep(step);

		if (isJumped)
		{
			return true;
		}

		return Fail(run, "%s", jumpError);
	}

	// Index of the socket called `name` among the outputs (or inputs) of view node `viewNode`, as a view socket index.
	u32 FindSocket(const editor::IDocument& document, u32 viewNode, const std::string& name, bool isInput)
	{
		const ui::GraphView view = document.View();

		if (viewNode >= view.m_Nodes.size())
		{
			return editor::NO_TOUR_INDEX;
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

		return editor::NO_TOUR_INDEX;
	}

	// The socket type a value type writes, and its component count (0 = any).
	struct ValueTarget
	{
		ui::SocketType m_SocketType;
		u32 m_ComponentCount;
		const char* m_Name;
	};

	ValueTarget TargetOf(editor::TourValueType type)
	{
		switch (type)
		{
			case editor::TourValueType::FLOAT: return { ui::SocketType::FLOAT, 0, "FLOAT" };
			case editor::TourValueType::INT: return { ui::SocketType::INT, 0, "INT" };
			case editor::TourValueType::BOOL: return { ui::SocketType::BOOL, 0, "BOOL" };
			case editor::TourValueType::VECTOR2: return { ui::SocketType::VECTOR, 2, "VECTOR2" };
			case editor::TourValueType::VECTOR3: return { ui::SocketType::VECTOR, 3, "VECTOR3" };
			case editor::TourValueType::COLOR3: return { ui::SocketType::COLOR, 0, "COLOR3" };
		}

		return { ui::SocketType::UNKNOWN, 0, "unknown" };
	}

	// SET_VALUE: writes the step's typed value into input `socket` through the document's own edits. False (with
	// m_Error, nothing changed) when the input is not of that type.
	bool WriteTourValue(editor::TourRun& run, editor::IDocument& document, const editor::TourStep& step, u32 socket)
	{
		const ui::SocketRow row = document.View().m_Sockets[socket];
		const ValueTarget target = TargetOf(step.m_ValueType);

		if (row.m_Type != target.m_SocketType ||
			(target.m_ComponentCount != 0 && row.m_ComponentCount != target.m_ComponentCount))
		{
			char detail[160];
			std::snprintf(detail, sizeof(detail), "input '%s' does not take a %s value", step.m_Input.c_str(), target.m_Name);

			return Fail(run, "%s", detail);
		}

		if (step.m_ValueType == editor::TourValueType::COLOR3)
		{
			const ui::ColorRGBA color =
			{
				.r = step.m_Vector[0],
				.g = step.m_Vector[1],
				.b = step.m_Vector[2],
				.a = row.m_Color.a,
			};

			document.SetSocketColor(socket, color);

			return true;
		}

		if (target.m_ComponentCount == 0)
		{
			document.SetSocketValue(socket, step.m_Value);

			return true;
		}

		for (u32 component = 0; component < target.m_ComponentCount; ++component)
		{
			document.SetSocketComponent(socket, component, step.m_Vector[component]);
		}

		return true;
	}

	u32 FindNodeType(const editor::IDocument& document, const std::string& name)
	{
		const std::vector<editor::NodeType>& types = document.NodeTypes();

		for (u32 i = 0; i < types.size(); ++i)
		{
			if (name == types[i].m_Name)
			{
				return i;
			}
		}

		return editor::NO_TOUR_INDEX;
	}

	// The tour node number an ADD_NODE step gives its node: the count of ADD_NODE steps before it, whichever branch the run is on.
	u32 AddedNodeNumber(const editor::TourFile& file, u32 stepIndex)
	{
		u32 number = 0;

		for (u32 i = 0; i < stepIndex; ++i)
		{
			number += file.m_Steps[i].m_Command == editor::TourCommand::ADD_NODE ? 1 : 0;
		}

		return number;
	}

	bool ApplyAddNodeStep(editor::TourRun& run, editor::IDocument& document, u32 stepIndex)
	{
		const editor::TourStep& step = run.m_File.m_Steps[stepIndex];

		const u32 type = FindNodeType(document, step.m_NodeType);

		if (type == editor::NO_TOUR_INDEX)
		{
			return Fail(run, "unknown node type '%s'", step.m_NodeType.c_str());
		}

		const u32 node = document.AddNode(type, ui::Vec2{ .x = step.m_Position[0], .y = step.m_Position[1] });

		if (node == ui::INVALID_INDEX)
		{
			return Fail(run, "the document refused to add '%s'", step.m_NodeType.c_str());
		}

		const u32 number = AddedNodeNumber(run.m_File, stepIndex);

		if (run.m_NodeKeys.size() <= number)
		{
			run.m_NodeKeys.resize(number + 1, 0);
		}

		run.m_NodeKeys[number] = document.View().m_Nodes[node].m_Key;

		return true;
	}

	bool ApplyConnectStep(editor::TourRun& run, editor::IDocument& document, u32 stepIndex)
	{
		const editor::TourStep& step = run.m_File.m_Steps[stepIndex];

		const u32 from = FindSocket(document, TourNodeViewIndex(run, document, step.m_Node), step.m_Output, false);

		const u32 to = FindSocket(document, TourNodeViewIndex(run, document, step.m_ToNode), step.m_Input, true);

		if (from == editor::NO_TOUR_INDEX || to == editor::NO_TOUR_INDEX)
		{
			return Fail
			(
				run,
				"no socket '%s' to connect",
				from == editor::NO_TOUR_INDEX ? step.m_Output.c_str() : step.m_Input.c_str()
			);
		}

		const bool isConnected = document.Connect(from, to);

		if (isConnected)
		{
			return true;
		}

		return Fail(run, "the document refused the link into '%s'", step.m_Input.c_str());
	}

	bool ApplySetValueStep(editor::TourRun& run, editor::IDocument& document, u32 stepIndex)
	{
		const editor::TourStep& step = run.m_File.m_Steps[stepIndex];

		const u32 socket = FindSocket(document, TourNodeViewIndex(run, document, step.m_Node), step.m_Input, true);

		if (socket == editor::NO_TOUR_INDEX)
		{
			return Fail(run, "no input '%s'", step.m_Input.c_str());
		}

		const bool isWritten = WriteTourValue(run, document, step, socket);
		// a tour value is a step of its own, never merged with the next one
		document.EndCoalescing();

		return isWritten;
	}

	bool ApplyJumpStep(editor::TourRun& run, editor::IDocument& document, u32 stepIndex)
	{
		const editor::TourStep& step = run.m_File.m_Steps[stepIndex];

		const i32 target = step.m_TourStep;

		const std::size_t stateCount = run.m_StateAfter.size();
		const bool isTargetInRange = target >= 0 && static_cast<u32>(target) < stateCount;
		bool isTargetApplied = false;

		if (isTargetInRange)
		{
			isTargetApplied = run.m_StateAfter[static_cast<u32>(target)] != editor::NO_TOUR_INDEX;
		}

		if (!isTargetApplied)
		{
			return Fail(run, "tour step %s has not been applied", std::to_string(target).c_str());
		}

		return JumpToState(run, document, run.m_StateAfter[static_cast<u32>(target)], "the jump failed");
	}

	// The state an earlier step of the tour made from the current one, the latest first; NO_TOUR_INDEX when there is none. The
	// document's own Redo follows the branch undone last, which is the user's after "Return to the tour".
	u32 FindStateToRedo(const editor::TourRun& run, const editor::IDocument& document, u32 stepIndex)
	{
		const undo::UndoHistory* history = document.History();

		if (history == nullptr)
		{
			return editor::NO_TOUR_INDEX;
		}

		for (u32 earlier = stepIndex; earlier-- > 0;)
		{
			const u32 state = run.m_StateAfter[earlier];
			const u32 step = state != editor::NO_TOUR_INDEX ? undo::FindStepByID(*history, state) : undo::NO_STEP;
			const bool isMadeFromHere = step != undo::NO_STEP && history->m_Steps[step].m_Parent == history->m_Current;

			if (isMadeFromHere)
			{
				return state;
			}
		}

		return editor::NO_TOUR_INDEX;
	}

	bool ApplyRedoStep(editor::TourRun& run, editor::IDocument& document, u32 stepIndex)
	{
		const u32 state = FindStateToRedo(run, document, stepIndex);

		if (state != editor::NO_TOUR_INDEX)
		{
			return JumpToState(run, document, state, "the redo failed");
		}

		const bool isRedone = document.Redo();

		if (isRedone)
		{
			return true;
		}

		return Fail(run, "%s", "nothing to redo");
	}

	// Runs one step's command. False (with run.m_Error) when an argument does not resolve; nothing is changed then.
	bool ApplyTourCommand(editor::TourRun& run, editor::IDocument& document, u32 stepIndex)
	{
		const editor::TourStep& step = run.m_File.m_Steps[stepIndex];

		switch (step.m_Command)
		{
			case editor::TourCommand::NONE: return true;
			case editor::TourCommand::ADD_NODE: return ApplyAddNodeStep(run, document, stepIndex);
			case editor::TourCommand::CONNECT: return ApplyConnectStep(run, document, stepIndex);
			case editor::TourCommand::SET_VALUE: return ApplySetValueStep(run, document, stepIndex);
			case editor::TourCommand::MOVE_NODE:
			{
				const u32 node = TourNodeViewIndex(run, document, step.m_Node);

				if (node == editor::NO_TOUR_INDEX)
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
			case editor::TourCommand::SET_ACTIVE:
			{
				const u32 node = TourNodeViewIndex(run, document, step.m_Node);

				if (node == editor::NO_TOUR_INDEX)
				{
					return Fail(run, "no tour node %s", std::to_string(step.m_Node).c_str());
				}

				document.SetActiveNode(node);

				return true;
			}
			case editor::TourCommand::UNDO:
			{
				const bool isUndone = document.Undo();

				if (isUndone)
				{
					return true;
				}

				return Fail(run, "%s", "nothing to undo");
			}
			case editor::TourCommand::REDO: return ApplyRedoStep(run, document, stepIndex);
			case editor::TourCommand::JUMP_TO_STEP: return ApplyJumpStep(run, document, stepIndex);
			// played by the virtual pointer while the step is shown (TourPointer.cpp)
			case editor::TourCommand::MOVE_POINTER:
			case editor::TourCommand::CLICK:
			case editor::TourCommand::DOUBLE_CLICK:
			case editor::TourCommand::DRAG:
			case editor::TourCommand::TYPE_TEXT:
			case editor::TourCommand::PRESS_KEY:
			case editor::TourCommand::WHEEL:
			case editor::TourCommand::RUN_COMMAND: return true;
		}

		return Fail(run, "%s", "unknown command");
	}

	// Sets the text and returns false, the answer of a check that failed.
	bool FailCheck(std::string* error, const std::string& text)
	{
		core::SetErrorText(error, text);

		return false;
	}

	// A SET_VALUE's number fits its type: whole for INT, 0 or 1 for BOOL, finite for all.
	bool CheckStepValue(const editor::TourStep& step, const std::string& where, std::string* error)
	{
		if (step.m_Command != editor::TourCommand::SET_VALUE)
		{
			return true;
		}

		const bool isValueFinite = std::isfinite(step.m_Value);
		const bool isVectorXFinite = std::isfinite(step.m_Vector[0]);
		const bool isVectorYFinite = std::isfinite(step.m_Vector[1]);
		const bool isVectorZFinite = std::isfinite(step.m_Vector[2]);
		const bool isFinite = isValueFinite && isVectorXFinite && isVectorYFinite && isVectorZFinite;

		if (!isFinite)
		{
			return FailCheck(error, where + "the value is not a finite number");
		}

		const bool isWhole = std::trunc(step.m_Value) == step.m_Value;

		if (step.m_ValueType == editor::TourValueType::INT && !isWhole)
		{
			return FailCheck(error, where + "an INT value must be a whole number");
		}

		if (step.m_ValueType == editor::TourValueType::BOOL && step.m_Value != 0.0f && step.m_Value != 1.0f)
		{
			return FailCheck(error, where + "a BOOL value must be 0 or 1");
		}

		return true;
	}

	// The highlight names a panel or a node added by this or an earlier step; the panel setup is a known one.
	bool CheckStepTargets(const editor::TourStep& step, i32 nodeCount, const std::string& where, std::string* error)
	{
		const std::string& highlight = step.m_Highlight;

		const bool isNodeHighlight = highlight.rfind("node:", 0) == 0;
		bool isPanelMissing = false;

		const bool hasHighlight = !highlight.empty();

		if (!isNodeHighlight && hasHighlight)
		{
			isPanelMissing = editor::FindTourPanelTarget(highlight) == nullptr;
		}

		if (isNodeHighlight)
		{
			const char* const numberStart = highlight.c_str() + 5;
			char* end = nullptr;
			const long number = std::strtol(numberStart, &end, 10);

			if (end == numberStart || *end != '\0' || number < 0 || number >= nodeCount)
			{
				return FailCheck(error, where + "m_Highlight '" + highlight + "' names no added node");
			}
		}
		else if (isPanelMissing)
		{
			return FailCheck(error, where + "m_Highlight '" + highlight + "' is no panel");
		}

		bool isPanelSetupMissing = false;

		if (!step.m_OpenPanel.empty())
		{
			isPanelSetupMissing = !editor::IsTourPanelSetup(step.m_OpenPanel);
		}

		if (isPanelSetupMissing)
		{
			return FailCheck(error, where + "m_OpenPanel '" + step.m_OpenPanel + "' is no panel setup");
		}

		return true;
	}

	// A generic pointer target that names a node ("node:N", "socket:N:name", "value:N:name") names one added by this or an
	// earlier step, and "panel:" names a panel. Widget names are only known while the editor draws: a missing one fails when
	// the step plays.
	bool CheckPointerTarget(const std::string& target, i32 nodeCount, const std::string& where, std::string* error)
	{
		const bool isNode = target.rfind("node:", 0) == 0;
		const bool isSocket = target.rfind("socket:", 0) == 0 || target.rfind("value:", 0) == 0;

		if (isNode || isSocket)
		{
			const char* number = target.c_str() + target.find(':') + 1;
			char* end = nullptr;
			const long node = std::strtol(number, &end, 10);
			const char expectedEnd = isNode ? '\0' : ':';
			const bool isNumber = end != number && *end == expectedEnd;

			if (!isNumber || node < 0 || node >= nodeCount)
			{
				return FailCheck(error, where + "target '" + target + "' names no added node");
			}

			return true;
		}

		const bool isPanel = target.rfind("panel:", 0) == 0;

		if (!isPanel)
		{
			return true;
		}

		const bool isKnownPanel = editor::FindTourPanelTarget(target.substr(6)) != nullptr;

		if (!isKnownPanel)
		{
			return FailCheck(error, where + "target '" + target + "' names no panel");
		}

		return true;
	}

	// Each widget of the target path `path` ("A > B > C") passes CheckPointerTarget, and the path is not too long.
	bool CheckPointerPath(const std::string& path, i32 nodeCount, const std::string& where, std::string* error)
	{
		const std::string_view separator = editor::TOUR_TARGET_PATH_SEPARATOR;
		std::size_t start = 0;
		u32 count = 0;

		while (start <= path.size())
		{
			const std::size_t end = std::min(path.find(separator, start), path.size());
			++count;

			if (count > editor::TOUR_TARGET_PATH_CAPACITY)
			{
				return FailCheck(error, where + "the target path '" + path + "' has too many widgets");
			}

			const bool isWidgetValid = CheckPointerTarget(path.substr(start, end - start), nodeCount, where, error);

			if (!isWidgetValid)
			{
				return false;
			}

			start = end + separator.size();
		}

		return true;
	}

	// m_Target is there unless the command can do without; m_Target, m_DragTarget and m_Expect are valid targets.
	bool CheckPointerTargets(const editor::TourStep& step, i32 nodeCount, const std::string& where, std::string* error)
	{
		const editor::TourCommand command = step.m_Command;
		const bool isTargetOptional = command == editor::TourCommand::TYPE_TEXT ||
			command == editor::TourCommand::PRESS_KEY ||
			command == editor::TourCommand::RUN_COMMAND;
		const bool hasTarget = !step.m_Target.empty();

		if (!hasTarget && !isTargetOptional)
		{
			return FailCheck(error, where + "m_Target names no widget");
		}

		const std::string* const targets[] = { &step.m_Target, &step.m_DragTarget, &step.m_Expect };

		for (const std::string* target : targets)
		{
			if (target->empty())
			{
				continue;
			}

			const bool isValid = CheckPointerPath(*target, nodeCount, where, error);

			if (!isValid)
			{
				return false;
			}
		}

		return true;
	}

	// The arguments of a pointer command: its targets, known keys and modifiers, text where it types, finite numbers.
	bool CheckStepPointer(const editor::TourStep& step, i32 nodeCount, const std::string& where, std::string* error)
	{
		const editor::TourCommand command = step.m_Command;

		if (!editor::IsTourPointerCommand(command))
		{
			return true;
		}

		const bool areTargetsValid = CheckPointerTargets(step, nodeCount, where, error);

		if (!areTargetsValid)
		{
			return false;
		}

		u32 modifiers = 0;
		const bool areModifiersKnown = editor::ParseTourModifiers(step.m_Modifiers, modifiers);

		if (!areModifiersKnown)
		{
			return FailCheck(error, where + "m_Modifiers '" + step.m_Modifiers + "' is not Ctrl, Shift or Alt joined by '+'");
		}

		const bool areNumbersFinite = std::isfinite(step.m_DragOffset[0]) &&
			std::isfinite(step.m_DragOffset[1]) &&
			std::isfinite(step.m_Wheel[0]) &&
			std::isfinite(step.m_Wheel[1]);

		if (!areNumbersFinite)
		{
			return FailCheck(error, where + "m_DragOffset and m_Wheel must be finite");
		}

		const bool typesText = command == editor::TourCommand::TYPE_TEXT || command == editor::TourCommand::RUN_COMMAND;
		const bool hasText = !step.m_TypedText.empty();

		if (typesText && !hasText)
		{
			return FailCheck(error, where + "m_TypedText is empty");
		}

		const bool needsKey = command == editor::TourCommand::PRESS_KEY;
		const bool hasKey = !step.m_Key.empty();
		const bool isKeyKnown = editor::IsTourKeyName(step.m_Key);

		if ((needsKey || hasKey) && !isKeyKnown)
		{
			return FailCheck(error, where + "m_Key '" + step.m_Key + "' is no key name");
		}

		return true;
	}

	bool CheckTourFile(const editor::TourFile& file, std::string* error)
	{
		auto fail = [error](const std::string& text)
		{
			if (error != nullptr)
			{
				*error = text;
			}

			return false;
		};

		if (file.m_Version > editor::TOUR_FILE_VERSION)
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
			const editor::TourStep& step = file.m_Steps[i];
			const std::string where = "step " + std::to_string(i) + " (" + step.m_Title + "): ";

			const bool placesNode =
				step.m_Command == editor::TourCommand::ADD_NODE || step.m_Command == editor::TourCommand::MOVE_NODE;
			const bool isPositionXFinite = std::isfinite(step.m_Position[0]);
			const bool isPositionYFinite = std::isfinite(step.m_Position[1]);
			const bool positionIsFinite = isPositionXFinite && isPositionYFinite;

			if (placesNode && !positionIsFinite)
			{
				return fail(where + "m_Position must be finite");
			}

			const bool needsNode = step.m_Command == editor::TourCommand::CONNECT ||
				step.m_Command == editor::TourCommand::SET_VALUE ||
				step.m_Command == editor::TourCommand::MOVE_NODE ||
				step.m_Command == editor::TourCommand::SET_ACTIVE;

			if (needsNode && (step.m_Node < 0 || step.m_Node >= nodeCount))
			{
				return fail(where + "m_Node names a node no earlier step added");
			}

			if (step.m_Command == editor::TourCommand::CONNECT &&
				(step.m_ToNode < 0 || step.m_ToNode >= nodeCount))
			{
				return fail(where + "m_ToNode names a node no earlier step added");
			}

			if (step.m_Command == editor::TourCommand::JUMP_TO_STEP &&
				(step.m_TourStep < 0 || static_cast<std::size_t>(step.m_TourStep) >= i))
			{
				return fail(where + "m_TourStep must name an earlier step");
			}

			if (step.m_Command == editor::TourCommand::ADD_NODE)
			{
				++nodeCount;
			}

			const bool isValueValid = CheckStepValue(step, where, error);

			if (!isValueValid)
			{
				return false;
			}

			const bool areTargetsValid = CheckStepTargets(step, nodeCount, where, error);

			if (!areTargetsValid)
			{
				return false;
			}

			const bool isPointerValid = CheckStepPointer(step, nodeCount, where, error);

			if (!isPointerValid)
			{
				return false;
			}
		}

		return true;
	}
} // namespace

namespace editor
{
	bool ReadTourText(const reflect::Registry& registry, std::string_view text, editor::TourFile& file, std::string* error)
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

		file = editor::TourFile{};
		const reflect::JSONResult result = reflect::ReadJSON(text, &file, *type);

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

	bool ReadTourFile(const reflect::Registry& registry, const char* path, editor::TourFile& file, std::string* error)
	{
		std::string text;

		if (!ReadBundledText(path, text))
		{
			if (error != nullptr)
			{
				*error = std::string("cannot read ") + path;
			}

			return false;
		}

		return ReadTourText(registry, text, file, error);
	}

	std::string WriteTourText(const reflect::Registry& registry, const editor::TourFile& file)
	{
		std::string text;

		if (const reflect::TypeInfo* type = TourFileType(registry))
		{
			reflect::WriteJSON(text, &file, *type, { .m_UsePrettyPrint = true });
		}

		return text;
	}

	TourStatus StartTour(editor::TourRun& run, const editor::TourFile& file, bool isDocumentModified)
	{
		// A second request while the question is open still has the first run behind it.
		const TourStatus playing = run.m_Status == TourStatus::NEEDS_SAVE_DECISION ? run.m_InterruptedStatus : run.m_Status;

		if (isDocumentModified &&
			(playing == TourStatus::RUNNING || playing == TourStatus::FINISHED))
		{
			run.m_PendingFile = file;
			run.m_InterruptedStatus = playing;
			run.m_Status = TourStatus::NEEDS_SAVE_DECISION;

			return run.m_Status;
		}

		run = editor::TourRun{};
		run.m_File = file;
		run.m_Status = isDocumentModified ? TourStatus::NEEDS_SAVE_DECISION : TourStatus::READY;

		return run.m_Status;
	}

	TourStatus AnswerSaveDecision(editor::TourRun& run, bool shouldStart)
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
			editor::TourFile file = std::move(run.m_PendingFile);
			run = editor::TourRun{};
			run.m_File = std::move(file);
			run.m_Status = TourStatus::READY;
		}
		else
		{
			run.m_Status = run.m_InterruptedStatus;
			run.m_InterruptedStatus = TourStatus::IDLE;
			run.m_PendingFile = editor::TourFile{};
		}

		return run.m_Status;
	}

	void BeginTour(editor::TourRun& run, editor::IDocument& document)
	{
		const std::size_t stepCount = run.m_File.m_Steps.size();
		run.m_Status = TourStatus::RUNNING;
		run.m_ShownStep = editor::NO_TOUR_INDEX;
		run.m_StateBefore.assign(stepCount, editor::NO_TOUR_INDEX);
		run.m_StateAfter.assign(stepCount, editor::NO_TOUR_INDEX);
		run.m_NodeKeys.clear();
		run.m_ExpectedState = CurrentState(document);
		run.m_Error.clear();
	}

	bool TourNext(editor::TourRun& run, editor::IDocument& document)
	{
		if (run.m_Status != TourStatus::RUNNING)
		{
			return false;
		}

		const editor::TourFile& file = run.m_File;
		const u32 next = run.m_ShownStep == editor::NO_TOUR_INDEX ? 0 : run.m_ShownStep + 1;

		if (next >= file.m_Steps.size())
		{
			run.m_Status = TourStatus::FINISHED;

			return false;
		}

		const u32 before = CurrentState(document);
		// A step applied before and gone back from: redo it (jump to its state) instead of running the command again, so
		// Back and Next walk one branch of the undo tree instead of growing a new branch each time.
		const bool canReplay = run.m_StateBefore[next] == before && run.m_StateAfter[next] != editor::NO_TOUR_INDEX;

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
				run.m_StateBefore[later] = editor::NO_TOUR_INDEX;
				run.m_StateAfter[later] = editor::NO_TOUR_INDEX;
			}
		}

		run.m_Error.clear();
		run.m_ShownStep = next;
		run.m_ExpectedState = CurrentState(document);
		++run.m_ShowSerial;

		if (next + 1 == file.m_Steps.size())
		{
			run.m_Status = TourStatus::FINISHED;
		}

		return true;
	}

	bool TourBack(editor::TourRun& run, editor::IDocument& document)
	{
		if ((run.m_Status != TourStatus::RUNNING && run.m_Status != TourStatus::FINISHED) ||
			run.m_ShownStep == editor::NO_TOUR_INDEX)
		{
			return false;
		}

		const u32 shown = run.m_ShownStep;

		if (!JumpToState(run, document, run.m_StateBefore[shown], "going back failed"))
		{
			return false;
		}

		run.m_Status = TourStatus::RUNNING;
		run.m_ShownStep = shown == 0 ? editor::NO_TOUR_INDEX : shown - 1;
		run.m_ExpectedState = CurrentState(document);
		run.m_Error.clear();
		++run.m_ShowSerial;

		return true;
	}

	bool IsTourOffPath(const editor::TourRun& run, const editor::IDocument& document)
	{
		const bool isOnTour = run.m_Status == TourStatus::RUNNING || run.m_Status == TourStatus::FINISHED;

		if (!isOnTour)
		{
			return false;
		}

		const u32 currentState = CurrentState(document);

		return currentState != run.m_ExpectedState;
	}

	bool ReturnToTour(editor::TourRun& run, editor::IDocument& document)
	{
		return JumpToState(run, document, run.m_ExpectedState, "the return to the tour failed");
	}

	void StopTour(editor::TourRun& run)
	{
		run = editor::TourRun{};
	}

	u32 TourNodeViewIndex(const editor::TourRun& run, const editor::IDocument& document, i32 node)
	{
		const std::size_t keyCount = run.m_NodeKeys.size();

		if (node < 0 || static_cast<u32>(node) >= keyCount)
		{
			return editor::NO_TOUR_INDEX;
		}

		const u32 key = run.m_NodeKeys[static_cast<u32>(node)];

		if (key == 0)
		{
			return editor::NO_TOUR_INDEX;
		}

		const ui::GraphView view = document.View();

		for (u32 index = 0; index < view.m_Nodes.size(); ++index)
		{
			if (view.m_Nodes[index].m_Key == key)
			{
				return index;
			}
		}

		return editor::NO_TOUR_INDEX;
	}

	const editor::TourStep* ShownTourStep(const editor::TourRun& run)
	{
		const std::vector<editor::TourStep>& steps = run.m_File.m_Steps;

		return run.m_ShownStep < steps.size() ? &steps[run.m_ShownStep] : nullptr;
	}

	i32 HighlightedTourNode(const std::string& highlight)
	{
		constexpr std::string_view NODE_PREFIX = "node:";

		if (!highlight.starts_with(NODE_PREFIX))
		{
			return -1;
		}

		return static_cast<i32>(std::strtol(highlight.c_str() + NODE_PREFIX.size(), nullptr, 10));
	}

	void FindShownStepNodes(const editor::TourRun& run, const editor::IDocument& document, std::vector<u32>& nodes)
	{
		nodes.clear();
		const editor::TourStep* const step = ShownTourStep(run);

		if (step == nullptr)
		{
			return;
		}

		const bool addsNode = step->m_Command == TourCommand::ADD_NODE;
		const i32 ownNode = addsNode ? static_cast<i32>(AddedNodeNumber(run.m_File, run.m_ShownStep)) : step->m_Node;
		const i32 tourNodes[] = { ownNode, step->m_ToNode, HighlightedTourNode(step->m_Highlight) };

		for (const i32 tourNode : tourNodes)
		{
			const u32 node = TourNodeViewIndex(run, document, tourNode);

			if (node != editor::NO_TOUR_INDEX)
			{
				nodes.push_back(node);
			}
		}
	}

	const TourPanelTarget* FindTourPanelTarget(std::string_view name)
	{
		for (const TourPanelTarget& target : TOUR_PANEL_TARGETS)
		{
			if (name == target.m_Name)
			{
				return &target;
			}
		}

		return nullptr;
	}

	bool IsTourPointerCommand(TourCommand command)
	{
		return command >= TourCommand::MOVE_POINTER && command <= TourCommand::RUN_COMMAND;
	}

	void AcceptTourPointerEdits(TourRun& run, const IDocument& document)
	{
		run.m_ExpectedState = CurrentState(document);

		if (run.m_ShownStep < run.m_StateAfter.size())
		{
			run.m_StateAfter[run.m_ShownStep] = run.m_ExpectedState;
		}
	}

	bool HasTourPointerEdited(const TourRun& run)
	{
		const bool isStepShown = run.m_ShownStep < run.m_StateAfter.size();

		return isStepShown && run.m_StateAfter[run.m_ShownStep] != run.m_StateBefore[run.m_ShownStep];
	}

	bool IsTourPanelSetup(std::string_view name)
	{
		for (const char* setup : TOUR_PANEL_SETUPS)
		{
			if (name == setup)
			{
				return true;
			}
		}

		return false;
	}
} // namespace editor
