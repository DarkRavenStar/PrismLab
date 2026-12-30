// Source/Editor/Tests/DocumentRandomEditTests.cpp
// Random edits of a material document, each checked against a model: the text of the document in every state of its undo tree.
//
// What must hold:
//   - Undo, redo and jumps must bring back exactly the text a state had.
//   - An edit that changes something must make a step (or continue the drag before it).
//   - A document that reads as unmodified must equal what was saved.
//   - Every state must save and load.
//
// Seeds: they are fixed; PRISMLAB_RANDOM_EDIT_SEEDS=<count> runs more of them.

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <iterator>
#include <memory>
#include <span>
#include <string>
#include <system_error>
#include <tuple>
#include <vector>

#include "doctest/doctest.h"

#include "Editor/Document.h"
#include "Editor/DocumentFile.h"
#include "Editor/DocumentSave.h"
#include "Editor/MaterialDocument.h"
#include "Editor/NodeClipboard.h"
#include "Editor/NodeSettingsInspector.h"
#include "Editor/Workspace.h"
#include "Material/NodeCatalog.h"
#include "Reflect/Registry.h"
#include "Test/RandomSource.h"
#include "UI/Canvas.h"
#include "Undo/UndoHistory.h"

namespace
{
	constexpr u32 DEFAULT_SEED_COUNT = 24;
	constexpr u32 EDITS_PER_SEED = 160;
	constexpr u32 LOAD_CHECK_INTERVAL = 16; // edits between two save-and-load checks
	constexpr u32 LARGEST_NODE_COUNT = 40; // above it the test adds no more nodes, so that the links stay dense

	enum class RandomEdit : u32
	{
		ADD_NODE,
		ADD_LINKED_NODE,
		CONNECT,
		CONNECT_AGAIN,
		DISCONNECT,
		MOVE_LINK,
		INSERT_IN_LINK,
		REMOVE_SELECTION,
		DELETE_AND_RECONNECT,
		DUPLICATE,
		TOGGLE_FLAG,
		SET_ACTIVE,
		SET_WIDTH,
		SET_COMPONENT,
		SET_COLOR,
		RESET_SOCKETS,
		RESET_COMPONENT,
		MOVE_SELECTION,
		WRAP_IN_FRAME,
		END_COALESCING,
		UNDO,
		REDO,
		JUMP,
		MARK_SAVED,
		COUNT,
	};

	const char* const RANDOM_EDIT_NAMES[] =
	{
		"ADD_NODE",
		"ADD_LINKED_NODE",
		"CONNECT",
		"CONNECT_AGAIN",
		"DISCONNECT",
		"MOVE_LINK",
		"INSERT_IN_LINK",
		"REMOVE_SELECTION",
		"DELETE_AND_RECONNECT",
		"DUPLICATE",
		"TOGGLE_FLAG",
		"SET_ACTIVE",
		"SET_WIDTH",
		"SET_COMPONENT",
		"SET_COLOR",
		"RESET_SOCKETS",
		"RESET_COMPONENT",
		"MOVE_SELECTION",
		"WRAP_IN_FRAME",
		"END_COALESCING",
		"UNDO",
		"REDO",
		"JUMP",
		"MARK_SAVED",
	};

	static_assert(std::size(RANDOM_EDIT_NAMES) == static_cast<u32>(RandomEdit::COUNT));

	const reflect::Registry& RandomEditRegistry()
	{
		static reflect::Registry registry = []
		{
			reflect::Registry created = reflect::MakeRegistry();
			editor::RegisterEditorReflection(created);
			material::RegisterNodeRecords(created);
			std::string errors;
			REQUIRE_MESSAGE(reflect::FinalizeRegistry(created, &errors), errors);

			return created;
		}();

		return registry;
	}

	// -1 to 1 in steps of 0.001
	f32 RandomNumber(engine::test::RandomSource& random)
	{
		return static_cast<f32>(random.Below(2001)) * 0.001f - 1.0f;
	}

	ui::Vec2 RandomPosition(engine::test::RandomSource& random)
	{
		return { .x = RandomNumber(random) * 1000.0f, .y = RandomNumber(random) * 1000.0f };
	}

