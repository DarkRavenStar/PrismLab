// Source/Editor/Tests/DocumentTests.cpp
// Headless tests of the document file (save and load through Source/Reflect) and of field-level undo of node settings.
//
// File tests:
//   - They fail if the document is written or read by anything but the reflected DocumentFile type table.
//   - They compare the JSON written from a document with the JSON written from the document loaded from it.
//   - They check that an unknown key and a missing key behave as reflect::ReadJSON defines.
//
// Undo tests:
//   - They fail if an edit stores more than the bytes of the field.

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "doctest/doctest.h"

#include "Core/TrackingAllocator.h"
#include "Editor/DocumentFile.h"
#include "Editor/DocumentSave.h"
#include "Editor/FileHandling.h"
#include "Editor/GraphDocument.h"
#include "Editor/MaterialDocument.h"
#include "Editor/MaterialXFile.h"
#include "Editor/MockDocument.h"
#include "Editor/MockNodeTypes.h"
#include "Editor/NavigationSelection.h"
#include "Editor/NodeFieldEdit.h"
#include "Editor/NodeSettings.h"
#include "Editor/NodeSettingsInspector.h"
#include "Editor/Settings.h"
#include "Editor/Workspace.h"
#include "Graph/GraphTypes.h"
#include "Material/IR.h"
#include "Material/MaterialX.h"
#include "Material/NodeCatalog.h"
#include "Platform/ProcessNumber.h"
#include "Test/TestSkip.h"
#include "UI/Canvas.h"
#include "Undo/UndoHistory.h"

namespace
{
	constexpr f32 WIDTH_A = 300.0f;
	constexpr f32 WIDEST_CARD = 480.0f; // the range of NodeSettings::m_Width
	constexpr f32 WIDTH_B = 320.0f;
	constexpr f32 DEFAULT_WIDTH = 240.0f;
	constexpr u32 IMAGE_TEXTURE_SLOT_INPUT = 2; // the ImageTexture node's inputs: uv, scale, slot
	// The Scale input of the mock catalogue's Mapping node: a vector that starts at (1, 1, 1).
	constexpr u32 MAPPING_SCALE_INPUT = 3;

	// A folder name no other run uses: two runs at once must not delete each other's files.
	std::string UniqueTestFolder(const char* prefix)
	{
		const u64 ticks = static_cast<u64>(std::chrono::steady_clock::now().time_since_epoch().count());

		return std::string(prefix) + "_" + std::to_string(platform::CurrentProcessNumber()) + "_" + std::to_string(ticks);
	}

	// Removes a file when the scope ends, so a failed REQUIRE leaves nothing behind.
	struct ScopedFileRemoval
	{
		std::string m_Path;

		explicit ScopedFileRemoval(std::string path)
			: m_Path(std::move(path))
		{
			std::remove(m_Path.c_str());
		}

		~ScopedFileRemoval()
		{
			std::remove(m_Path.c_str());
		}

		ScopedFileRemoval(const ScopedFileRemoval&) = delete;
		ScopedFileRemoval& operator=(const ScopedFileRemoval&) = delete;
	};

	// One registry for all tests, built the way the application builds it.
	reflect::Registry& TestRegistry()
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

	ui::FieldEdit MakeFieldEdit(const char* path, size_t offset, const void* oldValue, const void* newValue, size_t size)
	{
		ui::FieldEdit edit;
		edit.m_FieldPath = path;
		edit.m_Offset = static_cast<u32>(offset);
		edit.m_OldBytes.assign(static_cast<const u8*>(oldValue), static_cast<const u8*>(oldValue) + size);

		edit.m_NewBytes.assign(static_cast<const u8*>(newValue), static_cast<const u8*>(newValue) + size);

		return edit;
	}

	ui::FieldEdit WidthEdit(f32 from, f32 to)
	{
		return MakeFieldEdit("m_Width", offsetof(editor::NodeSettings, m_Width), &from, &to, sizeof(f32));
	}

	ui::FieldEdit FlagEdit(const char* path, size_t offset, bool from, bool to)
	{
		return MakeFieldEdit(path, offset, &from, &to, sizeof(bool));
	}

	// Three "Math" nodes of an empty document, for the cases about links that close a cycle.
	struct MathNodes
	{
		std::unique_ptr<editor::IDocument> m_Document;
		u32 m_First = ui::INVALID_INDEX;
		u32 m_Second = ui::INVALID_INDEX;
		u32 m_Third = ui::INVALID_INDEX;
	};

	MathNodes MakeMathNodes(bool useGraph)
	{
		MathNodes nodes;
		nodes.m_Document = editor::MakeSceneWithBackend("empty", useGraph);
		REQUIRE(nodes.m_Document != nullptr);
		nodes.m_First = nodes.m_Document->AddNode(editor::FindNodeType("Math"), { .x = 0.0f, .y = 0.0f });
		nodes.m_Second = nodes.m_Document->AddNode(editor::FindNodeType("Math"), { .x = 300.0f, .y = 0.0f });

		nodes.m_Third = nodes.m_Document->AddNode(editor::FindNodeType("Math"), { .x = 600.0f, .y = 0.0f });

		return nodes;
	}

	u32 FirstOutput(const editor::IDocument& document, u32 node)
	{
		return document.View().m_Nodes[node].m_FirstSocket;
	}

	u32 InputAt(const editor::IDocument& document, u32 node, u32 input)
	{
		const ui::NodeRow row = document.View().m_Nodes[node];

		return row.m_FirstSocket + row.m_OutputCount + input;
	}

	// The index of the link from `outputSocket` to `inputSocket`, or ui::INVALID_INDEX.
	u32 FindLinkIndex(const editor::IDocument& document, u32 outputSocket, u32 inputSocket)
	{
		const ui::GraphView view = document.View();

		for (u32 link = 0; link < view.m_Links.size(); ++link)
		{
			if (view.m_Links[link].m_FromSocket == outputSocket &&
				view.m_Links[link].m_ToSocket == inputSocket)
			{
				return link;
			}
		}

		return ui::INVALID_INDEX;
	}

	bool HasLink(const editor::IDocument& document, u32 outputSocket, u32 inputSocket)
	{
		return FindLinkIndex(document, outputSocket, inputSocket) != ui::INVALID_INDEX;
	}

	// One mark per node of the view, set for the nodes in `nodes`.
	ui::SelectionBitset MarkNodes(const editor::IDocument& document, const std::vector<u32>& nodes)
	{
		ui::SelectionBitset marks;
		marks.Resize(static_cast<u32>(document.View().m_Nodes.size()));

		for (const u32 node : nodes)
		{
			marks.Set(node);
		}

		return marks;
	}

	std::unique_ptr<editor::MaterialDocument> MakePBR()
	{
		std::unique_ptr<editor::IDocument> scene = editor::MakeMaterialScene("pbr");

		return std::unique_ptr<editor::MaterialDocument>(static_cast<editor::MaterialDocument*>(scene.release()));
	}

	// The bytes of `value` at the end of `bytes`, to build an undo payload by hand.
	template <typename T>
	void AppendValueBytes(std::vector<u8>& bytes, const T& value)
	{
		const u8* const begin = reinterpret_cast<const u8*>(&value);
		bytes.insert(bytes.end(), begin, begin + sizeof(value));
	}

	// Applies one change of the document's own undo domain with `payload` on both sides, as a loaded history would.
	undo::UndoError ApplyDocumentPayload
	(
		editor::GraphDocument& document,
		editor::GraphDocumentOp op,
		size_t offset,
		std::span<const u8> payload
	)
	{
		undo::UndoHistory history = undo::CreateHistory();
		undo::ChangeDesc desc;
		desc.m_Domain = &editor::GRAPH_DOCUMENT_CHANGES;
		desc.m_Op = static_cast<u16>(op);
		desc.m_Offset = static_cast<u32>(offset);
		undo::RecordChange(history, desc, payload, payload);

		return editor::ApplyDocumentChange
		(
			const_cast<editor::DocumentTables*>(&document.Tables()), // the context the history binds
			history,
			history.m_Changes[0],
			undo::ApplyDirection::APPLY
		);
	}
} // namespace

TEST_CASE("DocumentFileRoundTripsThroughTheReflectedTypeTable")
{
	REQUIRE(editor::IsMaterialSceneAvailable());
	std::unique_ptr<editor::MaterialDocument> document = MakePBR();
	REQUIRE(document != nullptr);
	const reflect::Registry& registry = TestRegistry();
	REQUIRE(reflect::FindType(registry, "editor::DocumentFile") != nullptr);
	REQUIRE(reflect::FindType(registry, "editor::DocumentNode") != nullptr);

	const editor::DocumentFile original = editor::DescribeDocumentFile(*document);
	CHECK(original.m_Nodes.size() > 3);
	CHECK(!original.m_Links.empty());
	const std::string text = editor::WriteDocumentText(registry, original);
	REQUIRE(!text.empty());
	// the nested reflected struct is in the file
	CHECK(text.find("\"m_Settings\"") != std::string::npos);

	editor::DocumentFile parsed;
	std::string error;
	REQUIRE(editor::ReadDocumentText(registry, text, parsed, &error));
	CHECK(editor::WriteDocumentText(registry, parsed) == text);

	std::unique_ptr<editor::MaterialDocument> loaded = editor::BuildDocumentFromFile(parsed, "loaded", &error);
	REQUIRE(loaded != nullptr);
	CHECK(editor::WriteDocumentText(registry, editor::DescribeDocumentFile(*loaded)) == text);
	CHECK(!loaded->CanUndo()); // a loaded document starts with an empty history
}

TEST_CASE("DocumentFileKeepsNodeSettings")
{
	std::unique_ptr<editor::MaterialDocument> document = MakePBR();
	REQUIRE(document != nullptr);
	const reflect::Registry& registry = TestRegistry();
	const ui::SelectionBitset none;
	const ui::FieldEdit width = WidthEdit(DEFAULT_WIDTH, WIDTH_A);
	const ui::FieldEdit collapsed = FlagEdit("m_IsCollapsed", offsetof(editor::NodeSettings, m_IsCollapsed), false, true);

	const ui::FieldEdit edits[] = { width, collapsed };
	document->EditNodeFields(1, none, edits);
	CHECK(document->StoredNodeSettings(1).m_Width == WIDTH_A);
	CHECK(document->StoredNodeSettings(1).m_IsCollapsed);

	std::string error;
	const std::string text = editor::WriteDocumentText(registry, editor::DescribeDocumentFile(*document));
	editor::DocumentFile parsed;
	REQUIRE(editor::ReadDocumentText(registry, text, parsed, &error));
	std::unique_ptr<editor::MaterialDocument> loaded = editor::BuildDocumentFromFile(parsed, "loaded", &error);
	REQUIRE(loaded != nullptr);
	CHECK(loaded->StoredNodeSettings(1).m_Width == WIDTH_A);
	CHECK(loaded->StoredNodeSettings(1).m_IsCollapsed);
	CHECK(!loaded->StoredNodeSettings(0).m_IsCollapsed);
}

TEST_CASE("ANodeWidthTypedAsNotANumberIsNotStored")
{
	std::unique_ptr<editor::MaterialDocument> document = MakePBR();
	REQUIRE(document != nullptr);
	const ui::SelectionBitset none;
	const ui::FieldEdit width = WidthEdit(DEFAULT_WIDTH, std::numeric_limits<f32>::quiet_NaN());
	document->EditNodeFields(0, none, std::span<const ui::FieldEdit>(&width, 1));
	CHECK(document->StoredNodeSettings(0).m_Width == DEFAULT_WIDTH);
	CHECK(!document->CanUndo());
}

TEST_CASE("DocumentFileKeepsFrames")
{
	std::unique_ptr<editor::MaterialDocument> document = MakePBR();
	REQUIRE(document != nullptr);
	const reflect::Registry& registry = TestRegistry();
	const ui::SelectionBitset selection = { 1, 1 }; // one flag per node: nodes 0 and 1 selected
	const size_t frameCount = document->View().m_Frames.size();
	document->WrapInFrame(selection, "Kept frame");
	REQUIRE(document->View().m_Frames.size() == frameCount + 1);

	std::string error;
	const std::string text = editor::WriteDocumentText(registry, editor::DescribeDocumentFile(*document));
	editor::DocumentFile parsed;
	REQUIRE(editor::ReadDocumentText(registry, text, parsed, &error));
	std::unique_ptr<editor::MaterialDocument> loaded = editor::BuildDocumentFromFile(parsed, "loaded", &error);
	REQUIRE(loaded != nullptr);
	const ui::GraphView view = loaded->View();
	REQUIRE(view.m_Frames.size() == frameCount + 1);
	const ui::FrameRow& frame = view.m_Frames[frameCount];
	CHECK(std::string(frame.m_Title) == "Kept frame");
	CHECK(frame.m_Position.x == document->View().m_Frames[frameCount].m_Position.x);
	CHECK(frame.m_Position.y == document->View().m_Frames[frameCount].m_Position.y);
	CHECK(frame.m_Size.x == document->View().m_Frames[frameCount].m_Size.x);
	CHECK(frame.m_Size.y == document->View().m_Frames[frameCount].m_Size.y);
	CHECK(!loaded->CanUndo());
}

TEST_CASE("DocumentFileSavesAndLoadsAFile")
{
	std::unique_ptr<editor::MaterialDocument> document = MakePBR();
	REQUIRE(document != nullptr);
	const reflect::Registry& registry = TestRegistry();
	// A name of its own: two runs in one folder must not meet over the same file.
	const ScopedFileRemoval fileRemoval(UniqueTestFolder("document_tests_roundtrip") + ".prismdoc");
	const char* const path = fileRemoval.m_Path.c_str();
	std::string error;
	REQUIRE(editor::SaveDocumentFile(registry, *document, path, &error));
	std::unique_ptr<editor::MaterialDocument> loaded = editor::LoadDocumentFile(registry, path, &error);
	REQUIRE(loaded != nullptr);
	CHECK
	(
		editor::WriteDocumentText(registry, editor::DescribeDocumentFile(*loaded)) ==
		editor::WriteDocumentText(registry, editor::DescribeDocumentFile(*document))
	);

	std::remove(path);
	CHECK(editor::LoadDocumentFile(registry, path, &error) == nullptr); // gone: a read error, not a crash
	CHECK(!error.empty());
}

TEST_CASE("DocumentFileReadingFollowsTheJsonRules")
{
	const reflect::Registry& registry = TestRegistry();
	editor::DocumentFile file;
	std::string error;
	// Unknown keys are skipped, missing keys keep their defaults. The version and the type are the exception: a text
	// without them is refused (see the next case), so this one names both.
	REQUIRE(editor::ReadDocumentText
	(
		registry,
		R"({"m_Version":1,"m_Type":"material","m_Future":{"a":[1,2,3]},"m_Nodes":[{"m_Type":"MixColor","m_Other":7}]})",
		file,
		&error
	));

	REQUIRE(file.m_Nodes.size() == 1);
	CHECK(file.m_Nodes[0].m_Type == "MixColor");
	CHECK(file.m_Nodes[0].m_Settings.m_Width == DEFAULT_WIDTH);
	CHECK(file.m_Type == editor::DOCUMENT_TYPE_MATERIAL);
	// Truncated and malformed text is an error with a position, and the output object is untouched.
	editor::DocumentFile untouched;
	untouched.m_Nodes.resize(2);
	CHECK(!editor::ReadDocumentText(registry, R"({"m_Nodes":[{"m_Type":)", untouched, &error));
	CHECK(!error.empty());
	CHECK(untouched.m_Nodes.size() == 2);
}

TEST_CASE("DocumentFileReadingRefusesJsonThatIsNotADocument")
{
	const reflect::Registry& registry = TestRegistry();
	const char* const texts[] =
	{
		"{}",
		R"({"name":"another program","version":"1.0.0"})",
		R"({"m_Version":1})",
		R"({"m_Type":"material"})",
	};

	for (const char* text : texts)
	{
		CAPTURE(text);
		editor::DocumentFile untouched;
		untouched.m_Nodes.resize(2);
		std::string error;
		CHECK(!editor::ReadDocumentText(registry, text, untouched, &error));
		CHECK(!error.empty());
		CHECK(untouched.m_Nodes.size() == 2);
	}
}

TEST_CASE("DocumentFileValidationRejectsWhatCannotBeBuilt")
{
	std::unique_ptr<editor::MaterialDocument> document = MakePBR();
	REQUIRE(document != nullptr);
	const editor::DocumentFile good = editor::DescribeDocumentFile(*document);
	std::string error;
	CHECK(editor::ValidateDocumentFile(good, &error));

	editor::DocumentFile newer = good;
	newer.m_Version = editor::DOCUMENT_FILE_VERSION + 1;
	CHECK(!editor::ValidateDocumentFile(newer, &error));
	CHECK(error.find("version") != std::string::npos);

	editor::DocumentFile unknownType = good;
	unknownType.m_Nodes[0].m_Type = "NoSuchNode";
	CHECK(!editor::ValidateDocumentFile(unknownType, &error));
	CHECK(editor::BuildDocumentFromFile(unknownType, "x", &error) == nullptr);

	editor::DocumentFile badLink = good;
	badLink.m_Links.push_back
	(
		{
			.m_FromNode = 0,
			.m_FromOutput = 0,
			.m_ToNode = 9999,
			.m_ToInput = 0,
		}
	);

	CHECK(!editor::ValidateDocumentFile(badLink, &error));

	editor::DocumentFile badSocket = good;
	badSocket.m_Links.push_back
	(
		{
			.m_FromNode = 0,
			.m_FromOutput = 9999,
			.m_ToNode = 0,
			.m_ToInput = 0,
		}
	);

	CHECK(!editor::ValidateDocumentFile(badSocket, &error));

	editor::DocumentFile badValue = good;
	badValue.m_Values.push_back
	(
		{
			.m_Node = 0,
			.m_Input = 9999,
			.m_Value = {},
		}
	);

	CHECK(!editor::ValidateDocumentFile(badValue, &error));

	editor::DocumentFile otherType = good;
	otherType.m_Type = "scene";
	CHECK(!editor::ValidateDocumentFile(otherType, &error));
}

TEST_CASE("FieldEditsAreOneUndoStepPerDrag")
{
	std::unique_ptr<editor::MaterialDocument> document = MakePBR();
	REQUIRE(document != nullptr);
	const ui::SelectionBitset none;
	REQUIRE(!document->CanUndo());
	const ui::FieldEdit first = WidthEdit(DEFAULT_WIDTH, WIDTH_A);
	document->EditNodeFields(0, none, std::span<const ui::FieldEdit>(&first, 1));
	const ui::FieldEdit second = WidthEdit(WIDTH_A, WIDTH_B);
	document->EditNodeFields(0, none, std::span<const ui::FieldEdit>(&second, 1));
	CHECK(document->StoredNodeSettings(0).m_Width == WIDTH_B);
	CHECK(std::strcmp(document->UndoLabel(), "Edit Width") == 0);

	REQUIRE(document->Undo()); // both drag frames are one step back to the start
	CHECK(document->StoredNodeSettings(0).m_Width == DEFAULT_WIDTH);
	CHECK(!document->CanUndo());
	REQUIRE(document->Redo());
	CHECK(document->StoredNodeSettings(0).m_Width == WIDTH_B);
	CHECK(std::strcmp(document->RedoLabel(), "") == 0);
}

TEST_CASE("UndoPutsTheDefaultNodeWidthBack")
{
	for (const bool useGraph : { true, false })
	{
		std::unique_ptr<editor::IDocument> document = editor::MakeSceneWithBackend("empty", useGraph);
		REQUIRE(document != nullptr);
		REQUIRE(document->AddNode(0, { 0.0f, 0.0f }) == 0);
		REQUIRE(document->View().m_Nodes[0].m_Width == 0.0f); // 0 stands for the default width
		const ui::SelectionBitset none;
		const ui::FieldEdit collapse = FlagEdit("m_IsCollapsed", offsetof(editor::NodeSettings, m_IsCollapsed), false, true);

		document->EditNodeFields(0, none, std::span<const ui::FieldEdit>(&collapse, 1));
		CHECK(document->View().m_Nodes[0].m_Width == 0.0f); // another field leaves the width alone
		document->EndCoalescing();
		const ui::FieldEdit width = WidthEdit(DEFAULT_WIDTH, WIDTH_A);
		document->EditNodeFields(0, none, std::span<const ui::FieldEdit>(&width, 1));
		CHECK(document->View().m_Nodes[0].m_Width == WIDTH_A);
		REQUIRE(document->Undo());
		CHECK(document->View().m_Nodes[0].m_Width == 0.0f);
		REQUIRE(document->Redo());
		CHECK(document->View().m_Nodes[0].m_Width == WIDTH_A);
		REQUIRE(document->Undo());
		REQUIRE(document->Undo()); // the collapse
		CHECK(document->View().m_Nodes[0].m_Width == 0.0f);
	}
}

TEST_CASE("SocketValueDragUndoesToTheValueBeforeIt")
{
	std::unique_ptr<editor::MaterialDocument> document = MakePBR();
	REQUIRE(document != nullptr);
	REQUIRE(!document->View().m_Sockets.empty());
	const f32 start = document->View().m_Sockets[0].m_Value;

	// Frames of one drag whose values differ from the frame before in other bytes of the float.
	for (const f32 value : { start + 1.0f, start + 1.0000001f, start + 1.0000002f, start + 2.5f, start + 0.1f })
	{
		document->SetSocketValue(0, value);
	}

	const f32 end = document->View().m_Sockets[0].m_Value;
	REQUIRE(document->Undo());
	CHECK(document->View().m_Sockets[0].m_Value == start);
	CHECK(!document->CanUndo());
	REQUIRE(document->Redo());
	CHECK(document->View().m_Sockets[0].m_Value == end);
}

// Zero and minus zero are one value to a user, but two texts in a file, whose hash the undo file keeps.
TEST_CASE("ATypedMinusZeroIsStoredAsZero")
{
	std::unique_ptr<editor::MaterialDocument> document = MakePBR();
	REQUIRE(document != nullptr);
	REQUIRE(!document->View().m_Sockets.empty());
	document->SetSocketValue(0, 5.0f);
	document->SetSocketValue(0, -0.0f);
	CHECK(document->View().m_Sockets[0].m_Value == 0.0f);
	CHECK_FALSE(std::signbit(document->View().m_Sockets[0].m_Value));

	document->SetSocketColor
	(
		0,
		{
			.r = 0.5f,
			.g = -0.0f,
			.b = 0.5f,
			.a = 1.0f,
		}
	);

	CHECK_FALSE(std::signbit(document->View().m_Sockets[0].m_Color.g));
}

// The clipboard may hold the text of another program or of an older editor.
TEST_CASE("APastedMinusZeroIsStoredAsZero")
{
	std::unique_ptr<editor::MaterialDocument> document = MakePBR();
	REQUIRE(document != nullptr);
	editor::NodeInsertion insertion;
	insertion.m_Nodes.resize(1);
	insertion.m_Nodes[0].m_NodeTypeIndex = material::FindNodeType(editor::MaterialCatalogue(), "Add");
	insertion.m_Values.push_back
	(
		{
			.m_Value = -0.0f,
			.m_Color =
			{
				.r = 0.5f,
				.g = -0.0f,
				.b = 0.5f,
				.a = 1.0f,
			},
			.m_Vector = { 1.0f, -0.0f },
		}
	);

	const editor::InsertionResult added = document->InsertNodes(insertion, editor::PASTE_STEP_LABEL);
	REQUIRE(added.m_Nodes.size() == 1);
	const ui::NodeRow node = document->View().m_Nodes[added.m_Nodes[0]];
	const ui::SocketRow input = document->View().m_Sockets[node.m_FirstSocket + node.m_OutputCount];
	CHECK_FALSE(std::signbit(input.m_Value));
	CHECK_FALSE(std::signbit(input.m_Color.g));
	CHECK_FALSE(std::signbit(input.m_Vector[1]));
	CHECK(input.m_Color.r == 0.5f);
	CHECK(input.m_Vector[0] == 1.0f);
}

TEST_CASE("SocketColorDragIsOneUndoStep")
{
	std::unique_ptr<editor::MaterialDocument> document = MakePBR();
	REQUIRE(document != nullptr);
	REQUIRE(!document->View().m_Sockets.empty());
	const ui::ColorRGBA start = document->View().m_Sockets[0].m_Color;

	for (const f32 red : { 0.1f, 0.25f, 0.2500001f, 0.75f })
	{
		document->SetSocketColor
		(
			0,
			{
				.r = red,
				.g = 0.5f,
				.b = red * 0.5f,
				.a = 1.0f,
			}
		);
	}

	const ui::ColorRGBA end = document->View().m_Sockets[0].m_Color;
	REQUIRE(document->Undo());
	CHECK(document->View().m_Sockets[0].m_Color == start);
	CHECK(!document->CanUndo());
	REQUIRE(document->Redo());
	CHECK(document->View().m_Sockets[0].m_Color == end);

	document->EndCoalescing(); // the mouse button went up: the next pick is a step of its own
	document->SetSocketColor(0, start);
	REQUIRE(document->Undo());
	CHECK(document->View().m_Sockets[0].m_Color == end);
}

TEST_CASE("ANonFiniteSocketColorIsIgnoredAndRecordsNoStep")
{
	std::unique_ptr<editor::MaterialDocument> document = MakePBR();
	REQUIRE(document != nullptr);
	REQUIRE(!document->View().m_Sockets.empty());
	const ui::ColorRGBA start = document->View().m_Sockets[0].m_Color;
	const f32 notANumber = std::numeric_limits<f32>::quiet_NaN();
	const f32 infinity = std::numeric_limits<f32>::infinity();

	document->SetSocketColor
	(
		0,
		{
			.r = notANumber,
			.g = 0.5f,
			.b = 0.5f,
			.a = 1.0f,
		}
	);

	document->SetSocketColor
	(
		0,
		{
			.r = 0.5f,
			.g = infinity,
			.b = 0.5f,
			.a = 1.0f,
		}
	);

	CHECK(document->View().m_Sockets[0].m_Color == start);
	CHECK(!document->CanUndo());
}

