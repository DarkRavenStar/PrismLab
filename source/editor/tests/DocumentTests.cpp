// source/editor/tests/DocumentTests.cpp
// Headless tests of the document file (save and load through engine/reflect) and of field-level undo of node settings.
// The file tests fail if the document is written or read by anything but the reflected DocumentFile type table: they compare
// the JSON written from a document with the JSON written from the document loaded from it, and check that an unknown key and a
// missing key behave as reflect::ReadJson defines. The undo tests fail if an edit stores more than the bytes of the field.
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <editor/DocumentFile.h>
#include <editor/MaterialDocument.h>
#include <editor/NodeFieldEdit.h>
#include <editor/NodeSettings.h>
#include <editor/NodeSettingsInspector.h>
#include <material/NodeCatalog.h>
#include <reflect/Json.h>
#include <test/TestFramework.h>

using namespace editor;

namespace
{
constexpr f32 WIDTH_A = 300.0f;
constexpr f32 WIDTH_B = 320.0f;
constexpr f32 DEFAULT_WIDTH = 240.0f;

// One registry for all tests, built the way the application builds it.
reflect::Registry& TestRegistry()
{
    static reflect::Registry registry = []
    {
        reflect::Registry created = reflect::MakeRegistry();
        RegisterEditorReflection(created);
        material::RegisterNodeRecords(created);
        std::string errors;
        const bool isReady = reflect::FinalizeRegistry(created, &errors);
        if (!isReady)
        {
            std::fprintf(stderr, "registry: %s\n", errors.c_str());
        }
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
    return MakeFieldEdit("m_Width", offsetof(NodeSettings, m_Width), &from, &to, sizeof(f32));
}

ui::FieldEdit FlagEdit(const char* path, size_t offset, bool from, bool to)
{
    return MakeFieldEdit(path, offset, &from, &to, sizeof(bool));
}

std::unique_ptr<MaterialDocument> MakePbr()
{
    std::unique_ptr<IDocument> scene = MakeMaterialScene("pbr");
    return std::unique_ptr<MaterialDocument>(static_cast<MaterialDocument*>(scene.release()));
}
}  // namespace

TEST_CASE(DocumentFileRoundTripsThroughTheReflectedTypeTable)
{
    TEST_REQUIRE(IsMaterialSceneAvailable());
    std::unique_ptr<MaterialDocument> document = MakePbr();
    TEST_REQUIRE(document != nullptr);
    const reflect::Registry& registry = TestRegistry();
    TEST_REQUIRE(reflect::FindType(registry, "editor::DocumentFile") != nullptr);
    TEST_REQUIRE(reflect::FindType(registry, "editor::DocumentNode") != nullptr);

    const DocumentFile original = DescribeDocumentFile(*document);
    TEST_CHECK(original.m_Nodes.size() > 3);
    TEST_CHECK(!original.m_Links.empty());
    const std::string text = WriteDocumentText(registry, original);
    TEST_REQUIRE(!text.empty());
    TEST_CHECK(text.find("\"m_Settings\"") != std::string::npos);  // the nested reflected struct is in the file

    DocumentFile parsed;
    std::string error;
    TEST_REQUIRE(ReadDocumentText(registry, text, parsed, &error));
    TEST_CHECK(WriteDocumentText(registry, parsed) == text);

    std::unique_ptr<MaterialDocument> loaded = BuildDocumentFromFile(parsed, "loaded", &error);
    TEST_REQUIRE(loaded != nullptr);
    TEST_CHECK(WriteDocumentText(registry, DescribeDocumentFile(*loaded)) == text);
    TEST_CHECK(!loaded->CanUndo());  // a loaded document starts with an empty history
}

TEST_CASE(DocumentFileKeepsNodeSettings)
{
    std::unique_ptr<MaterialDocument> document = MakePbr();
    TEST_REQUIRE(document != nullptr);
    const reflect::Registry& registry = TestRegistry();
    const std::vector<u8> none;
    const ui::FieldEdit width = WidthEdit(DEFAULT_WIDTH, WIDTH_A);
    const ui::FieldEdit collapsed = FlagEdit("m_IsCollapsed", offsetof(NodeSettings, m_IsCollapsed), false, true);
    const ui::FieldEdit edits[] = { width, collapsed };
    document->EditNodeFields(1, none, edits);
    TEST_CHECK(document->StoredNodeSettings(1).m_Width == WIDTH_A);
    TEST_CHECK(document->StoredNodeSettings(1).m_IsCollapsed);

    std::string error;
    const std::string text = WriteDocumentText(registry, DescribeDocumentFile(*document));
    DocumentFile parsed;
    TEST_REQUIRE(ReadDocumentText(registry, text, parsed, &error));
    std::unique_ptr<MaterialDocument> loaded = BuildDocumentFromFile(parsed, "loaded", &error);
    TEST_REQUIRE(loaded != nullptr);
    TEST_CHECK(loaded->StoredNodeSettings(1).m_Width == WIDTH_A);
    TEST_CHECK(loaded->StoredNodeSettings(1).m_IsCollapsed);
    TEST_CHECK(!loaded->StoredNodeSettings(0).m_IsCollapsed);
}

TEST_CASE(DocumentFileSavesAndLoadsAFile)
{
    std::unique_ptr<MaterialDocument> document = MakePbr();
    TEST_REQUIRE(document != nullptr);
    const reflect::Registry& registry = TestRegistry();
    const char* const path = "document_tests_roundtrip.prismdoc";
    std::string error;
    TEST_REQUIRE(SaveDocumentFile(registry, *document, path, &error));
    std::unique_ptr<MaterialDocument> loaded = LoadDocumentFile(registry, path, &error);
    TEST_REQUIRE(loaded != nullptr);
    TEST_CHECK(WriteDocumentText(registry, DescribeDocumentFile(*loaded)) ==
               WriteDocumentText(registry, DescribeDocumentFile(*document)));
    std::remove(path);
    TEST_CHECK(LoadDocumentFile(registry, path, &error) == nullptr);  // gone: a read error, not a crash
    TEST_CHECK(!error.empty());
}

TEST_CASE(DocumentFileReadingFollowsTheJsonRules)
{
    const reflect::Registry& registry = TestRegistry();
    DocumentFile file;
    std::string error;
    // Unknown keys are skipped, missing keys keep their defaults.
    TEST_REQUIRE(ReadDocumentText(registry, R"({"m_Version":1,"m_Future":{"a":[1,2,3]},"m_Nodes":[{"m_Kind":"MixColor","m_Other":7}]})", file, &error));
    TEST_REQUIRE(file.m_Nodes.size() == 1);
    TEST_CHECK(file.m_Nodes[0].m_Kind == "MixColor");
    TEST_CHECK(file.m_Nodes[0].m_Settings.m_Width == DEFAULT_WIDTH);
    TEST_CHECK(file.m_Type == DOCUMENT_TYPE_MATERIAL);
    // Truncated and malformed text is an error with a position, and the output object is untouched.
    DocumentFile untouched;
    untouched.m_Nodes.resize(2);
    TEST_CHECK(!ReadDocumentText(registry, R"({"m_Nodes":[{"m_Kind":)", untouched, &error));
    TEST_CHECK(!error.empty());
    TEST_CHECK(untouched.m_Nodes.size() == 2);
}

TEST_CASE(DocumentFileValidationRejectsWhatCannotBeBuilt)
{
    std::unique_ptr<MaterialDocument> document = MakePbr();
    TEST_REQUIRE(document != nullptr);
    const DocumentFile good = DescribeDocumentFile(*document);
    std::string error;
    TEST_CHECK(ValidateDocumentFile(good, &error));

    DocumentFile newer = good;
    newer.m_Version = DOCUMENT_FILE_VERSION + 1;
    TEST_CHECK(!ValidateDocumentFile(newer, &error));
    TEST_CHECK(error.find("version") != std::string::npos);

    DocumentFile unknownKind = good;
    unknownKind.m_Nodes[0].m_Kind = "NoSuchNode";
    TEST_CHECK(!ValidateDocumentFile(unknownKind, &error));
    TEST_CHECK(BuildDocumentFromFile(unknownKind, "x", &error) == nullptr);

    DocumentFile badLink = good;
    badLink.m_Links.push_back({ 0, 0, 9999, 0 });
    TEST_CHECK(!ValidateDocumentFile(badLink, &error));

    DocumentFile badSocket = good;
    badSocket.m_Links.push_back({ 0, 9999, 0, 0 });
    TEST_CHECK(!ValidateDocumentFile(badSocket, &error));

    DocumentFile badValue = good;
    badValue.m_Values.push_back({ 0, 9999, {} });
    TEST_CHECK(!ValidateDocumentFile(badValue, &error));

    DocumentFile otherType = good;
    otherType.m_Type = "scene";
    TEST_CHECK(!ValidateDocumentFile(otherType, &error));
}

TEST_CASE(FieldEditsAreOneUndoStepPerDrag)
{
    std::unique_ptr<MaterialDocument> document = MakePbr();
    TEST_REQUIRE(document != nullptr);
    const std::vector<u8> none;
    TEST_REQUIRE(!document->CanUndo());
    const ui::FieldEdit first = WidthEdit(DEFAULT_WIDTH, WIDTH_A);
    document->EditNodeFields(0, none, std::span<const ui::FieldEdit>(&first, 1));
    const ui::FieldEdit second = WidthEdit(WIDTH_A, WIDTH_B);
    document->EditNodeFields(0, none, std::span<const ui::FieldEdit>(&second, 1));
    TEST_CHECK(document->StoredNodeSettings(0).m_Width == WIDTH_B);
    TEST_CHECK(std::strcmp(document->UndoLabel(), "Edit Width") == 0);

    TEST_REQUIRE(document->Undo());  // both drag frames are one step back to the start
    TEST_CHECK(document->StoredNodeSettings(0).m_Width == DEFAULT_WIDTH);
    TEST_CHECK(!document->CanUndo());
    TEST_REQUIRE(document->Redo());
    TEST_CHECK(document->StoredNodeSettings(0).m_Width == WIDTH_B);
    TEST_CHECK(std::strcmp(document->RedoLabel(), "") == 0);
}

TEST_CASE(FieldEditsOfDifferentFieldsAreSeparateSteps)
{
    std::unique_ptr<MaterialDocument> document = MakePbr();
    TEST_REQUIRE(document != nullptr);
    const std::vector<u8> none;
    const ui::FieldEdit width = WidthEdit(DEFAULT_WIDTH, WIDTH_A);
    const ui::FieldEdit collapse = FlagEdit("m_IsCollapsed", offsetof(NodeSettings, m_IsCollapsed), false, true);
    document->EditNodeFields(0, none, std::span<const ui::FieldEdit>(&width, 1));
    document->EditNodeFields(0, none, std::span<const ui::FieldEdit>(&collapse, 1));
    TEST_CHECK(std::strcmp(document->UndoLabel(), "Edit Is Collapsed") == 0);
    TEST_REQUIRE(document->Undo());
    TEST_CHECK(!document->StoredNodeSettings(0).m_IsCollapsed);
    TEST_CHECK(document->StoredNodeSettings(0).m_Width == WIDTH_A);
    TEST_REQUIRE(document->Undo());
    TEST_CHECK(document->StoredNodeSettings(0).m_Width == DEFAULT_WIDTH);
    TEST_CHECK(!document->Undo());
}

TEST_CASE(FlagEditsReachTheSelectionAndActiveIsExclusive)
{
    std::unique_ptr<MaterialDocument> document = MakePbr();
    TEST_REQUIRE(document != nullptr);
    const u32 nodeCount = static_cast<u32>(document->View().m_Nodes.size());
    TEST_REQUIRE(nodeCount >= 3);
    std::vector<u8> selection(nodeCount, 0);
    selection[0] = 1;
    selection[2] = 1;

    const ui::FieldEdit bypass = FlagEdit("m_IsBypassed", offsetof(NodeSettings, m_IsBypassed), false, true);
    document->EditNodeFields(0, selection, std::span<const ui::FieldEdit>(&bypass, 1));
    TEST_CHECK(document->StoredNodeSettings(0).m_IsBypassed);
    TEST_CHECK(!document->StoredNodeSettings(1).m_IsBypassed);
    TEST_CHECK(document->StoredNodeSettings(2).m_IsBypassed);
    TEST_REQUIRE(document->Undo());  // one step undoes the whole selection
    TEST_CHECK(!document->StoredNodeSettings(0).m_IsBypassed);
    TEST_CHECK(!document->StoredNodeSettings(2).m_IsBypassed);

    const std::vector<u8> none;
    const ui::FieldEdit makeFirstActive = FlagEdit(ACTIVE_FIELD_PATH, offsetof(NodeSettings, m_IsActive), false, true);
    document->EditNodeFields(0, none, std::span<const ui::FieldEdit>(&makeFirstActive, 1));
    document->EditNodeFields(1, none, std::span<const ui::FieldEdit>(&makeFirstActive, 1));
    TEST_CHECK(!document->StoredNodeSettings(0).m_IsActive);  // moving the flag cleared the old holder
    TEST_CHECK(document->StoredNodeSettings(1).m_IsActive);
    TEST_REQUIRE(document->Undo());  // and undo gives it back
    TEST_CHECK(document->StoredNodeSettings(0).m_IsActive);
    TEST_CHECK(!document->StoredNodeSettings(1).m_IsActive);
}

TEST_CASE(NodeFieldChangesStoreOnlyTheChangedBytes)
{
    // A plan over plain rows (no document): the arena holds old and new bytes of the one field and nothing else.
    std::vector<ui::NodeRow> rows(3);
    for (ui::NodeRow& row : rows)
    {
        row.m_Width = DEFAULT_WIDTH;
    }
    const u32 live[] = { 0, 1, 2 };
    const ui::FieldEdit edit = WidthEdit(DEFAULT_WIDTH, WIDTH_A);
    NodeFieldChanges changes = PlanNodeFieldChanges(rows, live, 1, std::span<const u32>(), std::span<const ui::FieldEdit>(&edit, 1));
    TEST_REQUIRE(changes.m_Changes.size() == 1);
    TEST_CHECK(changes.m_Bytes.size() == 2 * sizeof(f32));
    TEST_CHECK(changes.m_Changes[0].m_Offset == offsetof(NodeSettings, m_Width));
    ApplyNodeFieldChanges(rows, changes, true);
    TEST_CHECK(rows[1].m_Width == WIDTH_A && rows[0].m_Width == DEFAULT_WIDTH);
    ApplyNodeFieldChanges(rows, changes, false);
    TEST_CHECK(rows[1].m_Width == DEFAULT_WIDTH);
    // An edit that changes nothing plans nothing.
    const ui::FieldEdit same = WidthEdit(DEFAULT_WIDTH, DEFAULT_WIDTH);
    TEST_CHECK(PlanNodeFieldChanges(rows, live, 1, std::span<const u32>(), std::span<const ui::FieldEdit>(&same, 1)).m_Changes.empty());
}

TEST_CASE(MockDocumentAppliesFieldEdits)
{
    std::unique_ptr<IDocument> mock = MakeSceneWithBackend("showcase", false);
    TEST_REQUIRE(mock != nullptr);
    const std::vector<u8> none;
    const ui::FieldEdit edit = WidthEdit(DEFAULT_WIDTH, WIDTH_A);
    mock->EditNodeFields(0, none, std::span<const ui::FieldEdit>(&edit, 1));
    TEST_CHECK(mock->View().m_Nodes[0].m_Width == WIDTH_A);
    TEST_REQUIRE(mock->Undo());
    TEST_CHECK(mock->View().m_Nodes[0].m_Width != WIDTH_A);
}