	// The document as text. Undo may bring links back in another order, which is the same document.
	std::string DocumentText(const editor::MaterialDocument& document)
	{
		editor::DocumentFile file = editor::DescribeDocumentFile(document);
		std::ranges::sort
		(
			file.m_Links,
			std::less<>{},
			[](const editor::DocumentLink& link)
			{
				return std::tuple(link.m_ToNode, link.m_ToInput, link.m_FromNode, link.m_FromOutput);
			}
		);

		return editor::WriteDocumentText(RandomEditRegistry(), file);
	}

	ui::SelectionBitset MakeRandomSelection(engine::test::RandomSource& random, u32 count, u32 oneIn)
	{
		ui::SelectionBitset selection;
		selection.Resize(count);

		for (u32 i = 0; i < count; ++i)
		{
			selection.Set(i, random.Below(oneIn) == 0);
		}

		return selection;
	}

	std::vector<u32> ListSelected(const ui::SelectionBitset& selection)
	{
		std::vector<u32> rows;

		for (u32 i = 0; i < selection.Size(); ++i)
		{
			if (selection[i] != 0)
			{
				rows.push_back(i);
			}
		}

		return rows;
	}

	// The writes of a drag may continue the step before them; every other edit makes a step of its own.
	bool CanContinueStep(RandomEdit edit)
	{
		return edit == RandomEdit::SET_WIDTH ||
			edit == RandomEdit::SET_COMPONENT ||
			edit == RandomEdit::SET_COLOR ||
			edit == RandomEdit::MOVE_SELECTION;
	}

	void ApplyLinkEdit(editor::MaterialDocument& document, engine::test::RandomSource& random, RandomEdit edit)
	{
		// Copies: the rows are valid only until the next change.
		const ui::GraphView view = document.View();
		const u32 socketCount = static_cast<u32>(view.m_Sockets.size());
		const u32 linkCount = static_cast<u32>(view.m_Links.size());
		const u32 nodeCount = static_cast<u32>(view.m_Nodes.size());
		const u32 link = random.Below(linkCount);
		const ui::LinkRow row = linkCount > 0 ? view.m_Links[link] : ui::LinkRow{};

		if (edit == RandomEdit::CONNECT)
		{
			if (nodeCount == 0)
			{
				return;
			}

			const ui::NodeRow from = view.m_Nodes[random.Below(nodeCount)];
			const ui::NodeRow to = view.m_Nodes[random.Below(nodeCount)];

			if (from.m_OutputCount > 0 && to.m_InputCount > 0)
			{
				document.Connect
				(
					from.m_FirstSocket + random.Below(from.m_OutputCount),
					to.m_FirstSocket + to.m_OutputCount + random.Below(to.m_InputCount)
				);
			}

			return;
		}

		if (linkCount == 0)
		{
			return;
		}

		if (edit == RandomEdit::CONNECT_AGAIN)
		{
			document.Connect(row.m_FromSocket, row.m_ToSocket);
		}
		else if (edit == RandomEdit::DISCONNECT)
		{
			const u32 links[] = { link, random.Below(linkCount) }; // may name one link twice
			document.DisconnectLinks(links);
		}
		else if (edit == RandomEdit::MOVE_LINK)
		{
			document.MoveLink(link, row.m_FromSocket, random.Below(socketCount));
		}
		else
		{
			const u32 node = random.Below(nodeCount);
			const ui::NodeRow inserted = view.m_Nodes[node];

			if (inserted.m_OutputCount > 0 && inserted.m_InputCount > 0)
			{
				document.InsertNodeInLink
				(
					{
						.m_Link = link,
						.m_Node = node,
						.m_InputSocket = inserted.m_FirstSocket + inserted.m_OutputCount + random.Below(inserted.m_InputCount),
						.m_OutputSocket = inserted.m_FirstSocket + random.Below(inserted.m_OutputCount),
					},
					RandomPosition(random)
				);
			}
		}
	}

	void ApplyValueEdit(editor::MaterialDocument& document, engine::test::RandomSource& random, RandomEdit edit)
	{
		const u32 socketCount = static_cast<u32>(document.View().m_Sockets.size());

		if (socketCount == 0)
		{
			return;
		}

		const u32 socket = random.Below(socketCount);
		const u32 component = random.Below(ui::MAX_VECTOR_COMPONENTS);

		if (edit == RandomEdit::SET_COMPONENT)
		{
			document.SetSocketComponent(socket, component, RandomNumber(random));
			document.SetSocketComponent(socket, component, RandomNumber(random)); // the second frame of a drag
		}
		else if (edit == RandomEdit::SET_COLOR)
		{
			document.SetSocketColor
			(
				socket,
				{
					.r = RandomNumber(random),
					.g = RandomNumber(random),
					.b = RandomNumber(random),
					.a = 1.0f,
				}
			);
		}
		else if (edit == RandomEdit::RESET_COMPONENT)
		{
			document.ResetSocketComponent(socket, component);
		}
		else
		{
			const u32 sockets[] = { socket, random.Below(socketCount), random.Below(socketCount) };
			document.ResetSocketsToDefault(sockets);
		}
	}