TEST_CASE("AMockDocumentIgnoresANonFiniteSocketColorAndRecordsNoStep")
{
	editor::MockDocument document("non-finite colour");
	const u32 node = document.AddNode(editor::FindNodeType("Math"), { .x = 0.0f, .y = 0.0f });
	REQUIRE(node != ui::INVALID_INDEX);
	document.ResetHistory();
	const u32 socket = FirstOutput(document, node);
	const ui::ColorRGBA start = document.View().m_Sockets[socket].m_Color;
	const f32 notANumber = std::numeric_limits<f32>::quiet_NaN();
	const f32 infinity = std::numeric_limits<f32>::infinity();

	document.SetSocketColor
	(
		socket,
		{
			.r = notANumber,
			.g = 0.5f,
			.b = 0.5f,
			.a = 1.0f,
		}
	);

	document.SetSocketColor
	(
		socket,
		{
			.r = 0.5f,
			.g = 0.5f,
			.b = 0.5f,
			.a = infinity,
		}
	);

	CHECK(document.View().m_Sockets[socket].m_Color == start);
	CHECK(!document.CanUndo());
}

TEST_CASE("AMockDocumentRefusesALinkToASocketNoNodeOwns")
{
	editor::MockDocument document("orphan socket");
	const u32 first = document.AddNode(editor::FindNodeType("Math"), { .x = 0.0f, .y = 0.0f });
	const u32 second = document.AddNode(editor::FindNodeType("Math"), { .x = 300.0f, .y = 0.0f });
	REQUIRE(first != ui::INVALID_INDEX);
	REQUIRE(second != ui::INVALID_INDEX);

	// a damaged document: one more socket that no node row names, the same type as an input so the types fit
	std::vector<ui::SocketRow>& sockets = document.Rows().m_Sockets;
	const ui::SocketRow inputRow = sockets[InputAt(document, second, 0)];
	const ui::SocketRow outputRow = sockets[FirstOutput(document, first)];
	sockets.push_back(inputRow);
	const u32 orphanInput = static_cast<u32>(sockets.size() - 1);
	sockets.push_back(outputRow);
	const u32 orphanOutput = static_cast<u32>(sockets.size() - 1);
	const size_t linkCount = document.View().m_Links.size();

	// each orphan on the side its own direction allows, so the refusal comes from the missing owner and not from the direction
	CHECK(!document.Connect(FirstOutput(document, first), orphanInput));
	CHECK(!document.Connect(orphanOutput, InputAt(document, second, 0)));
	CHECK(document.View().m_Links.size() == linkCount);

	// the sockets that nodes own still link
	CHECK(document.Connect(FirstOutput(document, first), InputAt(document, second, 0)));
}

TEST_CASE("FieldEditsOfDifferentFieldsAreSeparateSteps")
{
	std::unique_ptr<editor::MaterialDocument> document = MakePBR();
	REQUIRE(document != nullptr);
	const ui::SelectionBitset none;
	const ui::FieldEdit width = WidthEdit(DEFAULT_WIDTH, WIDTH_A);
	const ui::FieldEdit collapse = FlagEdit("m_IsCollapsed", offsetof(editor::NodeSettings, m_IsCollapsed), false, true);

	document->EditNodeFields(0, none, std::span<const ui::FieldEdit>(&width, 1));
	document->EditNodeFields(0, none, std::span<const ui::FieldEdit>(&collapse, 1));
	CHECK(std::strcmp(document->UndoLabel(), "Edit Is Collapsed") == 0);
	REQUIRE(document->Undo());
	CHECK(!document->StoredNodeSettings(0).m_IsCollapsed);
	CHECK(document->StoredNodeSettings(0).m_Width == WIDTH_A);
	REQUIRE(document->Undo());
	CHECK(document->StoredNodeSettings(0).m_Width == DEFAULT_WIDTH);
	CHECK(!document->Undo());
}

TEST_CASE("FlagEditsReachTheSelectionAndActiveIsExclusive")
{
	std::unique_ptr<editor::MaterialDocument> document = MakePBR();
	REQUIRE(document != nullptr);
	const u32 nodeCount = static_cast<u32>(document->View().m_Nodes.size());
	REQUIRE(nodeCount >= 3);
	ui::SelectionBitset selection;
	selection.Resize(nodeCount);
	selection.Set(0);
	selection.Set(2);

	const ui::FieldEdit bypass = FlagEdit("m_IsBypassed", offsetof(editor::NodeSettings, m_IsBypassed), false, true);

	document->EditNodeFields(0, selection, std::span<const ui::FieldEdit>(&bypass, 1));
	CHECK(document->StoredNodeSettings(0).m_IsBypassed);
	CHECK(!document->StoredNodeSettings(1).m_IsBypassed);
	CHECK(document->StoredNodeSettings(2).m_IsBypassed);
	REQUIRE(document->Undo()); // one step undoes the whole selection
	CHECK(!document->StoredNodeSettings(0).m_IsBypassed);
	CHECK(!document->StoredNodeSettings(2).m_IsBypassed);

	const ui::SelectionBitset none;
	const ui::FieldEdit makeFirstActive =
		FlagEdit(editor::ACTIVE_FIELD_PATH, offsetof(editor::NodeSettings, m_IsActive), false, true);

	document->EditNodeFields(0, none, std::span<const ui::FieldEdit>(&makeFirstActive, 1));
	document->EditNodeFields(1, none, std::span<const ui::FieldEdit>(&makeFirstActive, 1));
	CHECK(!document->StoredNodeSettings(0).m_IsActive); // moving the flag cleared the old holder
	CHECK(document->StoredNodeSettings(1).m_IsActive);
	REQUIRE(document->Undo()); // and undo gives it back
	CHECK(document->StoredNodeSettings(0).m_IsActive);
	CHECK(!document->StoredNodeSettings(1).m_IsActive);
}

TEST_CASE("NodeFieldChangesStoreOnlyTheChangedBytes")
{
	// A plan over plain rows (no document): the arena holds old and new bytes of the one field and nothing else.
	std::vector<ui::NodeRow> rows(3);

	for (ui::NodeRow& row : rows)
	{
		row.m_Width = DEFAULT_WIDTH;
	}

	const u32 live[] = { 0, 1, 2 };
	const ui::FieldEdit edit = WidthEdit(DEFAULT_WIDTH, WIDTH_A);
	editor::NodeFieldChanges changes =
		editor::PlanNodeFieldChanges(rows, live, 1, std::span<const u32>(), std::span<const ui::FieldEdit>(&edit, 1));

	REQUIRE(changes.m_Changes.size() == 1);
	CHECK(changes.m_Bytes.size() == 2 * sizeof(f32));
	CHECK(changes.m_Changes[0].m_Offset == offsetof(editor::NodeSettings, m_Width));
	editor::ApplyNodeFieldChanges(rows, changes, true);
	CHECK((rows[1].m_Width == WIDTH_A && rows[0].m_Width == DEFAULT_WIDTH));
	editor::ApplyNodeFieldChanges(rows, changes, false);
	CHECK(rows[1].m_Width == DEFAULT_WIDTH);
	// An edit that changes nothing plans nothing.
	const ui::FieldEdit same = WidthEdit(DEFAULT_WIDTH, DEFAULT_WIDTH);
	CHECK(editor::PlanNodeFieldChanges(rows, live, 1, std::span<const u32>(), std::span<const ui::FieldEdit>(&same, 1))
			  .m_Changes.empty());
}

TEST_CASE("OnlyFlagFieldsReachTheSelection")
{
	std::vector<ui::NodeRow> rows(3);

	for (ui::NodeRow& row : rows)
	{
		row.m_Width = DEFAULT_WIDTH;
	}

	const u32 live[] = { 0, 1, 2 };
	const u32 selected[] = { 0, 1, 2 };
	// A one-byte edit inside the width field is not a flag: it changes the target node only.
	constexpr u8 NEW_BYTE = 0x01;
	ui::FieldEdit byteEdit;
	byteEdit.m_FieldPath = "m_Width";
	byteEdit.m_Offset = static_cast<u32>(offsetof(editor::NodeSettings, m_Width));
	byteEdit.m_NewBytes.assign(1, NEW_BYTE);
	const editor::NodeFieldChanges plain =
		editor::PlanNodeFieldChanges(rows, live, 1, selected, std::span<const ui::FieldEdit>(&byteEdit, 1));

	CHECK(plain.m_Changes.size() == 1);
	// The same size at a flag offset still reaches the whole selection.
	const ui::FieldEdit bypass = FlagEdit("m_IsBypassed", offsetof(editor::NodeSettings, m_IsBypassed), false, true);
	const editor::NodeFieldChanges flag =
		editor::PlanNodeFieldChanges(rows, live, 1, selected, std::span<const ui::FieldEdit>(&bypass, 1));

	CHECK(flag.m_Changes.size() == 3);
}

TEST_CASE("TwoMaterialDocumentsNeverShareAResultVersion")
{
	const std::unique_ptr<editor::IDocument> first = editor::MakeScene("pbr");
	const std::unique_ptr<editor::IDocument> second = editor::MakeScene("pbr");
	REQUIRE(first != nullptr);
	REQUIRE(second != nullptr);
	first->Update();
	second->Update();
	REQUIRE(first->Material()->m_Version != 0);
	REQUIRE(second->Material()->m_Version != 0);
	CHECK(first->Material()->m_Version != second->Material()->m_Version);
}

// The opacity is a parameter, so its value edit keeps the shader text; the previews still have to switch between their
// opaque and their blended pipeline, so the version moves when the value leaves or reaches 1.
TEST_CASE("AnOpacityEditThatChangesHowTheSurfaceCoversGivesANewResultVersion")
{
	const std::unique_ptr<editor::MaterialDocument> document = editor::MakeNewMaterialDocument();
	REQUIRE(document != nullptr);
	constexpr u32 SURFACE_NODE = 0;
	const auto setOpacity = [&](f32 opacity)
	{
		document->SetInputValue(SURFACE_NODE, "geometry_opacity", opacity);
		document->Update();

		return *document->Material();
	};

	const editor::MaterialResult opaque = setOpacity(1.0f);
	CHECK(opaque.m_AlphaMode == render::AlphaMode::OPAQUE_SURFACE);
	const editor::MaterialResult partly = setOpacity(0.3f);
	CHECK(partly.m_AlphaMode == render::AlphaMode::BLEND);
	CHECK(partly.m_Hlsl == opaque.m_Hlsl);
	CHECK(partly.m_Version != opaque.m_Version);
	const editor::MaterialResult less = setOpacity(0.2f);
	CHECK(less.m_Version == partly.m_Version); // still blended: a value edit only
	CHECK(setOpacity(1.0f).m_AlphaMode == render::AlphaMode::OPAQUE_SURFACE);
}

TEST_CASE("PreviewTitleNamesALastGoodCompileOnlyWhenThereIsOne")
{
	REQUIRE(editor::IsMaterialSceneAvailable());
	// The scene whose output was never linked has not compiled once.
	const std::unique_ptr<editor::IDocument> unlinked = editor::MakeMaterialScene("pbr_error");
	REQUIRE(unlinked != nullptr);
	unlinked->Update();
	REQUIRE(!unlinked->Material()->m_IsOk);
	CHECK(!editor::HasGoodCompile(*unlinked->Material()));
	CHECK(std::string(editor::MaterialPreviewTitle(*unlinked->Material())) == "material (does not compile)");

	const std::unique_ptr<editor::MaterialDocument> document = MakePBR();
	REQUIRE(document != nullptr);
	document->Update();
	REQUIRE(document->Material()->m_IsOk);
	CHECK(std::string(editor::MaterialPreviewTitle(*document->Material())) == "material result");

	// Unlink the material output (the scene's active node): the compile fails and the earlier result stays.
	const ui::GraphView view = document->View();
	u32 outputLink = static_cast<u32>(view.m_Links.size());

	for (const ui::NodeRow& node : view.m_Nodes)
	{
		if ((node.m_Flags & ui::NODE_ACTIVE) == 0)
		{
			continue;
		}

		const u32 socketEnd = node.m_FirstSocket + node.m_OutputCount + node.m_InputCount;

		for (u32 link = 0; link < view.m_Links.size(); ++link)
		{
			if (view.m_Links[link].m_ToSocket >= node.m_FirstSocket &&
				view.m_Links[link].m_ToSocket < socketEnd)
			{
				outputLink = link;
			}
		}
	}

	REQUIRE(outputLink < view.m_Links.size());
	document->Disconnect(outputLink);
	document->Update();
	REQUIRE(!document->Material()->m_IsOk);
	CHECK(std::string(editor::MaterialPreviewTitle(*document->Material())) == "material (last good compile)");
}

TEST_CASE("AnEmptyGraphShowsAHintAndNotACompileError")
{
	REQUIRE(editor::IsMaterialSceneAvailable());
	const std::unique_ptr<editor::MaterialDocument> document = editor::MakeEmptyMaterialDocument();
	REQUIRE(document != nullptr);
	document->Update();
	REQUIRE(document->Material()->m_IsEmptyGraph);
	CHECK(std::string(editor::MaterialPreviewTitle(*document->Material())) == editor::EMPTY_GRAPH_HINT);
	CHECK
	(
		std::string(editor::MaterialGPUPreviewTitle(*document->Material(), render::MaterialProgramState::EMPTY, false)) ==
		editor::EMPTY_GRAPH_HINT
	);
}

// The stress scene in the Viewport says nothing about the document: no hint to add a surface node over it.
TEST_CASE("TheStressPictureDoesNotCarryTheHintOfAnEmptyGraph")
{
	constexpr render::MaterialProgramState NO_PROGRAM = render::MaterialProgramState::EMPTY;
	editor::MaterialResult result;
	result.m_IsEmptyGraph = true;
	CHECK(std::string(editor::ViewportPictureTitle(&result, NO_PROGRAM, false, false)) == editor::EMPTY_GRAPH_HINT);
	CHECK(std::string(editor::ViewportPictureTitle(&result, NO_PROGRAM, false, true)) == editor::RENDERER_PICTURE_TITLE);
	CHECK(std::string(editor::ViewportPictureTitle(nullptr, NO_PROGRAM, false, false)) == editor::RENDERER_PICTURE_TITLE);
}

TEST_CASE("MaterialGpuPreviewWordsCoverEveryProgramState")
{
	editor::MaterialResult result;
	result.m_IsOk = true;
	CHECK
	(
		std::string(editor::MaterialGPUPreviewTitle(result, render::MaterialProgramState::EMPTY, false)) == "material result"
	);

	CHECK
	(
		std::string(editor::MaterialGPUPreviewTitle(result, render::MaterialProgramState::COMPILING, false)) ==
		"shader compiling"
	);

	CHECK(std::string(editor::MaterialGPUPreviewTitle(result, render::MaterialProgramState::READY, true)) == "material result");

	CHECK(std::string(editor::MaterialGPUPreviewTitle(result, render::MaterialProgramState::FAILED, false)) == "shader failed");

	CHECK
	(
		std::string(editor::MaterialGPUPreviewTitle(result, render::MaterialProgramState::FAILED, true)) ==
		"shader failed (showing the last good one)"
	);

	editor::MaterialResult compiled;
	compiled.m_Version = 1;
	CHECK
	(
		std::string(editor::MaterialPlaceholderFooter(&compiled, render::MaterialProgramState::EMPTY)) ==
		"CPU placeholder (no GPU preview available)"
	);

	CHECK
	(
		std::string(editor::MaterialPlaceholderFooter(&compiled, render::MaterialProgramState::COMPILING)) ==
		"CPU placeholder (shader compiling)"
	);

	CHECK
	(
		std::string(editor::MaterialPlaceholderFooter(&compiled, render::MaterialProgramState::READY)) ==
		"CPU placeholder (no GPU preview available)"
	);

	CHECK
	(
		std::string(editor::MaterialPlaceholderFooter(&compiled, render::MaterialProgramState::FAILED)) ==
		"CPU placeholder (shader failed)"
	);

	// a graph that is not a material says so instead of blaming the GPU
	CHECK
	(
		std::string(editor::MaterialPlaceholderFooter(nullptr, render::MaterialProgramState::EMPTY)) ==
		"Not a material graph: no material preview"
	);

	// a graph that never compiled has no shader to preview: no words about the GPU preview
	const editor::MaterialResult neverCompiled;
	CHECK(std::string(editor::MaterialPlaceholderFooter(&neverCompiled, render::MaterialProgramState::EMPTY)).empty());
}

TEST_CASE("MockDocumentAppliesFieldEdits")
{
	std::unique_ptr<editor::IDocument> mock = editor::MakeSceneWithBackend("showcase", false);
	REQUIRE(mock != nullptr);
	const ui::SelectionBitset none;
	REQUIRE(mock->View().m_Nodes[0].m_Width == 0.0f); // 0 stands for the default width
	const ui::FieldEdit edit = WidthEdit(DEFAULT_WIDTH, WIDTH_A);
	mock->EditNodeFields(0, none, std::span<const ui::FieldEdit>(&edit, 1));
	CHECK(mock->View().m_Nodes[0].m_Width == WIDTH_A);
	REQUIRE(mock->Undo());
	CHECK(mock->View().m_Nodes[0].m_Width == 0.0f);
}

TEST_CASE("MockDocumentDragIsOneUndoStep")
{
	std::unique_ptr<editor::IDocument> mock = editor::MakeSceneWithBackend("showcase", false);
	REQUIRE(mock != nullptr);
	REQUIRE(!mock->View().m_Sockets.empty());
	REQUIRE(!mock->CanUndo());
	const f32 start = mock->View().m_Sockets[0].m_Value;

	for (const f32 value : { start + 1.0f, start + 2.0f, start + 3.0f })
	{
		mock->SetSocketValue(0, value);
	}

	CHECK(mock->View().m_Sockets[0].m_Value == start + 3.0f);
	REQUIRE(mock->Undo()); // all frames of the drag are one step
	CHECK(mock->View().m_Sockets[0].m_Value == start);
	CHECK(!mock->CanUndo());
}

// A cancelled drag reports its starting value again, and a drag may also simply end there: neither is an edit.
TEST_CASE("AValueDragThatEndsOnItsStartLeavesNoUndoStepInBothDocuments")
{
	for (const bool useGraph : { false, true })
	{
		CAPTURE(useGraph);
		std::unique_ptr<editor::IDocument> document = editor::MakeSceneWithBackend("empty", useGraph);
		REQUIRE(document != nullptr);
		const u32 node = document->AddNode(editor::FindNodeType("Mapping"), { .x = 0.0f, .y = 0.0f });
		const ui::NodeRow row = document->View().m_Nodes[node];
		const u32 scale = row.m_FirstSocket + row.m_OutputCount + MAPPING_SCALE_INPUT;
		const auto component = [&](u32 index) { return document->View().m_Sockets[scale].m_Vector[index]; };

		const auto stepCount = [&]() { return undo::StepCount(*document->History()); };

		document->SetSocketComponent(scale, 0, 4.0f);
		document->EndCoalescing();
		REQUIRE(document->Undo()); // leaves a branch for Redo
		document->MarkSaved();
		const u32 steps = stepCount();

		// Frames that differ in different bytes of the float, so the step holds more than one patch.
		for (const f32 value : { 2.0f, 2.0000002f, 3.5f, 1.0f })
		{
			document->SetSocketComponent(scale, 1, value);
		}

		CHECK(stepCount() == steps + 1);
		document->EndCoalescing();
		CHECK(stepCount() == steps);
		CHECK(component(1) == 1.0f);
		CHECK(!document->IsModified());
		REQUIRE(document->Redo()); // the branch from before the drag
		CHECK(component(0) == 4.0f);

		document->SetSocketComponent(scale, 1, 2.0f);
		document->SetSocketComponent(scale, 1, 3.0f);
		document->EndCoalescing();
		CHECK(stepCount() == steps + 1); // a drag that ends elsewhere stays
		REQUIRE(document->Undo());
		CHECK(component(1) == 1.0f);
	}
}

TEST_CASE("ResetToDefaultIsOneUndoStepInBothDocuments")
{
	for (const bool useGraph : { false, true })
	{
		CAPTURE(useGraph);
		std::unique_ptr<editor::IDocument> document = editor::MakeSceneWithBackend("empty", useGraph);
		REQUIRE(document != nullptr);
		const u32 node = document->AddNode(editor::FindNodeType("Principled BSDF"), { .x = 0.0f, .y = 0.0f });

		const ui::NodeRow row = document->View().m_Nodes[node];
		const u32 baseColor = row.m_FirstSocket + row.m_OutputCount;
		const u32 metallic = baseColor + 1;
		const u32 sockets[] = { baseColor, metallic };
		const ui::ColorRGBA declaredColor = document->View().m_Sockets[baseColor].m_Color;
		const ui::ColorRGBA red =
		{
			.r = 1.0f,
			.g = 0.0f,
			.b = 0.0f,
			.a = 1.0f,
		};

		CHECK(!editor::CanResetSocket(*document, document->View(), metallic));
		CHECK(!editor::CanResetSocket(*document, document->View(), row.m_FirstSocket)); // an output
		document->SetSocketValue(metallic, 0.7f);
		document->SetSocketColor(baseColor, red);
		document->EndCoalescing();
		CHECK(editor::CanResetSocket(*document, document->View(), metallic));
		CHECK(editor::CanResetSocket(*document, document->View(), baseColor));

		document->ResetSocketsToDefault(sockets);
		CHECK(document->View().m_Sockets[metallic].m_Value == 0.0f);
		CHECK(document->View().m_Sockets[baseColor].m_Color == declaredColor);
		const u32 revision = document->Revision();
		document->ResetSocketsToDefault(sockets); // nothing left to reset: no change, no step
		CHECK(document->Revision() == revision);

		REQUIRE(document->Undo()); // one step brings both back
		CHECK(document->View().m_Sockets[metallic].m_Value == 0.7f);
		CHECK(document->View().m_Sockets[baseColor].m_Color == red);
	}
}

TEST_CASE("ANodeAddedForADroppedLinkIsOneUndoStepInBothDocuments")
{
	for (const bool useGraph : { false, true })
	{
		CAPTURE(useGraph);
		std::unique_ptr<editor::IDocument> document = editor::MakeSceneWithBackend("empty", useGraph);
		REQUIRE(document != nullptr);
		const u32 value = document->AddNode(editor::FindNodeType("Value"), { .x = 0.0f, .y = 0.0f });
		const u32 output = document->View().m_Nodes[value].m_FirstSocket;
		const size_t nodeCount = document->View().m_Nodes.size();

		const u32 added = document->AddLinkedNode(editor::FindNodeType("Principled BSDF"), { .x = 300.0f, .y = 0.0f }, output);

		REQUIRE(added != ui::INVALID_INDEX);
		REQUIRE(document->View().m_Links.size() == 1);
		CHECK(document->View().m_Links[0].m_FromSocket == output);

		REQUIRE(document->Undo()); // one step takes the node and its link
		CHECK(document->View().m_Nodes.size() == nodeCount);
		CHECK(document->View().m_Links.empty());
		REQUIRE(document->Redo());
		CHECK(document->View().m_Nodes.size() == nodeCount + 1);
		CHECK(document->View().m_Links.size() == 1);
	}
}

TEST_CASE("TheResettableInputsOfANodeAreThoseThatCanResetAcceptsOneByOne")
{
	for (const bool useGraph : { true, false })
	{
		CAPTURE(useGraph);
		std::unique_ptr<editor::IDocument> document = editor::MakeSceneWithBackend("material", useGraph);
		REQUIRE(document != nullptr);
		// Change the number (or the x of a vector) of every input, linked ones too.
		const u32 socketCount = static_cast<u32>(document->View().m_Sockets.size());

		for (u32 socket = 0; socket < socketCount; ++socket)
		{
			document->SetSocketValue(socket, ui::SocketComponent(document->View().m_Sockets[socket], 0) + 1.0f);
		}

		const ui::GraphView view = document->View();
		u32 linkedCount = 0;
		u32 resettableCount = 0;

		for (u32 node = 0; node < view.m_Nodes.size(); ++node)
		{
			const ui::NodeRow& row = view.m_Nodes[node];
			const std::vector<u8> linked = editor::FindLinkedInputs(view, node);
			REQUIRE(linked.size() == row.m_InputCount);
			std::vector<u32> expected;

			for (u32 input = 0; input < row.m_InputCount; ++input)
			{
				const u32 socket = row.m_FirstSocket + row.m_OutputCount + input;
				bool isLinked = false;

				for (const ui::LinkRow& link : view.m_Links)
				{
					isLinked = isLinked || link.m_ToSocket == socket;
				}

				CHECK((linked[input] != 0) == isLinked);
				linkedCount += isLinked ? 1 : 0;

				if (editor::CanResetSocket(*document, view, socket))
				{
					expected.push_back(socket);
				}
			}

			CHECK(editor::FindResettableInputs(*document, view, node, linked) == expected);
			resettableCount += static_cast<u32>(expected.size());
		}

		CHECK((linkedCount > 0 && resettableCount > 0)); // both answers were met
	}
}

