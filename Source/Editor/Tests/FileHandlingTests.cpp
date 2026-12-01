// Source/Editor/Tests/FileHandlingTests.cpp
// Headless tests of the editor's file handling: which command the keys ask for, the new document, Save with and
// without a file, the recent files and the autosave. The file tests write into a folder of their own in the working
// directory and remove it.
#include <chrono>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <system_error>
#include <vector>

#include "doctest/doctest.h"

#include "Editor/Document.h"
#include "Editor/DocumentFile.h"
#include "Editor/FileHandling.h"
#include "Editor/NodeSettingsInspector.h"
#include "Editor/Settings.h"
#include "Editor/Workspace.h"
#include "Material/NodeCatalog.h"
#include "Platform/FileRead.h"
#include "Reflect/Registry.h"

using namespace editor;

namespace
{
	constexpr u32 TEST_INTERVAL_SECONDS = 30;

	const reflect::Registry& FileTestRegistry()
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

	// A new folder, removed with everything in it at the end of the test. The clock keeps two runs apart.
	struct TestFolder
	{
		TestFolder()
		{
			const u64 ticks = static_cast<u64>(std::chrono::steady_clock::now().time_since_epoch().count());
			m_Path = "file_handling_tests_" + std::to_string(ticks);
			std::error_code error;
			std::filesystem::create_directory(m_Path, error);
		}

		~TestFolder()
		{
			std::error_code error;
			std::filesystem::remove_all(m_Path, error);
		}

		TestFolder(const TestFolder&) = delete;
		TestFolder& operator=(const TestFolder&) = delete;

		std::string File(const char* name) const
		{
			return m_Path + "/" + name;
		}

		std::string m_Path;
	};

	// A workspace without a window, with a new (savable, unmodified) document.
	std::unique_ptr<Workspace> MakeFileWorkspace()
	{
		std::unique_ptr<Workspace> workspace = std::make_unique<Workspace>();
		workspace->m_Engine.m_Registry = &FileTestRegistry();
		LoadScene(*workspace, NEW_DOCUMENT_SCENE);
		return workspace;
	}

	void MoveFirstNode(Workspace& workspace)
	{
		const u32 node = 0;
		workspace.m_Document->EndCoalescing();
		workspace.m_Document->MoveSelection(std::span<const u32>(&node, 1), {}, { 10.0f, 0.0f });
	}
} // namespace

TEST_CASE("TheRecentListKeepsTheNewestFirstWithoutRepeats")
{
	std::vector<std::string> recentFiles;
	AddRecentFile(recentFiles, "folder/first.prismdoc");
	AddRecentFile(recentFiles, "folder/second.prismdoc");
	AddRecentFile(recentFiles, "folder/first.prismdoc");
	REQUIRE(recentFiles.size() == 2);
	CHECK(recentFiles[0] == "folder/first.prismdoc");
	CHECK(recentFiles[1] == "folder/second.prismdoc");

	// An entry of the list itself moves to the front.
	AddRecentFile(recentFiles, recentFiles[1]);
	REQUIRE(recentFiles.size() == 2);
	CHECK(recentFiles[0] == "folder/second.prismdoc");

	AddRecentFile(recentFiles, "");
	CHECK(recentFiles.size() == 2);

	RemoveRecentFile(recentFiles, recentFiles[0]);
	REQUIRE(recentFiles.size() == 1);
	CHECK(recentFiles[0] == "folder/first.prismdoc");
}

TEST_CASE("TheRecentListDropsItsOldestEntryAtTheCapacity")
{
	std::vector<std::string> recentFiles;
	for (u32 i = 0; i <= RECENT_FILE_CAPACITY; ++i)
	{
		AddRecentFile(recentFiles, "file" + std::to_string(i));
	}
	REQUIRE(recentFiles.size() == RECENT_FILE_CAPACITY);
	CHECK(recentFiles.front() == "file" + std::to_string(RECENT_FILE_CAPACITY));
	CHECK(recentFiles.back() == "file1");
}