	void ApplyNodeEdit(editor::MaterialDocument& document, engine::test::RandomSource& random, RandomEdit edit)
	{
		const u32 nodeCount = static_cast<u32>(document.View().m_Nodes.size());
		const u32 frameCount = static_cast<u32>(document.View().m_Frames.size());
		const u32 socketCount = static_cast<u32>(document.View().m_Sockets.size());
		const u32 typeCount = static_cast<u32>(document.NodeTypes().size());
		const bool canGrow = nodeCount < LARGEST_NODE_COUNT;
		const ui::SelectionBitset nodes = MakeRandomSelection(random, nodeCount, 5);
		const ui::SelectionBitset frames = MakeRandomSelection(random, frameCount, 3);

		switch (edit)
		{
			case RandomEdit::ADD_NODE:
				if (canGrow)
				{
					document.AddNode(random.Below(typeCount), RandomPosition(random));
				}

				break;
			case RandomEdit::ADD_LINKED_NODE:
				if (canGrow && socketCount > 0)
				{
					document.AddLinkedNode(random.Below(typeCount), RandomPosition(random), random.Below(socketCount));
				}

				break;
			case RandomEdit::REMOVE_SELECTION: document.RemoveSelection(nodes, frames, editor::DELETE_STEP_LABEL); break;
			case RandomEdit::DELETE_AND_RECONNECT: document.DeleteAndReconnect(nodes); break;
			case RandomEdit::DUPLICATE:
				if (canGrow)
				{
					std::vector<std::string> skippedTypes;
					editor::NodeInsertion insertion = editor::PlanNodeInsertion
					(
						editor::CopyNodes(document, nodes),
						document.NodeTypes(),
						document.CanAddReroute(),
						skippedTypes
					);

					editor::MoveInsertion(insertion, RandomPosition(random));
					document.InsertNodes(insertion, editor::DUPLICATE_STEP_LABEL);
				}

				break;
			case RandomEdit::TOGGLE_FLAG:
				document.ToggleFlag(nodes, random.Below(2) == 0 ? ui::NODE_BYPASSED : ui::NODE_COLLAPSED);
				break;
			case RandomEdit::SET_ACTIVE:
				if (nodeCount > 0)
				{
					document.SetActiveNode(random.Below(nodeCount));
				}

				break;
			case RandomEdit::SET_WIDTH:
				if (nodeCount > 0)
				{
					document.SetNodeWidth(random.Below(nodeCount), 200.0f + static_cast<f32>(random.Below(200)));
				}

				break;
			case RandomEdit::MOVE_SELECTION:
				document.MoveSelection(ListSelected(nodes), ListSelected(frames), RandomPosition(random));
				break;
			case RandomEdit::WRAP_IN_FRAME: document.WrapInFrame(nodes, "Frame"); break;
			default: break;
		}
	}

	void ApplyHistoryEdit(editor::MaterialDocument& document, engine::test::RandomSource& random, RandomEdit edit)
	{
		if (edit == RandomEdit::UNDO)
		{
			const bool canUndo = document.CanUndo();
			CHECK(document.Undo() == canUndo);
		}
		else if (edit == RandomEdit::REDO)
		{
			const bool canRedo = document.CanRedo();
			CHECK(document.Redo() == canRedo);
		}
		else if (edit == RandomEdit::JUMP)
		{
			CHECK(document.JumpToStep(random.Below(undo::StepCount(*document.History()))));
		}
	}