TEST_CASE("MockDocumentRefusesAnUnknownNodeType")
{
	std::unique_ptr<editor::IDocument> mock = editor::MakeSceneWithBackend("empty", false);
	REQUIRE(mock != nullptr);
	const size_t nodeCount = mock->View().m_Nodes.size();
	// what FindNodeType gives for a misspelt name
	CHECK(mock->AddNode(ui::INVALID_INDEX, { 0.0f, 0.0f }) == ui::INVALID_INDEX);

	CHECK(mock->AddNode(0xfffffu, { 0.0f, 0.0f }) == ui::INVALID_INDEX);
	CHECK(mock->View().m_Nodes.size() == nodeCount);
}

TEST_CASE("AMockDocumentAnswersAnInvalidTypeIndexForANodeItDoesNotHave")
{
	editor::MockDocument document("no nodes");
	CHECK(document.NodeTypeIndex(0) == ui::INVALID_INDEX);
	CHECK(document.NodeTypeIndex(0xfffffu) == ui::INVALID_INDEX);

	const u32 math = editor::FindNodeType("Math");
	const u32 node = document.AddNode(math, { 0.0f, 0.0f });
	REQUIRE(node != ui::INVALID_INDEX);
	CHECK(document.NodeTypeIndex(node) == math);
	CHECK(document.NodeTypeIndex(node + 1) == ui::INVALID_INDEX);

	std::unique_ptr<editor::IDocument> graph = editor::MakeSceneWithBackend("empty", true);
	REQUIRE(graph != nullptr);
	CHECK(graph->NodeTypeIndex(0) == ui::INVALID_INDEX);
	CHECK(graph->NodeTypeIndex(0xfffffu) == ui::INVALID_INDEX);
}

// ------------------------------------------------------------------------------- saves, load diagnostics, history
namespace
{
	// A folder under the working directory that no other test uses; removed by the test.
	const std::string ATOMIC_SAVE_FOLDER = UniqueTestFolder("document_tests_atomic");
	const std::string ATOMIC_SAVE_PATH = ATOMIC_SAVE_FOLDER + "/atomic.prismdoc";

	std::string ReadTextFile(const char* path)
	{
		std::string text;
		std::FILE* file = std::fopen(path, "rb");

		if (file == nullptr)
		{
			return text;
		}

		char buffer[4096];
		size_t count = 0;

		while ((count = std::fread(buffer, 1, sizeof(buffer), file)) > 0)
		{
			text.append(buffer, count);
		}

		std::fclose(file);

		return text;
	}

	// A save makes a new temporary file and renames it over the target. Windows refuses to replace a read-only file;
	// other systems refuse a new file in a folder without write permission.
	void SetSaveBlocked(const std::filesystem::path& target, bool isBlocked)
	{
#if defined(_WIN32)
		const std::filesystem::path& locked = target;
#else
		const std::filesystem::path locked = target.parent_path();
#endif
		const std::filesystem::perms writeBits =
			std::filesystem::perms::owner_write | std::filesystem::perms::group_write | std::filesystem::perms::others_write;
		std::error_code ignored; // nothing to unlock before the first save
		std::filesystem::permissions
		(
			locked,
			writeBits,
			isBlocked ? std::filesystem::perm_options::remove : std::filesystem::perm_options::add,
			ignored
		);
	}

	bool CanBlockSaves()
	{
#if defined(_WIN32)
		return true;
#else
		return geteuid() != 0; // root writes in spite of the permissions
#endif
	}

	// The save-that-cannot-finish checks did not run (root writes in spite of the permissions): the log says so and the test
	// program exits with the skip code instead of passing as if they had run.
	void ReportBlockedSaveChecksSkipped()
	{
		MESSAGE("skipped: the blocked-save checks did not run, this user can write to a read-only folder (root)");
		engine::test::MarkTestSkipped();
	}

	// Puts the folder (or file) back to writable when the scope ends, so a failed check or an exception leaves it usable.
	struct SaveBlockGuard
	{
		std::filesystem::path m_Target;

		explicit SaveBlockGuard(std::filesystem::path target)
			: m_Target(std::move(target))
		{
			SetSaveBlocked(m_Target, true);
		}

		~SaveBlockGuard()
		{
			SetSaveBlocked(m_Target, false);
		}

		SaveBlockGuard(const SaveBlockGuard&) = delete;
		SaveBlockGuard& operator=(const SaveBlockGuard&) = delete;
	};

	// A refused rename keeps its temporary file; the test removes it before it counts what a good save leaves.
	void RemoveTemporaryFiles(const std::filesystem::path& folder)
	{
		std::vector<std::filesystem::path> temporaryFiles;

		for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(folder))
		{
			if (entry.path().extension() == ".tmp")
			{
				temporaryFiles.push_back(entry.path());
			}
		}

		for (const std::filesystem::path& temporaryFile : temporaryFiles)
		{
			std::filesystem::remove(temporaryFile);
		}
	}

	u32 CountEntries(const std::filesystem::path& folder)
	{
		u32 count = 0;

		for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(folder))
		{
			MARK_UNUSED(entry);
			++count;
		}

		return count;
	}
} // namespace

TEST_CASE("DocumentSaveRefusesAFileThatOpenWouldRefuse")
{
	std::unique_ptr<editor::MaterialDocument> document = MakePBR();
	REQUIRE(document != nullptr);
	const reflect::Registry& registry = TestRegistry();
	std::string error;
	const bool wasCreated = std::filesystem::create_directory(ATOMIC_SAVE_FOLDER);
	REQUIRE(wasCreated);
	REQUIRE(editor::SaveDocumentFile(registry, *document, ATOMIC_SAVE_PATH.c_str(), &error));
	const std::string saved = ReadTextFile(ATOMIC_SAVE_PATH.c_str());

	const std::vector<u32> moved = { 0 };
	document->MoveSelection(moved, {}, { .x = std::numeric_limits<f32>::infinity(), .y = 0.0f });

	CHECK(!editor::SaveDocumentFile(registry, *document, ATOMIC_SAVE_PATH.c_str(), &error));
	CHECK(error.find("not a finite number") != std::string::npos);
	CHECK(ReadTextFile(ATOMIC_SAVE_PATH.c_str()) == saved);
	std::filesystem::remove_all(ATOMIC_SAVE_FOLDER);
}

TEST_CASE("DocumentSaveKeepsTheOldFileWhenTheNewOneCannotBeWritten")
{
	std::unique_ptr<editor::MaterialDocument> document = MakePBR();
	REQUIRE(document != nullptr);
	const reflect::Registry& registry = TestRegistry();
	std::string error;
	const bool wasCreated = std::filesystem::create_directory(ATOMIC_SAVE_FOLDER);
	REQUIRE(wasCreated);
	REQUIRE(editor::SaveDocumentFile(registry, *document, ATOMIC_SAVE_PATH.c_str(), &error));
	const std::string saved = ReadTextFile(ATOMIC_SAVE_PATH.c_str());
	REQUIRE(!saved.empty());

	const ui::FieldEdit width = WidthEdit(DEFAULT_WIDTH, WIDTH_A);
	const ui::SelectionBitset none;
	document->EditNodeFields(0, none, std::span<const ui::FieldEdit>(&width, 1));

	// A save that cannot finish must fail without touching the target.
	if (CanBlockSaves())
	{
		{
			const SaveBlockGuard blocked{ std::filesystem::path(ATOMIC_SAVE_PATH) };
			CHECK(!editor::SaveDocumentFile(registry, *document, ATOMIC_SAVE_PATH.c_str(), &error));
			CHECK(error.find("cannot write") != std::string::npos);
			CHECK(ReadTextFile(ATOMIC_SAVE_PATH.c_str()) == saved);
			CHECK(!std::filesystem::exists(ATOMIC_SAVE_PATH + editor::BACKUP_FILE_SUFFIX));
		}

		RemoveTemporaryFiles(ATOMIC_SAVE_FOLDER);
	}
	else
	{
		ReportBlockedSaveChecksSkipped(); // root writes in spite of the permissions
	}

	// With the way clear the save goes through and leaves only the backup beside it; the file loads and saves to the same
	// bytes.
	REQUIRE(editor::SaveDocumentFile(registry, *document, ATOMIC_SAVE_PATH.c_str(), &error));
	CHECK(CountEntries(ATOMIC_SAVE_FOLDER) == 2);
	std::unique_ptr<editor::MaterialDocument> loaded = editor::LoadDocumentFile(registry, ATOMIC_SAVE_PATH.c_str(), &error);

	REQUIRE(loaded != nullptr);
	const std::string written = ReadTextFile(ATOMIC_SAVE_PATH.c_str());
	REQUIRE(editor::SaveDocumentFile(registry, *loaded, ATOMIC_SAVE_PATH.c_str(), &error));
	CHECK(ReadTextFile(ATOMIC_SAVE_PATH.c_str()) == written); // load, save, byte-compare round trip
	std::filesystem::remove_all(ATOMIC_SAVE_FOLDER);
}

TEST_CASE("AFailedSaveRestoresTheBackupOnlyAsFarAsItChangedIt")
{
	CHECK(editor::ChooseBackupRestore(false, false) == editor::BackupRestoreOp::NONE);
	CHECK(editor::ChooseBackupRestore(false, true) == editor::BackupRestoreOp::REMOVE_NEW_BACKUP);
	CHECK(editor::ChooseBackupRestore(true, false) == editor::BackupRestoreOp::RESTORE_SET_ASIDE_BACKUP);
	CHECK(editor::ChooseBackupRestore(true, true) == editor::BackupRestoreOp::RESTORE_SET_ASIDE_BACKUP);
}

TEST_CASE("EverySaveKeepsThePreviousFileAsTheBackup")
{
	std::unique_ptr<editor::MaterialDocument> document = MakePBR();
	REQUIRE(document != nullptr);
	const reflect::Registry& registry = TestRegistry();
	std::string error;
	const std::string folder = UniqueTestFolder("document_tests_backup");
	const std::string path = folder + "/backup.prismdoc";
	const std::string backupPath = path + editor::BACKUP_FILE_SUFFIX;
	const bool wasCreated = std::filesystem::create_directory(folder);
	REQUIRE(wasCreated);
	REQUIRE(editor::SaveDocumentFile(registry, *document, path.c_str(), &error));
	CHECK(!std::filesystem::exists(backupPath)); // a new file has nothing to keep
	const std::string first = ReadTextFile(path.c_str());

	const ui::SelectionBitset none;
	const ui::FieldEdit firstWidth = WidthEdit(DEFAULT_WIDTH, WIDTH_A);
	document->EditNodeFields(0, none, std::span<const ui::FieldEdit>(&firstWidth, 1));
	REQUIRE(editor::SaveDocumentFile(registry, *document, path.c_str(), &error));
	const std::string second = ReadTextFile(path.c_str());
	REQUIRE(second != first);
	CHECK(ReadTextFile(backupPath.c_str()) == first);

	// Saved without an edit: the backup is replaced all the same.
	REQUIRE(editor::SaveDocumentFile(registry, *document, path.c_str(), &error));
	CHECK(ReadTextFile(backupPath.c_str()) == second);
	CHECK(CountEntries(folder) == 2);
	std::filesystem::remove_all(folder);
}

// A save gives the file's name longer endings. Windows opens a plain path only below 260 characters.
TEST_CASE("AFileWithALongPathIsSavedAgainAndAgain")
{
	const std::unique_ptr<editor::MaterialDocument> document = MakePBR();
	REQUIRE(document != nullptr);
	const std::string folder = UniqueTestFolder("document_tests_long_path");
	REQUIRE(std::filesystem::create_directory(folder));
	const std::string folderPath = std::filesystem::absolute(folder).generic_string();
	const std::string ending = ".prismdoc";
	constexpr size_t PATH_LENGTH = 250; // the file and its backup are below the limit, the old backup set aside is not
	REQUIRE(folderPath.size() + 1 + ending.size() < PATH_LENGTH);
	const size_t stemLength = PATH_LENGTH - folderPath.size() - 1 - ending.size();
	const std::string path = folderPath + '/' + std::string(stemLength, 'n') + ending;

	for (u32 save = 0; save < 4; ++save)
	{
		CAPTURE(save);
		std::string error;
		CHECK(editor::SaveDocumentFile(TestRegistry(), *document, path.c_str(), &error));
		CHECK(error == "");
		CHECK(CountEntries(folder) == (save == 0 ? 1 : 2)); // the file, then the file and its backup
	}

	CHECK(!editor::IsFileMissing(path.c_str()));
	std::filesystem::remove_all(folder);
}

TEST_CASE("AFailedSaveLeavesTheFileAndItsBackupAsTheyWere")
{
	std::unique_ptr<editor::MaterialDocument> document = MakePBR();
	REQUIRE(document != nullptr);
	const reflect::Registry& registry = TestRegistry();
	std::string error;
	const std::string folder = UniqueTestFolder("document_tests_backup_failure");
	const std::string path = folder + "/backup.prismdoc";
	const std::string backupPath = path + editor::BACKUP_FILE_SUFFIX;
	const std::string setAsidePath =
		path + editor::SET_ASIDE_BACKUP_SUFFIX + "." + std::to_string(platform::CurrentProcessNumber());

	const bool wasCreated = std::filesystem::create_directory(folder);
	REQUIRE(wasCreated);
	REQUIRE(editor::SaveDocumentFile(registry, *document, path.c_str(), &error));
	const ui::SelectionBitset none;
	const ui::FieldEdit width = WidthEdit(DEFAULT_WIDTH, WIDTH_A);
	document->EditNodeFields(0, none, std::span<const ui::FieldEdit>(&width, 1));
	REQUIRE(editor::SaveDocumentFile(registry, *document, path.c_str(), &error));
	const std::string saved = ReadTextFile(path.c_str());
	const std::string backup = ReadTextFile(backupPath.c_str());
	REQUIRE(saved != backup);

	// The old backup cannot step aside: a folder that is not empty has the name it would take.
	const bool wasBlocked = std::filesystem::create_directories(setAsidePath + "/taken");
	REQUIRE(wasBlocked);
	CHECK(!editor::SaveDocumentFile(registry, *document, path.c_str(), &error));
	CHECK(ReadTextFile(path.c_str()) == saved);
	CHECK(ReadTextFile(backupPath.c_str()) == backup);
	std::filesystem::remove_all(setAsidePath);

	// The new content cannot be written: on Windows after the new backup was, elsewhere before.
	if (CanBlockSaves())
	{
		const SaveBlockGuard blocked{ std::filesystem::path(path) };
		CHECK(!editor::SaveDocumentFile(registry, *document, path.c_str(), &error));
		CHECK(ReadTextFile(path.c_str()) == saved);
		CHECK(ReadTextFile(backupPath.c_str()) == backup);
		CHECK(!std::filesystem::exists(setAsidePath));
	}
	else
	{
		ReportBlockedSaveChecksSkipped();
	}

	// The name without this process's number belongs to no save of it: what is there neither stops one nor goes.
	const std::string sharedPath = path + editor::SET_ASIDE_BACKUP_SUFFIX;
	REQUIRE(std::filesystem::create_directories(sharedPath + "/taken"));
	REQUIRE(editor::SaveDocumentFile(registry, *document, path.c_str(), &error));
	CHECK(std::filesystem::exists(sharedPath + "/taken"));
	CHECK(!std::filesystem::exists(setAsidePath));

	std::filesystem::remove_all(folder);
}

TEST_CASE("DocumentValidationRejectsDoubleInputsAndCycles")
{
	std::unique_ptr<editor::MaterialDocument> document = MakePBR();
	REQUIRE(document != nullptr);
	const editor::DocumentFile good = editor::DescribeDocumentFile(*document);
	REQUIRE(!good.m_Links.empty());
	std::string error;

	// A second link into an input that already has one must not load as "OK" with the last link winning.
	editor::DocumentFile doubled = good;
	editor::DocumentLink extra = good.m_Links[0];
	extra.m_FromNode = (extra.m_FromNode + 1) % static_cast<u32>(good.m_Nodes.size());
	doubled.m_Links.push_back(extra);
	CHECK(!editor::ValidateDocumentFile(doubled, &error));
	// the stable order names link 0 and the copy appended after the last link
	const std::string doubledPair = "links 0 and " + std::to_string(good.m_Links.size()) + " both feed input";
	CHECK(error.find(doubledPair) != std::string::npos);
	CHECK(editor::BuildDocumentFromFile(doubled, "x", &error) == nullptr);

	// A cycle: two MixColor nodes feeding each other (output 0 into input 0 both ways; the ranges are valid).
	editor::DocumentFile loop;
	loop.m_Nodes.resize(2);
	loop.m_Nodes[0].m_Type = "MixColor";
	loop.m_Nodes[1].m_Type = "MixColor";
	loop.m_Links.push_back
	(
		{
			.m_FromNode = 0,
			.m_FromOutput = 0,
			.m_ToNode = 1,
			.m_ToInput = 0,
		}
	);

	loop.m_Links.push_back
	(
		{
			.m_FromNode = 1,
			.m_FromOutput = 0,
			.m_ToNode = 0,
			.m_ToInput = 0,
		}
	);

	CHECK(!editor::ValidateDocumentFile(loop, &error));
	CHECK(error.find("cycle") != std::string::npos);
	CHECK(editor::BuildDocumentFromFile(loop, "x", &error) == nullptr);
}

TEST_CASE("DocumentFileRejectsNonFiniteSocketValues")
{
	REQUIRE(editor::IsMaterialSceneAvailable());
	editor::DocumentFile file;
	// assigned, not designated: GCC and clang warn about the members a designated list leaves out
	editor::DocumentNode mixColor;
	mixColor.m_Type = "MixColor";
	file.m_Nodes.push_back(mixColor);
	file.m_Values.push_back({ .m_Node = 0, .m_Input = 0 });
	std::string error;
	CHECK(editor::ValidateDocumentFile(file, &error));

	for (u32 component = 0; component < 4; ++component)
	{
		file.m_Values[0].m_Value[component] = std::numeric_limits<f32>::infinity();
		CHECK(!editor::ValidateDocumentFile(file, &error));
		file.m_Values[0].m_Value[component] = std::numeric_limits<f32>::quiet_NaN();
		CHECK(!editor::ValidateDocumentFile(file, &error));
		file.m_Values[0].m_Value[component] = 0.0f;
	}
}

TEST_CASE("DocumentLoadCountsLinksTheGraphRefuses")
{
	REQUIRE(editor::IsMaterialSceneAvailable());
	const material::NodeCatalog& catalogue = editor::MaterialCatalogue();
	const u32 mix = material::FindNodeType(catalogue, "MixColor");
	REQUIRE(mix != material::INVALID_TYPE);
	// Two nodes linked both ways: the second link closes a cycle, which the graph refuses. The description path has no
	// validation (a MaterialX import), so the document must report the link it left out instead of dropping it silently.
	// The link must pass the type rule on its own, so pick an input whose type equals the type of output 0.
	const material::SocketType outputType = catalogue.m_Sockets.m_Type[catalogue.m_OutputBegin[mix]];
	u32 input = catalogue.m_InputCount[mix];

	for (u32 i = 0; i < catalogue.m_InputCount[mix]; ++i)
	{
		if (catalogue.m_Sockets.m_Type[catalogue.m_InputBegin[mix] + i] == outputType)
		{
			input = i;
			break;
		}
	}

	REQUIRE(input < catalogue.m_InputCount[mix]);
	material::MaterialDescription description;
	description.m_Nodes.push_back
	(
		{
			.m_Type = mix,
			.m_Position = { 0.0f, 0.0f },
		}
	);

	description.m_Nodes.push_back
	(
		{
			.m_Type = mix,
			.m_Position = { 300.0f, 0.0f },
		}
	);

	description.m_Links.push_back
	(
		{
			.m_FromNode = 0,
			.m_FromOutput = 0,
			.m_ToNode = 1,
			.m_ToInput = input,
		}
	);

	description.m_Links.push_back
	(
		{
			.m_FromNode = 1,
			.m_FromOutput = 0,
			.m_ToNode = 0,
			.m_ToInput = input,
		}
	);

	u32 skippedLinkCount = 0;
	std::unique_ptr<editor::MaterialDocument> document = editor::MakeMaterialDocument(description, "cycle", &skippedLinkCount);

	REQUIRE(document != nullptr);
	CHECK(skippedLinkCount == 1);
	CHECK(document->View().m_Links.size() == 1);
}

TEST_CASE("NodeSettingsAreSavedBySlotNotByListPosition")
{
	REQUIRE(editor::IsMaterialSceneAvailable());
	// A node the catalogue does not know (a reroute, made through the base class: material documents do not offer one yet)
	// sits first. Describe() skips it, so the saved node 0 is the first catalogue node; its settings must be its own.
	std::unique_ptr<editor::MaterialDocument> document = editor::MakeMaterialDocument({}, "slots");
	REQUIRE(document != nullptr);
	REQUIRE(document->GraphDocument::AddReroute({ 0.0f, 0.0f }, ui::SocketType::FLOAT) != ui::INVALID_INDEX);

	const u32 value = document->AddSceneNode("Value", { .x = 100.0f, .y = 0.0f });
	const u32 second = document->AddSceneNode("Value", { .x = 200.0f, .y = 0.0f });
	REQUIRE((value != ui::INVALID_INDEX && second != ui::INVALID_INDEX));
	editor::NodeSettings settings;
	settings.m_Width = WIDTH_A;
	document->SetStoredNodeSettings(value, settings);
	const editor::DocumentFile file = editor::DescribeDocumentFile(*document);
	REQUIRE(file.m_Nodes.size() == 2);
	CHECK(file.m_Nodes[0].m_Settings.m_Width == WIDTH_A);
	CHECK(file.m_Nodes[1].m_Settings.m_Width == 0.0f); // 0 stands for the default width
}

TEST_CASE("ADefaultNodeWidthStaysTheDefaultThroughSaveAndLoad")
{
	REQUIRE(editor::IsMaterialSceneAvailable());
	std::unique_ptr<editor::MaterialDocument> document = editor::MakeMaterialDocument({}, "width");
	REQUIRE(document != nullptr);
	REQUIRE(document->AddSceneNode("Value", { 0.0f, 0.0f }) == 0);

	const std::string text = editor::WriteDocumentText(TestRegistry(), editor::DescribeDocumentFile(*document));
	editor::DocumentFile parsed;
	std::string error;
	REQUIRE(editor::ReadDocumentText(TestRegistry(), text, parsed, &error));
	REQUIRE(parsed.m_Nodes.size() == 1);
	CHECK(parsed.m_Nodes[0].m_Settings.m_Width == 0.0f);

	std::unique_ptr<editor::MaterialDocument> loaded = editor::BuildDocumentFromFile(parsed, "loaded", &error);
	REQUIRE(loaded != nullptr);
	CHECK(loaded->View().m_Nodes[0].m_Width == 0.0f);
}

TEST_CASE("AVectorInputKeepsEveryComponent")
{
	REQUIRE(editor::IsMaterialSceneAvailable());
	const material::NodeCatalog& catalogue = editor::MaterialCatalogue();
	const u32 nodeType = material::FindNodeType(catalogue, "DotProduct");
	REQUIRE(nodeType != material::INVALID_TYPE);
	// The number of the second input is its default: only the other components differ.
	const f32 defaultX = catalogue.m_Sockets.m_Default[catalogue.m_InputBegin[nodeType] + 1].x;
	material::MaterialDescription description;
	description.m_Nodes =
	{
		{
			.m_Type = nodeType,
			.m_Position = { 0.0f, 0.0f },
		},
	};

	description.m_Values =
	{
		{
			.m_Node = 0,
			.m_Input = 0,
			.m_Value =
			{
				.x = 1.0f,
				.y = 2.0f,
				.z = 3.0f,
				.w = 0.0f,
			},
		},
		{
			.m_Node = 0,
			.m_Input = 1,
			.m_Value =
			{
				.x = defaultX,
				.y = defaultX + 4.0f,
				.z = defaultX + 5.0f,
				.w = 0.0f,
			},
		},
	};

	std::unique_ptr<editor::MaterialDocument> document = editor::MakeMaterialDocument(description, "vector");
	REQUIRE(document != nullptr);

	std::string error;
	std::unique_ptr<editor::MaterialDocument> loaded =
		editor::BuildDocumentFromFile(editor::DescribeDocumentFile(*document), "loaded", &error);

	REQUIRE(loaded != nullptr);
	const material::Vec4 saved = material::EffectiveValue(loaded->Describe(), catalogue, 0, 0);
	CHECK(saved.x == 1.0f);
	CHECK(saved.y == 2.0f);
	CHECK(saved.z == 3.0f);

	const ui::NodeRow row = loaded->View().m_Nodes[0];
	const u32 first = row.m_FirstSocket + row.m_OutputCount;
	const u32 second = first + 1;
	CHECK(loaded->View().m_Sockets[first].m_Vector[2] == 3.0f);
	loaded->SetSocketComponent(first, 1, 7.0f);
	loaded->EndCoalescing();
	const material::Vec4 edited = material::EffectiveValue(loaded->Describe(), catalogue, 0, 0);
	CHECK(edited.x == 1.0f);
	CHECK(edited.y == 7.0f);
	CHECK(edited.z == 3.0f);

	REQUIRE(editor::CanResetSocketComponent(*loaded, loaded->View(), second, 1));
	loaded->ResetSocketComponent(second, 1);
	CHECK(material::EffectiveValue(loaded->Describe(), catalogue, 0, 1).y == defaultX);
	CHECK(material::EffectiveValue(loaded->Describe(), catalogue, 0, 1).z == defaultX + 5.0f);
	REQUIRE(loaded->Undo());
	CHECK(material::EffectiveValue(loaded->Describe(), catalogue, 0, 1).y == defaultX + 4.0f);

	loaded->ResetSocketsToDefault({ &second, 1 });
	CHECK(material::EffectiveValue(loaded->Describe(), catalogue, 0, 1).y == defaultX);
	CHECK(material::EffectiveValue(loaded->Describe(), catalogue, 0, 1).z == defaultX);
	REQUIRE(loaded->Undo());
	CHECK(material::EffectiveValue(loaded->Describe(), catalogue, 0, 1).z == defaultX + 5.0f);
}