TEST_CASE("ALoadedRecentListIsCleanedInItsOrder")
{
	std::vector<std::string> recentFiles = { "b", "", "a", "b" };
	for (u32 i = 0; i < RECENT_FILE_CAPACITY; ++i)
	{
		recentFiles.push_back("file" + std::to_string(i));
	}
	CleanRecentFiles(recentFiles);
	REQUIRE(recentFiles.size() == RECENT_FILE_CAPACITY);
	CHECK(recentFiles[0] == "b");
	CHECK(recentFiles[1] == "a");
	CHECK(recentFiles[2] == "file0");
}

TEST_CASE("PathsCompareAsThePlatformSpellsThem")
{
	CHECK(IsSameFilePath("folder/wall.prismdoc", "folder/wall.prismdoc"));
	CHECK(!IsSameFilePath("folder/wall.prismdoc", "folder/floor.prismdoc"));
	CHECK(!IsSameFilePath("folder/wall", "folder/wall.prismdoc"));
#if defined(_WIN32)
	CHECK(IsSameFilePath("Folder\\Wall.prismdoc", "folder/wall.prismdoc"));
#else
	CHECK(!IsSameFilePath("Folder/Wall.prismdoc", "folder/wall.prismdoc"));
#endif
}

TEST_CASE("SaveAndOpenPutTheFileAtTheTopOfTheRecentList")
{
	const TestFolder folder;
	const std::string first = folder.File("first.prismdoc");
	const std::string second = folder.File("second.prismdoc");
	const std::unique_ptr<Workspace> workspace = MakeFileWorkspace();
	REQUIRE(SaveDocumentToPath(*workspace, first.c_str()));
	REQUIRE(SaveDocumentToPath(*workspace, second.c_str()));
	REQUIRE(workspace->m_RecentFiles.size() == 2);
	CHECK(workspace->m_RecentFiles[0] == second);
	REQUIRE(OpenDocumentFromPath(*workspace, first.c_str()));
	REQUIRE(workspace->m_RecentFiles.size() == 2);
	CHECK(workspace->m_RecentFiles[0] == first);
}

TEST_CASE("ARecentFileOpensAfterTheUnsavedQuestion")
{
	const TestFolder folder;
	const std::string path = folder.File("wall.prismdoc");
	const std::unique_ptr<Workspace> workspace = MakeFileWorkspace();
	REQUIRE(SaveDocumentToPath(*workspace, path.c_str()));
	REQUIRE(LoadScene(*workspace, NEW_DOCUMENT_SCENE));
	MoveFirstNode(*workspace);
	RequestOpenRecentDocument(*workspace, workspace->m_RecentFiles[0].c_str());
	CHECK(workspace->m_PendingDiscard == DiscardAction::OPEN_RECENT_DOCUMENT);
	CHECK(workspace->m_PendingOpenPath.empty());
	AnswerDiscardQuestion(*workspace, DiscardAnswer::DISCARD);
	CHECK(workspace->m_PendingOpenPath == path);
	REQUIRE(OpenRecentDocument(*workspace, path.c_str()));
	CHECK(workspace->m_DocumentPath == path);
	CHECK(!workspace->m_Document->IsModified());
}

TEST_CASE("AMissingRecentFileLeavesTheListAndTheDocumentStays")
{
	const TestFolder folder;
	const std::string path = folder.File("gone.prismdoc");
	const std::unique_ptr<Workspace> workspace = MakeFileWorkspace();
	AddRecentFile(workspace->m_RecentFiles, path);
	MoveFirstNode(*workspace);
	const IDocument* const before = workspace->m_Document.get();
	const std::size_t logSize = workspace->m_Log.size();
	RequestOpenRecentDocument(*workspace, workspace->m_RecentFiles[0].c_str());
	CHECK(workspace->m_RecentFiles.empty());
	CHECK(workspace->m_PendingDiscard == DiscardAction::NONE);
	CHECK(workspace->m_Document.get() == before);
	CHECK(workspace->m_Log.size() == logSize + 1);

	// Gone between the answer and the open.
	AddRecentFile(workspace->m_RecentFiles, path);
	CHECK(!OpenRecentDocument(*workspace, path.c_str()));
	CHECK(workspace->m_RecentFiles.empty());
	CHECK(workspace->m_Document.get() == before);
}