	void ApplyRandomEdit(editor::MaterialDocument& document, engine::test::RandomSource& random, RandomEdit edit)
	{
		switch (edit)
		{
			case RandomEdit::CONNECT:
			case RandomEdit::CONNECT_AGAIN:
			case RandomEdit::DISCONNECT:
			case RandomEdit::MOVE_LINK:
			case RandomEdit::INSERT_IN_LINK: ApplyLinkEdit(document, random, edit); break;
			case RandomEdit::SET_COMPONENT:
			case RandomEdit::SET_COLOR:
			case RandomEdit::RESET_SOCKETS:
			case RandomEdit::RESET_COMPONENT: ApplyValueEdit(document, random, edit); break;
			case RandomEdit::END_COALESCING: document.EndCoalescing(); break;
			case RandomEdit::UNDO:
			case RandomEdit::REDO:
			case RandomEdit::JUMP: ApplyHistoryEdit(document, random, edit); break;
			case RandomEdit::MARK_SAVED: document.MarkSaved(); break;
			default: ApplyNodeEdit(document, random, edit); break;
		}
	}

	// The document that a save and a load give has the same text.
	void CheckSaveAndLoad(const editor::MaterialDocument& document)
	{
		const editor::DocumentFile file = editor::DescribeDocumentFile(document);
		std::string error;
		u32 skippedLinkCount = 0;
		editor::DocumentFile read;
		REQUIRE_MESSAGE
		(
			editor::ReadDocumentText(RandomEditRegistry(), editor::WriteDocumentText(RandomEditRegistry(), file), read, &error),
			error
		);

		const std::unique_ptr<editor::MaterialDocument> loaded =
			editor::BuildDocumentFromFile(read, "loaded", &error, &skippedLinkCount);

		REQUIRE_MESSAGE(loaded != nullptr, error);
		CHECK(skippedLinkCount == 0);
		CHECK(DocumentText(*loaded) == DocumentText(document));
	}

	void VisitEveryStep(editor::IDocument& document, const std::vector<std::string>& texts)
	{
		const u32 stepCount = undo::StepCount(*document.History());
		REQUIRE(stepCount == texts.size());

		for (u32 step = 0; step < stepCount; ++step)
		{
			CAPTURE(step);
			REQUIRE(document.JumpToStep(step));
			REQUIRE(DocumentText(static_cast<const editor::MaterialDocument&>(document)) == texts[step]);
		}
	}

	void RunRandomEdits(u32 seed)
	{
		CAPTURE(seed);
		engine::test::RandomSource random = engine::test::MakeRandomSource(seed);
		const std::unique_ptr<editor::MaterialDocument> document = editor::MakeNewMaterialDocument();
		REQUIRE(document != nullptr);
		const undo::UndoHistory& history = *document->History();
		// The model: the text of every state of the undo tree, and what was saved last.
		std::vector<std::string> texts = { DocumentText(*document) };
		std::string savedText = texts[0];
		bool isStepOpenForDrag = false;

		for (u32 i = 0; i < EDITS_PER_SEED; ++i)
		{
			const RandomEdit edit = static_cast<RandomEdit>(random.Below(static_cast<u32>(RandomEdit::COUNT)));
			const u32 stepBefore = history.m_Current;
			const std::string textBefore = texts[stepBefore];
			CAPTURE(i);
			const std::string editName = RANDOM_EDIT_NAMES[static_cast<u32>(edit)];
			CAPTURE(editName);
			ApplyRandomEdit(*document, random, edit);
			document->Update();

			const u32 stepCount = undo::StepCount(history);
			const std::string text = DocumentText(*document);
			const bool isNewStep = stepCount > texts.size();

			if (isNewStep)
			{
				REQUIRE(stepCount == texts.size() + 1);
				REQUIRE(history.m_Current == stepCount - 1);
				CHECK((text != textBefore || CanContinueStep(edit))); // a step that changes nothing is no step
				texts.push_back(text);
			}
			else if (stepCount < texts.size()) // a drag that ended where it began leaves no step
			{
				REQUIRE(stepCount == texts.size() - 1);
				texts.pop_back();
			}
			else if (text != texts[history.m_Current])
			{
				// The state changed without a step: only a drag that goes on may do that.
				CHECK(isStepOpenForDrag);
				CHECK(CanContinueStep(edit));
				texts[history.m_Current] = text;
			}

			REQUIRE(text == texts[history.m_Current]);

			// Every new step and every move in the history ends the drag; an edit that was refused does not.
			if (isNewStep || history.m_Current != stepBefore || edit == RandomEdit::END_COALESCING)
			{
				isStepOpenForDrag = isNewStep && CanContinueStep(edit);
			}

			if (edit == RandomEdit::MARK_SAVED)
			{
				savedText = text;
				CHECK(!document->IsModified());
			}

			// What reads as saved is what was saved: closing the document loses nothing.
			CHECK((document->IsModified() || text == savedText));

			if (i % LOAD_CHECK_INTERVAL == 0)
			{
				CheckSaveAndLoad(*document);
			}
		}

		document->EndCoalescing();
		texts.resize(undo::StepCount(history));
		VisitEveryStep(*document, texts);
	}