TEST_CASE("VectorComponentsSurviveAMaterialXRoundTrip")
{
	REQUIRE(editor::IsMaterialSceneAvailable());
	const material::NodeCatalog& catalogue = editor::MaterialCatalogue();
	const u32 surface = material::FindNodeType(catalogue, "OpenPbrSurface");
	const u32 output = material::FindNodeType(catalogue, "MaterialOutput");
	const u32 normalize = material::FindNodeType(catalogue, "Normalize");
	REQUIRE(surface != material::INVALID_TYPE);
	REQUIRE(output != material::INVALID_TYPE);
	REQUIRE(normalize != material::INVALID_TYPE);
	material::MaterialDescription description;
	description.m_Nodes.push_back
	(
		{
			.m_Type = surface,
			.m_Position = { 0.0f, 0.0f },
		}
	);

	description.m_Nodes.push_back
	(
		{
			.m_Type = output,
			.m_Position = { 300.0f, 0.0f },
		}
	);

	description.m_Nodes.push_back
	(
		{
			.m_Type = normalize,
			.m_Position = { -300.0f, 0.0f },
		}
	);

	description.m_Links.push_back
	(
		{
			.m_FromNode = 0,
			.m_FromOutput = 0,
			.m_ToNode = 1,
			.m_ToInput = 0,
		}
	);

	description.m_Links.push_back
	(
		{
			.m_FromNode = 2,
			.m_FromOutput = 0,
			.m_ToNode = 0,
			.m_ToInput = 5,
		}
	); // into the surface's normal

	const std::unique_ptr<editor::MaterialDocument> document = editor::MakeMaterialDocument(description, "exported");

	REQUIRE(document != nullptr);
	const ui::NodeRow row = document->View().m_Nodes[2];
	const u32 vectorInput = row.m_FirstSocket + row.m_OutputCount;
	document->SetSocketComponent(vectorInput, 0, 1.0f);
	document->SetSocketComponent(vectorInput, 1, 2.0f);
	document->SetSocketComponent(vectorInput, 2, 3.0f);

	std::string text;
	material::Report report;
	REQUIRE(material::ExportMaterialX(document->Describe(), catalogue, text, report));
	material::MaterialDescription imported;
	REQUIRE(material::ImportMaterialX(text, catalogue, {}, imported, report));
	const std::unique_ptr<editor::MaterialDocument> back = editor::MakeMaterialDocument(imported, "imported");
	REQUIRE(back != nullptr);
	const material::MaterialDescription saved = back->Describe();
	u32 normalizeNode = 0;

	while (normalizeNode < saved.m_Nodes.size() && saved.m_Nodes[normalizeNode].m_Type != normalize)
	{
		++normalizeNode;
	}

	REQUIRE(normalizeNode < saved.m_Nodes.size());
	const material::Vec4 value = material::EffectiveValue(saved, catalogue, normalizeNode, 0);
	CHECK(value.x == 1.0f);
	CHECK(value.y == 2.0f);
	CHECK(value.z == 3.0f);
}

TEST_CASE("AVectorComponentDragIsOneUndoStepInBothDocuments")
{
	for (const bool useGraph : { false, true })
	{
		CAPTURE(useGraph);
		std::unique_ptr<editor::IDocument> document = editor::MakeSceneWithBackend("empty", useGraph);
		REQUIRE(document != nullptr);
		const u32 node = document->AddNode(editor::FindNodeType("Mapping"), { .x = 0.0f, .y = 0.0f });
		const ui::NodeRow row = document->View().m_Nodes[node];
		const u32 scale = row.m_FirstSocket + row.m_OutputCount + MAPPING_SCALE_INPUT;
		const auto component = [&](u32 index) { return document->View().m_Sockets[scale].m_Vector[index]; };

		REQUIRE(component(1) == 1.0f);

		for (const f32 value : { 2.0f, 3.0f, 4.0f })
		{
			document->SetSocketComponent(scale, 1, value);
		}

		CHECK(component(0) == 1.0f);
		CHECK(component(1) == 4.0f);
		CHECK(component(2) == 1.0f);

		// Another field is a step of its own, even right after the first one.
		document->SetSocketComponent(scale, 2, 5.0f);
		REQUIRE(document->Undo());
		CHECK(component(2) == 1.0f);
		CHECK(component(1) == 4.0f);
		REQUIRE(document->Undo()); // the whole drag
		CHECK(component(1) == 1.0f);
		REQUIRE(document->Redo());
		CHECK(component(1) == 4.0f);

		const u32 revision = document->Revision();
		document->SetSocketComponent(scale, 1, 4.0f); // the value it holds
		document->SetSocketComponent(scale, ui::MAX_VECTOR_COMPONENTS, 9.0f); // no such component
		CHECK(document->Revision() == revision);
	}
}

TEST_CASE("ANumberThatIsNotFiniteIsNotStoredInEitherDocument")
{
	for (const bool useGraph : { false, true })
	{
		CAPTURE(useGraph);
		std::unique_ptr<editor::IDocument> document = editor::MakeSceneWithBackend("empty", useGraph);
		REQUIRE(document != nullptr);
		const u32 mapping = document->AddNode(editor::FindNodeType("Mapping"), { .x = 0.0f, .y = 0.0f });
		const u32 math = document->AddNode(editor::FindNodeType("Math"), { .x = 400.0f, .y = 0.0f });
		const ui::NodeRow mappingRow = document->View().m_Nodes[mapping];
		const ui::NodeRow mathRow = document->View().m_Nodes[math];
		const u32 scale = mappingRow.m_FirstSocket + mappingRow.m_OutputCount + MAPPING_SCALE_INPUT;
		const u32 number = mathRow.m_FirstSocket + mathRow.m_OutputCount;
		const f32 declaredNumber = document->View().m_Sockets[number].m_Value;
		const u32 revision = document->Revision();

		const std::array<f32, 3> notFinite =
		{
			std::numeric_limits<f32>::infinity(),
			-std::numeric_limits<f32>::infinity(),
			std::numeric_limits<f32>::quiet_NaN(),
		};

		for (const f32 value : notFinite)
		{
			CAPTURE(value);
			document->SetSocketComponent(scale, 0, value);
			document->SetSocketValue(number, value);
			CHECK(document->View().m_Sockets[scale].m_Vector[0] == 1.0f);
			CHECK(document->View().m_Sockets[number].m_Value == declaredNumber);
		}

		CHECK(document->Revision() == revision);
	}
}

TEST_CASE("ALinkThatClosesACycleIsRefusedInBothDocuments")
{
	for (const bool useGraph : { false, true })
	{
		CAPTURE(useGraph);
		const MathNodes nodes = MakeMathNodes(useGraph);
		editor::IDocument& document = *nodes.m_Document;
		REQUIRE(document.Connect(FirstOutput(document, nodes.m_First), InputAt(document, nodes.m_Second, 0)));

		REQUIRE(document.Connect(FirstOutput(document, nodes.m_Second), InputAt(document, nodes.m_Third, 0)));

		const u32 step = document.History()->m_Current;

		// Back to the start of the chain, and a node into itself.
		CHECK(!document.Connect(FirstOutput(document, nodes.m_Third), InputAt(document, nodes.m_First, 0)));

		CHECK(!document.Connect(FirstOutput(document, nodes.m_First), InputAt(document, nodes.m_First, 1)));

		CHECK(document.View().m_Links.size() == 2);
		CHECK(document.History()->m_Current == step);
	}
}

TEST_CASE("AMovedLinkIsJudgedWithoutItsOldPlaceInBothDocuments")
{
	for (const bool useGraph : { false, true })
	{
		CAPTURE(useGraph);
		const MathNodes nodes = MakeMathNodes(useGraph);
		editor::IDocument& document = *nodes.m_Document;
		const u32 firstOutput = FirstOutput(document, nodes.m_First);
		const u32 secondOutput = FirstOutput(document, nodes.m_Second);
		const u32 thirdOutput = FirstOutput(document, nodes.m_Third);
		const u32 firstInput = InputAt(document, nodes.m_First, 0);
		const u32 secondInput = InputAt(document, nodes.m_Second, 0);
		const u32 thirdInput = InputAt(document, nodes.m_Third, 0);
		const u32 spareInput = InputAt(document, nodes.m_Third, 1);
		REQUIRE(document.Connect(firstOutput, secondInput));
		REQUIRE(document.Connect(secondOutput, thirdInput));
		REQUIRE(document.Connect(firstOutput, spareInput));

		const u32 spare = FindLinkIndex(document, firstOutput, spareInput);
		REQUIRE(spare != ui::INVALID_INDEX);
		CHECK(!document.MoveLink(spare, thirdOutput, firstInput));
		CHECK(FindLinkIndex(document, firstOutput, spareInput) != ui::INVALID_INDEX);

		// With the first link gone, the reverse of it closes nothing.
		document.Disconnect(FindLinkIndex(document, secondOutput, thirdInput));
		document.Disconnect(FindLinkIndex(document, firstOutput, spareInput));
		const u32 first = FindLinkIndex(document, firstOutput, secondInput);
		REQUIRE(first != ui::INVALID_INDEX);
		CHECK(document.MoveLink(first, secondOutput, firstInput));
		CHECK(FindLinkIndex(document, secondOutput, firstInput) != ui::INVALID_INDEX);
	}
}

TEST_CASE("ANodeDroppedOnALinkClosesNoCycleInEitherDocument")
{
	for (const bool useGraph : { false, true })
	{
		// The dropped node already feeds the start of the link, or is already fed by its end.
		for (const bool isFeedingTheStart : { true, false })
		{
			CAPTURE(useGraph);
			CAPTURE(isFeedingTheStart);
			const MathNodes nodes = MakeMathNodes(useGraph);
			editor::IDocument& document = *nodes.m_Document;
			const u32 firstOutput = FirstOutput(document, nodes.m_First);
			const u32 secondInput = InputAt(document, nodes.m_Second, 0);
			REQUIRE(document.Connect(firstOutput, secondInput));

			if (isFeedingTheStart)
			{
				REQUIRE(document.Connect(FirstOutput(document, nodes.m_Third), InputAt(document, nodes.m_First, 0)));
			}
			else
			{
				REQUIRE(document.Connect(FirstOutput(document, nodes.m_Second), InputAt(document, nodes.m_Third, 1)));
			}

			const u32 step = document.History()->m_Current;
			const ui::LinkInsert insert =
			{
				.m_Link = FindLinkIndex(document, firstOutput, secondInput),
				.m_Node = nodes.m_Third,
				.m_InputSocket = InputAt(document, nodes.m_Third, 0),
				.m_OutputSocket = FirstOutput(document, nodes.m_Third),
			};

			REQUIRE(insert.m_Link != ui::INVALID_INDEX);

			CHECK(!document.InsertNodeInLink(insert, {}));
			CHECK(document.View().m_Links.size() == 2);
			CHECK(FindLinkIndex(document, firstOutput, secondInput) != ui::INVALID_INDEX);
			CHECK(document.History()->m_Current == step);
		}
	}
}

TEST_CASE("AnInsertedCycleLosesItsClosingLinkInBothDocuments")
{
	for (const bool useGraph : { false, true })
	{
		CAPTURE(useGraph);
		std::unique_ptr<editor::IDocument> document = editor::MakeSceneWithBackend("empty", useGraph);
		REQUIRE(document != nullptr);
		editor::NodeInsertion insertion;
		insertion.m_Nodes.resize(2);
		insertion.m_Nodes[0].m_NodeTypeIndex = editor::FindNodeType("Math");
		insertion.m_Nodes[1].m_NodeTypeIndex = editor::FindNodeType("Math");
		insertion.m_Links.push_back
		(
			{
				.m_FromNode = 0,
				.m_FromOutput = 0,
				.m_ToNode = 1,
				.m_ToInput = 0,
			}
		);

		insertion.m_Links.push_back
		(
			{
				.m_FromNode = 1,
				.m_FromOutput = 0,
				.m_ToNode = 0,
				.m_ToInput = 0,
			}
		); // closes the loop

		const editor::InsertionResult result = document->InsertNodes(insertion, editor::PASTE_STEP_LABEL);

		REQUIRE(result.m_Nodes.size() == 2);
		CHECK(result.m_RefusedLinkCount == 1);
		REQUIRE(document->View().m_Links.size() == 1);
		CHECK(document->View().m_Links[0].m_FromSocket == FirstOutput(*document, result.m_Nodes[0]));
	}
}

TEST_CASE("AVectorInputResetsOneComponentOrAllInBothDocuments")
{
	for (const bool useGraph : { false, true })
	{
		CAPTURE(useGraph);
		std::unique_ptr<editor::IDocument> document = editor::MakeSceneWithBackend("empty", useGraph);
		REQUIRE(document != nullptr);
		const u32 node = document->AddNode(editor::FindNodeType("Mapping"), { .x = 0.0f, .y = 0.0f });
		const ui::NodeRow row = document->View().m_Nodes[node];
		const u32 scale = row.m_FirstSocket + row.m_OutputCount + MAPPING_SCALE_INPUT;
		const auto component = [&](u32 index) { return document->View().m_Sockets[scale].m_Vector[index]; };

		CHECK(!editor::CanResetSocket(*document, document->View(), scale));
		document->SetSocketComponent(scale, 0, 2.0f);
		document->SetSocketComponent(scale, 1, 3.0f);
		document->EndCoalescing();
		CHECK(editor::CanResetSocket(*document, document->View(), scale));
		CHECK(editor::CanResetSocketComponent(*document, document->View(), scale, 0));
		CHECK(!editor::CanResetSocketComponent(*document, document->View(), scale, 2));

		document->ResetSocketComponent(scale, 0);
		CHECK(component(0) == 1.0f);
		CHECK(component(1) == 3.0f);
		const u32 revision = document->Revision();
		document->ResetSocketComponent(scale, 0); // already the default: no change, no step
		CHECK(document->Revision() == revision);
		REQUIRE(document->Undo());
		CHECK(component(0) == 2.0f);

		document->ResetSocketsToDefault({ &scale, 1 });
		CHECK(component(0) == 1.0f);
		CHECK(component(1) == 1.0f);
		REQUIRE(document->Undo()); // one step brings both back
		CHECK(component(0) == 2.0f);
		CHECK(component(1) == 3.0f);
	}
}

TEST_CASE("HistoryNavigationSelectsTheNodeWhoseVectorComponentChanged")
{
	editor::MockDocument document("navigation vector");
	const u32 node = document.AddNode(editor::FindNodeType("Mapping"), { .x = 0.0f, .y = 0.0f });
	REQUIRE(node != ui::INVALID_INDEX);
	REQUIRE(document.AddNode(editor::FindNodeType("Value"), { 400.0f, 0.0f }) != ui::INVALID_INDEX);
	document.ResetHistory();
	const ui::NodeRow row = document.View().m_Nodes[node];
	document.SetSocketComponent(row.m_FirstSocket + row.m_OutputCount + MAPPING_SCALE_INPUT, 2, 5.0f);

	ui::CanvasState canvas;
	canvas.m_IsNodeSelected = { 0, 1 };
	editor::NavigationSnapshot before;
	editor::CaptureNavigationSnapshot(before, document.View(), canvas);
	REQUIRE(document.Undo());
	editor::SelectNavigationChanges(before, document.View(), canvas);
	REQUIRE(canvas.m_IsNodeSelected.Size() == 2);
	CHECK(canvas.m_IsNodeSelected[0] == 1);
	CHECK(canvas.m_IsNodeSelected[1] == 0);
}

TEST_CASE("EachSurfaceNodeShowsItsOwnBaseColor")
{
	REQUIRE(editor::IsMaterialSceneAvailable());
	std::unique_ptr<editor::MaterialDocument> document = editor::MakeMaterialDocument({}, "surfaces");
	REQUIRE(document != nullptr);
	const u32 red = document->AddSceneNode("OpenPbrSurface", { .x = 0.0f, .y = 0.0f });
	const u32 green = document->AddSceneNode("OpenPbrSurface", { .x = 0.0f, .y = 600.0f });
	const u32 output = document->AddSceneNode("MaterialOutput", { .x = 400.0f, .y = 0.0f });
	document->SetInputColor
	(
		red,
		"base_color",
		{
			.r = 1.0f,
			.g = 0.0f,
			.b = 0.0f,
			.a = 1.0f,
		}
	);

	document->SetInputColor
	(
		green,
		"base_color",
		{
			.r = 0.0f,
			.g = 1.0f,
			.b = 0.0f,
			.a = 1.0f,
		}
	);

	REQUIRE(document->ConnectByName(red, "surface", output, "surface"));
	document->Update();
	REQUIRE(document->Material()->m_IsOk);

	const ui::GraphView view = document->View();
	CHECK(view.m_Nodes[red].m_PreviewColor.r > view.m_Nodes[red].m_PreviewColor.g);
	CHECK(view.m_Nodes[green].m_PreviewColor.g > view.m_Nodes[green].m_PreviewColor.r);
}

TEST_CASE("MaterialOverTheInstructionLimitShowsItsErrorOnTheOutputNode")
{
	REQUIRE(editor::IsMaterialSceneAvailable());
	const material::NodeCatalog& catalogue = editor::MaterialCatalogue();
	material::MaterialDescription description;
	description.m_Nodes.push_back({ .m_Type = material::FindNodeType(catalogue, "OpenPbrSurface") });
	description.m_Nodes.push_back({ .m_Type = material::FindNodeType(catalogue, "MaterialOutput") });
	description.m_Links.push_back
	(
		{
			.m_FromNode = 0,
			.m_FromOutput = 0,
			.m_ToNode = 1,
			.m_ToInput = 0,
		}
	);

	std::unique_ptr<editor::MaterialDocument> document = editor::MakeMaterialDocument(description, "too large");
	REQUIRE(document != nullptr);

	// Only what the output reaches is lowered: a chain of Add nodes into the surface's metalness, two instructions a node.
	// The chain goes in as one paste: connecting it link by link takes minutes in a debug build.
	constexpr u32 ADDS = material::MAX_SHADER_INSTRUCTIONS / 2;
	editor::NodeInsertion chain;
	chain.m_Nodes.resize(ADDS);

	for (u32 i = 0; i < ADDS; ++i)
	{
		chain.m_Nodes[i].m_NodeTypeIndex = material::FindNodeType(catalogue, "Add");

		if (i > 0)
		{
			chain.m_Links.push_back
			(
				{
					.m_FromNode = i - 1,
					.m_FromOutput = 0,
					.m_ToNode = i,
					.m_ToInput = 0,
				}
			);
		}
	}

	const editor::InsertionResult added = document->InsertNodes(chain, editor::PASTE_STEP_LABEL);
	REQUIRE(added.m_Nodes.size() == ADDS);
	CHECK(added.m_RefusedLinkCount == 0);

	// copies: connecting changes the view
	const ui::NodeRow surface = document->View().m_Nodes[0];
	const ui::NodeRow last = document->View().m_Nodes[added.m_Nodes.back()];
	CHECK(document->Connect(last.m_FirstSocket, surface.m_FirstSocket + surface.m_OutputCount + 2));

	document->Update();
	CHECK_FALSE(document->Material()->m_IsOk);
	CHECK(document->Material()->m_ErrorCount == 1);
	const char* text = document->NodeDiagnostic(1);
	REQUIRE(text != nullptr);
	CHECK(std::string(text).starts_with("TOO_MANY_INSTRUCTIONS"));
}

TEST_CASE("UnknownNodeTypeIsRefusedNotIndexed")
{
	REQUIRE(editor::IsMaterialSceneAvailable());
	std::unique_ptr<editor::MaterialDocument> document = editor::MakeMaterialDocument({}, "kinds");
	REQUIRE(document != nullptr);
	CHECK(document->AddSceneNode("NoSuchNodeType", { 0.0f, 0.0f }) == ui::INVALID_INDEX);
	CHECK(document->View().m_Nodes.empty());
}

TEST_CASE("FailedConnectLeavesGraphAndEditorHistoryInStep")
{
	// Find a connect that replaces an occupied input and then fails (a cycle or a type rule): try every output against every
	// linked input, each on a fresh document, until the graph refuses one.
	REQUIRE(editor::IsMaterialSceneAvailable());
	bool isFound = false;
	const u32 nodeCount = static_cast<u32>(MakePBR()->View().m_Nodes.size());
	const u32 linkCount = static_cast<u32>(MakePBR()->View().m_Links.size());

	for (u32 linkIndex = 0; linkIndex < linkCount && !isFound; ++linkIndex)
	{
		for (u32 outputNode = 0; outputNode < nodeCount && !isFound; ++outputNode)
		{
			std::unique_ptr<editor::MaterialDocument> document = MakePBR();
			REQUIRE(document != nullptr);
			// Leave one undone-able edit on the stack so a stray history step would show.
			const u32 added = document->AddSceneNode("Value", { .x = 0.0f, .y = 900.0f });
			REQUIRE(added != ui::INVALID_INDEX);
			const ui::GraphView view = document->View();

			if (view.m_Nodes[outputNode].m_OutputCount == 0)
			{
				continue;
			}

			const u32 occupiedInput = view.m_Links[linkIndex].m_ToSocket;
			const u32 outputSocket = view.m_Nodes[outputNode].m_FirstSocket;
			const std::string before = editor::WriteDocumentText(TestRegistry(), editor::DescribeDocumentFile(*document));

			const bool couldUndoBefore = document->CanUndo();
			const std::string undoLabelBefore = document->UndoLabel();

			if (document->Connect(outputSocket, occupiedInput))
			{
				continue; // this pair connects: no failure to examine
			}

			isFound = true;
			// The failed connect changed nothing: same graph text, same undo state, no stray redo step.
			CHECK(editor::WriteDocumentText(TestRegistry(), editor::DescribeDocumentFile(*document)) == before);
			CHECK(document->CanUndo() == couldUndoBefore);
			CHECK(undoLabelBefore == document->UndoLabel());
			CHECK(!document->CanRedo());
			// Undo and redo walk the editor and graph stacks together: the added node goes and comes back.
			REQUIRE(document->Undo());
			CHECK(document->View().m_Nodes.size() == nodeCount);
			REQUIRE(document->Redo());
			CHECK(document->View().m_Nodes.size() == nodeCount + 1);
			CHECK(editor::WriteDocumentText(TestRegistry(), editor::DescribeDocumentFile(*document)) == before);
		}
	}

	CHECK(isFound);
}

// ---- Link rules and moving a link (one rule for the canvas and the graph; a moved link is one step) ----

TEST_CASE("CanvasAndGraphAgreeOnEveryTypePair")
{
	// The canvas judges links with the table the document hands it, so for every pair of the material's socket types the
	// canvas answer must equal the graph rule. vec2 -> vec3 is a pair both must refuse.
	REQUIRE(editor::IsMaterialSceneAvailable());
	std::unique_ptr<editor::MaterialDocument> document = MakePBR();
	REQUIRE(document != nullptr);
	const ui::GraphView view = document->View();
	const graph::TypeRules rules = material::MakeTypeRules();
	REQUIRE(view.m_TypeCount == rules.m_TypeCount);

	for (u32 from = 0; from < rules.m_TypeCount; ++from)
	{
		for (u32 to = 0; to < rules.m_TypeCount; ++to)
		{
			const bool isGraphAllowed =
				graph::CanConnectTypes(rules, static_cast<graph::SocketTypeID>(from), static_cast<graph::SocketTypeID>(to));

			CHECK(ui::AreTypeIdsCompatible(view, from, to) == isGraphAllowed);
		}
	}

	const u32 vec2 = static_cast<u32>(material::SocketType::VEC2);
	const u32 vec3 = static_cast<u32>(material::SocketType::VEC3);
	CHECK(!ui::AreTypeIdsCompatible(view, vec2, vec3));
	CHECK(!ui::AreTypeIdsCompatible(view, vec3, vec2));
}

namespace
{
	// First pair (link, output socket, input socket) where the canvas rule says `isAllowed` and the target input is not already
	// the link's own; false when there is none.
	bool FindMovePair(const ui::GraphView& view, bool isAllowed, u32& link, u32& outputSocket, u32& inputSocket)
	{
		for (u32 l = 0; l < view.m_Links.size(); ++l)
		{
			const u32 output = view.m_Links[l].m_FromSocket;

			for (const ui::NodeRow& node : view.m_Nodes)
			{
				for (u32 s = node.m_OutputCount; s < static_cast<u32>(node.m_OutputCount) + node.m_InputCount; ++s)
				{
					const u32 input = node.m_FirstSocket + s;

					if (input != view.m_Links[l].m_ToSocket &&
						ui::CanConnectSockets(view, output, input) == isAllowed)
					{
						bool isInputFree = true;

						for (const ui::LinkRow& other : view.m_Links)
						{
							isInputFree = isInputFree && other.m_ToSocket != input;
						}

						if (isInputFree)
						{
							link = l;
							outputSocket = output;
							inputSocket = input;

							return true;
						}
					}
				}
			}
		}

		return false;
	}
} // namespace

TEST_CASE("RefusedMoveLinkKeepsOldLinkAndHistory")
{
	REQUIRE(editor::IsMaterialSceneAvailable());
	std::unique_ptr<editor::MaterialDocument> document = MakePBR();
	REQUIRE(document != nullptr);
	u32 link = 0;
	u32 output = 0;
	u32 input = 0;
	REQUIRE(FindMovePair(document->View(), false, link, output, input));
	const std::string before = editor::WriteDocumentText(TestRegistry(), editor::DescribeDocumentFile(*document));
	const bool couldUndoBefore = document->CanUndo();
	const std::string undoLabelBefore = document->UndoLabel();
	CHECK(!document->MoveLink(link, output, input));
	// the link was not lost
	CHECK(editor::WriteDocumentText(TestRegistry(), editor::DescribeDocumentFile(*document)) == before);

	CHECK(document->CanUndo() == couldUndoBefore);
	CHECK(undoLabelBefore == document->UndoLabel());
	CHECK(!document->CanRedo());
}