TEST_CASE("TheRecentListGoesThroughTheSettingsFile")
{
	std::unique_ptr<Workspace> written = std::make_unique<Workspace>();
	AddRecentFile(written->m_RecentFiles, "folder/first.prismdoc");
	AddRecentFile(written->m_RecentFiles, "folder/second.prismdoc");
	const std::string text = WriteSettingsText(FileTestRegistry(), ReadUserSettings(*written));
	UserSettings loaded;
	std::string error;
	REQUIRE(ReadSettingsText(FileTestRegistry(), text, loaded, &error));
	const std::unique_ptr<Workspace> read = std::make_unique<Workspace>();
	ApplyUserSettings(loaded, *read);
	CHECK(read->m_RecentFiles == written->m_RecentFiles);

	// A settings file without the field gives an empty list.
	UserSettings older;
	REQUIRE(ReadSettingsText(FileTestRegistry(), R"({"m_Version": 1, "m_Settings": {}})", older, &error));
	CHECK(older.m_RecentFiles.empty());
}

TEST_CASE("AnAutosaveIsDueOnceTheIntervalPassedWithChangesNoFileHolds")
{
	AutosaveState state;
	AutosaveDocument document{
	    .m_Serial = 1,
	    .m_Revision = 5,
	    .m_IsModified = true,
	};
	CHECK(!AdvanceAutosaveTimer(state, document, TEST_INTERVAL_SECONDS, 29.0f));
	CHECK(AdvanceAutosaveTimer(state, document, TEST_INTERVAL_SECONDS, 1.0f));
	RecordAutosave(state, document, "folder/file");
	// The revision is on disk: no further write, however long it takes.
	CHECK(!AdvanceAutosaveTimer(state, document, TEST_INTERVAL_SECONDS, 100.0f));
	document.m_Revision = 6;
	CHECK(!AdvanceAutosaveTimer(state, document, TEST_INTERVAL_SECONDS, 29.0f));
	CHECK(AdvanceAutosaveTimer(state, document, TEST_INTERVAL_SECONDS, 1.0f));
}

TEST_CASE("NoAutosaveIsDueWhenItIsOffOrNothingIsUnsaved")
{
	AutosaveState state;
	const AutosaveDocument modified{
	    .m_Serial = 1,
	    .m_Revision = 5,
	    .m_IsModified = true,
	};
	const AutosaveDocument saved{
	    .m_Serial = 1,
	    .m_Revision = 5,
	    .m_IsModified = false,
	};
	CHECK(!AdvanceAutosaveTimer(state, modified, AUTOSAVE_OFF, 1000.0f));
	CHECK(!AdvanceAutosaveTimer(state, saved, TEST_INTERVAL_SECONDS, 1000.0f));
	// A saved moment starts the wait again.
	CHECK(!AdvanceAutosaveTimer(state, modified, TEST_INTERVAL_SECONDS, 29.0f));
	CHECK(!AdvanceAutosaveTimer(state, saved, TEST_INTERVAL_SECONDS, 0.0f));
	CHECK(!AdvanceAutosaveTimer(state, modified, TEST_INTERVAL_SECONDS, 29.0f));
}

TEST_CASE("AnotherDocumentStartsItsOwnAutosaveWait")
{
	AutosaveState state;
	AutosaveDocument document{
	    .m_Serial = 1,
	    .m_Revision = 5,
	    .m_IsModified = true,
	};
	CHECK(!AdvanceAutosaveTimer(state, document, TEST_INTERVAL_SECONDS, 29.0f));
	RecordAutosave(state, document, "folder/file");
	document.m_Serial = 2;
	CHECK(!AdvanceAutosaveTimer(state, document, TEST_INTERVAL_SECONDS, 29.0f));
	CHECK(state.m_WrittenPath.empty());
	CHECK(AdvanceAutosaveTimer(state, document, TEST_INTERVAL_SECONDS, 1.0f));
}

TEST_CASE("AShortAutosaveIntervalBecomesTheMinimum")
{
	CHECK(ValidAutosaveInterval(AUTOSAVE_OFF) == AUTOSAVE_OFF);
	CHECK(ValidAutosaveInterval(1) == MINIMUM_AUTOSAVE_INTERVAL_SECONDS);
	CHECK(ValidAutosaveInterval(600) == 600);
}