	u32 SeedCount()
	{
		return engine::test::EnvironmentNumber("PRISMLAB_RANDOM_EDIT_SEEDS", DEFAULT_SEED_COUNT);
	}
} // namespace

TEST_CASE("RandomEditsKeepTheUndoTreeTheSavedStateAndTheFileInStep")
{
	REQUIRE(editor::IsMaterialSceneAvailable());
	const u32 seedCount = SeedCount();

	for (u32 seed = 1; seed <= seedCount; ++seed)
	{
		RunRandomEdits(seed);
	}
}

// Only additions and values here: a document that lost a node keeps no undo file (its slots do not reload).
TEST_CASE("ARestoredUndoTreeReachesEveryStateOfTheDocumentThatWasSaved")
{
	REQUIRE(editor::IsMaterialSceneAvailable());
	const u64 ticks = static_cast<u64>(std::chrono::steady_clock::now().time_since_epoch().count());
	const std::string path = "random_edit_tests_" + std::to_string(ticks) + ".prismdoc";
	const u32 seedCount = SeedCount();
	const RandomEdit edits[] =
	{
		RandomEdit::ADD_NODE,
		RandomEdit::ADD_LINKED_NODE,
		RandomEdit::SET_COMPONENT,
		RandomEdit::SET_COLOR,
		RandomEdit::RESET_SOCKETS,
		RandomEdit::SET_WIDTH,
		RandomEdit::TOGGLE_FLAG,
		RandomEdit::SET_ACTIVE,
		RandomEdit::MOVE_SELECTION,
		RandomEdit::WRAP_IN_FRAME,
		RandomEdit::DUPLICATE,
		RandomEdit::END_COALESCING,
	};

	u32 restoredCount = 0;

	for (u32 seed = 1; seed <= seedCount; ++seed)
	{
		CAPTURE(seed);
		engine::test::RandomSource random = engine::test::MakeRandomSource(seed);
		editor::Workspace workspace;
		workspace.m_Engine.m_Registry = &RandomEditRegistry();
		editor::LoadScene(workspace, editor::NEW_DOCUMENT_SCENE);
		editor::MaterialDocument* const document = editor::AsMaterialDocument(workspace);
		REQUIRE(document != nullptr);
		constexpr u32 ADDITION_COUNT = 40;

		for (u32 i = 0; i < ADDITION_COUNT; ++i)
		{
			ApplyRandomEdit(*document, random, edits[random.Below(static_cast<u32>(std::size(edits)))]);
		}

		document->EndCoalescing();
		const u32 savedStep = document->History()->m_Current;
		REQUIRE(editor::SaveDocumentToPath(workspace, path.c_str()));

		std::vector<std::string> texts;
		const u32 stepCount = undo::StepCount(*document->History());

		for (u32 step = 0; step < stepCount; ++step)
		{
			REQUIRE(document->JumpToStep(step));
			texts.push_back(DocumentText(*document));
		}

		editor::Workspace reopened;
		reopened.m_Engine.m_Registry = &RandomEditRegistry();
		editor::LoadScene(reopened, editor::NEW_DOCUMENT_SCENE);
		REQUIRE(editor::OpenDocumentFromPath(reopened, path.c_str()));
		editor::MaterialDocument* const restored = editor::AsMaterialDocument(reopened);
		REQUIRE(restored != nullptr);
		CHECK(DocumentText(*restored) == texts[savedStep]);
		CHECK(!restored->IsModified());

		if (undo::StepCount(*restored->History()) > 1)
		{
			++restoredCount;
			CHECK(restored->History()->m_Current == savedStep);
			VisitEveryStep(*restored, texts);
		}
	}

	std::error_code ignored;

	for (const char* const suffix : { "", ".bak", editor::UNDO_FILE_SUFFIX })
	{
		std::filesystem::remove(path + suffix, ignored);
	}

	CHECK(restoredCount > 0);
}