TEST_CASE("MoveLinkIsOneUndoStep")
{
	REQUIRE(editor::IsMaterialSceneAvailable());
	std::unique_ptr<editor::MaterialDocument> document = MakePBR();
	REQUIRE(document != nullptr);
	u32 link = 0;
	u32 output = 0;
	u32 input = 0;
	REQUIRE(FindMovePair(document->View(), true, link, output, input));
	const std::string before = editor::WriteDocumentText(TestRegistry(), editor::DescribeDocumentFile(*document));
	const size_t linkCountBefore = document->View().m_Links.size();
	REQUIRE(document->MoveLink(link, output, input));
	CHECK(document->View().m_Links.size() == linkCountBefore); // moved, not added
	CHECK(std::string(document->UndoLabel()) == "Move link");
	// one Undo returns to the start: the remove and the add were one step
	REQUIRE(document->Undo());

	CHECK(editor::WriteDocumentText(TestRegistry(), editor::DescribeDocumentFile(*document)) == before);
}

// The undo file beside a document: written and read back through the platform file layer,
// refused when the document state differs.
TEST_CASE("UndoFileBesideTheDocumentRoundTripsAndRefusesAnotherDocumentState")
{
	struct Counter
	{
		i32 m_Value = 0;
	};

	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	const undo::DomainBinding bindings[] = { undo::BindObject(&undo::OBJECT_FIELDS, counter) };

	for (i32 value = 1; value <= 3; ++value)
	{
		undo::BeginStep(history, "Set", undo::NO_COALESCE_KEY);
		undo::ChangeDesc desc;
		desc.m_Domain = &undo::OBJECT_FIELDS;
		desc.m_Path = "m_Value";
		const i32 oldValue = counter.m_Value;
		counter.m_Value = value;
		undo::RecordChange
		(
			history,
			desc,
			{ reinterpret_cast<const u8*>(&oldValue), sizeof(i32) },
			{ reinterpret_cast<const u8*>(&value), sizeof(i32) }
		);

		undo::EndStep(history);
	}

	undo::Undo(history, bindings);
	const std::filesystem::path directory =
		std::filesystem::temp_directory_path() / UniqueTestFolder("prismlab_undo_file_test");

	const bool wasCreated = std::filesystem::create_directory(directory);
	REQUIRE(wasCreated);
	const std::string documentPath = (directory / "wall.prismdoc").string();
	const undo::ChangeDomain* const domains[] = { &undo::OBJECT_FIELDS };
	undo::UndoFileContext context = { .m_Domains = domains, .m_DocumentHash = 77 };

	std::string error;
	CHECK(editor::UndoFilePath(documentPath.c_str()) == documentPath + editor::UNDO_FILE_SUFFIX);
	REQUIRE(editor::SaveUndoFile(history, context, documentPath.c_str(), &error));
	undo::UndoHistory loaded;
	REQUIRE(editor::LoadUndoFile(loaded, context, documentPath.c_str(), &error));
	CHECK((undo::StepCount(loaded) == 4 && loaded.m_Current == 2 && undo::CanRedo(loaded)));

	context.m_DocumentHash = 78; // the document was edited elsewhere
	undo::UndoHistory refused = undo::CreateHistory();
	CHECK(!editor::LoadUndoFile(refused, context, documentPath.c_str(), &error));
	CHECK(error.find("DOCUMENT_CHANGED") != std::string::npos);
	CHECK(undo::StepCount(refused) == 1);

	// a file above the limit is refused by its size; it is extended without writing its bytes
	std::error_code resizeError;
	std::filesystem::resize_file(editor::UndoFilePath(documentPath.c_str()), editor::MAXIMUM_UNDO_FILE_BYTES + 1, resizeError);
	REQUIRE(!resizeError);
	context.m_DocumentHash = 77;
	CHECK(!editor::LoadUndoFile(refused, context, documentPath.c_str(), &error));
	CHECK(error == "cannot read " + editor::UndoFilePath(documentPath.c_str()));

	std::filesystem::remove_all(directory);
	context.m_DocumentHash = 77; // the hash the file was written with: only the missing file can refuse now
	CHECK(!editor::LoadUndoFile(refused, context, documentPath.c_str(), &error)); // no file
}

TEST_CASE("SettingsFileThatCannotBeReadIsToldApartFromAMissingOne")
{
	const reflect::Registry& registry = TestRegistry();
	const ScopedFileRemoval fileRemoval(UniqueTestFolder("document_tests_settings") + ".json");
	const char* const path = fileRemoval.m_Path.c_str();
	editor::UserSettings settings;
	CHECK(editor::LoadSettingsFile(registry, path, settings) == editor::SettingsLoadStatus::ABSENT);
	std::FILE* file = std::fopen(path, "wb");
	REQUIRE(file != nullptr);
	std::fputs("{", file);
	std::fclose(file);
	settings.m_ShowGrid = false;
	CHECK(editor::LoadSettingsFile(registry, path, settings) == editor::SettingsLoadStatus::UNREADABLE);
	CHECK(!settings.m_ShowGrid); // left as it was
	REQUIRE(editor::SaveSettingsFile(registry, path, settings));
	editor::UserSettings loaded;
	CHECK(editor::LoadSettingsFile(registry, path, loaded) == editor::SettingsLoadStatus::LOADED);
	CHECK(!loaded.m_ShowGrid);

	// a file that would load, padded past the limit: refused without being read
	std::FILE* padded = std::fopen(path, "ab");
	REQUIRE(padded != nullptr);
	const std::string padding(editor::MAXIMUM_SETTINGS_FILE_BYTES + 1, ' ');
	std::fwrite(padding.data(), 1, padding.size(), padded);
	std::fclose(padded);
	editor::UserSettings refused;
	refused.m_ShowGrid = true;
	CHECK(editor::LoadSettingsFile(registry, path, refused) == editor::SettingsLoadStatus::UNREADABLE);
	CHECK(refused.m_ShowGrid); // left as it was
}

// One open copy of the editor in the tests below: what its workspace holds, and what it knows of the file.
struct SettingsRun
{
	editor::UserSettings m_Current;
	editor::UserSettings m_Known;
};

static SettingsRun StartSettingsRun(const char* path)
{
	SettingsRun run;
	REQUIRE(editor::LoadSettingsFile(TestRegistry(), path, run.m_Current) == editor::SettingsLoadStatus::LOADED);
	run.m_Known = run.m_Current;

	return run;
}

static editor::UserSettings LoadedSettings(const char* path)
{
	return StartSettingsRun(path).m_Current;
}

static void WriteStartSettings(const char* path)
{
	editor::UserSettings settings;
	settings.m_RecentFiles = { "old.mtlx", "older.mtlx" };
	REQUIRE(editor::SaveSettingsFile(TestRegistry(), path, settings));
}

TEST_CASE("TwoCopiesOfTheEditorKeepEachOthersSettings")
{
	const ScopedFileRemoval fileRemoval(UniqueTestFolder("document_tests_two_copies") + ".json");
	const char* const path = fileRemoval.m_Path.c_str();
	WriteStartSettings(path);
	SettingsRun first = StartSettingsRun(path);
	SettingsRun second = StartSettingsRun(path);
	first.m_Current.m_ShowGrid = false;
	first.m_Current.m_UIScale = 1.5f;
	editor::AddRecentFile(first.m_Current.m_RecentFiles, "first.mtlx");
	second.m_Current.m_AutosaveIntervalSeconds = 30;
	editor::AddRecentFile(second.m_Current.m_RecentFiles, "second.mtlx");
	REQUIRE(editor::SaveSettingsOfRun(TestRegistry(), path, first.m_Current, first.m_Known));
	REQUIRE(editor::SaveSettingsOfRun(TestRegistry(), path, second.m_Current, second.m_Known));

	const editor::UserSettings saved = LoadedSettings(path);
	CHECK(!saved.m_ShowGrid);
	CHECK(saved.m_UIScale == 1.5f);
	CHECK(saved.m_AutosaveIntervalSeconds == 30);
	CHECK(saved.m_ShowMinimap);
	CHECK(saved.m_RecentFiles == std::vector<std::string>{ "second.mtlx", "first.mtlx", "old.mtlx", "older.mtlx" });
}

TEST_CASE("ACopyThatChangesNothingLeavesTheSettingsOfTheOther")
{
	const ScopedFileRemoval fileRemoval(UniqueTestFolder("document_tests_idle_copy") + ".json");
	const char* const path = fileRemoval.m_Path.c_str();
	WriteStartSettings(path);
	SettingsRun busy = StartSettingsRun(path);
	SettingsRun idle = StartSettingsRun(path);
	busy.m_Current.m_ShowTooltips = false;
	editor::RemoveRecentFile(busy.m_Current.m_RecentFiles, "old.mtlx"); // it does not exist any more
	REQUIRE(editor::SaveSettingsOfRun(TestRegistry(), path, busy.m_Current, busy.m_Known));
	REQUIRE(editor::SaveSettingsOfRun(TestRegistry(), path, idle.m_Current, idle.m_Known));

	const editor::UserSettings saved = LoadedSettings(path);
	CHECK(!saved.m_ShowTooltips);
	CHECK(saved.m_RecentFiles == std::vector<std::string>{ "older.mtlx" });
}

TEST_CASE("ACopyThatSavesTwiceKeepsWhatTheOtherSavedInBetween")
{
	const ScopedFileRemoval fileRemoval(UniqueTestFolder("document_tests_saved_twice") + ".json");
	const char* const path = fileRemoval.m_Path.c_str();
	WriteStartSettings(path);
	SettingsRun first = StartSettingsRun(path);
	SettingsRun second = StartSettingsRun(path);
	first.m_Current.m_ShowGrid = false;
	REQUIRE(editor::SaveSettingsOfRun(TestRegistry(), path, first.m_Current, first.m_Known));
	second.m_Current.m_ShowGrid = false;
	REQUIRE(editor::SaveSettingsOfRun(TestRegistry(), path, second.m_Current, second.m_Known));
	second.m_Current.m_ShowGrid = true;
	editor::AddRecentFile(second.m_Current.m_RecentFiles, "older.mtlx"); // an entry of the start, opened again
	REQUIRE(editor::SaveSettingsOfRun(TestRegistry(), path, second.m_Current, second.m_Known));
	first.m_Current.m_ShowMinimap = false;
	REQUIRE(editor::SaveSettingsOfRun(TestRegistry(), path, first.m_Current, first.m_Known));

	const editor::UserSettings saved = LoadedSettings(path);
	CHECK(saved.m_ShowGrid);
	CHECK(!saved.m_ShowMinimap);
	CHECK(saved.m_RecentFiles == std::vector<std::string>{ "older.mtlx", "old.mtlx" });
}

TEST_CASE("SavedSettingsMeetAFileThatIsGoneOrBroken")
{
	const ScopedFileRemoval fileRemoval(UniqueTestFolder("document_tests_lost_settings") + ".json");
	const char* const path = fileRemoval.m_Path.c_str();
	WriteStartSettings(path);
	SettingsRun run = StartSettingsRun(path);
	run.m_Current.m_ShowGrid = false;
	std::filesystem::remove(path);
	REQUIRE(editor::SaveSettingsOfRun(TestRegistry(), path, run.m_Current, run.m_Known));
	CHECK(LoadedSettings(path).m_RecentFiles == run.m_Current.m_RecentFiles); // the whole of it

	std::FILE* broken = std::fopen(path, "wb");
	REQUIRE(broken != nullptr);
	std::fputs("{", broken);
	std::fclose(broken);
	run.m_Current.m_ShowMinimap = false;
	CHECK(!editor::SaveSettingsOfRun(TestRegistry(), path, run.m_Current, run.m_Known));
	CHECK(std::filesystem::file_size(path) == 1); // left as the user wrote it, like at the start
}

TEST_CASE("DocumentFileAboveTheSizeLimitIsRefusedAsUnreadable")
{
	const reflect::Registry& registry = TestRegistry();
	const ScopedFileRemoval fileRemoval(UniqueTestFolder("document_tests_oversized") + ".prismdoc");
	const char* const path = fileRemoval.m_Path.c_str();
	std::FILE* file = std::fopen(path, "wb");
	REQUIRE(file != nullptr);
	std::fclose(file);

	// the file is extended without writing its bytes, so the test does not write 256 MiB
	std::error_code resizeError;
	std::filesystem::resize_file(fileRemoval.m_Path, editor::MAXIMUM_DOCUMENT_FILE_BYTES + 1, resizeError);
	REQUIRE(!resizeError);
	std::string error;
	const std::unique_ptr<editor::MaterialDocument> refused = editor::LoadDocumentFile(registry, path, &error);
	CHECK(refused == nullptr);
	CHECK(error == std::string("cannot read ") + path);
}

namespace
{
	// A surface into the material output, so the graph lowers and its nodes get thumbnails.
	void AddSurfaceAndOutput(material::MaterialDescription& description)
	{
		const material::NodeCatalog& catalogue = editor::MaterialCatalogue();
		const u32 surface = material::FindNodeType(catalogue, "OpenPbrSurface");
		const u32 output = material::FindNodeType(catalogue, "MaterialOutput");
		REQUIRE(surface != material::INVALID_TYPE);
		REQUIRE(output != material::INVALID_TYPE);
		const u32 surfaceNode = static_cast<u32>(description.m_Nodes.size());
		description.m_Nodes.push_back
		(
			{
				.m_Type = surface,
				.m_Position = { 0.0f, 600.0f },
			}
		);

		description.m_Nodes.push_back
		(
			{
				.m_Type = output,
				.m_Position = { 600.0f, 600.0f },
			}
		);

		description.m_Links.push_back
		(
			{
				.m_FromNode = surfaceNode,
				.m_FromOutput = 0,
				.m_ToNode = surfaceNode + 1,
				.m_ToInput = 0,
			}
		);
	}
} // namespace

TEST_CASE("AnImageTextureThumbnailShowsTheTextureNotItsScale")
{
	REQUIRE(editor::IsMaterialSceneAvailable());
	const material::NodeCatalog& catalogue = editor::MaterialCatalogue();
	const u32 image = material::FindNodeType(catalogue, "ImageTexture");
	const u32 color = material::FindNodeType(catalogue, "RGB");
	REQUIRE(image != material::INVALID_TYPE);
	REQUIRE(color != material::INVALID_TYPE);
	material::MaterialDescription description;
	description.m_Nodes.push_back
	(
		{
			.m_Type = image,
			.m_Position = { 0.0f, 0.0f },
		}
	);

	description.m_Nodes.push_back
	(
		{
			.m_Type = color,
			.m_Position = { 300.0f, 0.0f },
		}
	);

	description.m_Values =
	{
		{
			.m_Node = 1,
			.m_Input = 0,
			.m_Value = { 1.0f, 1.0f, 1.0f, 1.0f },
		},
	};

	AddSurfaceAndOutput(description);
	const std::unique_ptr<editor::MaterialDocument> document = editor::MakeMaterialDocument(description, "thumbnails");
	REQUIRE(document != nullptr);
	document->Update();
	const ui::GraphView view = document->View();

	// an empty texture slot reads white
	REQUIRE(view.m_Nodes[0].m_PreviewPixels != nullptr);
	REQUIRE(view.m_Nodes[1].m_PreviewPixels != nullptr);
	CHECK(view.m_Nodes[0].m_PreviewPixels[0] == view.m_Nodes[1].m_PreviewPixels[0]);
}

TEST_CASE("ANodeShowsItsPictureWhileAnotherNodeHasAnError")
{
	REQUIRE(editor::IsMaterialSceneAvailable());
	const u32 color = material::FindNodeType(editor::MaterialCatalogue(), "RGB");
	const u32 output = material::FindNodeType(editor::MaterialCatalogue(), "MaterialOutput");
	REQUIRE(color != material::INVALID_TYPE);
	REQUIRE(output != material::INVALID_TYPE);
	material::MaterialDescription description;

	for (const material::Vec4& value : { material::Vec4{ 1.0f, 0.0f, 0.0f, 1.0f }, material::Vec4{ 0.0f, 1.0f, 0.0f, 1.0f } })
	{
		description.m_Values.push_back
		(
			{
				.m_Node = static_cast<u32>(description.m_Nodes.size()),
				.m_Input = 0,
				.m_Value = value,
			}
		);

		description.m_Nodes.push_back
		(
			{
				.m_Type = color,
				.m_Position = { 0.0f, 300.0f * static_cast<f32>(description.m_Nodes.size()) },
			}
		);
	}

	// nothing is linked to the output: the material has an error
	description.m_Nodes.push_back
	(
		{
			.m_Type = output,
			.m_Position = { 600.0f, 0.0f },
		}
	);

	const std::unique_ptr<editor::MaterialDocument> document = editor::MakeMaterialDocument(description, "unlinked output");
	REQUIRE(document != nullptr);
	document->Update();
	const ui::GraphView view = document->View();
	REQUIRE(view.m_Nodes.size() == 3);
	CHECK(document->NodeDiagnostic(2) != nullptr);
	CHECK(view.m_Nodes[2].m_PreviewPixels == nullptr);
	REQUIRE(view.m_Nodes[0].m_PreviewPixels != nullptr);
	REQUIRE(view.m_Nodes[1].m_PreviewPixels != nullptr);
	CHECK(view.m_Nodes[0].m_PreviewPixels[0] != view.m_Nodes[1].m_PreviewPixels[0]);
}

TEST_CASE("AColourNodeFedByALinkShowsThePictureOfTheLink")
{
	REQUIRE(editor::IsMaterialSceneAvailable());
	const u32 color = material::FindNodeType(editor::MaterialCatalogue(), "RGB");
	REQUIRE(color != material::INVALID_TYPE);
	material::MaterialDescription description;
	description.m_Nodes.push_back
	(
		{
			.m_Type = color,
			.m_Position = { 0.0f, 0.0f },
		}
	);

	description.m_Nodes.push_back
	(
		{
			.m_Type = color,
			.m_Position = { 300.0f, 0.0f },
		}
	);

	description.m_Values.push_back
	(
		{
			.m_Node = 0,
			.m_Input = 0,
			.m_Value = { 1.0f, 0.0f, 0.0f, 1.0f },
		}
	);

	description.m_Links.push_back
	(
		{
			.m_FromNode = 0,
			.m_FromOutput = 0,
			.m_ToNode = 1,
			.m_ToInput = 0,
		}
	);

	const std::unique_ptr<editor::MaterialDocument> document = editor::MakeMaterialDocument(description, "linked colour");
	REQUIRE(document != nullptr);
	document->Update();
	const ui::GraphView view = document->View();
	REQUIRE(view.m_Nodes.size() == 2);
	REQUIRE(view.m_Links.size() == 1);
	REQUIRE(view.m_Nodes[0].m_PreviewPixels != nullptr);
	REQUIRE(view.m_Nodes[1].m_PreviewPixels != nullptr);
	CHECK(view.m_Nodes[1].m_PreviewPixels[0] == view.m_Nodes[0].m_PreviewPixels[0]);
}

TEST_CASE("ANodeWithAnErrorShowsNoPictureOfItsOtherInputs")
{
	REQUIRE(editor::IsMaterialSceneAvailable());
	const material::NodeCatalog& catalogue = editor::MaterialCatalogue();
	const u32 value = material::FindNodeType(catalogue, "Value");
	const u32 image = material::FindNodeType(catalogue, "ImageTexture");
	const u32 mix = material::FindNodeType(catalogue, "MixColor");
	REQUIRE(value != material::INVALID_TYPE);
	REQUIRE(image != material::INVALID_TYPE);
	REQUIRE(mix != material::INVALID_TYPE);
	material::MaterialDescription description;

	for (const u32 type : { value, image, mix })
	{
		description.m_Nodes.push_back
		(
			{
				.m_Type = type,
				.m_Position = { 300.0f * static_cast<f32>(description.m_Nodes.size()), 0.0f },
			}
		);
	}

	// the texture slot takes no link: the image has an error, and the mix gets no colour from it
	description.m_Links.push_back
	(
		{
			.m_FromNode = 0,
			.m_FromOutput = 0,
			.m_ToNode = 1,
			.m_ToInput = IMAGE_TEXTURE_SLOT_INPUT,
		}
	);

	description.m_Links.push_back
	(
		{
			.m_FromNode = 1,
			.m_FromOutput = 0,
			.m_ToNode = 2,
			.m_ToInput = 1,
		}
	);

	const std::unique_ptr<editor::MaterialDocument> document = editor::MakeMaterialDocument(description, "linked slot");
	REQUIRE(document != nullptr);
	document->Update();
	const ui::GraphView view = document->View();
	REQUIRE(view.m_Nodes.size() == 3);
	CHECK(document->NodeDiagnostic(1) != nullptr);
	CHECK(view.m_Nodes[0].m_PreviewPixels != nullptr);
	CHECK(view.m_Nodes[1].m_PreviewPixels == nullptr);
	CHECK(view.m_Nodes[2].m_PreviewPixels == nullptr);
}

TEST_CASE("ABypassedNodeThatPassesAValueThroughHasNoThumbnailOfAnUnusedInput")
{
	REQUIRE(editor::IsMaterialSceneAvailable());
	const u32 mix = material::FindNodeType(editor::MaterialCatalogue(), "MixColor");
	REQUIRE(mix != material::INVALID_TYPE);
	material::MaterialDescription description;
	description.m_Nodes.push_back
	(
		{
			.m_Type = mix,
			.m_Position = { 0.0f, 0.0f },
		}
	);

	AddSurfaceAndOutput(description);
	const std::unique_ptr<editor::MaterialDocument> document = editor::MakeMaterialDocument(description, "bypassed");
	REQUIRE(document != nullptr);
	document->Update();
	REQUIRE(document->View().m_Nodes[0].m_PreviewPixels != nullptr);
	ui::SelectionBitset selection;
	selection.Resize(static_cast<u32>(description.m_Nodes.size()));
	selection.Set(0);
	const ui::FieldEdit bypass = FlagEdit("m_IsBypassed", offsetof(editor::NodeSettings, m_IsBypassed), false, true);
	document->EditNodeFields(0, selection, std::span<const ui::FieldEdit>(&bypass, 1));
	document->Update();

	// the node passes `a` (black); it showed `b` (white), an input it no longer reads
	CHECK(document->View().m_Nodes[0].m_PreviewPixels == nullptr);
}

TEST_CASE("AGraphWithMoreValuesThanTheParameterBlockHoldsStillFitsIt")
{
	REQUIRE(editor::IsMaterialSceneAvailable());
	const material::NodeCatalog& catalogue = editor::MaterialCatalogue();
	const u32 mix = material::FindNodeType(catalogue, "MixColor");
	const u32 surface = material::FindNodeType(catalogue, "OpenPbrSurface");
	const u32 output = material::FindNodeType(catalogue, "MaterialOutput");
	REQUIRE(mix != material::INVALID_TYPE);
	REQUIRE(surface != material::INVALID_TYPE);
	REQUIRE(output != material::INVALID_TYPE);
	// each Mix Color of the chain keeps one row of values (factor and b)
	constexpr u32 MIX_COUNT = material::MAX_PARAMETER_ROWS + 64;
	material::MaterialDescription description;

	for (u32 i = 0; i < MIX_COUNT; ++i)
	{
		description.m_Nodes.push_back
		(
			{
				.m_Type = mix,
				.m_Position = { 200.0f * static_cast<f32>(i), 0.0f },
			}
		);

		if (i > 0)
		{
			description.m_Links.push_back
			(
				{
					.m_FromNode = i - 1,
					.m_FromOutput = 0,
					.m_ToNode = i,
					.m_ToInput = 1,
				}
			);
		}
	}

	description.m_Nodes.push_back
	(
		{
			.m_Type = surface,
			.m_Position = { 0.0f, 300.0f },
		}
	);

	description.m_Nodes.push_back
	(
		{
			.m_Type = output,
			.m_Position = { 300.0f, 300.0f },
		}
	);

	description.m_Links.push_back
	(
		{
			.m_FromNode = MIX_COUNT - 1,
			.m_FromOutput = 0,
			.m_ToNode = MIX_COUNT,
			.m_ToInput = 0,
		}
	);

	description.m_Links.push_back
	(
		{
			.m_FromNode = MIX_COUNT,
			.m_FromOutput = 0,
			.m_ToNode = MIX_COUNT + 1,
			.m_ToInput = 0,
		}
	);

	const std::unique_ptr<editor::MaterialDocument> document = editor::MakeMaterialDocument(description, "large");
	REQUIRE(document != nullptr);
	document->Update();
	const editor::MaterialResult* const result = document->Material();
	REQUIRE(result != nullptr);
	REQUIRE(result->m_IsOk);
	CHECK(material::ParameterRowCount(result->m_ParameterPlaces) <= material::MAX_PARAMETER_ROWS);
}