TEST_CASE("TheAutosaveFileIsNamedAfterTheDocumentTheRunAndItsNumber")
{
	CHECK(AutosaveFilePath("folder/", "work/wall.prismdoc", 7, 3) == "folder/wall_7-3_autosave.prismdoc");
	CHECK(AutosaveFilePath("folder", "", 7, 3) == "folder/untitled_7-3_autosave.prismdoc");
	CHECK(AutosaveFilePath("folder", "", 7, 3, 2) == "folder/untitled_7-3-2_autosave.prismdoc");
}

TEST_CASE("OnlyASaveOfItsDocumentGivesUpAnAutosaveFile")
{
	AutosaveState state;
	const AutosaveDocument document{
	    .m_Serial = 2,
	    .m_Revision = 5,
	    .m_IsModified = true,
	};
	RecordAutosave(state, document, "folder/copy");
	CHECK(TakeAutosaveToRemove(state, 3, "work/wall").empty());
	CHECK(TakeAutosaveToRemove(state, 2, "work/wall") == "folder/copy");
	CHECK(TakeAutosaveToRemove(state, 2, "work/wall").empty());
	// Saved over the autosave file itself: it stays.
	RecordAutosave(state, document, "folder/copy");
	CHECK(TakeAutosaveToRemove(state, 2, "folder/copy").empty());
}

TEST_CASE("AnAutosaveLeavesTheDocumentAndItsFileAloneAndGoesWithTheNextSave")
{
	const TestFolder folder;
	const std::string path = folder.File("wall.prismdoc");
	const std::unique_ptr<Workspace> workspace = MakeFileWorkspace();
	REQUIRE(SaveDocumentToPath(*workspace, path.c_str()));
	std::string savedText;
	REQUIRE(platform::ReadWholeFile(path.c_str(), savedText) == platform::PlatformStatus::OK);
	EnableAutosave(*workspace, folder.m_Path.c_str(), 7);
	workspace->m_AutosaveIntervalSeconds = TEST_INTERVAL_SECONDS;
	MoveFirstNode(*workspace);
	UpdateAutosave(*workspace, 30.0f);
	const std::string autosavePath = workspace->m_Autosave.m_WrittenPath;
	REQUIRE(!autosavePath.empty());
	CHECK(autosavePath != path);
	CHECK(!IsFileMissing(autosavePath.c_str()));
	CHECK(workspace->m_Document->IsModified());
	CHECK(workspace->m_DocumentPath == path);
	CHECK(workspace->m_RecentFiles.size() == 1);
	std::string textAfter;
	REQUIRE(platform::ReadWholeFile(path.c_str(), textAfter) == platform::PlatformStatus::OK);
	CHECK(textAfter == savedText);
	std::string autosaveText;
	REQUIRE(platform::ReadWholeFile(autosavePath.c_str(), autosaveText) == platform::PlatformStatus::OK);
	CHECK(autosaveText != savedText);

	SaveOpenDocument(*workspace);
	CHECK(!workspace->m_Document->IsModified());
	CHECK(IsFileMissing(autosavePath.c_str()));
}

TEST_CASE("ALaterRunWritesBesideTheAutosaveFileOfAnEarlierRun")
{
	const TestFolder folder;
	// Two runs with the same session id, as when there is no clock to tell them apart.
	const std::unique_ptr<Workspace> earlier = MakeFileWorkspace();
	EnableAutosave(*earlier, folder.m_Path.c_str(), 0);
	earlier->m_AutosaveIntervalSeconds = TEST_INTERVAL_SECONDS;
	MoveFirstNode(*earlier);
	UpdateAutosave(*earlier, 30.0f);
	const std::string earlierPath = earlier->m_Autosave.m_WrittenPath;
	std::string earlierText;
	REQUIRE(platform::ReadWholeFile(earlierPath.c_str(), earlierText) == platform::PlatformStatus::OK);

	const std::unique_ptr<Workspace> later = MakeFileWorkspace();
	EnableAutosave(*later, folder.m_Path.c_str(), 0);
	later->m_AutosaveIntervalSeconds = TEST_INTERVAL_SECONDS;
	MoveFirstNode(*later);
	MoveFirstNode(*later);
	UpdateAutosave(*later, 30.0f);
	const std::string laterPath = later->m_Autosave.m_WrittenPath;
	REQUIRE(!laterPath.empty());
	CHECK(laterPath != earlierPath);
	std::string textAfter;
	REQUIRE(platform::ReadWholeFile(earlierPath.c_str(), textAfter) == platform::PlatformStatus::OK);
	CHECK(textAfter == earlierText);

	// The next autosave of the later run goes to its own file again.
	MoveFirstNode(*later);
	UpdateAutosave(*later, 30.0f);
	CHECK(later->m_Autosave.m_WrittenPath == laterPath);
}

TEST_CASE("ScriptedRunsAndRunsWithoutAFolderWriteNoAutosave")
{
	const TestFolder folder;
	const std::unique_ptr<Workspace> workspace = MakeFileWorkspace();
	workspace->m_AutosaveIntervalSeconds = TEST_INTERVAL_SECONDS;
	MoveFirstNode(*workspace);
	UpdateAutosave(*workspace, 30.0f); // no folder named
	CHECK(workspace->m_Autosave.m_WrittenPath.empty());
	EnableAutosave(*workspace, folder.m_Path.c_str(), 7);
	workspace->m_Options.m_IsScripted = true;
	UpdateAutosave(*workspace, 30.0f);
	CHECK(workspace->m_Autosave.m_WrittenPath.empty());
	CHECK(std::filesystem::is_empty(folder.m_Path));
}

TEST_CASE("TheAutosaveIntervalGoesThroughTheSettingsFile")
{
	const std::unique_ptr<Workspace> written = std::make_unique<Workspace>();
	written->m_AutosaveIntervalSeconds = AUTOSAVE_OFF;
	const std::string text = WriteSettingsText(FileTestRegistry(), ReadUserSettings(*written));
	UserSettings loaded;
	std::string error;
	REQUIRE(ReadSettingsText(FileTestRegistry(), text, loaded, &error));
	const std::unique_ptr<Workspace> read = std::make_unique<Workspace>();
	ApplyUserSettings(loaded, *read);
	CHECK(read->m_AutosaveIntervalSeconds == AUTOSAVE_OFF);

	// A settings file without the field gives the default.
	UserSettings older;
	REQUIRE(ReadSettingsText(FileTestRegistry(), R"({"m_Version": 1, "m_Settings": {}})", older, &error));
	CHECK(older.m_AutosaveIntervalSeconds == DEFAULT_AUTOSAVE_INTERVAL_SECONDS);
}

TEST_CASE("ControlWithNOrOOrSNamesAFileCommand")
{
	CHECK(ChooseFileShortcut({ .m_IsControlDown = true, .m_WasNewPressed = true }) == FileShortcut::NEW_DOCUMENT);
	CHECK(ChooseFileShortcut({ .m_IsControlDown = true, .m_WasOpenPressed = true }) == FileShortcut::OPEN_DOCUMENT);
	CHECK(ChooseFileShortcut({ .m_IsControlDown = true, .m_WasSavePressed = true }) == FileShortcut::SAVE_DOCUMENT);
	CHECK(ChooseFileShortcut({ .m_IsControlDown = true }) == FileShortcut::NONE);
	CHECK(ChooseFileShortcut({ .m_WasSavePressed = true }) == FileShortcut::NONE);
	const FileShortcutKeys withShift{
	    .m_IsControlDown = true,
	    .m_IsShiftDown = true,
	    .m_WasSavePressed = true,
	};
	CHECK(ChooseFileShortcut(withShift) == FileShortcut::NONE);
	const FileShortcutKeys withAlt{
	    .m_IsControlDown = true,
	    .m_IsAltDown = true,
	    .m_WasOpenPressed = true,
	};
	CHECK(ChooseFileShortcut(withAlt) == FileShortcut::NONE);
}

TEST_CASE("NoFileShortcutActsInATextFieldOrOverAQuestion")
{
	FileShortcutKeys keys{
	    .m_IsControlDown = true,
	    .m_WasSavePressed = true,
	    .m_IsTextInputActive = true,
	};
	CHECK(ChooseFileShortcut(keys) == FileShortcut::NONE);
	keys.m_IsTextInputActive = false;
	keys.m_IsQuestionOpen = true;
	CHECK(ChooseFileShortcut(keys) == FileShortcut::NONE);
	keys.m_IsQuestionOpen = false;
	CHECK(ChooseFileShortcut(keys) == FileShortcut::SAVE_DOCUMENT);
}