// Past the parameter block the values are baked into the text, so an overflow folds into the shader as "inf".
TEST_CASE("ABakedOverflowOfALargeGraphIsAnErrorAndNotShaderText")
{
	REQUIRE(editor::IsMaterialSceneAvailable());
	const material::NodeCatalog& catalogue = editor::MaterialCatalogue();
	const u32 mix = material::FindNodeType(catalogue, "MixColor");
	const u32 power = material::FindNodeType(catalogue, "Power");
	const u32 surface = material::FindNodeType(catalogue, "OpenPbrSurface");
	const u32 output = material::FindNodeType(catalogue, "MaterialOutput");
	REQUIRE(mix != material::INVALID_TYPE);
	REQUIRE(power != material::INVALID_TYPE);
	// each Mix Color of the chain keeps one row of values
	constexpr u32 MIX_COUNT = material::MAX_PARAMETER_ROWS + 64;
	material::MaterialDescription description;

	for (u32 i = 0; i < MIX_COUNT; ++i)
	{
		description.m_Nodes.push_back({ .m_Type = mix });

		if (i > 0)
		{
			description.m_Links.push_back
			(
				{
					.m_FromNode = i - 1,
					.m_FromOutput = 0,
					.m_ToNode = i,
					.m_ToInput = 1,
				}
			);
		}
	}

	description.m_Nodes.push_back({ .m_Type = surface });
	description.m_Nodes.push_back({ .m_Type = output });
	description.m_Nodes.push_back({ .m_Type = power });
	description.m_Links.push_back
	(
		{
			.m_FromNode = MIX_COUNT - 1,
			.m_FromOutput = 0,
			.m_ToNode = MIX_COUNT,
			.m_ToInput = 0,
		}
	);

	description.m_Links.push_back
	(
		{
			.m_FromNode = MIX_COUNT,
			.m_FromOutput = 0,
			.m_ToNode = MIX_COUNT + 1,
			.m_ToInput = 0,
		}
	);

	description.m_Links.push_back
	(
		{
			.m_FromNode = MIX_COUNT + 2,
			.m_FromOutput = 0,
			.m_ToNode = MIX_COUNT,
			.m_ToInput = 1,
		}
	);

	description.m_Values.push_back
	(
		{
			.m_Node = MIX_COUNT + 2,
			.m_Input = 0,
			.m_Value = { 1.0e30f, 0.0f, 0.0f, 0.0f },
		}
	);

	description.m_Values.push_back
	(
		{
			.m_Node = MIX_COUNT + 2,
			.m_Input = 1,
			.m_Value = { 2.0f, 0.0f, 0.0f, 0.0f },
		}
	);

	const std::unique_ptr<editor::MaterialDocument> document = editor::MakeMaterialDocument(description, "overflow");
	REQUIRE(document != nullptr);
	document->Update();
	const editor::MaterialResult* const result = document->Material();
	REQUIRE(result != nullptr);
	CHECK(result->m_ErrorCount > 0);
	CHECK_FALSE(result->m_IsOk);
}

// The preview keeps drawing the last good text: the parameters it packs must be the ones of that text.
TEST_CASE("AFailedBakeKeepsTheParameterPlacesOfTheLastGoodText")
{
	REQUIRE(editor::IsMaterialSceneAvailable());
	const material::NodeCatalog& catalogue = editor::MaterialCatalogue();
	const u32 mix = material::FindNodeType(catalogue, "MixColor");
	material::MaterialDescription description;
	description.m_Nodes.push_back({ .m_Type = material::FindNodeType(catalogue, "OpenPbrSurface") });
	description.m_Nodes.push_back({ .m_Type = material::FindNodeType(catalogue, "MaterialOutput") });
	description.m_Nodes.push_back({ .m_Type = material::FindNodeType(catalogue, "Power") });
	description.m_Links.push_back
	(
		{
			.m_FromNode = 0,
			.m_FromOutput = 0,
			.m_ToNode = 1,
			.m_ToInput = 0,
		}
	);

	description.m_Links.push_back
	(
		{
			.m_FromNode = 2,
			.m_FromOutput = 0,
			.m_ToNode = 0,
			.m_ToInput = 1,
		}
	);

	// the GPU works this out; written into the text it would overflow
	description.m_Values.push_back
	(
		{
			.m_Node = 2,
			.m_Input = 0,
			.m_Value = { 1.0e30f, 0.0f, 0.0f, 0.0f },
		}
	);

	description.m_Values.push_back
	(
		{
			.m_Node = 2,
			.m_Input = 1,
			.m_Value = { 2.0f, 0.0f, 0.0f, 0.0f },
		}
	);

	const std::unique_ptr<editor::MaterialDocument> document = editor::MakeMaterialDocument(description, "grown");
	REQUIRE(document != nullptr);
	document->Update();
	const editor::MaterialResult* const result = document->Material();
	REQUIRE(result->m_IsOk);
	const u64 version = result->m_Version;
	const std::size_t placeCount = result->m_ParameterPlaces.size();
	const u32 rowCount = material::ParameterRowCount(result->m_ParameterPlaces);
	REQUIRE(placeCount > 0);

	// more values than the parameter block holds: they are baked into the text, and the overflow is an error
	constexpr u32 MIX_COUNT = material::MAX_PARAMETER_ROWS + 64;
	editor::NodeInsertion chain;
	chain.m_Nodes.resize(MIX_COUNT);

	for (u32 i = 0; i < MIX_COUNT; ++i)
	{
		chain.m_Nodes[i].m_NodeTypeIndex = mix;

		if (i > 0)
		{
			chain.m_Links.push_back
			(
				{
					.m_FromNode = i - 1,
					.m_FromOutput = 0,
					.m_ToNode = i,
					.m_ToInput = 1,
				}
			);
		}
	}

	const editor::InsertionResult added = document->InsertNodes(chain, editor::PASTE_STEP_LABEL);
	REQUIRE(added.m_Nodes.size() == MIX_COUNT);
	// copies: connecting changes the view
	const ui::NodeRow surface = document->View().m_Nodes[0];
	const ui::NodeRow last = document->View().m_Nodes[added.m_Nodes.back()];
	REQUIRE(document->Connect(last.m_FirstSocket, surface.m_FirstSocket + surface.m_OutputCount));
	document->Update();
	REQUIRE_FALSE(result->m_IsOk);
	REQUIRE(result->m_Version == version);
	CHECK(result->m_ParameterPlaces.size() == placeCount);
	CHECK(material::ParameterRowCount(result->m_ParameterPlaces) == rowCount);
	CHECK(result->m_ParameterPlaces.size() * material::PARAMETER_ROW_FLOATS == result->m_Parameters.size());
}

TEST_CASE("MaterialXImportReportsSkippedLinks")
{
	REQUIRE(editor::IsMaterialSceneAvailable());
	const u32 mix = material::FindNodeType(editor::MaterialCatalogue(), "MixColor");
	REQUIRE(mix != material::INVALID_TYPE);
	material::MaterialDescription description;
	description.m_Nodes.push_back
	(
		{
			.m_Type = mix,
			.m_Position = { 0.0f, 0.0f },
		}
	);

	description.m_Nodes.push_back
	(
		{
			.m_Type = mix,
			.m_Position = { 300.0f, 0.0f },
		}
	);

	description.m_Links.push_back
	(
		{
			.m_FromNode = 0,
			.m_FromOutput = 0,
			.m_ToNode = 1,
			.m_ToInput = 1,
		}
	);

	description.m_Links.push_back
	(
		{
			.m_FromNode = 1,
			.m_FromOutput = 0,
			.m_ToNode = 0,
			.m_ToInput = 1,
		}
	); // closes a cycle: the graph refuses it

	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	REQUIRE(editor::OpenImportedMaterial(*workspace, description, "cycle", 0));
	CHECK(workspace->m_Document->View().m_Links.size() == 1);
	REQUIRE(workspace->m_Log.size() >= 2);
	const editor::LogLine& warning = workspace->m_Log[workspace->m_Log.size() - 2];
	CHECK(warning.m_Level == editor::LogLevel::WARN);
	CHECK(warning.m_Text.find("1 link(s) were left out") != std::string::npos);
	CHECK(workspace->m_Log.back().m_Text.find("2 nodes, 1 links, 1 warnings") != std::string::npos);
}

TEST_CASE("DocumentFileLimitsTheNodeWidth")
{
	REQUIRE(editor::IsMaterialSceneAvailable());
	editor::DocumentFile file;
	file.m_Nodes.resize(2);
	file.m_Nodes[0].m_Type = "MixColor";
	file.m_Nodes[0].m_Settings.m_Width = 100000.0f;
	file.m_Nodes[1].m_Type = "MixColor";
	file.m_Nodes[1].m_Settings.m_Width = WIDTH_A;
	std::string error;
	const std::unique_ptr<editor::MaterialDocument> document = editor::BuildDocumentFromFile(file, nullptr, &error, nullptr);

	REQUIRE(document != nullptr);
	CHECK(document->StoredNodeSettings(0).m_Width == WIDEST_CARD);
	CHECK(document->StoredNodeSettings(1).m_Width == WIDTH_A);
}

TEST_CASE("DocumentFileRefusesFramesThatBreakTheView")
{
	REQUIRE(editor::IsMaterialSceneAvailable());
	editor::DocumentFile file;
	file.m_Nodes.resize(1);
	file.m_Nodes[0].m_Type = "MixColor";
	file.m_Frames.resize(1);
	file.m_Frames[0].m_Size[0] = 100.0f;
	file.m_Frames[0].m_Size[1] = 100.0f;
	std::string error;
	CHECK(editor::ValidateDocumentFile(file, &error));
	file.m_Nodes[0].m_Position[0] = std::numeric_limits<f32>::quiet_NaN();
	CHECK(!editor::ValidateDocumentFile(file, &error));
	CHECK(error.find("node 0 has a position") != std::string::npos);
	file.m_Nodes[0].m_Position[0] = 0.0f;
	file.m_Nodes[0].m_Position[1] = std::numeric_limits<f32>::infinity();
	CHECK(!editor::ValidateDocumentFile(file, &error));
	file.m_Nodes[0].m_Position[1] = 0.0f;
	file.m_Frames[0].m_Size[1] = std::numeric_limits<f32>::quiet_NaN();
	CHECK(!editor::ValidateDocumentFile(file, &error));
	CHECK(error.find("frame 0 has a position or size") != std::string::npos);
	file.m_Frames[0].m_Size[1] = -1.0f;
	CHECK(!editor::ValidateDocumentFile(file, &error));
	file.m_Frames[0].m_Size[1] = 100.0f;
	file.m_Frames[0].m_Position[0] = std::numeric_limits<f32>::infinity();
	CHECK(!editor::ValidateDocumentFile(file, &error));
}

TEST_CASE("DocumentUndoRefusesASettingsPatchPastTheSettings")
{
	REQUIRE(editor::IsMaterialSceneAvailable());
	std::unique_ptr<editor::MaterialDocument> document = MakePBR();
	REQUIRE(document != nullptr);
	std::vector<u8> payload;
	AppendValueBytes(payload, WIDTH_B);
	// The change targets node slot 0: inside the settings it is written.
	CHECK
	(
		ApplyDocumentPayload
		(
			*document,
			editor::GraphDocumentOp::NODE_SETTINGS,
			offsetof(editor::NodeSettings, m_Width),
			payload
		) == undo::UndoError::NONE
	);

	CHECK(document->StoredNodeSettingsOfSlot(0).m_Width == WIDTH_B);
	CHECK
	(
		ApplyDocumentPayload(*document, editor::GraphDocumentOp::NODE_SETTINGS, sizeof(editor::NodeSettings), payload) ==
		undo::UndoError::APPLY_FAILED
	);
}

TEST_CASE("AFrameAroundARerouteIsAsWideAsTheDot")
{
	editor::MockDocument document("reroute");
	REQUIRE(document.AddReroute({ .x = 0.0f, .y = 0.0f }, ui::SocketType::FLOAT) != ui::INVALID_INDEX);

	const ui::SelectionBitset selection = { 1 };
	document.WrapInFrame(selection, "Dot");
	REQUIRE(document.View().m_Frames.size() == 1);

	// The dot is as wide as it is high, and the padding is the same on every side; only the title adds height.
	const ui::Vec2 size = document.View().m_Frames[0].m_Size;
	CHECK(size.x == size.y - ui::FRAME_HEADER_HEIGHT);
}

TEST_CASE("AFrameAroundAFrameLeavesTheInnerHeaderFree")
{
	REQUIRE(editor::IsMaterialSceneAvailable());
	std::unique_ptr<editor::MaterialDocument> document = MakePBR();
	REQUIRE(document != nullptr);
	const ui::SelectionBitset selection = { 1, 1 };
	document->WrapInFrame(selection, "Inner");
	document->WrapInFrame(selection, "Outer");
	const size_t frameCount = document->View().m_Frames.size();
	REQUIRE(frameCount >= 2);

	const ui::FrameRow inner = document->View().m_Frames[frameCount - 2];
	const ui::FrameRow outer = document->View().m_Frames[frameCount - 1];
	CHECK(outer.m_Position.y <= inner.m_Position.y - ui::FRAME_HEADER_HEIGHT);
	CHECK(outer.m_Position.x < inner.m_Position.x);
}

// A card moved inwards leaves the inner frame sticking out past the new bounds.
TEST_CASE("AFrameAroundALooseFrameLeavesItsHeaderFree")
{
	REQUIRE(editor::IsMaterialSceneAvailable());
	std::unique_ptr<editor::MaterialDocument> document = MakePBR();
	REQUIRE(document != nullptr);
	const ui::SelectionBitset selection = { 1, 1 };
	document->WrapInFrame(selection, "Inner");
	const u32 right = document->View().m_Nodes[0].m_Position.x > document->View().m_Nodes[1].m_Position.x ? 0u : 1u;
	const u32 moved[] = { right };
	document->MoveSelection(moved, {}, { .x = -ui::FRAME_HEADER_HEIGHT, .y = 0.0f });
	document->WrapInFrame(selection, "Outer");
	const size_t frameCount = document->View().m_Frames.size();
	REQUIRE(frameCount >= 2);

	const ui::FrameRow inner = document->View().m_Frames[frameCount - 2];
	const ui::FrameRow outer = document->View().m_Frames[frameCount - 1];
	CHECK(outer.m_Position.y <= inner.m_Position.y - ui::FRAME_HEADER_HEIGHT);
}

TEST_CASE("DocumentUndoKeepsTheFramesWhenAPayloadEndsEarly")
{
	REQUIRE(editor::IsMaterialSceneAvailable());
	std::unique_ptr<editor::MaterialDocument> document = MakePBR();
	REQUIRE(document != nullptr);
	const ui::SelectionBitset selection = { 1, 1 }; // one flag per node: nodes 0 and 1 selected
	document->WrapInFrame(selection, "First");
	document->WrapInFrame(selection, "Second");
	const size_t frameCount = document->View().m_Frames.size();
	REQUIRE(frameCount >= 2);

	// A frame count the payload cannot hold.
	std::vector<u8> payload;
	AppendValueBytes(payload, u32{ 1000 });
	CHECK(ApplyDocumentPayload(*document, editor::GraphDocumentOp::FRAMES, 0, payload) == undo::UndoError::APPLY_FAILED);

	REQUIRE(document->View().m_Frames.size() == frameCount);

	// One whole frame row, then a title length with no characters behind it.
	payload.clear();
	AppendValueBytes(payload, u32{ 1 });
	AppendValueBytes(payload, ui::FrameRow{});
	AppendValueBytes(payload, u32{ 100 });
	CHECK(ApplyDocumentPayload(*document, editor::GraphDocumentOp::FRAMES, 0, payload) == undo::UndoError::APPLY_FAILED);

	REQUIRE(document->View().m_Frames.size() == frameCount);
	CHECK(std::string(document->View().m_Frames[frameCount - 1].m_Title) == "Second");

	// A recorded frame table still decodes.
	REQUIRE(document->Undo());
	REQUIRE(document->View().m_Frames.size() == frameCount - 1);
	CHECK(std::string(document->View().m_Frames[frameCount - 2].m_Title) == "First");
}

TEST_CASE("HistoryNavigationSelectsRestoredNodesAndKeepsSelections")
{
	editor::MockDocument document("navigation selection");
	REQUIRE(document.AddNode(0, { 0.0f, 0.0f }) != ui::INVALID_INDEX);
	REQUIRE(document.AddNode(0, { 200.0f, 0.0f }) != ui::INVALID_INDEX);
	REQUIRE(document.AddNode(0, { 400.0f, 0.0f }) != ui::INVALID_INDEX);
	document.ResetHistory();
	ui::SelectionBitset deletedNodes = { 1, 0, 0 };
	ui::SelectionBitset noFrames;
	document.DeleteSelection(deletedNodes, noFrames);
	ui::CanvasState canvas;
	canvas.m_IsNodeSelected.Resize(2);
	canvas.m_IsFrameSelected.Resize(0);
	editor::NavigationSnapshot beforeUndo;
	editor::CaptureNavigationSnapshot(beforeUndo, document.View(), canvas);
	REQUIRE(document.Undo());
	editor::SelectNavigationChanges(beforeUndo, document.View(), canvas);
	REQUIRE(canvas.m_IsNodeSelected.Size() == 3);
	CHECK(canvas.m_IsNodeSelected[0] == 1);
	CHECK(canvas.m_IsNodeSelected[1] == 0);
	CHECK(canvas.m_IsNodeSelected[2] == 0);

	canvas.m_IsNodeSelected = { 0, 0, 1 };
	editor::NavigationSnapshot beforeRedo;
	editor::CaptureNavigationSnapshot(beforeRedo, document.View(), canvas);
	REQUIRE(document.Redo());
	editor::SelectNavigationChanges(beforeRedo, document.View(), canvas);
	REQUIRE(canvas.m_IsNodeSelected.Size() == 2);
	CHECK(canvas.m_IsNodeSelected[0] == 0);
	CHECK(canvas.m_IsNodeSelected[1] == 1);
}

TEST_CASE("NavigationMatchesDuplicateFramesAndReorderedKeys")
{
	constexpr u32 COUNT = 200;
	std::vector<ui::FrameRow> frames(COUNT);
	std::vector<ui::NodeRow> nodes(COUNT);
	ui::CanvasState canvas;
	canvas.m_IsFrameSelected.Resize(COUNT);
	canvas.m_IsNodeSelected.Resize(COUNT);

	for (u32 i = 0; i < COUNT; ++i)
	{
		frames[i].m_Title = "same";
		nodes[i].m_Key = i + 1;
		canvas.m_IsFrameSelected.Set(i, i % 3 == 0);
		canvas.m_IsNodeSelected.Set(i, i % 5 == 0);
	}

	ui::GraphView view;
	view.m_Nodes = nodes;
	view.m_Frames = frames;
	editor::NavigationSnapshot snapshot;
	editor::CaptureNavigationSnapshot(snapshot, view, canvas);
	std::reverse(nodes.begin(), nodes.end());
	editor::SelectNavigationChanges(snapshot, view, canvas);

	for (u32 i = 0; i < COUNT; ++i)
	{
		CHECK(canvas.m_IsFrameSelected[i] == (i % 3 == 0));
		CHECK(canvas.m_IsNodeSelected[i] == ((COUNT - 1 - i) % 5 == 0));
	}

	frames.back().m_Title = "different";
	editor::SelectNavigationChanges(snapshot, view, canvas);

	for (u32 i = 0; i < COUNT; ++i)
	{
		CHECK(canvas.m_IsFrameSelected[i] == (i == COUNT - 1));
		CHECK(canvas.m_IsNodeSelected[i] == 0);
	}
}

TEST_CASE("HistoryNavigationMatchesNodesWithoutAKeyByTheirPlaceAndStaysInsideTheSockets")
{
	// The second node names two sockets past the end of the list.
	std::array<ui::NodeRow, 2> nodes{};
	nodes[0].m_InputCount = 1;
	nodes[1].m_FirstSocket = 1;
	nodes[1].m_InputCount = 2;
	const std::array<ui::SocketRow, 1> sockets{};
	ui::GraphView view;
	view.m_Nodes = nodes;
	view.m_Sockets = sockets;
	ui::CanvasState canvas;
	canvas.m_IsNodeSelected = { 0, 1 };
	editor::NavigationSnapshot before;
	editor::CaptureNavigationSnapshot(before, view, canvas);
	canvas.m_IsNodeSelected = { 1, 0 };
	editor::SelectNavigationChanges(before, view, canvas);
	REQUIRE(canvas.m_IsNodeSelected.Size() == 2);
	// Nothing changed, so the earlier selection comes back.
	CHECK(canvas.m_IsNodeSelected[0] == 0);
	CHECK(canvas.m_IsNodeSelected[1] == 1);
}

TEST_CASE("ANodeInAReusedSlotGetsAKeyOfItsOwn")
{
	editor::GraphDocument document("reused slot");
	REQUIRE(document.AddNode(0, { 0.0f, 0.0f }) != ui::INVALID_INDEX);
	const u32 deletedKey = document.View().m_Nodes[0].m_Key;
	std::vector<graph::NodeHandle> handles;
	graph::ListNodes(document.Graph(), handles);
	REQUIRE(handles.size() == 1);
	const graph::NodeHandle deleted = handles[0];
	const ui::SelectionBitset selected = { 1 };
	document.DeleteSelection(selected, {});
	REQUIRE(document.AddNode(0, { 200.0f, 0.0f }) != ui::INVALID_INDEX);

	// Past the step limit the history forgets the first node and its removal, which gives the slot back.
	const std::vector<u32> moved = { 0 };

	for (u32 step = 0; step < undo::DEFAULT_STEP_LIMIT; ++step)
	{
		document.MoveSelection(moved, {}, { .x = 1.0f, .y = 0.0f });
	}

	const u32 added = document.AddNode(0, { .x = 400.0f, .y = 0.0f });
	REQUIRE(added != ui::INVALID_INDEX);
	graph::ListNodes(document.Graph(), handles);
	bool isSlotReused = false;

	for (const graph::NodeHandle handle : handles)
	{
		isSlotReused = isSlotReused ||
			(handle.m_Index == deleted.m_Index && handle.m_Generation != deleted.m_Generation);
	}

	REQUIRE(isSlotReused);
	CHECK(document.View().m_Nodes[added].m_Key != deletedKey);
}

// In the "delete and reconnect" cases the removed nodes are added last, so the kept ones keep their view indices.
TEST_CASE("DeleteAndReconnectKeepsAChainAcrossTheRemovedMiddleNodeInBothDocuments")
{
	for (const bool useGraph : { false, true })
	{
		CAPTURE(useGraph);
		std::unique_ptr<editor::IDocument> document = editor::MakeSceneWithBackend("empty", useGraph);
		REQUIRE(document != nullptr);
		const u32 first = document->AddNode(editor::FindNodeType("Math"), { .x = 0.0f, .y = 0.0f });
		const u32 last = document->AddNode(editor::FindNodeType("Math"), { .x = 600.0f, .y = 0.0f });
		const u32 middle = document->AddNode(editor::FindNodeType("Math"), { .x = 300.0f, .y = 0.0f });
		REQUIRE(document->Connect(FirstOutput(*document, first), InputAt(*document, middle, 0)));
		REQUIRE(document->Connect(FirstOutput(*document, middle), InputAt(*document, last, 1)));

		document->DeleteAndReconnect(MarkNodes(*document, { middle }));

		REQUIRE(document->View().m_Nodes.size() == 2);
		REQUIRE(document->View().m_Links.size() == 1);
		CHECK(HasLink(*document, FirstOutput(*document, first), InputAt(*document, last, 1)));
	}
}

TEST_CASE("DeleteAndReconnectWalksThroughTwoRemovedNodesInARowInBothDocuments")
{
	for (const bool useGraph : { false, true })
	{
		CAPTURE(useGraph);
		std::unique_ptr<editor::IDocument> document = editor::MakeSceneWithBackend("empty", useGraph);
		REQUIRE(document != nullptr);
		const u32 first = document->AddNode(editor::FindNodeType("Math"), { .x = 0.0f, .y = 0.0f });
		const u32 last = document->AddNode(editor::FindNodeType("Math"), { .x = 900.0f, .y = 0.0f });
		const u32 second = document->AddNode(editor::FindNodeType("Math"), { .x = 300.0f, .y = 0.0f });
		const u32 third = document->AddNode(editor::FindNodeType("Math"), { .x = 600.0f, .y = 0.0f });
		// The chain goes through the second input of the first removed node: its first input has no link.
		REQUIRE(document->Connect(FirstOutput(*document, first), InputAt(*document, second, 1)));
		REQUIRE(document->Connect(FirstOutput(*document, second), InputAt(*document, third, 0)));
		REQUIRE(document->Connect(FirstOutput(*document, third), InputAt(*document, last, 0)));

		document->DeleteAndReconnect(MarkNodes(*document, { second, third }));

		REQUIRE(document->View().m_Nodes.size() == 2);
		REQUIRE(document->View().m_Links.size() == 1);
		CHECK(HasLink(*document, FirstOutput(*document, first), InputAt(*document, last, 0)));
	}
}

TEST_CASE("DeleteAndReconnectDropsALinkWhoseDestinationRefusesEverySourceInBothDocuments")
{
	for (const bool useGraph : { false, true })
	{
		CAPTURE(useGraph);
		std::unique_ptr<editor::IDocument> document = editor::MakeSceneWithBackend("empty", useGraph);
		REQUIRE(document != nullptr);
		const u32 value = document->AddNode(editor::FindNodeType("Value"), { .x = 0.0f, .y = 0.0f });
		const u32 output = document->AddNode(editor::FindNodeType("Material Output"), { .x = 600.0f, .y = 0.0f });

		const u32 emission = document->AddNode(editor::FindNodeType("Emission"), { .x = 300.0f, .y = 0.0f });

		// A number may feed the strength of the emission, but not the surface that the emission feeds.
		REQUIRE(document->Connect(FirstOutput(*document, value), InputAt(*document, emission, 1)));
		REQUIRE(document->Connect(FirstOutput(*document, emission), InputAt(*document, output, 0)));

		document->DeleteAndReconnect(MarkNodes(*document, { emission }));

		CHECK(document->View().m_Nodes.size() == 2);
		CHECK(document->View().m_Links.empty());
	}
}