TEST_CASE("TheNewDocumentCompilesCanBeSavedAndIsUnmodified")
{
	const std::unique_ptr<Workspace> workspace = MakeFileWorkspace();
	REQUIRE(workspace->m_Document != nullptr);
	CHECK(CanSaveDocument(*workspace));
	CHECK(!workspace->m_Document->IsModified());
	CHECK(workspace->m_DocumentPath.empty());
	workspace->m_Document->Update();
	REQUIRE(workspace->m_Document->Material() != nullptr);
	CHECK(workspace->m_Document->Material()->m_IsOk);
}

TEST_CASE("SaveAsksForANameOnceAndThenWritesTheSameFile")
{
	const TestFolder folder;
	const std::string path = folder.File("wall.prismdoc");
	const std::unique_ptr<Workspace> workspace = MakeFileWorkspace();
	MoveFirstNode(*workspace);
	SaveOpenDocument(*workspace);
	CHECK(workspace->m_FileRequest == FileRequest::SAVE_DOCUMENT);
	CHECK(workspace->m_Document->IsModified());

	workspace->m_FileRequest = FileRequest::NONE;
	REQUIRE(SaveDocumentToPath(*workspace, path.c_str())); // what the answer of the dialog does
	CHECK(workspace->m_DocumentPath == path);
	MoveFirstNode(*workspace);
	REQUIRE(workspace->m_Document->IsModified());
	SaveOpenDocument(*workspace);
	CHECK(workspace->m_FileRequest == FileRequest::NONE);
	CHECK(!workspace->m_Document->IsModified());
}

TEST_CASE("SaveAsksForANameWhenTheFileCannotBeWritten")
{
	const TestFolder folder;
	const std::unique_ptr<Workspace> workspace = MakeFileWorkspace();
	workspace->m_DocumentPath = folder.File("no-such-folder/wall.prismdoc");
	MoveFirstNode(*workspace);
	SaveOpenDocument(*workspace);
	CHECK(workspace->m_FileRequest == FileRequest::SAVE_DOCUMENT);
	CHECK(workspace->m_Document->IsModified());
}

TEST_CASE("AnotherDocumentForgetsTheFileOfSaveAndAnOpenedOneBringsItsOwn")
{
	const TestFolder folder;
	const std::string path = folder.File("wall.prismdoc");
	const std::unique_ptr<Workspace> workspace = MakeFileWorkspace();
	REQUIRE(SaveDocumentToPath(*workspace, path.c_str()));
	REQUIRE(LoadScene(*workspace, NEW_DOCUMENT_SCENE));
	CHECK(workspace->m_DocumentPath.empty());
	REQUIRE(OpenDocumentFromPath(*workspace, path.c_str()));
	CHECK(workspace->m_DocumentPath == path);
	// Opened again through the workspace's own copy of the path, which the new document clears.
	REQUIRE(OpenDocumentFromPath(*workspace, workspace->m_DocumentPath.c_str()));
	CHECK(workspace->m_DocumentPath == path);
}

TEST_CASE("SaveInTheUnsavedQuestionWritesTheFileOfTheDocumentWithoutADialog")
{
	const TestFolder folder;
	const std::string path = folder.File("wall.prismdoc");
	const std::unique_ptr<Workspace> workspace = MakeFileWorkspace();
	REQUIRE(SaveDocumentToPath(*workspace, path.c_str()));
	MoveFirstNode(*workspace);
	CHECK(!RequestDiscard(*workspace, DiscardAction::NEW_SCENE, NEW_DOCUMENT_SCENE));
	AnswerDiscardQuestion(*workspace, DiscardAnswer::SAVE);
	CHECK(workspace->m_FileRequest == FileRequest::NONE);
	CHECK(!workspace->m_Document->IsModified());
	FinishDiscardAfterSave(*workspace);
	CHECK(workspace->m_PendingScene == NEW_DOCUMENT_SCENE);
}