TEST_CASE("DeleteAndReconnectTakesTheFirstInputInSocketOrderThatTheDestinationAcceptsInBothDocuments")
{
	for (const bool useGraph : { false, true })
	{
		CAPTURE(useGraph);
		std::unique_ptr<editor::IDocument> document = editor::MakeSceneWithBackend("empty", useGraph);
		REQUIRE(document != nullptr);
		const u32 value = document->AddNode(editor::FindNodeType("Value"), { .x = 0.0f, .y = 0.0f });
		const u32 emission = document->AddNode(editor::FindNodeType("Emission"), { .x = 0.0f, .y = 200.0f });

		const u32 diffuse = document->AddNode(editor::FindNodeType("Diffuse BSDF"), { .x = 0.0f, .y = 400.0f });

		const u32 output = document->AddNode(editor::FindNodeType("Material Output"), { .x = 600.0f, .y = 0.0f });

		const u32 mix = document->AddNode(editor::FindNodeType("Mix Shader"), { .x = 300.0f, .y = 0.0f });
		// The links are made last input first: the order of the sockets decides, not the order of the links.
		REQUIRE(document->Connect(FirstOutput(*document, diffuse), InputAt(*document, mix, 2)));
		REQUIRE(document->Connect(FirstOutput(*document, emission), InputAt(*document, mix, 1)));
		REQUIRE(document->Connect(FirstOutput(*document, value), InputAt(*document, mix, 0)));
		REQUIRE(document->Connect(FirstOutput(*document, mix), InputAt(*document, output, 0)));

		document->DeleteAndReconnect(MarkNodes(*document, { mix }));

		REQUIRE(document->View().m_Links.size() == 1);
		CHECK(HasLink(*document, FirstOutput(*document, emission), InputAt(*document, output, 0)));
	}
}

TEST_CASE("DeleteAndReconnectFeedsEveryDestinationOfARemovedNodeInBothDocuments")
{
	for (const bool useGraph : { false, true })
	{
		CAPTURE(useGraph);
		std::unique_ptr<editor::IDocument> document = editor::MakeSceneWithBackend("empty", useGraph);
		REQUIRE(document != nullptr);
		const u32 source = document->AddNode(editor::FindNodeType("Math"), { .x = 0.0f, .y = 0.0f });
		const u32 math = document->AddNode(editor::FindNodeType("Math"), { .x = 600.0f, .y = 0.0f });
		const u32 mixColor = document->AddNode(editor::FindNodeType("Mix Color"), { .x = 600.0f, .y = 200.0f });

		const u32 middle = document->AddNode(editor::FindNodeType("Math"), { .x = 300.0f, .y = 0.0f });
		REQUIRE(document->Connect(FirstOutput(*document, source), InputAt(*document, middle, 0)));
		REQUIRE(document->Connect(FirstOutput(*document, middle), InputAt(*document, math, 0)));
		// A number into a colour input: the new link needs the same conversion.
		REQUIRE(document->Connect(FirstOutput(*document, middle), InputAt(*document, mixColor, 1)));

		document->DeleteAndReconnect(MarkNodes(*document, { middle }));

		REQUIRE(document->View().m_Links.size() == 2);
		CHECK(HasLink(*document, FirstOutput(*document, source), InputAt(*document, math, 0)));
		CHECK(HasLink(*document, FirstOutput(*document, source), InputAt(*document, mixColor, 1)));
	}
}

TEST_CASE("DeleteAndReconnectIsOneUndoStepThatRedoRepeatsInBothDocuments")
{
	for (const bool useGraph : { false, true })
	{
		CAPTURE(useGraph);
		std::unique_ptr<editor::IDocument> document = editor::MakeSceneWithBackend("empty", useGraph);
		REQUIRE(document != nullptr);
		const u32 first = document->AddNode(editor::FindNodeType("Math"), { .x = 0.0f, .y = 0.0f });
		const u32 last = document->AddNode(editor::FindNodeType("Math"), { .x = 600.0f, .y = 0.0f });
		const u32 middle = document->AddNode(editor::FindNodeType("Math"), { .x = 300.0f, .y = 0.0f });
		REQUIRE(document->Connect(FirstOutput(*document, first), InputAt(*document, middle, 0)));
		REQUIRE(document->Connect(FirstOutput(*document, middle), InputAt(*document, last, 0)));
		const u32 steps = undo::StepCount(*document->History());

		document->DeleteAndReconnect(MarkNodes(*document, {})); // nothing marked: no step
		CHECK(undo::StepCount(*document->History()) == steps);

		document->DeleteAndReconnect(MarkNodes(*document, { middle }));
		CHECK(undo::StepCount(*document->History()) == steps + 1);
		CHECK(std::string(document->UndoLabel()) == editor::DELETE_AND_RECONNECT_STEP_LABEL);

		ui::CanvasState canvas;
		editor::NavigationSnapshot beforeUndo;
		editor::CaptureNavigationSnapshot(beforeUndo, document->View(), canvas);
		REQUIRE(document->Undo());
		editor::SelectNavigationChanges(beforeUndo, document->View(), canvas);
		REQUIRE(document->View().m_Nodes.size() == 3);
		REQUIRE(document->View().m_Links.size() == 2);
		CHECK(HasLink(*document, FirstOutput(*document, first), InputAt(*document, middle, 0)));
		CHECK(HasLink(*document, FirstOutput(*document, middle), InputAt(*document, last, 0)));
		// As after undoing Delete, the selection is what came back or got its link back.
		REQUIRE(canvas.m_IsNodeSelected.Size() == 3);
		CHECK(canvas.m_IsNodeSelected[first] == 0);
		CHECK(canvas.m_IsNodeSelected[last] == 1);
		CHECK(canvas.m_IsNodeSelected[middle] == 1);

		REQUIRE(document->Redo());
		REQUIRE(document->View().m_Nodes.size() == 2);
		REQUIRE(document->View().m_Links.size() == 1);
		CHECK(HasLink(*document, FirstOutput(*document, first), InputAt(*document, last, 0)));
	}
}

// The undo history is bound to the addresses of the tables on every navigation call, so they must not move or be copied.
static_assert(!std::is_copy_constructible_v<editor::DocumentTables> && !std::is_move_constructible_v<editor::DocumentTables>);
static_assert(!std::is_copy_assignable_v<editor::DocumentTables> && !std::is_move_assignable_v<editor::DocumentTables>);
static_assert(!std::is_copy_constructible_v<editor::GraphDocument> && !std::is_move_constructible_v<editor::GraphDocument>);

TEST_CASE("TheTablesStayWhereTheUndoBindingsPointWhileTheDocumentGrows")
{
	constexpr u32 NODE_COUNT = 300; // enough for every table vector to reallocate several times
	editor::GraphDocument document("tables stay");
	editor::DocumentTables* const tables = const_cast<editor::DocumentTables*>(&document.Tables());
	const editor::DocumentBindings before = editor::MakeBindings(*tables);
	CHECK(before.m_Items[0].m_Context == &tables->m_Graph);
	CHECK(before.m_Items[1].m_Context == tables);
	CHECK(&document.Graph() == &tables->m_Graph);

	for (u32 node = 0; node < NODE_COUNT; ++node)
	{
		REQUIRE(document.AddNode(0, { static_cast<f32>(node), 0.0f }) != ui::INVALID_INDEX);
	}

	const std::vector<u32> moved = { 0 };
	const ui::Vec2 start = document.View().m_Nodes[0].m_Position;
	document.MoveSelection(moved, {}, { .x = 5.0f, .y = 0.0f });

	// Nothing moved: the same addresses, so bindings made before the growth are still the ones made now.
	const editor::DocumentBindings after = editor::MakeBindings(*tables);
	CHECK(&document.Tables() == tables);
	CHECK(after.m_Items[0].m_Context == before.m_Items[0].m_Context);
	CHECK(after.m_Items[1].m_Context == before.m_Items[1].m_Context);

	// An undo reaches the live sidecar (a row change of the document's own domain) and the live graph.
	REQUIRE(document.Undo());
	CHECK(document.View().m_Nodes[0].m_Position == start);

	while (document.CanUndo())
	{
		REQUIRE(document.Undo());
	}

	CHECK(document.View().m_Nodes.empty());

	while (document.CanRedo())
	{
		REQUIRE(document.Redo());
	}

	CHECK(document.View().m_Nodes.size() == NODE_COUNT);
	CHECK(&document.Tables() == tables);
}

TEST_CASE("ADocumentOwnedByAPointerKeepsItsTablesAndTheViewStaysValidUntilTheNextEdit")
{
	std::unique_ptr<editor::GraphDocument> document = std::make_unique<editor::GraphDocument>("view lifetime");
	const editor::DocumentTables* const tables = &document->Tables();
	REQUIRE(document->AddNode(0, { 0.0f, 0.0f }) != ui::INVALID_INDEX);
	const ui::GraphView view = document->View();
	const ui::NodeRow* const rows = view.m_Nodes.data();

	// Reading again (const calls) does not rebuild the rows the first view points into.
	CHECK(document->View().m_Nodes.data() == rows);
	CHECK(document->NodeTypeIndex(0) == 0);
	CHECK(document->View().m_Revision == view.m_Revision);

	// Moving the owner (not the document) keeps the tables where they are.
	std::unique_ptr<editor::GraphDocument> moved = std::move(document);
	CHECK(&moved->Tables() == tables);
	moved->MoveSelection(std::vector<u32>{ 0 }, {}, { .x = 1.0f, .y = 0.0f });
	CHECK(moved->View().m_Revision != view.m_Revision);
	CHECK(moved->Undo());
	CHECK(&moved->Tables() == tables);
}

TEST_CASE("ADocumentReturnsEveryBlockToItsAllocator")
{
	core::AllocationTracker tracker
	{
		.m_Parent = core::HeapAllocator(),
		.m_Name = "graph document",
	};

	{
		editor::GraphDocument document("tracked", nullptr, nullptr, core::TrackingAllocator(tracker));
		const u64 emptyBytes = core::GetAllocationStats(tracker).m_LiveBytes;
		CHECK(emptyBytes != 0); // the graph pools
		const u32 node = document.AddNode(0, { .x = 0.0f, .y = 0.0f });
		REQUIRE(node != ui::INVALID_INDEX);
		// the sidecar and view rows
		CHECK(core::GetAllocationStats(tracker).m_LiveBytes > emptyBytes);

		const ui::SelectionBitset selected = { 1 };
		document.WrapInFrame(selected, "frame");
		document.MoveSelection(std::vector<u32>{ node }, std::vector<u32>{ 0 }, { .x = 5.0f, .y = 0.0f });

		document.RemoveSelection(selected, selected, "Delete");

		while (document.CanUndo())
		{
			REQUIRE(document.Undo());
			document.View();
		}

		while (document.CanRedo())
		{
			REQUIRE(document.Redo());
			document.View();
		}
	}
	CHECK(core::GetAllocationStats(tracker).m_AllocationCount != 0);
	CHECK(core::ReportLeaks(tracker) == 0);
}

namespace
{
	// True when every row of the two views is the same (names, types, values, flags, positions, links); the rows hold pointers
	// and padding, so they are compared field by field.
	bool AreViewsEqual(const ui::GraphView& a, const ui::GraphView& b)
	{
		if (a.m_Nodes.size() != b.m_Nodes.size() ||
			a.m_Sockets.size() != b.m_Sockets.size() ||
			a.m_Links.size() != b.m_Links.size())
		{
			return false;
		}

		for (std::size_t i = 0; i < a.m_Nodes.size(); ++i)
		{
			const ui::NodeRow& x = a.m_Nodes[i];
			const ui::NodeRow& y = b.m_Nodes[i];

			if (x.m_Key != y.m_Key ||
				x.m_Flags != y.m_Flags ||
				x.m_FirstSocket != y.m_FirstSocket ||
				x.m_OutputCount != y.m_OutputCount ||
				x.m_InputCount != y.m_InputCount ||
				x.m_Position.x != y.m_Position.x ||
				x.m_Position.y != y.m_Position.y ||
				x.m_Width != y.m_Width ||
				x.m_PreviewColor.r != y.m_PreviewColor.r)
			{
				return false;
			}
		}

		for (std::size_t i = 0; i < a.m_Sockets.size(); ++i)
		{
			const ui::SocketRow& x = a.m_Sockets[i];
			const ui::SocketRow& y = b.m_Sockets[i];

			if (std::strcmp(x.m_Name, y.m_Name) != 0 ||
				x.m_Type != y.m_Type ||
				x.m_TypeId != y.m_TypeId ||
				x.m_HasValue != y.m_HasValue ||
				x.m_Value != y.m_Value ||
				x.m_Color != y.m_Color ||
				x.m_Vector != y.m_Vector)
			{
				return false;
			}
		}

		for (std::size_t i = 0; i < a.m_Links.size(); ++i)
		{
			if (a.m_Links[i].m_FromSocket != b.m_Links[i].m_FromSocket ||
				a.m_Links[i].m_ToSocket != b.m_Links[i].m_ToSocket)
			{
				return false;
			}
		}

		return true;
	}

	// Rebuilds the view of `tables` from the graph, the way every structural edit does.
	ui::GraphView RebuiltView(const editor::DocumentTables& tables)
	{
		tables.m_View.m_BuiltRevision = 0;

		return editor::MakeGraphView(tables);
	}
} // namespace

TEST_CASE("ASliderDragPatchesTheViewAndMatchesAFullRebuild")
{
	std::unique_ptr<editor::IDocument> document = editor::MakeSceneWithBackend("empty", true);
	REQUIRE(document != nullptr);
	auto* graphDocument = dynamic_cast<editor::GraphDocument*>(document.get());
	REQUIRE(graphDocument != nullptr);
	const editor::DocumentTables& tables = graphDocument->Tables();

	std::vector<u32> nodes;

	for (u32 i = 0; i < 40; ++i)
	{
		nodes.push_back(document->AddNode(editor::FindNodeType("Math"), { .x = 300.0f * i, .y = 0.0f }));
	}

	for (u32 i = 0; i + 1 < nodes.size(); ++i)
	{
		REQUIRE(document->Connect(FirstOutput(*document, nodes[i]), InputAt(*document, nodes[i + 1], 0)));
	}

	MARK_UNUSED(document->View());

	const u32 rebuildsBefore = tables.m_View.m_RebuildCount;
	const u32 patchesBefore = tables.m_View.m_PatchCount;
	const u32 dragged = InputAt(*document, nodes[7], 1);
	f32 value = 0.0f;

	// a drag: one edit per frame, the view read after each
	for (u32 frame = 0; frame < 30; ++frame)
	{
		value += 0.01f;
		document->SetSocketValue(dragged, value);
		const ui::GraphView patched = document->View();
		CHECK(patched.m_Sockets[dragged].m_Value == doctest::Approx(value));
	}

	CHECK(tables.m_View.m_RebuildCount == rebuildsBefore); // not one full rebuild
	CHECK(tables.m_View.m_PatchCount == patchesBefore + 30);

	// the patched rows are the rows a rebuild writes
	const ui::GraphView patched = document->View();
	std::vector<ui::SocketRow> patchedSockets(patched.m_Sockets.begin(), patched.m_Sockets.end());
	std::vector<ui::NodeRow> patchedNodes(patched.m_Nodes.begin(), patched.m_Nodes.end());
	std::vector<ui::LinkRow> patchedLinks(patched.m_Links.begin(), patched.m_Links.end());
	ui::GraphView before = patched;
	before.m_Sockets = patchedSockets;
	before.m_Nodes = patchedNodes;
	before.m_Links = patchedLinks;
	const ui::GraphView rebuilt = RebuiltView(tables);
	CHECK(AreViewsEqual(before, rebuilt));
	CHECK(tables.m_View.m_RebuildCount == rebuildsBefore + 1);

	// a colour edit and a reset patch too
	const u32 resetInput = InputAt(*document, nodes[3], 1);
	document->SetSocketValue(resetInput, 0.9f);
	MARK_UNUSED(document->View());
	document->ResetSocketsToDefault({ &resetInput, 1 });
	CHECK(document->View().m_Sockets[resetInput].m_Value == doctest::Approx(0.5f));
	CHECK(tables.m_View.m_PatchCount > patchesBefore + 30);

	// a structural edit falls back to a rebuild, and a patch after it still matches
	const u32 rebuildsMid = tables.m_View.m_RebuildCount;
	const u32 added = document->AddNode(editor::FindNodeType("Math"), { .x = 0.0f, .y = 300.0f });
	MARK_UNUSED(document->View());
	CHECK(tables.m_View.m_RebuildCount == rebuildsMid + 1);
	document->SetSocketValue(InputAt(*document, added, 1), 0.25f);
	CHECK(document->View().m_Sockets[InputAt(*document, added, 1)].m_Value == doctest::Approx(0.25f));

	std::vector<ui::SocketRow> afterSockets(document->View().m_Sockets.begin(), document->View().m_Sockets.end());

	ui::GraphView afterView = document->View();
	afterView.m_Sockets = afterSockets;
	CHECK(AreViewsEqual(afterView, RebuiltView(tables)));

	// undo goes through a rebuild and restores the value
	REQUIRE(document->Undo());
	CHECK(document->View().m_Sockets[InputAt(*document, added, 1)].m_Value == doctest::Approx(0.5f));
}

TEST_CASE("AResetOfMoreInputsThanThePatchLimitRebuildsTheView")
{
	std::unique_ptr<editor::IDocument> document = editor::MakeSceneWithBackend("empty", true);
	auto* graphDocument = dynamic_cast<editor::GraphDocument*>(document.get());
	REQUIRE(graphDocument != nullptr);
	const editor::DocumentTables& tables = graphDocument->Tables();
	std::vector<u32> inputs;

	for (u32 i = 0; i < editor::MAX_PATCHED_SOCKETS; ++i)
	{
		const u32 node = document->AddNode(editor::FindNodeType("Math"), { .x = 300.0f * i, .y = 0.0f });
		inputs.push_back(InputAt(*document, node, 0));
		inputs.push_back(InputAt(*document, node, 1));
	}

	for (const u32 input : inputs)
	{
		document->SetSocketValue(input, 0.9f);
	}

	document->EndCoalescing();
	MARK_UNUSED(document->View());
	const u32 rebuildsBefore = tables.m_View.m_RebuildCount;
	const u32 patchesBefore = tables.m_View.m_PatchCount;

	// one batch of 2 * MAX_PATCHED_SOCKETS rows: a rebuild is cheaper than that many patches
	document->ResetSocketsToDefault(inputs);
	const ui::GraphView view = document->View();
	CHECK(tables.m_View.m_RebuildCount == rebuildsBefore + 1);
	CHECK(tables.m_View.m_PatchCount == patchesBefore);

	for (const u32 input : inputs)
	{
		CHECK(view.m_Sockets[input].m_Value == doctest::Approx(0.5f));
	}
}

TEST_CASE("ResetSocketsToDefaultResetsOnlyUnlinkedChangedInputsInOneStepInBothDocuments")
{
	for (const bool useGraph : { false, true })
	{
		CAPTURE(useGraph);
		MathNodes nodes = MakeMathNodes(useGraph);
		editor::IDocument& document = *nodes.m_Document;
		REQUIRE(document.Connect(FirstOutput(document, nodes.m_First), InputAt(document, nodes.m_Second, 0)));

		// 0: changed and unlinked; 1: changed and linked; 2: not changed; 3: an output (never resettable)
		const u32 changed = InputAt(document, nodes.m_Third, 0);
		const u32 linked = InputAt(document, nodes.m_Second, 0);
		const u32 unchanged = InputAt(document, nodes.m_Third, 1);
		const u32 otherChanged = InputAt(document, nodes.m_First, 1);
		document.SetSocketValue(changed, 0.9f);
		document.SetSocketValue(linked, 0.8f);
		document.SetSocketValue(otherChanged, 0.7f);
		document.EndCoalescing();

		const u32 requested[] = { changed, linked,
			unchanged, FirstOutput(document, nodes.m_First),
			otherChanged, 9999 };

		const u32 stepsBefore = document.History()->m_Current;
		document.ResetSocketsToDefault(requested);

		CHECK(document.View().m_Sockets[changed].m_Value == doctest::Approx(0.5f));
		CHECK(document.View().m_Sockets[otherChanged].m_Value == doctest::Approx(0.5f));
		CHECK(document.View().m_Sockets[linked].m_Value == doctest::Approx(0.8f)); // linked: kept
		CHECK(document.View().m_Sockets[unchanged].m_Value == doctest::Approx(0.5f));
		CHECK(document.History()->m_Current == stepsBefore + 1);

		// the batch agrees with asking CanResetSocket for each socket
		for (const u32 socket : requested)
		{
			if (socket < document.View().m_Sockets.size())
			{
				// nothing is left that CanResetSocket would still accept
				const bool isStillResettable = editor::CanResetSocket(document, document.View(), socket);
				CHECK(!isStillResettable);
			}
		}

		REQUIRE(document.Undo());
		CHECK(document.View().m_Sockets[changed].m_Value == doctest::Approx(0.9f));
		CHECK(document.View().m_Sockets[otherChanged].m_Value == doctest::Approx(0.7f));

		const u32 stepsAfterUndo = document.History()->m_Current;
		const u32 linkedOnly[] = { linked };
		document.ResetSocketsToDefault(linkedOnly); // nothing resettable: no step
		CHECK(document.History()->m_Current == stepsAfterUndo);
	}
}

TEST_CASE("AResetOfAnUnknownSocketOrWithoutADeclarationChangesNothingAndRecordsNoStep")
{
	MathNodes nodes = MakeMathNodes(true);
	auto* graphDocument = dynamic_cast<editor::GraphDocument*>(nodes.m_Document.get());
	REQUIRE(graphDocument != nullptr);
	editor::DocumentTables* const tables = const_cast<editor::DocumentTables*>(&graphDocument->Tables());
	const u32 changed = InputAt(*nodes.m_Document, nodes.m_First, 0);
	nodes.m_Document->SetSocketValue(changed, 0.9f);
	nodes.m_Document->EndCoalescing();
	const u32 stepsBefore = nodes.m_Document->History()->m_Current;
	const u32 unknownSocket = static_cast<u32>(nodes.m_Document->View().m_Sockets.size()) + 100;

	const editor::SocketReset invalidResets[] =
	{
		{ .m_Socket = unknownSocket, .m_Declaration = nullptr },
		{ .m_Socket = changed, .m_Declaration = nullptr },
	};

	editor::ResetSocketsToDefault(*tables, invalidResets);
	editor::ResetSocketComponent(*tables, invalidResets[0], 0);
	editor::ResetSocketComponent(*tables, invalidResets[1], 0);

	CHECK(nodes.m_Document->History()->m_Current == stepsBefore);
	CHECK(nodes.m_Document->View().m_Sockets[changed].m_Value == doctest::Approx(0.9f));
}

TEST_CASE("FindResettableSocketsMatchesCanResetSocketForEverySocket")
{
	for (const bool useGraph : { false, true })
	{
		CAPTURE(useGraph);
		MathNodes nodes = MakeMathNodes(useGraph);
		editor::IDocument& document = *nodes.m_Document;
		REQUIRE(document.Connect(FirstOutput(document, nodes.m_First), InputAt(document, nodes.m_Third, 1)));

		document.SetSocketValue(InputAt(document, nodes.m_First, 0), 0.1f);
		document.SetSocketValue(InputAt(document, nodes.m_Third, 1), 0.2f);
		document.SetSocketValue(InputAt(document, nodes.m_Second, 1), 0.3f);

		const ui::GraphView view = document.View();
		std::vector<u32> all;
		std::vector<u32> expected;

		// descending: the order of the request is the order of the answer
		for (u32 socket = static_cast<u32>(view.m_Sockets.size()); socket-- > 0;)
		{
			all.push_back(socket);

			if (editor::CanResetSocket(document, view, socket))
			{
				expected.push_back(socket);
			}
		}

		std::vector<editor::SocketDefault> resettable;
		editor::FindResettableSockets(document, view, all, resettable);
		REQUIRE(resettable.size() == expected.size());
		CHECK(!expected.empty());

		for (std::size_t i = 0; i < expected.size(); ++i)
		{
			CHECK(resettable[i].m_Socket == expected[i]);
			CHECK(resettable[i].m_Declaration == editor::FindInputDefault(document, view, expected[i]));
		}
	}
}

TEST_CASE("APasteChecksCyclesAgainstOneAdjacencyThatFollowsReplacedInputs")
{
	// three Math nodes (A, B, C) and links in an order that tells a stale adjacency from a current one:
	//   A -> B.0, C -> B.0 (replaces A -> B.0), B -> A.0 (fine only once A -> B is gone), B -> C.0 (C -> B exists: a cycle)
	editor::NodeInsertion insertion;
	const u32 math = editor::FindNodeType("Math");

	for (u32 i = 0; i < 3; ++i)
	{
		insertion.m_Nodes.push_back
		(
			{
				.m_NodeTypeIndex = math,
				.m_Position = { .x = 300.0f * i, .y = 0.0f },
				.m_Settings = {},
			}
		);
	}

	insertion.m_Links =
	{
		{
			.m_FromNode = 0,
			.m_FromOutput = 0,
			.m_ToNode = 1,
			.m_ToInput = 0,
		},
		{
			.m_FromNode = 2,
			.m_FromOutput = 0,
			.m_ToNode = 1,
			.m_ToInput = 0,
		},
		{
			.m_FromNode = 1,
			.m_FromOutput = 0,
			.m_ToNode = 0,
			.m_ToInput = 0,
		},
		{
			.m_FromNode = 1,
			.m_FromOutput = 0,
			.m_ToNode = 2,
			.m_ToInput = 0,
		},
		{
			.m_FromNode = 0,
			.m_FromOutput = 0,
			.m_ToNode = 0,
			.m_ToInput = 1,
		}, // a node into itself
	};

	// MockDocument only: it replaces an input's link in place, which is the case the adjacency has to follow
	{
		std::unique_ptr<editor::IDocument> document = editor::MakeSceneWithBackend("empty", false);
		REQUIRE(document != nullptr);
		const editor::InsertionResult result = document->InsertNodes(insertion, editor::PASTE_STEP_LABEL);
		REQUIRE(result.m_Nodes.size() == 3);
		const u32 a = result.m_Nodes[0];
		const u32 b = result.m_Nodes[1];
		const u32 c = result.m_Nodes[2];

		CHECK(result.m_RefusedLinkCount == 2);
		CHECK(document->View().m_Links.size() == 2);
		CHECK(HasLink(*document, FirstOutput(*document, c), InputAt(*document, b, 0)));
		CHECK(HasLink(*document, FirstOutput(*document, b), InputAt(*document, a, 0)));
		CHECK(!HasLink(*document, FirstOutput(*document, a), InputAt(*document, b, 0)));
	}
}

TEST_CASE("APasteIntoADocumentWithLinksChecksCyclesThroughTheExistingOnes")
{
	for (const bool useGraph : { false, true })
	{
		CAPTURE(useGraph);
		MathNodes nodes = MakeMathNodes(useGraph);
		editor::IDocument& document = *nodes.m_Document;
		REQUIRE(document.Connect(FirstOutput(document, nodes.m_First), InputAt(document, nodes.m_Second, 0)));

		// pasted links only join pasted nodes, so an existing chain never makes a pasted link a cycle; the pasted ones still
		// agree with one another
		editor::NodeInsertion insertion;
		const u32 math = editor::FindNodeType("Math");

		for (u32 i = 0; i < 2; ++i)
		{
			insertion.m_Nodes.push_back
			(
				{
					.m_NodeTypeIndex = math,
					.m_Position = { .x = 300.0f * i, .y = 400.0f },
					.m_Settings = {},
				}
			);
		}

		insertion.m_Links =
		{
			{
				.m_FromNode = 0,
				.m_FromOutput = 0,
				.m_ToNode = 1,
				.m_ToInput = 0,
			},
			{
				.m_FromNode = 1,
				.m_FromOutput = 0,
				.m_ToNode = 0,
				.m_ToInput = 0,
			}, // closes a cycle
		};

		const editor::InsertionResult result = document.InsertNodes(insertion, editor::PASTE_STEP_LABEL);
		REQUIRE(result.m_Nodes.size() == 2);
		CHECK(result.m_RefusedLinkCount == 1);
		CHECK(HasLink(document, FirstOutput(document, nodes.m_First), InputAt(document, nodes.m_Second, 0)));

		CHECK(HasLink(document, FirstOutput(document, result.m_Nodes[0]), InputAt(document, result.m_Nodes[1], 0)));

		CHECK(document.View().m_Links.size() == 2);
	}
}

namespace
{
	template <typename Body>
	f64 MicrosecondsPerCall(u32 calls, Body&& body)
	{
		const auto start = std::chrono::steady_clock::now();

		for (u32 i = 0; i < calls; ++i)
		{
			body(i);
		}

		const auto end = std::chrono::steady_clock::now();

		return static_cast<f64>(std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count()) * 0.001 /
			static_cast<f64>(calls);
	}

	// Baseline for the benchmark: a linear scan over every node until one owns the socket.
	const editor::SocketDeclaration* FindInputDefaultByScan
	(
		const editor::IDocument& document,
		const ui::GraphView& view,
		u32 socket
	)
	{
		for (u32 node = 0; node < view.m_Nodes.size(); ++node)
		{
			const ui::NodeRow& row = view.m_Nodes[node];
			const u32 firstInput = row.m_FirstSocket + row.m_OutputCount;

			if (socket >= firstInput && socket < firstInput + row.m_InputCount)
			{
				const u32 typeIndex = document.NodeTypeIndex(node);

				return typeIndex < document.NodeTypes().size()
					? &document.NodeTypes()[typeIndex].m_Inputs[socket - firstInput]
					: nullptr;
			}
		}

		return nullptr;
	}
} // namespace

TEST_CASE("EditorMicrobenchmarkAt2000Nodes")
{
#ifdef NDEBUG
	constexpr u32 NODES = 2000;
#else
	// an unoptimized build commits a multiple of the optimized peak: 2000 nodes would pass the 1 GB cap of the test launcher
	constexpr u32 NODES = 500;
#endif
	constexpr u32 SLIDER_EDITS = 400;
	constexpr u32 RESET_SOCKETS = 64;
	constexpr u32 PASTED_NODES = 100;

	// 1. a slider drag: one value edit and one read of the view per frame
	{
		std::unique_ptr<editor::IDocument> document = editor::MakeSceneWithBackend("empty", true);
		auto* graphDocument = dynamic_cast<editor::GraphDocument*>(document.get());
		REQUIRE(graphDocument != nullptr);
		const editor::DocumentTables& tables = graphDocument->Tables();
		std::vector<u32> nodes;

		for (u32 i = 0; i < NODES; ++i)
		{
			nodes.push_back(document->AddNode(editor::FindNodeType("Math"), { .x = 300.0f * (i % 50), .y = 200.0f * (i / 50) })
			);
		}

		for (u32 i = 0; i + 1 < nodes.size(); ++i)
		{
			MARK_UNUSED(document->Connect(FirstOutput(*document, nodes[i]), InputAt(*document, nodes[i + 1], 0)));
		}

		const u32 input = InputAt(*document, nodes[NODES / 2], 1);
		MARK_UNUSED(document->View());
		u32 sink = 0;
		const f64 patched = MicrosecondsPerCall
		(
			SLIDER_EDITS,
			[&](u32 i)
			{
				document->SetSocketValue(input, 0.01f * static_cast<f32>(i + 1));
				sink += static_cast<u32>(document->View().m_Sockets.size());
			}
		);

		const f64 rebuilt = MicrosecondsPerCall
		(
			SLIDER_EDITS,
			[&](u32 i)
			{
				document->SetSocketValue(input, -0.01f * static_cast<f32>(i + 1));
				// the baseline: rebuild the whole view on every edit
				tables.m_View.m_BuiltRevision = 0;
				sink += static_cast<u32>(document->View().m_Sockets.size());
			}
		);

		std::printf
		(
			"editor benchmark, %u nodes, slider drag (edit + View): patched view %.2f us/frame, "
			"full rebuild %.2f us/frame, %.1fx (sink %u)\n",
			NODES,
			patched,
			rebuilt,
			rebuilt / patched,
			sink
		);
	}

	// 2. ResetSocketsToDefault of 64 changed inputs
	{
		std::unique_ptr<editor::IDocument> document = editor::MakeSceneWithBackend("empty", false);
		std::vector<u32> inputs;

		for (u32 i = 0; i < NODES; ++i)
		{
			const u32 node =
				document->AddNode(editor::FindNodeType("Math"), { .x = 300.0f * (i % 50), .y = 200.0f * (i / 50) });

			if (i < RESET_SOCKETS)
			{
				inputs.push_back(InputAt(*document, node, 1));
			}
		}

		for (u32 i = 0; i + 1 < NODES; i += 2)
		{
			MARK_UNUSED(document->Connect(FirstOutput(*document, i), InputAt(*document, i + 1, 0)));
		}

		for (const u32 input : inputs)
		{
			document->SetSocketValue(input, 0.9f);
		}

		const ui::GraphView view = document->View();
		u32 sink = 0;
		const f64 perSocketMicroseconds = MicrosecondsPerCall
		(
			20,
			[&](u32)
			{
				// per socket: the scan for its node, then the scan of every link
				for (const u32 socket : inputs)
				{
					const editor::SocketDeclaration* declaration = FindInputDefaultByScan(*document, view, socket);

					bool isLinked = false;

					for (const ui::LinkRow& link : view.m_Links)
					{
						isLinked = isLinked || link.m_ToSocket == socket;
					}

					sink += declaration != nullptr && !isLinked ? 1 : 0;
				}
			}
		);

		std::vector<editor::SocketDefault> resettable;
		const f64 batchMicroseconds = MicrosecondsPerCall
		(
			20,
			[&](u32)
			{
				editor::FindResettableSockets(*document, view, inputs, resettable);
				sink += static_cast<u32>(resettable.size());
			}
		);

		std::printf
		(
			"editor benchmark, %u nodes, deciding which of %u changed inputs reset: "
			"per-socket scans %.1f us, batch %.1f us, %.1fx (sink %u)\n",
			NODES,
			RESET_SOCKETS,
			perSocketMicroseconds,
			batchMicroseconds,
			perSocketMicroseconds / batchMicroseconds,
			sink
		);
	}

	// 3. a paste of PASTED_NODES nodes in a chain into a document of NODES nodes and as many links
	{
		std::unique_ptr<editor::IDocument> document = editor::MakeSceneWithBackend("empty", false);

		for (u32 i = 0; i < NODES; ++i)
		{
			MARK_UNUSED(document->AddNode(editor::FindNodeType("Math"), { .x = 300.0f * (i % 50), .y = 200.0f * (i / 50) }));
		}

		for (u32 i = 0; i + 1 < NODES; ++i)
		{
			MARK_UNUSED(document->Connect(FirstOutput(*document, i), InputAt(*document, i + 1, 0)));
		}

		editor::NodeInsertion insertion;

		for (u32 i = 0; i < PASTED_NODES; ++i)
		{
			insertion.m_Nodes.push_back
			(
				{
					.m_NodeTypeIndex = editor::FindNodeType("Math"),
					.m_Position = { .x = 300.0f * i, .y = -400.0f },
					.m_Settings = {},
				}
			);
		}

		for (u32 i = 0; i + 1 < PASTED_NODES; ++i)
		{
			insertion.m_Links.push_back
			(
				{
					.m_FromNode = i,
					.m_FromOutput = 0,
					.m_ToNode = i + 1,
					.m_ToInput = 0,
				}
			);
		}

		// the same nodes without links, to see what the links cost
		editor::NodeInsertion nodesOnly = insertion;
		nodesOnly.m_Links.clear();
		const f64 withoutLinks = MicrosecondsPerCall
		(
			1,
			[&](u32) { MARK_UNUSED(document->InsertNodes(nodesOnly, editor::PASTE_STEP_LABEL)); }
		);

		CHECK(document->View().m_Nodes.size() == NODES + PASTED_NODES);

		const f64 withLinks = MicrosecondsPerCall
		(
			1,
			[&](u32) { MARK_UNUSED(document->InsertNodes(insertion, editor::PASTE_STEP_LABEL)); }
		);

		std::printf
		(
			"editor benchmark, %u nodes, %u links in the document: paste of %u nodes: without links %.1f us, "
			"with %u links %.1f us (links add %.1f us, %.2f us/link)\n",
			NODES,
			NODES - 1,
			PASTED_NODES,
			withoutLinks,
			PASTED_NODES - 1,
			withLinks,
			withLinks - withoutLinks,
			(withLinks - withoutLinks) / (PASTED_NODES - 1)
		);

		CHECK(document->View().m_Nodes.size() == NODES + 2 * PASTED_NODES);
		CHECK(document->View().m_Links.size() == NODES + PASTED_NODES - 2);
	}
}

TEST_CASE("MoveSelectionIgnoresStaleIndicesInBothDocuments")
{
	editor::GraphDocument graph("graph");
	editor::MockDocument mock("mock");
	editor::IDocument* documents[] = { &graph, &mock };

	for (editor::IDocument* document : documents)
	{
		const u32 node = document->AddNode(0, { .x = 0.0f, .y = 0.0f });
		REQUIRE(node != ui::INVALID_INDEX);
		const u32 nodes[] = { node, ui::INVALID_INDEX };
		const u32 frames[] = { ui::INVALID_INDEX };
		document->MoveSelection(nodes, frames, { .x = 5.0f, .y = 0.0f });
		CHECK(document->View().m_Nodes[node].m_Position.x == 5.0f);
		REQUIRE(document->Undo());
		CHECK(document->View().m_Nodes[node].m_Position.x == 0.0f);
	}
}

TEST_CASE("DocumentValidationRejectsExcessiveItemCounts")
{
	editor::DocumentFile file;
	std::string error;
	const size_t excessive = static_cast<size_t>(editor::MAXIMUM_DOCUMENT_ITEM_COUNT) + 1;
	file.m_Nodes.resize(excessive);
	CHECK_FALSE(editor::ValidateDocumentFile(file, &error));
	CHECK(error.find("maximum item count") != std::string::npos);
	file.m_Nodes.clear();
	file.m_Links.resize(excessive);
	CHECK_FALSE(editor::ValidateDocumentFile(file, &error));
	CHECK(error.find("maximum item count") != std::string::npos);
	file.m_Links.clear();
	file.m_Values.resize(excessive);
	CHECK_FALSE(editor::ValidateDocumentFile(file, &error));
	CHECK(error.find("maximum item count") != std::string::npos);
	file.m_Values.clear();
	file.m_Frames.resize(excessive);
	CHECK_FALSE(editor::ValidateDocumentFile(file, &error));
	CHECK(error.find("maximum item count") != std::string::npos);

	// a huge file from a newer build reports its version, the reason an update helps
	file.m_Version = editor::DOCUMENT_FILE_VERSION + 1;
	CHECK_FALSE(editor::ValidateDocumentFile(file, &error));
	CHECK(error.find("this build reads up to") != std::string::npos);
}

// An item takes far more memory than the three bytes that name it: the reader stops at the limit, not at the end of the text.
TEST_CASE("ADocumentWithFarTooManyItemsIsRefusedWhileItIsRead")
{
	const u32 count = editor::MAXIMUM_DOCUMENT_ITEM_COUNT * 2;
	const std::string start = R"({"m_Version":2,"m_Type":"material","m_Nodes":[{})";
	std::string text = start;

	for (u32 index = 1; index < count; ++index)
	{
		text += ",{}";
	}

	text += "]}";
	editor::DocumentFile file;
	std::string error;
	CHECK_FALSE(editor::ReadDocumentText(TestRegistry(), text, file, &error));
	const size_t limitOffset = start.size() + static_cast<size_t>(editor::MAXIMUM_DOCUMENT_ITEM_COUNT) * std::strlen(",{}") + 1;
	CHECK(error == "an array has too many elements at offset " + std::to_string(limitOffset));
	CHECK(file.m_Nodes.empty());
}

TEST_CASE("EveryDemoSceneBuildsWithoutALinkTheGraphRefuses")
{
	u32 count = 0;
	const char* const* names = editor::SceneNames(count);
	REQUIRE(count > 0);

	for (u32 index = 0; index < count; ++index)
	{
		const std::string name = names[index];
		CAPTURE(name);
		const std::unique_ptr<editor::IDocument> document = editor::MakeScene(name.c_str());
		REQUIRE(document != nullptr);
		const editor::GraphDocument* const graphDocument = dynamic_cast<const editor::GraphDocument*>(document.get());

		if (graphDocument != nullptr)
		{
			CHECK(graphDocument->LoadIssueCount() == 0);
		}
	}
}

// MaterialX has no frames: the export says so when the document has some, and is silent when it has none.
TEST_CASE("MaterialXExportTellsThatFramesAreLeftOut")
{
	const auto countFrameWarnings = [](const editor::Workspace& workspace)
	{
		u32 count = 0;

		for (const editor::LogLine& line : workspace.m_Log)
		{
			const bool isAboutFrames = line.m_Text.find("frame") != std::string::npos;
			count += line.m_Level == editor::LogLevel::WARN && isAboutFrames ? 1 : 0;
		}

		return count;
	};

	std::unique_ptr<editor::MaterialDocument> document = MakePBR();
	REQUIRE(document != nullptr);
	const ui::SelectionBitset selection = { 1, 1 }; // one flag per node: nodes 0 and 1 selected
	document->WrapInFrame(selection, "Lacquer");
	REQUIRE(!document->View().m_Frames.empty());

	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	workspace->m_Document = std::move(document);
	std::string text;
	REQUIRE(editor::ExportMaterialXText(*workspace, text));
	CHECK(countFrameWarnings(*workspace) == 1);

	const std::unique_ptr<editor::Workspace> withoutFrames = std::make_unique<editor::Workspace>();
	material::MaterialDescription description;
	description.m_Nodes =
	{
		{ .m_Type = material::FindNodeType(editor::MaterialCatalogue(), "MaterialOutput") },
	};

	withoutFrames->m_Document = editor::MakeMaterialDocument(description, "no frames");
	REQUIRE(withoutFrames->m_Document != nullptr);
	REQUIRE(editor::ExportMaterialXText(*withoutFrames, text));
	CHECK(countFrameWarnings(*withoutFrames) == 0);
}

TEST_CASE("MaterialXExportPassesThroughBypassedNodes")
{
	REQUIRE(editor::IsMaterialSceneAvailable());
	const material::NodeCatalog& catalogue = editor::MaterialCatalogue();
	const char* const typeNames[] = { "Value", "Multiply", "Multiply", "Add", "OpenPbrSurface", "MaterialOutput" };
	material::MaterialDescription description;

	for (const char* typeName : typeNames)
	{
		const u32 type = material::FindNodeType(catalogue, typeName);
		REQUIRE(type != material::INVALID_TYPE);
		const f32 x = 300.0f * static_cast<f32>(description.m_Nodes.size());
		description.m_Nodes.push_back
		(
			{
				.m_Type = type,
				.m_Position = { x, 0.0f },
			}
		);
	}

	description.m_Links =
	{
		{
			.m_FromNode = 0,
			.m_FromOutput = 0,
			.m_ToNode = 1,
			.m_ToInput = 0,
		},
		{
			.m_FromNode = 1,
			.m_FromOutput = 0,
			.m_ToNode = 3,
			.m_ToInput = 0,
		},
		{
			.m_FromNode = 2,
			.m_FromOutput = 0,
			.m_ToNode = 3,
			.m_ToInput = 1,
		},
		{
			.m_FromNode = 3,
			.m_FromOutput = 0,
			.m_ToNode = 4,
			.m_ToInput = 1,
		},
		{
			.m_FromNode = 4,
			.m_FromOutput = 0,
			.m_ToNode = 5,
			.m_ToInput = 0,
		},
	};

	// the second Multiply has nothing linked, so bypassed it stands for its first input
	description.m_Values =
	{
		{
			.m_Node = 2,
			.m_Input = 0,
			.m_Value = { 0.75f, 0.0f, 0.0f, 0.0f },
		},
	};

	std::unique_ptr<editor::MaterialDocument> document = editor::MakeMaterialDocument(description, "bypassed");
	REQUIRE(document != nullptr);
	ui::SelectionBitset selection;
	selection.Resize(static_cast<u32>(document->View().m_Nodes.size()));
	selection.Set(1);
	selection.Set(2);
	const ui::FieldEdit bypass = FlagEdit("m_IsBypassed", offsetof(editor::NodeSettings, m_IsBypassed), false, true);
	document->EditNodeFields(1, selection, std::span<const ui::FieldEdit>(&bypass, 1));
	REQUIRE(document->StoredNodeSettings(2).m_IsBypassed);

	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	workspace->m_Document = std::move(document);
	std::string text;
	REQUIRE(editor::ExportMaterialXText(*workspace, text));
	material::MaterialDescription imported;
	material::Report report;
	REQUIRE(material::ImportMaterialX(text, catalogue, {}, imported, report));

	const u32 add = material::FindNodeType(catalogue, "Add");
	const u32 value = material::FindNodeType(catalogue, "Value");
	u32 addNode = 0;

	while (addNode < imported.m_Nodes.size() && imported.m_Nodes[addNode].m_Type != add)
	{
		++addNode;
	}

	REQUIRE(addNode < imported.m_Nodes.size());
	bool isFirstLinkedToValue = false;
	bool isSecondLinked = false;

	for (const material::DescriptionLink& link : imported.m_Links)
	{
		if (link.m_ToNode != addNode)
		{
			continue;
		}

		if (link.m_ToInput == 0)
		{
			isFirstLinkedToValue = imported.m_Nodes[link.m_FromNode].m_Type == value;
		}
		else
		{
			isSecondLinked = true;
		}
	}

	CHECK(isFirstLinkedToValue);
	CHECK(!isSecondLinked);
	CHECK(material::EffectiveValue(imported, catalogue, addNode, 1).x == 0.75f);
}

TEST_CASE("MaterialXExportOfABypassedSourceReplacesTheStoredValueOfTheLinkedInput")
{
	REQUIRE(editor::IsMaterialSceneAvailable());
	const material::NodeCatalog& catalogue = editor::MaterialCatalogue();
	const char* const typeNames[] = { "Multiply", "Add", "OpenPbrSurface", "MaterialOutput" };
	material::MaterialDescription description;

	for (const char* typeName : typeNames)
	{
		const u32 type = material::FindNodeType(catalogue, typeName);
		REQUIRE(type != material::INVALID_TYPE);
		const f32 x = 300.0f * static_cast<f32>(description.m_Nodes.size());
		description.m_Nodes.push_back
		(
			{
				.m_Type = type,
				.m_Position = { x, 0.0f },
			}
		);
	}

	description.m_Links =
	{
		{
			.m_FromNode = 0,
			.m_FromOutput = 0,
			.m_ToNode = 1,
			.m_ToInput = 1,
		},
		{
			.m_FromNode = 1,
			.m_FromOutput = 0,
			.m_ToNode = 2,
			.m_ToInput = 1,
		},
		{
			.m_FromNode = 2,
			.m_FromOutput = 0,
			.m_ToNode = 3,
			.m_ToInput = 0,
		},
	};

	// the linked input Add.b keeps its own stored value, which the bypassed Multiply's `a` must replace
	description.m_Values =
	{
		{
			.m_Node = 0,
			.m_Input = 0,
			.m_Value = { 0.75f, 0.0f, 0.0f, 0.0f },
		},
		{
			.m_Node = 1,
			.m_Input = 1,
			.m_Value = { 0.2f, 0.0f, 0.0f, 0.0f },
		},
	};

	std::unique_ptr<editor::MaterialDocument> document = editor::MakeMaterialDocument(description, "bypassedSource");
	REQUIRE(document != nullptr);
	ui::SelectionBitset selection;
	selection.Resize(static_cast<u32>(document->View().m_Nodes.size()));
	selection.Set(0);
	const ui::FieldEdit bypass = FlagEdit("m_IsBypassed", offsetof(editor::NodeSettings, m_IsBypassed), false, true);
	document->EditNodeFields(0, selection, std::span<const ui::FieldEdit>(&bypass, 1));
	REQUIRE(document->StoredNodeSettings(0).m_IsBypassed);

	const u32 add = material::FindNodeType(catalogue, "Add");
	const auto findAdd = [add](const material::MaterialDescription& searched)
	{
		u32 node = 0;

		while (node < searched.m_Nodes.size() && searched.m_Nodes[node].m_Type != add)
		{
			++node;
		}

		return node;
	};

	const auto countValues = [](const material::MaterialDescription& searched, u32 node)
	{
		return std::count_if
		(
			searched.m_Values.begin(),
			searched.m_Values.end(),
			[node](const material::DescriptionValue& value)
			{
				return value.m_Node == node && value.m_Input == 1;
			}
		);
	};

	material::Report report;
	const material::MaterialDescription passed = document->DescribeWithBypass(report);
	const u32 passedAdd = findAdd(passed);
	REQUIRE(passedAdd < passed.m_Nodes.size());
	CHECK(countValues(passed, passedAdd) == 1);
	CHECK(material::EffectiveValue(passed, catalogue, passedAdd, 1).x == 0.75f);

	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	workspace->m_Document = std::move(document);
	std::string text;
	REQUIRE(editor::ExportMaterialXText(*workspace, text));
	material::MaterialDescription imported;
	REQUIRE(material::ImportMaterialX(text, catalogue, {}, imported, report));
	const u32 importedAdd = findAdd(imported);
	REQUIRE(importedAdd < imported.m_Nodes.size());
	CHECK(countValues(imported, importedAdd) == 1);
	CHECK(material::EffectiveValue(imported, catalogue, importedAdd, 1).x == 0.75f);
	CHECK(text.find("value=\"0.2\"") == std::string::npos);
}

// Drawing the link that is already there changes nothing: no undo step, no "modified", and Redo keeps its branch.
TEST_CASE("ConnectingAnInputToTheOutputItAlreadyHasIsNoEditInBothDocuments")
{
	for (const bool useGraph : { false, true })
	{
		CAPTURE(useGraph);
		std::unique_ptr<editor::IDocument> document = editor::MakeSceneWithBackend("empty", useGraph);
		REQUIRE(document != nullptr);
		const u32 first = document->AddNode(editor::FindNodeType("Math"), { .x = 0.0f, .y = 0.0f });
		const u32 second = document->AddNode(editor::FindNodeType("Math"), { .x = 300.0f, .y = 0.0f });
		REQUIRE(document->Connect(FirstOutput(*document, first), InputAt(*document, second, 0)));
		document->MarkSaved();
		document->AddNode(editor::FindNodeType("Math"), { .x = 600.0f, .y = 0.0f });
		document->Undo();
		REQUIRE(document->CanRedo());
		REQUIRE_FALSE(document->IsModified());

		CHECK(document->Connect(FirstOutput(*document, first), InputAt(*document, second, 0)));
		CHECK(document->View().m_Links.size() == 1);
		CHECK(HasLink(*document, FirstOutput(*document, first), InputAt(*document, second, 0)));
		CHECK(document->CanRedo());
		CHECK_FALSE(document->IsModified());
	}
}
