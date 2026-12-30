// Source/Editor/Tests/FileHandlingTests.cpp
// Headless tests of the editor's file handling: which command the keys ask for, the new document, Save with and
// without a file, the recent files, the autosave and the recovery of an earlier run's changes. The file tests write into
// a folder of their own in the working directory and remove it.

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <system_error>
#include <vector>

#include "doctest/doctest.h"

#include "Core/Hash.h"
#include "Editor/Document.h"
#include "Editor/DocumentFile.h"
#include "Editor/DocumentRecovery.h"
#include "Editor/DocumentSave.h"
#include "Editor/FileHandling.h"
#include "Editor/MaterialDocument.h"
#include "Editor/MockNodeTypes.h"
#include "Editor/NodeSettingsInspector.h"
#include "Editor/Settings.h"
#include "Editor/Workspace.h"
#include "Graph/GraphTypes.h"
#include "Material/NodeCatalog.h"
#include "Platform/ContentURI.h"
#include "Platform/FilePath.h"
#include "Platform/FileRead.h"
#include "Platform/FileWrite.h"
#include "Platform/ProcessNumber.h"
#include "Reflect/JSON.h"
#include "Reflect/Registry.h"
#include "Render/ModelAsset.h"
#include "Undo/UndoFile.h"
#include "Undo/UndoHistory.h"

#if defined(_WIN32)
#include <windows.h>
#else
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace
{
	constexpr u32 TEST_INTERVAL_SECONDS = 30;
	// the time of one frame that reaches the autosave interval
	constexpr f32 INTERVAL_REACHED_SECONDS = static_cast<f32>(TEST_INTERVAL_SECONDS);

	const reflect::Registry& FileTestRegistry()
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

	constexpr const char* PICKED_DOCUMENT_URI = "content://prismlab.test/document/wall.prismdoc";

	// Stands in for Android's content resolver: keeps what is written and every URI it was asked for.
	struct PickedFiles
	{
		std::map<std::string, std::vector<u8>> m_Contents;
		std::vector<std::string> m_RequestedURIs;
	};

	platform::PlatformStatus ReadPickedFile
	(
		const char* uri,
		void* userData,
		platform::ContentURIAppendFn append,
		void* destination
	)
	{
		PickedFiles& files = *static_cast<PickedFiles*>(userData);
		files.m_RequestedURIs.push_back(uri);
		const auto found = files.m_Contents.find(uri);

		if (found == files.m_Contents.end())
		{
			return platform::PlatformStatus::NOT_FOUND;
		}

		const bool isAppended = append(destination, found->second.data(), found->second.size());

		return isAppended ? platform::PlatformStatus::OK : platform::PlatformStatus::OUT_OF_MEMORY;
	}

	platform::PlatformStatus WritePickedFile(const char* uri, std::span<const u8> bytes, void* userData)
	{
		PickedFiles& files = *static_cast<PickedFiles*>(userData);
		files.m_RequestedURIs.push_back(uri);
		files.m_Contents[uri].assign(bytes.begin(), bytes.end());

		return platform::PlatformStatus::OK;
	}

	// Registers `files` for its own lifetime and puts the previous handler back.
	struct PickedFilesRegistration
	{
		platform::ContentURIHandler m_Previous = platform::GetContentURIHandler();

		explicit PickedFilesRegistration(PickedFiles& files)
		{
			platform::SetContentURIHandler
			(
				{
					.m_Read = ReadPickedFile,
					.m_Write = WritePickedFile,
					.m_UserData = &files,
				}
			);
		}

		~PickedFilesRegistration()
		{
			platform::SetContentURIHandler(m_Previous);
		}

		PickedFilesRegistration(const PickedFilesRegistration&) = delete;
		PickedFilesRegistration& operator=(const PickedFilesRegistration&) = delete;
	};

	// `path` as std::filesystem takes it at any length: without the prefix Windows stops at 260 characters.
	std::filesystem::path LongPath(const std::string& path)
	{
#if defined(_WIN32)
		return L"\\\\?\\" + std::filesystem::absolute(path).make_preferred().native();
#else
		return path;
#endif
	}

	// Removes a folder with everything in it. std::filesystem::remove_all of MinGW never ends in a folder with a long path.
	void RemoveFolder(const std::filesystem::path& folder)
	{
		std::vector<std::filesystem::path> entries;
		platform::ListFolder(folder, entries);
		std::error_code error;

		for (const std::filesystem::path& entry : entries)
		{
			if (std::filesystem::symlink_status(entry, error).type() == std::filesystem::file_type::directory)
			{
				RemoveFolder(entry);
			}
			else
			{
				std::filesystem::remove(entry, error);
			}
		}

		std::filesystem::remove(folder, error);
	}

	// A new folder, removed with everything in it at the end of the test. The clock keeps two runs apart.
	struct TestFolder
	{
		TestFolder()
		{
			const u64 ticks = static_cast<u64>(std::chrono::steady_clock::now().time_since_epoch().count());

			m_Path = "file_handling_tests_" + std::to_string(ticks);
			std::error_code error;
			const bool wasCreated = std::filesystem::create_directory(m_Path, error);
			// a folder that was not made would show up as unrelated file failures later
			REQUIRE_MESSAGE((!error && wasCreated), m_Path << ": " << error.message());
		}

		~TestFolder()
		{
			RemoveFolder(LongPath(m_Path));
		}

		TestFolder(const TestFolder&) = delete;
		TestFolder& operator=(const TestFolder&) = delete;

		std::string File(const char* name) const
		{
			return m_Path + "/" + name;
		}

		std::string m_Path;
	};

	constexpr const char* RECOVERED_NODE_NAME = "added before the crash";

	// A workspace without a window, with a new (savable, unmodified) document.
	std::unique_ptr<editor::Workspace> MakeFileWorkspace()
	{
		std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
		workspace->m_Engine.m_Registry = &FileTestRegistry();
		editor::LoadScene(*workspace, editor::NEW_DOCUMENT_SCENE);

		return workspace;
	}

	void MoveFirstNode(editor::Workspace& workspace)
	{
		const u32 node = 0;
		workspace.m_Document->EndCoalescing();
		workspace.m_Document->MoveSelection(std::span<const u32>(&node, 1), {}, { .x = 10.0f, .y = 0.0f });
	}

	// Changes the document and lets the run `sessionId` autosave them into `folder`; the path of the autosave file.
	std::string AutosaveChanges(editor::Workspace& workspace, const std::string& folder, u64 sessionId)
	{
		editor::EnableAutosave(workspace, folder.c_str(), sessionId);
		workspace.m_AutosaveIntervalSeconds = TEST_INTERVAL_SECONDS;
		MoveFirstNode(workspace);
		editor::UpdateAutosave(workspace, static_cast<f32>(TEST_INTERVAL_SECONDS));

		return workspace.m_Autosave.m_WrittenPath;
	}

	// A later run, which has looked for what earlier runs left in `folder`.
	std::unique_ptr<editor::Workspace> MakeLaterRun(const std::string& folder, u64 sessionId)
	{
		std::unique_ptr<editor::Workspace> workspace = MakeFileWorkspace();
		editor::EnableAutosave(*workspace, folder.c_str(), sessionId);
		editor::FindRecoveryOffers(*workspace);

		return workspace;
	}

	// A workspace whose Outliner shows a model of the name `modelKey` ("": the built-in one).
	std::unique_ptr<editor::Workspace> MakeSceneWorkspace(const char* modelKey)
	{
		std::unique_ptr<editor::Workspace> workspace = MakeFileWorkspace();
		editor::BindOutliner(workspace->m_OutlinerPanel, workspace->m_Engine);
		editor::SetOutlinerModel(workspace->m_OutlinerPanel, render::MakeMaterialGridModel(2, 1), modelKey);

		return workspace;
	}

	// Adds a node to the Outliner scene and lets the run `sessionId` autosave into `folder`.
	void AutosaveSceneEdit(editor::Workspace& workspace, const std::string& folder, u64 sessionId)
	{
		editor::EnableAutosave(workspace, folder.c_str(), sessionId);
		workspace.m_AutosaveIntervalSeconds = TEST_INTERVAL_SECONDS;
		REQUIRE(editor::OutlinerAddNode(workspace.m_OutlinerPanel, {}, RECOVERED_NODE_NAME).m_Generation != 0);
		editor::UpdateAutosave(workspace, static_cast<f32>(TEST_INTERVAL_SECONDS));
	}

	// A later run with the Outliner scene of `modelKey`, which has looked for what earlier runs left in `folder`.
	std::unique_ptr<editor::Workspace> MakeLaterSceneRun(const std::string& folder, u64 sessionId, const char* modelKey)
	{
		std::unique_ptr<editor::Workspace> workspace = MakeSceneWorkspace(modelKey);
		editor::EnableAutosave(*workspace, folder.c_str(), sessionId);
		workspace->m_AutosaveIntervalSeconds = TEST_INTERVAL_SECONDS;
		editor::FindRecoveryOffers(*workspace);

		return workspace;
	}

	bool HasRecoveredNode(const editor::Workspace& workspace)
	{
		const std::vector<std::string>& names = workspace.m_OutlinerPanel.m_Scene.m_Names;

		return std::ranges::find(names, RECOVERED_NODE_NAME) != names.end();
	}

	// The workspace as the host starts it with --perf-hud, before any settings file is read.
	std::unique_ptr<editor::Workspace> StartWithPerfHUDFlag()
	{
		std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
		editor::InitializeWorkspace
		(
			*workspace,
			{
				.m_Scene = "empty",
				.m_IsScripted = true,
				.m_ShouldShowPerformanceHUD = true,
			},
			{ .m_Registry = &FileTestRegistry() }
		);

		return workspace;
	}

	// Gives `path` a last write that is `offset` away from that of `reference`, whatever the file system's resolution.
	void SetWriteTimeFrom(const std::string& path, const std::string& reference, std::chrono::hours offset)
	{
		std::filesystem::last_write_time(LongPath(path), std::filesystem::last_write_time(LongPath(reference)) + offset);
	}

	// A second process that stays until the end of the scope and does nothing.
	struct OtherProcess
	{
		OtherProcess()
		{
#if defined(_WIN32)
			// This program once more, suspended: it never runs a line.
			wchar_t programPath[MAX_PATH] = {};
			GetModuleFileNameW(nullptr, programPath, MAX_PATH);
			STARTUPINFOW startup = {};
			startup.cb = sizeof startup;
			PROCESS_INFORMATION process = {};

			if (CreateProcessW
			(
				programPath,
				nullptr,
				nullptr,
				nullptr,
				FALSE,
				CREATE_SUSPENDED | CREATE_NO_WINDOW,
				nullptr,
				nullptr,
				&startup,
				&process
			) != FALSE)
			{
				CloseHandle(process.hThread);
				m_Handle = process.hProcess;
				m_Number = static_cast<u32>(process.dwProcessId);
			}
#else
			const pid_t child = fork();

			if (child == 0)
			{
				pause();
				_exit(0);
			}

			m_Number = child > 0 ? static_cast<u32>(child) : 0;
#endif
		}

		~OtherProcess()
		{
			if (m_Number == 0)
			{
				return;
			}

#if defined(_WIN32)
			TerminateProcess(m_Handle, 0);
			WaitForSingleObject(m_Handle, INFINITE);
			CloseHandle(m_Handle);
#else
			kill(static_cast<pid_t>(m_Number), SIGKILL);
			waitpid(static_cast<pid_t>(m_Number), nullptr, 0);
#endif
		}

		OtherProcess(const OtherProcess&) = delete;
		OtherProcess& operator=(const OtherProcess&) = delete;

		u32 m_Number = 0; // 0: it did not start
#if defined(_WIN32)
		HANDLE m_Handle = nullptr;
#endif
	};

	std::string ReadTestText(const std::string& path)
	{
		std::string text;
		REQUIRE(platform::ReadWholeFile(path.c_str(), text) == platform::PlatformStatus::OK);

		return text;
	}

	// The recovery record beside the autosave file at `autosavePath`.
	editor::RecoveryRecord ReadTestRecord(const std::string& autosavePath)
	{
		editor::RecoveryRecord record;
		const reflect::TypeInfo* recordType = reflect::FindType(FileTestRegistry(), "editor::RecoveryRecord");

		REQUIRE(recordType != nullptr);
		std::string text;
		const std::string recordPath = editor::RecoveryRecordPath(autosavePath);
		REQUIRE(platform::ReadWholeFile(recordPath.c_str(), text) == platform::PlatformStatus::OK);
		REQUIRE(reflect::ReadJSON(text, &record, *recordType).m_IsOk);

		return record;
	}

	void WriteTestRecord(const std::string& autosavePath, const editor::RecoveryRecord& record)
	{
		const reflect::TypeInfo* recordType = reflect::FindType(FileTestRegistry(), "editor::RecoveryRecord");

		REQUIRE(recordType != nullptr);
		std::string text;
		reflect::WriteJSON(text, &record, *recordType, { .m_UsePrettyPrint = true });
		const std::string recordPath = editor::RecoveryRecordPath(autosavePath);
		REQUIRE(platform::WriteFileAtomically(recordPath.c_str(), text) == platform::PlatformStatus::OK);
	}
} // namespace

// ImGui's default is "imgui.ini" in the working directory, which is wherever the editor happened to be started.
TEST_CASE("TheDockLayoutIsKeptInThePreferencesFolder")
{
	CHECK(editor::LayoutFilePath("preferences/", false) == "preferences/imgui.ini");
	// a run the command line drives, and a test, write nothing there
	CHECK(editor::LayoutFilePath("preferences/", true).empty());
	CHECK(editor::LayoutFilePath(nullptr, false).empty());
}

TEST_CASE("AnAppPackageKeepsTheDockLayoutInThePreferencesFolderToo")
{
	constexpr const char* WORKING_FOLDER_FILE = "imgui.ini";
	const std::string layoutFile = editor::LayoutFilePath("preferences/", false);

	CHECK(editor::ChooseLayoutFile(layoutFile, WORKING_FOLDER_FILE, true) == layoutFile);
	CHECK(editor::ChooseLayoutFile(layoutFile, WORKING_FOLDER_FILE, false) == layoutFile);
	// without a file of its own, only a desktop program can keep one in the working directory
	CHECK(editor::ChooseLayoutFile("", WORKING_FOLDER_FILE, true) == nullptr);
	CHECK(editor::ChooseLayoutFile("", WORKING_FOLDER_FILE, false) == WORKING_FOLDER_FILE);
}

TEST_CASE("TheRecentListKeepsTheNewestFirstWithoutRepeats")
{
	std::vector<std::string> recentFiles;
	editor::AddRecentFile(recentFiles, "folder/first.prismdoc");
	editor::AddRecentFile(recentFiles, "folder/second.prismdoc");
	editor::AddRecentFile(recentFiles, "folder/first.prismdoc");
	REQUIRE(recentFiles.size() == 2);
	CHECK(recentFiles[0] == "folder/first.prismdoc");
	CHECK(recentFiles[1] == "folder/second.prismdoc");

	// An entry of the list itself moves to the front.
	editor::AddRecentFile(recentFiles, recentFiles[1]);
	REQUIRE(recentFiles.size() == 2);
	CHECK(recentFiles[0] == "folder/second.prismdoc");

	editor::AddRecentFile(recentFiles, "");
	CHECK(recentFiles.size() == 2);

	editor::RemoveRecentFile(recentFiles, recentFiles[0]);
	REQUIRE(recentFiles.size() == 1);
	CHECK(recentFiles[0] == "folder/first.prismdoc");
}

TEST_CASE("TheRecentListDropsItsOldestEntryAtTheCapacity")
{
	std::vector<std::string> recentFiles;

	for (u32 i = 0; i <= editor::RECENT_FILE_CAPACITY; ++i)
	{
		editor::AddRecentFile(recentFiles, "file" + std::to_string(i));
	}

	REQUIRE(recentFiles.size() == editor::RECENT_FILE_CAPACITY);
	CHECK(recentFiles.front() == "file" + std::to_string(editor::RECENT_FILE_CAPACITY));
	CHECK(recentFiles.back() == "file1");
}

TEST_CASE("ALoadedRecentListIsCleanedInItsOrder")
{
	std::vector<std::string> recentFiles = { "b", "", "a", "b" };

	for (u32 i = 0; i < editor::RECENT_FILE_CAPACITY; ++i)
	{
		recentFiles.push_back("file" + std::to_string(i));
	}

	editor::CleanRecentFiles(recentFiles);
	REQUIRE(recentFiles.size() == editor::RECENT_FILE_CAPACITY);
	CHECK(recentFiles[0] == "b");
	CHECK(recentFiles[1] == "a");
	CHECK(recentFiles[2] == "file0");
}

TEST_CASE("PathsCompareAsThePlatformSpellsThem")
{
	CHECK(editor::IsSameFilePath("folder/wall.prismdoc", "folder/wall.prismdoc"));
	CHECK(!editor::IsSameFilePath("folder/wall.prismdoc", "folder/floor.prismdoc"));
	CHECK(!editor::IsSameFilePath("folder/wall", "folder/wall.prismdoc"));
#if defined(_WIN32)
	CHECK(editor::IsSameFilePath("Folder\\Wall.prismdoc", "folder/wall.prismdoc"));
#else
	CHECK(!editor::IsSameFilePath("Folder/Wall.prismdoc", "folder/wall.prismdoc"));
#endif
}

TEST_CASE("SaveAndOpenPutTheFileAtTheTopOfTheRecentList")
{
	const TestFolder folder;
	const std::string first = folder.File("first.prismdoc");
	const std::string second = folder.File("second.prismdoc");
	const std::unique_ptr<editor::Workspace> workspace = MakeFileWorkspace();
	REQUIRE(editor::SaveDocumentToPath(*workspace, first.c_str()));
	REQUIRE(editor::SaveDocumentToPath(*workspace, second.c_str()));
	REQUIRE(workspace->m_RecentFiles.size() == 2);
	CHECK(workspace->m_RecentFiles[0] == second);
	REQUIRE(editor::OpenDocumentFromPath(*workspace, first.c_str()));
	REQUIRE(workspace->m_RecentFiles.size() == 2);
	CHECK(workspace->m_RecentFiles[0] == first);
}

TEST_CASE("SaveKeepsTheUndoHistoryBesideTheFileAndOpenRestoresIt")
{
	const TestFolder folder;
	const std::string path = folder.File("wall.prismdoc");
	const std::unique_ptr<editor::Workspace> workspace = MakeFileWorkspace();
	MoveFirstNode(*workspace);
	const u32 savedStepCount = undo::StepCount(*workspace->m_Document->History());
	REQUIRE(savedStepCount > 1);
	REQUIRE(editor::SaveDocumentToPath(*workspace, path.c_str()));
	std::vector<u8> undoBytes;
	REQUIRE(platform::ReadWholeFile(editor::UndoFilePath(path.c_str()).c_str(), undoBytes) == platform::PlatformStatus::OK);

	// A later run opens the file: the history comes back, and the step that moved the node can be undone.
	const std::unique_ptr<editor::Workspace> reopened = MakeFileWorkspace();
	REQUIRE(editor::OpenDocumentFromPath(*reopened, path.c_str()));
	CHECK(undo::StepCount(*reopened->m_Document->History()) == savedStepCount);
	CHECK(!reopened->m_Document->IsModified());
	REQUIRE(reopened->m_Document->CanUndo());
	CHECK(reopened->m_Document->Undo());
	CHECK(reopened->m_Document->IsModified());

	// The file is changed outside the editor (no undo file written with it): the history no longer fits and is not loaded.
	const std::unique_ptr<editor::Workspace> editedElsewhere = MakeFileWorkspace();
	MoveFirstNode(*editedElsewhere);
	MoveFirstNode(*editedElsewhere);
	std::string error;
	const editor::MaterialDocument* edited = dynamic_cast<const editor::MaterialDocument*>(editedElsewhere->m_Document.get());

	REQUIRE(edited != nullptr);
	REQUIRE(editor::SaveDocumentFile(FileTestRegistry(), *edited, path.c_str(), &error));
	const std::unique_ptr<editor::Workspace> stale = MakeFileWorkspace();
	REQUIRE(editor::OpenDocumentFromPath(*stale, path.c_str()));
	CHECK(undo::StepCount(*stale->m_Document->History()) == 1);
	CHECK(!stale->m_Document->CanUndo());
}

// The History panel says "made 2 h ago", also after the document was closed, opened and saved again.
TEST_CASE("TheStepsOfAReopenedDocumentAreAsOldAsTheirFile")
{
	constexpr u64 MILLISECONDS_PER_HOUR = 60u * 60u * 1000u;
	constexpr u64 STEP_AGE_HOURS = 2;
	const TestFolder folder;
	const std::string path = folder.File("wall.prismdoc");
	const std::unique_ptr<editor::Workspace> workspace = MakeFileWorkspace();
	MoveFirstNode(*workspace);
	editor::GraphDocument* const document = dynamic_cast<editor::GraphDocument*>(workspace->m_Document.get());
	REQUIRE(document != nullptr);
	document->RestorableHistory().m_StartTicks -= STEP_AGE_HOURS * MILLISECONDS_PER_HOUR;
	REQUIRE(editor::SaveDocumentToPath(*workspace, path.c_str()));

	const std::unique_ptr<editor::Workspace> next = MakeFileWorkspace();
	REQUIRE(editor::OpenDocumentFromPath(*next, path.c_str()));
	const undo::UndoHistory& history = *next->m_Document->History();
	REQUIRE(history.m_Steps.size() > 1);
	const u64 age = undo::NowMs(history) - history.m_Steps.back().m_TimeMs;
	CHECK(age >= STEP_AGE_HOURS * MILLISECONDS_PER_HOUR);
	CHECK(age < (STEP_AGE_HOURS + 1) * MILLISECONDS_PER_HOUR);

	// A save without a new step writes the file again and makes no step younger.
	REQUIRE(editor::SaveDocumentToPath(*next, path.c_str()));
	const std::unique_ptr<editor::Workspace> third = MakeFileWorkspace();
	REQUIRE(editor::OpenDocumentFromPath(*third, path.c_str()));
	const undo::UndoHistory& savedAgain = *third->m_Document->History();
	REQUIRE(savedAgain.m_Steps.size() == history.m_Steps.size());
	const u64 laterAge = undo::NowMs(savedAgain) - savedAgain.m_Steps.back().m_TimeMs;
	CHECK(laterAge >= STEP_AGE_HOURS * MILLISECONDS_PER_HOUR);
	CHECK(laterAge < (STEP_AGE_HOURS + 1) * MILLISECONDS_PER_HOUR);
}

TEST_CASE("SaveKeepsTheUndoHistoryOfADocumentThatOutgrewTheFirstSocketTable")
{
	constexpr u32 ADDED_NODE_COUNT = 100; // enough sockets for the table of a new graph to grow
	const TestFolder folder;
	const std::string path = folder.File("large.prismdoc");
	const std::unique_ptr<editor::Workspace> workspace = MakeFileWorkspace();

	for (u32 i = 0; i < ADDED_NODE_COUNT; ++i)
	{
		workspace->m_Document->AddNode(editor::FindNodeType("Mix Color"), { .x = 40.0f * static_cast<f32>(i), .y = 800.0f });
	}

	REQUIRE(workspace->m_Document->View().m_Sockets.size() > graph::GraphDesc{}.m_SocketCapacity);
	const u32 savedStepCount = undo::StepCount(*workspace->m_Document->History());
	REQUIRE(editor::SaveDocumentToPath(*workspace, path.c_str()));

	const std::unique_ptr<editor::Workspace> reopened = MakeFileWorkspace();
	REQUIRE(editor::OpenDocumentFromPath(*reopened, path.c_str()));
	const std::size_t nodeCount = reopened->m_Document->View().m_Nodes.size();
	CHECK(undo::StepCount(*reopened->m_Document->History()) == savedStepCount);
	REQUIRE(reopened->m_Document->CanUndo());
	CHECK(reopened->m_Document->Undo());
	CHECK(reopened->m_Document->View().m_Nodes.size() == nodeCount - 1);
}

namespace
{
	constexpr std::size_t UNDO_FILE_VERSION_OFFSET = sizeof(u32); // behind the magic number

	u32 VersionOfUndoFile(const std::vector<u8>& bytes)
	{
		u32 version = 0;
		REQUIRE(bytes.size() > UNDO_FILE_VERSION_OFFSET + sizeof(version));
		std::memcpy(&version, bytes.data() + UNDO_FILE_VERSION_OFFSET, sizeof(version));

		return version;
	}

	// The same undo file with the version of the older socket order, and the checksum made again.
	void MakeUndoFileOfTheOlderSocketOrder(std::vector<u8>& bytes)
	{
		const u32 version = undo::UNDO_FILE_VERSION;
		std::memcpy(bytes.data() + UNDO_FILE_VERSION_OFFSET, &version, sizeof(version));
		const std::size_t checkedSize = bytes.size() - undo::UNDO_FILE_CHECKSUM_BYTES;
		const u64 checksum = core::HashBytes64(bytes.data(), checkedSize);
		std::memcpy(bytes.data() + checkedSize, &checksum, undo::UNDO_FILE_CHECKSUM_BYTES);
	}
} // namespace

// The older order gave out the slots of a grown socket table differently: the changes of such an undo file name other
// sockets than the ones they were made for, and an undo would write into the wrong input.
TEST_CASE("AnUndoFileOfTheOlderSocketOrderIsRefusedWhenItsSocketsDiffer")
{
	constexpr u32 ADDED_NODE_COUNT = 100; // enough sockets for the table of a new graph to grow
	const TestFolder folder;
	const std::string path = folder.File("large.prismdoc");
	const std::string undoPath = editor::UndoFilePath(path.c_str());
	const std::unique_ptr<editor::Workspace> workspace = MakeFileWorkspace();
	std::vector<u8> undoBytes;

	// A graph that fits the first table has the same order in both: either one reads the file of the other.
	MoveFirstNode(*workspace);
	REQUIRE(editor::SaveDocumentToPath(*workspace, path.c_str()));
	REQUIRE(platform::ReadWholeFile(undoPath.c_str(), undoBytes) == platform::PlatformStatus::OK);
	CHECK(VersionOfUndoFile(undoBytes) == undo::UNDO_FILE_VERSION);

	for (u32 i = 0; i < ADDED_NODE_COUNT; ++i)
	{
		workspace->m_Document->AddNode(editor::FindNodeType("Mix Color"), { .x = 40.0f * static_cast<f32>(i), .y = 800.0f });
	}

	REQUIRE(editor::SaveDocumentToPath(*workspace, path.c_str()));
	REQUIRE(platform::ReadWholeFile(undoPath.c_str(), undoBytes) == platform::PlatformStatus::OK);
	MakeUndoFileOfTheOlderSocketOrder(undoBytes);
	REQUIRE(platform::WriteFileAtomically(undoPath.c_str(), undoBytes) == platform::PlatformStatus::OK);

	const std::unique_ptr<editor::Workspace> reopened = MakeFileWorkspace();
	REQUIRE(editor::OpenDocumentFromPath(*reopened, path.c_str()));
	CHECK(reopened->m_Document->View().m_Nodes.size() == workspace->m_Document->View().m_Nodes.size());
	CHECK(!reopened->m_Document->CanUndo());
	u32 refusedCount = 0;

	for (const editor::LogLine& line : reopened->m_Log)
	{
		refusedCount += line.m_Text.find("undo history not restored") != std::string::npos ? 1 : 0;
	}

	CHECK(refusedCount == 1);
}

TEST_CASE("ADocumentFromAnAndroidFilePickerIsTheOnlyFileThatSaveAndOpenTouch")
{
	PickedFiles picked;
	const PickedFilesRegistration registration(picked);
	const std::unique_ptr<editor::Workspace> workspace = MakeFileWorkspace();
	MoveFirstNode(*workspace);
	REQUIRE(editor::SaveDocumentToPath(*workspace, PICKED_DOCUMENT_URI));
	CHECK(picked.m_Contents.count(PICKED_DOCUMENT_URI) == 1);

	const std::unique_ptr<editor::Workspace> reopened = MakeFileWorkspace();
	REQUIRE(editor::OpenDocumentFromPath(*reopened, PICKED_DOCUMENT_URI));
	CHECK(!reopened->m_Document->IsModified());

	// The user granted access to the picked file alone: Android answers a request for any other URI with a
	// SecurityException.
	for (const std::string& uri : picked.m_RequestedURIs)
	{
		CHECK(uri == PICKED_DOCUMENT_URI);
	}
}

TEST_CASE("ADocumentThatLostANodeKeepsNoUndoFileBecauseItsSlotsDoNotReload")
{
	const TestFolder folder;
	const std::string path = folder.File("wall.prismdoc");
	const std::unique_ptr<editor::Workspace> workspace = MakeFileWorkspace();
	REQUIRE(editor::SaveDocumentToPath(*workspace, path.c_str()));
	std::vector<u8> undoBytes;
	REQUIRE(platform::ReadWholeFile(editor::UndoFilePath(path.c_str()).c_str(), undoBytes) == platform::PlatformStatus::OK);

	ui::SelectionBitset first;
	first.Resize(static_cast<u32>(workspace->m_Document->View().m_Nodes.size()));
	first.Set(0);
	workspace->m_Document->DeleteAndReconnect(first);
	REQUIRE(editor::SaveDocumentToPath(*workspace, path.c_str()));
	CHECK
	(
		platform::ReadWholeFile(editor::UndoFilePath(path.c_str()).c_str(), undoBytes) == platform::PlatformStatus::NOT_FOUND
	);
}

TEST_CASE("ADocumentWithAnUndoneNodeKeepsNoUndoFileBecauseRedoCouldNotReviveItsSlot")
{
	const TestFolder folder;
	const std::string path = folder.File("wall.prismdoc");
	const std::unique_ptr<editor::Workspace> workspace = MakeFileWorkspace();
	const std::size_t nodeCount = workspace->m_Document->View().m_Nodes.size();
	workspace->m_Document->AddNode(0, { .x = 800.0f, .y = 800.0f });
	REQUIRE(workspace->m_Document->View().m_Nodes.size() == nodeCount + 1);
	REQUIRE(workspace->m_Document->Undo());
	REQUIRE(workspace->m_Document->View().m_Nodes.size() == nodeCount);
	REQUIRE(editor::SaveDocumentToPath(*workspace, path.c_str()));

	// The undone node's slot is retired, which a reloaded graph cannot reproduce: no history is written, so no broken redo.
	std::vector<u8> undoBytes;
	CHECK
	(
		platform::ReadWholeFile(editor::UndoFilePath(path.c_str()).c_str(), undoBytes) == platform::PlatformStatus::NOT_FOUND
	);

	const std::unique_ptr<editor::Workspace> reopened = MakeFileWorkspace();
	REQUIRE(editor::OpenDocumentFromPath(*reopened, path.c_str()));
	CHECK(reopened->m_Document->View().m_Nodes.size() == nodeCount);
	CHECK(!reopened->m_Document->CanUndo());
	CHECK(!reopened->m_Document->CanRedo());
}

TEST_CASE("ARecentFileOpensAfterTheUnsavedQuestion")
{
	const TestFolder folder;
	const std::string path = folder.File("wall.prismdoc");
	const std::unique_ptr<editor::Workspace> workspace = MakeFileWorkspace();
	REQUIRE(editor::SaveDocumentToPath(*workspace, path.c_str()));
	REQUIRE(editor::LoadScene(*workspace, editor::NEW_DOCUMENT_SCENE));
	MoveFirstNode(*workspace);
	editor::RequestOpenRecentDocument(*workspace, workspace->m_RecentFiles[0].c_str());
	CHECK(workspace->m_PendingDiscard == editor::DiscardAction::OPEN_RECENT_DOCUMENT);
	CHECK(workspace->m_PendingOpenPath.empty());
	editor::AnswerDiscardQuestion(*workspace, editor::DiscardAnswer::DISCARD);
	CHECK(workspace->m_PendingOpenPath == path);
	REQUIRE(editor::OpenRecentDocument(*workspace, path.c_str()));
	CHECK(workspace->m_DocumentPath == path);
	CHECK(!workspace->m_Document->IsModified());
}

TEST_CASE("AMissingRecentFileLeavesTheListAndTheDocumentStays")
{
	const TestFolder folder;
	const std::string path = folder.File("gone.prismdoc");
	const std::unique_ptr<editor::Workspace> workspace = MakeFileWorkspace();
	editor::AddRecentFile(workspace->m_RecentFiles, path);
	MoveFirstNode(*workspace);
	const editor::IDocument* const before = workspace->m_Document.get();
	const std::size_t logSize = workspace->m_Log.size();
	editor::RequestOpenRecentDocument(*workspace, workspace->m_RecentFiles[0].c_str());
	CHECK(workspace->m_RecentFiles.empty());
	CHECK(workspace->m_PendingDiscard == editor::DiscardAction::NONE);
	CHECK(workspace->m_Document.get() == before);
	CHECK(workspace->m_Log.size() == logSize + 1);

	// Gone between the answer and the open.
	editor::AddRecentFile(workspace->m_RecentFiles, path);
	CHECK(!editor::OpenRecentDocument(*workspace, path.c_str()));
	CHECK(workspace->m_RecentFiles.empty());
	CHECK(workspace->m_Document.get() == before);
}

#if defined(_WIN32)
// A settings file saved in another code page names files by bytes that are not UTF-8: no file has such a name.
TEST_CASE("ARecentFileNameThatIsNotUTF8LeavesTheList")
{
	const std::unique_ptr<editor::Workspace> workspace = MakeFileWorkspace();
	editor::AddRecentFile(workspace->m_RecentFiles, "folder/caf\xE9.prismdoc");
	CHECK_NOTHROW(editor::RequestOpenRecentDocument(*workspace, workspace->m_RecentFiles[0].c_str()));
	CHECK(workspace->m_RecentFiles.empty());
	CHECK(workspace->m_PendingDiscard == editor::DiscardAction::NONE);
}
#endif

TEST_CASE("TheRecentListGoesThroughTheSettingsFile")
{
	std::unique_ptr<editor::Workspace> written = std::make_unique<editor::Workspace>();
	editor::AddRecentFile(written->m_RecentFiles, "folder/first.prismdoc");
	editor::AddRecentFile(written->m_RecentFiles, "folder/second.prismdoc");
	const std::string text = editor::WriteSettingsText(FileTestRegistry(), editor::ReadUserSettings(*written));
	editor::UserSettings loaded;
	std::string error;
	REQUIRE(editor::ReadSettingsText(FileTestRegistry(), text, loaded, &error));
	const std::unique_ptr<editor::Workspace> read = std::make_unique<editor::Workspace>();
	editor::ApplyUserSettings(loaded, *read);
	CHECK(read->m_RecentFiles == written->m_RecentFiles);

	// A settings file without the field gives an empty list.
	editor::UserSettings older;
	REQUIRE(editor::ReadSettingsText(FileTestRegistry(), R"({"m_Version": 1, "m_Settings": {}})", older, &error));

	CHECK(older.m_RecentFiles.empty());
}

// The run saves no settings then, so the user has to hear of it.
TEST_CASE("ASettingsFileWithATypoIsNamedInTheLog")
{
	const TestFolder folder;
	const std::string path = folder.File("settings.json");
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	CHECK(editor::LoadWorkspaceSettings(FileTestRegistry(), path.c_str(), *workspace)); // no file yet
	CHECK(workspace->m_Log.empty());

	std::ofstream(LongPath(path), std::ios::binary) << R"({"m_Version": 1, "m_Settings": {"m_ShowGrid": false,}})";
	CHECK(!editor::LoadWorkspaceSettings(FileTestRegistry(), path.c_str(), *workspace));
	CHECK(workspace->m_CanvasOptions.m_ShowGrid);
	REQUIRE(workspace->m_Log.size() == 1);
	CHECK(workspace->m_Log[0].m_Level == editor::LogLevel::WARN);
	CHECK(workspace->m_Log[0].m_Text.find(path) != std::string::npos);

	std::ofstream(LongPath(path), std::ios::binary) << R"({"m_Version": 1, "m_Settings": {"m_ShowGrid": false}})";
	CHECK(editor::LoadWorkspaceSettings(FileTestRegistry(), path.c_str(), *workspace));
	CHECK(!workspace->m_CanvasOptions.m_ShowGrid);
}

TEST_CASE("AnAutosaveIsDueOnceTheIntervalPassedWithChangesNoFileHolds")
{
	editor::AutosaveState state;
	editor::AutosaveDocument document
	{
		.m_Serial = 1,
		.m_Revision = 5,
		.m_IsModified = true,
	};

	CHECK(!editor::AdvanceAutosaveTimer(state, document, TEST_INTERVAL_SECONDS, 29.0f));
	CHECK(editor::AdvanceAutosaveTimer(state, document, TEST_INTERVAL_SECONDS, 1.0f));
	editor::RecordAutosave(state, document, "folder/file");
	// The revision is on disk: no further write, however long it takes.
	CHECK(!editor::AdvanceAutosaveTimer(state, document, TEST_INTERVAL_SECONDS, 100.0f));
	document.m_Revision = 6;
	CHECK(!editor::AdvanceAutosaveTimer(state, document, TEST_INTERVAL_SECONDS, 29.0f));
	CHECK(editor::AdvanceAutosaveTimer(state, document, TEST_INTERVAL_SECONDS, 1.0f));
}

TEST_CASE("NoAutosaveIsDueWhenItIsOffOrNothingIsUnsaved")
{
	editor::AutosaveState state;
	const editor::AutosaveDocument modified
	{
		.m_Serial = 1,
		.m_Revision = 5,
		.m_IsModified = true,
	};

	const editor::AutosaveDocument saved
	{
		.m_Serial = 1,
		.m_Revision = 5,
		.m_IsModified = false,
	};

	CHECK(!editor::AdvanceAutosaveTimer(state, modified, editor::AUTOSAVE_OFF, 1000.0f));
	CHECK(!editor::AdvanceAutosaveTimer(state, saved, TEST_INTERVAL_SECONDS, 1000.0f));
	// A saved moment starts the wait again.
	CHECK(!editor::AdvanceAutosaveTimer(state, modified, TEST_INTERVAL_SECONDS, 29.0f));
	CHECK(!editor::AdvanceAutosaveTimer(state, saved, TEST_INTERVAL_SECONDS, 0.0f));
	CHECK(!editor::AdvanceAutosaveTimer(state, modified, TEST_INTERVAL_SECONDS, 29.0f));
}

TEST_CASE("AnotherDocumentStartsItsOwnAutosaveWait")
{
	editor::AutosaveState state;
	editor::AutosaveDocument document
	{
		.m_Serial = 1,
		.m_Revision = 5,
		.m_IsModified = true,
	};

	CHECK(!editor::AdvanceAutosaveTimer(state, document, TEST_INTERVAL_SECONDS, 29.0f));
	editor::RecordAutosave(state, document, "folder/file");
	document.m_Serial = 2;
	CHECK(!editor::AdvanceAutosaveTimer(state, document, TEST_INTERVAL_SECONDS, 29.0f));
	CHECK(state.m_WrittenPath.empty());
	CHECK(editor::AdvanceAutosaveTimer(state, document, TEST_INTERVAL_SECONDS, 1.0f));
}

TEST_CASE("AShortAutosaveIntervalBecomesTheMinimum")
{
	CHECK(editor::ValidAutosaveInterval(editor::AUTOSAVE_OFF) == editor::AUTOSAVE_OFF);
	CHECK(editor::ValidAutosaveInterval(1) == editor::MINIMUM_AUTOSAVE_INTERVAL_SECONDS);
	CHECK(editor::ValidAutosaveInterval(600) == 600);
}

TEST_CASE("TheAutosaveFileIsNamedAfterTheDocumentTheRunAndItsNumber")
{
	CHECK(editor::AutosaveFilePath("folder/", "work/wall.prismdoc", 7, 3) == "folder/wall_7-3_autosave.prismdoc");

	CHECK(editor::AutosaveFilePath("folder", "", 7, 3) == "folder/untitled_7-3_autosave.prismdoc");
	CHECK(editor::AutosaveFilePath("folder", "", 7, 3, 2) == "folder/untitled_7-3-2_autosave.prismdoc");
}

TEST_CASE("TheAutosaveFileNameOfALongDocumentNameFitsAFileSystem")
{
	// an Android document: the last segment of its URI holds the folder and the name, percent-encoded
	std::string uri = "content://com.android.externalstorage.documents/document/primary%3ADocuments%2F";
	std::string plain = "work/";

	for (u32 i = 0; i < 40; ++i)
	{
		uri += "%E6%97%A5"; // one Japanese letter, nine characters here
		plain += "abcdefgh";
	}

	for (const std::string& document : { uri + ".prismdoc", plain + ".prismdoc" })
	{
		const std::string path = editor::AutosaveFilePath("folder", document, UINT64_MAX, UINT32_MAX, 999);
		const std::string name = path.substr(path.find('/') + 1);

		// 255 bytes is the longest file name, and the recovery record adds its suffix
		CHECK(name.size() + std::strlen(editor::RECOVERY_RECORD_SUFFIX) <= 200);
		CHECK(name.ends_with("_autosave.prismdoc"));
		CHECK_FALSE(name.starts_with("_"));
	}

	// a name that fits is not shortened
	const std::string fits(100, 'a');
	CHECK
	(
		editor::AutosaveFilePath("folder", "work/" + fits + ".prismdoc", 7, 3) == "folder/" + fits + "_7-3_autosave.prismdoc"
	);

	CHECK
	(
		editor::AutosaveFilePath("folder", "work/My wall v2.final%2F.prismdoc", 7, 3) ==
		"folder/My wall v2.final%2F_7-3_autosave.prismdoc"
	);

	CHECK
	(
		editor::AutosaveFilePath("folder", "content://x/document/primary%3ADocuments%2Fwall.prismdoc", 7, 3) ==
		"folder/primary%3ADocuments%2Fwall_7-3_autosave.prismdoc"
	);
}

TEST_CASE("TwoLongDocumentNamesThatAreCutAlikeGetDifferentAutosaveFiles")
{
	const TestFolder folder;
	const std::string shared = "work/" + std::string(200, 'a');
	const std::string first = editor::FreeAutosaveFilePath(folder.m_Path, shared + "1.prismdoc", 7, 3);
	REQUIRE_FALSE(first.empty());
	REQUIRE(platform::WriteFileAtomically(first.c_str(), "first") == platform::PlatformStatus::OK);

	const std::string second = editor::FreeAutosaveFilePath(folder.m_Path, shared + "2.prismdoc", 7, 3);
	CHECK_FALSE(second.empty());
	CHECK(second != first);
}

TEST_CASE("OnlyASaveOfItsDocumentGivesUpAnAutosaveFile")
{
	editor::AutosaveState state;
	const editor::AutosaveDocument document
	{
		.m_Serial = 2,
		.m_Revision = 5,
		.m_IsModified = true,
	};

	editor::RecordAutosave(state, document, "folder/copy");
	CHECK(editor::TakeAutosaveToRemove(state, 3, "work/wall").empty());
	CHECK(editor::TakeAutosaveToRemove(state, 2, "work/wall") == "folder/copy");
	CHECK(editor::TakeAutosaveToRemove(state, 2, "work/wall").empty());
	// Saved over the autosave file itself: it stays.
	editor::RecordAutosave(state, document, "folder/copy");
	CHECK(editor::TakeAutosaveToRemove(state, 2, "folder/copy").empty());
}

TEST_CASE("AnAutosaveLeavesTheDocumentAndItsFileAloneAndGoesWithTheNextSave")
{
	const TestFolder folder;
	const std::string path = folder.File("wall.prismdoc");
	const std::unique_ptr<editor::Workspace> workspace = MakeFileWorkspace();
	REQUIRE(editor::SaveDocumentToPath(*workspace, path.c_str()));
	std::string savedText;
	REQUIRE(platform::ReadWholeFile(path.c_str(), savedText) == platform::PlatformStatus::OK);
	editor::EnableAutosave(*workspace, folder.m_Path.c_str(), 7);
	workspace->m_AutosaveIntervalSeconds = TEST_INTERVAL_SECONDS;
	MoveFirstNode(*workspace);
	editor::UpdateAutosave(*workspace, INTERVAL_REACHED_SECONDS);
	const std::string autosavePath = workspace->m_Autosave.m_WrittenPath;
	REQUIRE(!autosavePath.empty());
	CHECK(autosavePath != path);
	CHECK(!editor::IsFileMissing(autosavePath.c_str()));
	CHECK(workspace->m_Document->IsModified());
	CHECK(workspace->m_DocumentPath == path);
	CHECK(workspace->m_RecentFiles.size() == 1);
	std::string textAfter;
	REQUIRE(platform::ReadWholeFile(path.c_str(), textAfter) == platform::PlatformStatus::OK);
	CHECK(textAfter == savedText);
	std::string autosaveText;
	REQUIRE(platform::ReadWholeFile(autosavePath.c_str(), autosaveText) == platform::PlatformStatus::OK);

	CHECK(autosaveText != savedText);

	editor::SaveOpenDocument(*workspace);
	CHECK(!workspace->m_Document->IsModified());
	CHECK(editor::IsFileMissing(autosavePath.c_str()));
}

// The oracle is the standard library, not the function under test; the answer is a status call and reads no file.
TEST_CASE("IsFileMissingAgreesWithTheFileSystem")
{
	const TestFolder folder;
	const std::string present = folder.File("present.txt");
	const std::string absent = folder.File("absent.txt");
	const std::string subfolder = folder.File("sub");
	REQUIRE(std::filesystem::create_directory(subfolder));
	std::FILE* file = std::fopen(present.c_str(), "wb");
	REQUIRE(file != nullptr);
	std::fclose(file);

	CHECK(std::filesystem::exists(present));
	CHECK(!editor::IsFileMissing(present.c_str()));
	CHECK(!std::filesystem::exists(absent));
	CHECK(editor::IsFileMissing(absent.c_str()));
	CHECK(!editor::IsFileMissing(subfolder.c_str()));
	CHECK(editor::IsFileMissing(folder.File("sub/inside.txt").c_str()));
	CHECK(!editor::IsFileMissing(""));
	CHECK(!editor::IsFileMissing(nullptr));
}

TEST_CASE("ALaterRunWritesBesideTheAutosaveFileOfAnEarlierRun")
{
	const TestFolder folder;
	// Two runs with the same session id, as when there is no clock to tell them apart.
	const std::unique_ptr<editor::Workspace> earlier = MakeFileWorkspace();
	editor::EnableAutosave(*earlier, folder.m_Path.c_str(), 0);
	earlier->m_AutosaveIntervalSeconds = TEST_INTERVAL_SECONDS;
	MoveFirstNode(*earlier);
	editor::UpdateAutosave(*earlier, INTERVAL_REACHED_SECONDS);
	const std::string earlierPath = earlier->m_Autosave.m_WrittenPath;
	std::string earlierText;
	REQUIRE(platform::ReadWholeFile(earlierPath.c_str(), earlierText) == platform::PlatformStatus::OK);

	const std::unique_ptr<editor::Workspace> later = MakeFileWorkspace();
	editor::EnableAutosave(*later, folder.m_Path.c_str(), 0);
	later->m_AutosaveIntervalSeconds = TEST_INTERVAL_SECONDS;
	MoveFirstNode(*later);
	MoveFirstNode(*later);
	editor::UpdateAutosave(*later, INTERVAL_REACHED_SECONDS);
	const std::string laterPath = later->m_Autosave.m_WrittenPath;
	REQUIRE(!laterPath.empty());
	CHECK(laterPath != earlierPath);
	std::string textAfter;
	REQUIRE(platform::ReadWholeFile(earlierPath.c_str(), textAfter) == platform::PlatformStatus::OK);

	CHECK(textAfter == earlierText);

	// The next autosave of the later run goes to its own file again.
	MoveFirstNode(*later);
	editor::UpdateAutosave(*later, INTERVAL_REACHED_SECONDS);
	CHECK(later->m_Autosave.m_WrittenPath == laterPath);
}

TEST_CASE("ScriptedRunsAndRunsWithoutAFolderWriteNoAutosave")
{
	const TestFolder folder;
	const std::unique_ptr<editor::Workspace> workspace = MakeFileWorkspace();
	workspace->m_AutosaveIntervalSeconds = TEST_INTERVAL_SECONDS;
	MoveFirstNode(*workspace);
	editor::UpdateAutosave(*workspace, INTERVAL_REACHED_SECONDS); // no folder named
	CHECK(workspace->m_Autosave.m_WrittenPath.empty());
	editor::EnableAutosave(*workspace, folder.m_Path.c_str(), 7);
	workspace->m_Options.m_IsScripted = true;
	editor::UpdateAutosave(*workspace, INTERVAL_REACHED_SECONDS);
	CHECK(workspace->m_Autosave.m_WrittenPath.empty());
	CHECK(std::filesystem::is_empty(folder.m_Path));
}

TEST_CASE("RecoveryIsOfferedForWorkThatOnlyTheAutosaveOfAGoneRunHolds")
{
	editor::RecoveryFacts facts
	{
		.m_HasAutosaveFile = true,
		.m_HasDocumentFile = true,
	};

	CHECK(editor::ShouldOfferRecovery(facts));
	facts.m_IsAutosaveInDocument = true; // the file holds it all
	CHECK(!editor::ShouldOfferRecovery(facts));
	facts.m_HasDocumentFile = false;
	CHECK(editor::ShouldOfferRecovery(facts));
	facts.m_IsWriterRunning = true;
	CHECK(!editor::ShouldOfferRecovery(facts));
	facts.m_IsWriterRunning = false;
	facts.m_IsOfThisRun = true;
	CHECK(!editor::ShouldOfferRecovery(facts));
	facts.m_IsOfThisRun = false;
	facts.m_HasAutosaveFile = false;
	CHECK(!editor::ShouldOfferRecovery(facts));
}

TEST_CASE("ARecordPathNamesItsAutosaveFile")
{
	const std::string recordPath = editor::RecoveryRecordPath("folder/copy.prismdoc");
	CHECK(editor::AutosavePathOfRecord(recordPath) == "folder/copy.prismdoc");
	CHECK(editor::AutosavePathOfRecord("folder/copy.prismdoc").empty());
	CHECK(editor::AutosavePathOfRecord(editor::RECOVERY_RECORD_SUFFIX).empty());
}

TEST_CASE("ARunForgetsOnlyTheRecoveryRecordsItWrote")
{
	editor::AutosaveState state;
	editor::RememberRecoveryRecord(state, "folder/copy");
	editor::RememberRecoveryRecord(state, "folder/copy");
	CHECK(state.m_RecordedAutosaves.size() == 1);
	CHECK(!editor::ForgetRecoveryRecord(state, "folder/other"));
	CHECK(editor::ForgetRecoveryRecord(state, "folder/copy"));
	CHECK(!editor::ForgetRecoveryRecord(state, "folder/copy"));
}

TEST_CASE("NoProcessNumberAndTheOwnOneAreNotAnotherRunningProcess")
{
	CHECK(!editor::IsOtherProcessRunning(0, 0));
	CHECK(!editor::IsOtherProcessRunning(platform::CurrentProcessNumber(), 0));
}

TEST_CASE("AForeignProcessThatHidesItsStartTimeIsNotTheRecordedOne")
{
	CHECK(!editor::IsRecordedProcess(editor::ProcessAccess::NOT_RUNNING, 0, 7));
	CHECK(!editor::IsRecordedProcess(editor::ProcessAccess::DENIED, 0, 7));
	CHECK(!editor::IsRecordedProcess(editor::ProcessAccess::DENIED, 0, 0));
	CHECK(editor::IsRecordedProcess(editor::ProcessAccess::DENIED, 7, 7)); // the same program, run as another user
	CHECK(!editor::IsRecordedProcess(editor::ProcessAccess::DENIED, 8, 7));
	CHECK(editor::IsRecordedProcess(editor::ProcessAccess::ALLOWED, 0, 7)); // a system without start times
	CHECK(editor::IsRecordedProcess(editor::ProcessAccess::ALLOWED, 7, 0)); // a record that does not say
	CHECK(editor::IsRecordedProcess(editor::ProcessAccess::ALLOWED, 7, 7));
	CHECK(!editor::IsRecordedProcess(editor::ProcessAccess::ALLOWED, 8, 7));
}

TEST_CASE("AProcessIsToldFromALaterOneWithItsNumberByItsStartTime")
{
	CHECK(editor::ProcessStartTime(0) == 0);
	const OtherProcess other;
	REQUIRE(other.m_Number != 0);
	const u64 startTime = editor::ProcessStartTime(other.m_Number);
	CHECK(editor::IsOtherProcessRunning(other.m_Number, 0)); // a record that does not say
	CHECK(editor::IsOtherProcessRunning(other.m_Number, startTime));
#if defined(_WIN32) || defined(__linux__)
	REQUIRE(startTime != 0);
	CHECK(editor::ProcessStartTime(other.m_Number) == startTime);
	CHECK(!editor::IsOtherProcessRunning(other.m_Number, startTime + 1));
#else
	MESSAGE("process start times are read only on Windows and Linux: the start-time checks are skipped here");
#endif
}

TEST_CASE("AReusedProcessNumberDoesNotHideAnOffer")
{
	const TestFolder folder;
	const std::unique_ptr<editor::Workspace> crashed = MakeFileWorkspace();
	const std::string autosavePath = AutosaveChanges(*crashed, folder.m_Path, 1);
	editor::RecoveryRecord record = ReadTestRecord(autosavePath);
	CHECK(record.m_ProcessStartTime == editor::ProcessStartTime(platform::CurrentProcessNumber()));

	// The record of a process that is still there: its autosave is its own.
	const OtherProcess other;
	REQUIRE(other.m_Number != 0);
	record.m_ProcessNumber = other.m_Number;
	record.m_ProcessStartTime = editor::ProcessStartTime(other.m_Number);
	WriteTestRecord(autosavePath, record);
	CHECK(MakeLaterRun(folder.m_Path, 2)->m_Autosave.m_RecoveryOffers.empty());

#if defined(_WIN32) || defined(__linux__)
	// The same number, but the process that wrote the record started at another time.
	record.m_ProcessStartTime += 1;
	WriteTestRecord(autosavePath, record);
	CHECK(MakeLaterRun(folder.m_Path, 3)->m_Autosave.m_RecoveryOffers.size() == 1);
#else
	MESSAGE("process start times are read only on Windows and Linux: the reused-number check is skipped here");
#endif
}

TEST_CASE("AnAutosaveLeftBehindIsRecoveredAsAnUnsavedChangeOfItsFile")
{
	const TestFolder folder;
	const std::string path = folder.File("wall.prismdoc");
	const std::unique_ptr<editor::Workspace> crashed = MakeFileWorkspace();
	REQUIRE(editor::SaveDocumentToPath(*crashed, path.c_str()));
	const std::string autosavePath = AutosaveChanges(*crashed, folder.m_Path, 1);
	REQUIRE(!autosavePath.empty());
	SetWriteTimeFrom(path, autosavePath, std::chrono::hours(-1));
	std::string autosaveText;
	REQUIRE(platform::ReadWholeFile(autosavePath.c_str(), autosaveText) == platform::PlatformStatus::OK);

	const std::unique_ptr<editor::Workspace> next = MakeLaterRun(folder.m_Path, 2);
	REQUIRE(next->m_Autosave.m_RecoveryOffers.size() == 1);
	REQUIRE(editor::RecoverAutosave(*next));
	CHECK(next->m_Autosave.m_RecoveryOffers.empty());
	CHECK(next->m_Document->IsModified());
	CHECK(std::filesystem::equivalent(next->m_DocumentPath, path));
	const editor::MaterialDocument* recovered = dynamic_cast<const editor::MaterialDocument*>(next->m_Document.get());

	REQUIRE(recovered != nullptr);
	CHECK(editor::WriteDocumentText(FileTestRegistry(), editor::DescribeDocumentFile(*recovered)) == autosaveText);

	// The file has a name of the recovering run now.
	const std::string takenPath = next->m_Autosave.m_WrittenPath;
	CHECK(takenPath != autosavePath);
	CHECK(editor::IsFileMissing(autosavePath.c_str()));
	CHECK(editor::IsFileMissing(editor::RecoveryRecordPath(autosavePath).c_str()));
	CHECK(!editor::IsFileMissing(takenPath.c_str()));
	CHECK(!editor::IsFileMissing(editor::RecoveryRecordPath(takenPath).c_str()));

	// The save takes the autosave file and its record with it.
	editor::SaveOpenDocument(*next);
	CHECK(!next->m_Document->IsModified());
	CHECK(editor::IsFileMissing(takenPath.c_str()));
	CHECK(editor::IsFileMissing(editor::RecoveryRecordPath(takenPath).c_str()));
}

TEST_CASE("ADocumentWithTheLongestNameThatSavesIsAutosavedToo")
{
	constexpr u32 LONGEST_NAME = 240; // file systems take 255, and a save adds a few characters of its own
	const TestFolder folder;
	const std::unique_ptr<editor::Workspace> crashed = MakeFileWorkspace();
	std::string path;
	bool isSaved = false;

	for (u32 length = LONGEST_NAME; length > 0 && !isSaved; --length)
	{
		path = folder.File((std::string(length, 'w') + ".prismdoc").c_str());
		isSaved = editor::SaveDocumentToPath(*crashed, path.c_str());
	}

	REQUIRE(isSaved);
	const std::string autosavePath = AutosaveChanges(*crashed, folder.m_Path, 1);
	REQUIRE(!autosavePath.empty());
	SetWriteTimeFrom(path, autosavePath, std::chrono::hours(-1));
	const std::unique_ptr<editor::Workspace> next = MakeLaterRun(folder.m_Path, 2);
	REQUIRE(next->m_Autosave.m_RecoveryOffers.size() == 1);
	REQUIRE(editor::RecoverAutosave(*next));
	CHECK(std::filesystem::equivalent(LongPath(next->m_DocumentPath), LongPath(path)));
}

TEST_CASE("ARecoveredAutosaveWithoutItsNewRecordIsStillOffered")
{
	const TestFolder folder;
	const std::unique_ptr<editor::Workspace> crashed = MakeFileWorkspace();
	REQUIRE(!AutosaveChanges(*crashed, folder.m_Path, 1).empty());

	const std::unique_ptr<editor::Workspace> next = MakeLaterRun(folder.m_Path, 2);
	REQUIRE(next->m_Autosave.m_RecoveryOffers.size() == 1);

	// A directory that is not empty stands where the record of the recovering run goes.
	const std::string blocked = editor::RecoveryRecordPath(editor::AutosaveFilePath(folder.m_Path, "", 2, 0));
	REQUIRE(std::filesystem::create_directories(blocked + "/taken"));
	REQUIRE(editor::RecoverAutosave(*next));

	const std::unique_ptr<editor::Workspace> third = MakeLaterRun(folder.m_Path, 3);
	CHECK(third->m_Autosave.m_RecoveryOffers.size() == 1);
}

TEST_CASE("AFileSavedAfterTheOfferIsNotWrittenOverByTheRecoveredDocument")
{
	const TestFolder folder;
	const std::string path = folder.File("wall.prismdoc");
	const std::unique_ptr<editor::Workspace> crashed = MakeFileWorkspace();
	REQUIRE(editor::SaveDocumentToPath(*crashed, path.c_str()));
	const std::string autosavePath = AutosaveChanges(*crashed, folder.m_Path, 1);
	SetWriteTimeFrom(path, autosavePath, std::chrono::hours(-1));
	const std::unique_ptr<editor::Workspace> next = MakeLaterRun(folder.m_Path, 2);
	REQUIRE(next->m_Autosave.m_RecoveryOffers.size() == 1);
	// Saved elsewhere while the question was open: other content and a later time.
	{
		std::ofstream elsewhere(path, std::ios::app | std::ios::binary);
		elsewhere << '\n';
	}

	SetWriteTimeFrom(path, autosavePath, std::chrono::hours(1));
	std::string savedText;
	REQUIRE(platform::ReadWholeFile(path.c_str(), savedText) == platform::PlatformStatus::OK);

	REQUIRE(editor::RecoverAutosave(*next));
	CHECK(next->m_Document->IsModified());
	CHECK(next->m_DocumentPath.empty());
	editor::SaveOpenDocument(*next);
	CHECK(next->m_FileRequest == editor::FileRequest::SAVE_DOCUMENT);
	std::string textAfter;
	REQUIRE(platform::ReadWholeFile(path.c_str(), textAfter) == platform::PlatformStatus::OK);
	CHECK(textAfter == savedText);

	// The record names no file either: a later run offers the content as a document that was never saved.
	const std::unique_ptr<editor::Workspace> third = MakeLaterRun(folder.m_Path, 3);
	REQUIRE(third->m_Autosave.m_RecoveryOffers.size() == 1);
	CHECK(third->m_Autosave.m_RecoveryOffers[0].m_DocumentPath.empty());
}

TEST_CASE("OnlyOneRunRecoversAnAutosaveThatTwoWereOffered")
{
	const TestFolder folder;
	const std::unique_ptr<editor::Workspace> crashed = MakeFileWorkspace();
	REQUIRE(!AutosaveChanges(*crashed, folder.m_Path, 1).empty());
	const std::unique_ptr<editor::Workspace> first = MakeLaterRun(folder.m_Path, 2);
	const std::unique_ptr<editor::Workspace> second = MakeLaterRun(folder.m_Path, 3);
	REQUIRE(first->m_Autosave.m_RecoveryOffers.size() == 1);
	REQUIRE(second->m_Autosave.m_RecoveryOffers.size() == 1);
	REQUIRE(editor::RecoverAutosave(*first));
	const editor::IDocument* const before = second->m_Document.get();
	CHECK(!editor::RecoverAutosave(*second));
	CHECK(second->m_Document.get() == before);
	CHECK(second->m_Autosave.m_RecoveryOffers.empty());
}

TEST_CASE("AnAutosaveThatCannotBeTakenLeavesTheOpenDocument")
{
	const TestFolder folder;
	const std::unique_ptr<editor::Workspace> crashed = MakeFileWorkspace();
	const std::string autosavePath = AutosaveChanges(*crashed, folder.m_Path, 1);
	const std::unique_ptr<editor::Workspace> next = MakeLaterRun(folder.m_Path, 2);
	REQUIRE(next->m_Autosave.m_RecoveryOffers.size() == 1);
	// The file loads, but the name it would move to is in a folder that is not there.
	next->m_Autosave.m_Folder = folder.File("no-such-folder");
	const editor::IDocument* const before = next->m_Document.get();
	CHECK(!editor::RecoverAutosave(*next));
	CHECK(next->m_Document.get() == before);
	CHECK(next->m_Autosave.m_RecoveryOffers.empty());
	CHECK(!editor::IsFileMissing(autosavePath.c_str()));
	CHECK(!editor::IsFileMissing(editor::RecoveryRecordPath(autosavePath).c_str()));
}

TEST_CASE("AManualSaveRemovesTheRecoveryOffer")
{
	const TestFolder folder;
	const std::string path = folder.File("wall.prismdoc");
	const std::unique_ptr<editor::Workspace> workspace = MakeFileWorkspace();
	const std::string autosavePath = AutosaveChanges(*workspace, folder.m_Path, 1);
	REQUIRE(!editor::IsFileMissing(editor::RecoveryRecordPath(autosavePath).c_str()));
	REQUIRE(editor::SaveDocumentToPath(*workspace, path.c_str()));
	CHECK(editor::IsFileMissing(editor::RecoveryRecordPath(autosavePath).c_str()));
	const std::unique_ptr<editor::Workspace> next = MakeLaterRun(folder.m_Path, 2);
	CHECK(next->m_Autosave.m_RecoveryOffers.empty());
}

TEST_CASE("ADiscardedOfferDoesNotComeBackAndKeepsTheAutosaveFile")
{
	const TestFolder folder;
	const std::unique_ptr<editor::Workspace> crashed = MakeFileWorkspace();
	const std::string autosavePath = AutosaveChanges(*crashed, folder.m_Path, 1);
	const std::unique_ptr<editor::Workspace> next = MakeLaterRun(folder.m_Path, 2);
	REQUIRE(next->m_Autosave.m_RecoveryOffers.size() == 1);
	CHECK(next->m_Autosave.m_RecoveryOffers[0].m_DocumentPath.empty());
	editor::DiscardRecoveryOffer(*next);
	CHECK(next->m_Autosave.m_RecoveryOffers.empty());
	CHECK(!next->m_Document->IsModified());
	CHECK(!editor::IsFileMissing(autosavePath.c_str()));
	CHECK(editor::IsFileMissing(editor::RecoveryRecordPath(autosavePath).c_str()));
	const std::unique_ptr<editor::Workspace> third = MakeLaterRun(folder.m_Path, 3);
	CHECK(third->m_Autosave.m_RecoveryOffers.empty());
}

TEST_CASE("ANeverSavedDocumentIsRecoveredWithoutAFile")
{
	const TestFolder folder;
	const std::unique_ptr<editor::Workspace> crashed = MakeFileWorkspace();
	REQUIRE(!AutosaveChanges(*crashed, folder.m_Path, 1).empty());
	const std::unique_ptr<editor::Workspace> next = MakeLaterRun(folder.m_Path, 2);
	REQUIRE(editor::RecoverAutosave(*next));
	CHECK(next->m_Document->IsModified());
	CHECK(next->m_DocumentPath.empty());

	// The recovering run did not close cleanly either: the offer comes again.
	const std::unique_ptr<editor::Workspace> third = MakeLaterRun(folder.m_Path, 3);
	CHECK(third->m_Autosave.m_RecoveryOffers.size() == 1);
}

TEST_CASE("ACleanExitRemovesTheRecoveryRecordsOfItsRunOnly")
{
	const TestFolder folder;
	const std::unique_ptr<editor::Workspace> crashed = MakeFileWorkspace();
	const std::string crashedPath = AutosaveChanges(*crashed, folder.m_Path, 1);
	const std::unique_ptr<editor::Workspace> closed = MakeFileWorkspace();
	const std::string closedPath = AutosaveChanges(*closed, folder.m_Path, 2);
	editor::RemoveRecoveryRecords(*closed);
	CHECK(editor::IsFileMissing(editor::RecoveryRecordPath(closedPath).c_str()));
	CHECK(!editor::IsFileMissing(closedPath.c_str()));
	CHECK(!editor::IsFileMissing(editor::RecoveryRecordPath(crashedPath).c_str()));
	const std::unique_ptr<editor::Workspace> next = MakeLaterRun(folder.m_Path, 3);
	REQUIRE(next->m_Autosave.m_RecoveryOffers.size() == 1);
	CHECK(editor::IsSameFilePath(next->m_Autosave.m_RecoveryOffers[0].m_AutosavePath, crashedPath));
}

// The graphics device went away for good: the editor quits without a question, so it keeps the changes made since the last
// autosave.
TEST_CASE("ARunThatEndsWithoutAskingAutosavesItsLastChanges")
{
	const TestFolder folder;
	const std::unique_ptr<editor::Workspace> ended = MakeFileWorkspace();
	REQUIRE(!AutosaveChanges(*ended, folder.m_Path, 1).empty());
	MoveFirstNode(*ended); // after the last autosave
	const ui::Vec2 lastPosition = ended->m_Document->View().m_Nodes[0].m_Position;
	editor::EndDocumentSession(*ended);

	const std::unique_ptr<editor::Workspace> next = MakeLaterRun(folder.m_Path, 2);
	REQUIRE(next->m_Autosave.m_RecoveryOffers.size() == 1);
	REQUIRE(editor::RecoverAutosave(*next));
	const ui::Vec2 recoveredPosition = next->m_Document->View().m_Nodes[0].m_Position;
	CHECK(recoveredPosition.x == lastPosition.x);
	CHECK(recoveredPosition.y == lastPosition.y);

	// The user closed this one and was asked: nothing is offered again.
	next->m_IsQuitRequested = true;
	editor::EndDocumentSession(*next);
	const std::unique_ptr<editor::Workspace> third = MakeLaterRun(folder.m_Path, 3);
	CHECK(third->m_Autosave.m_RecoveryOffers.empty());
}

TEST_CASE("AnAutosaveThatItsDocumentHoldsAndAScriptedRunGetNoRecoveryOffer")
{
	const TestFolder folder;
	const std::string path = folder.File("wall.prismdoc");
	const std::unique_ptr<editor::Workspace> crashed = MakeFileWorkspace();
	REQUIRE(editor::SaveDocumentToPath(*crashed, path.c_str()));
	const std::string autosavePath = AutosaveChanges(*crashed, folder.m_Path, 1);
	const std::string savedText = ReadTestText(path);

	// another editor made the same change and saved it, with other line ends
	std::string sameDocument = ReadTestText(autosavePath);

	for (std::size_t end = sameDocument.find('\n'); end != std::string::npos; end = sameDocument.find('\n', end + 2))
	{
		sameDocument.insert(end, 1, '\r');
	}

	{
		std::ofstream later(path, std::ios::trunc | std::ios::binary);
		later << sameDocument;
	}

	SetWriteTimeFrom(path, autosavePath, std::chrono::hours(1));
	CHECK(MakeLaterRun(folder.m_Path, 2)->m_Autosave.m_RecoveryOffers.empty());
	SetWriteTimeFrom(path, autosavePath, std::chrono::hours(-1));
	CHECK(MakeLaterRun(folder.m_Path, 3)->m_Autosave.m_RecoveryOffers.empty());

	{
		std::ofstream original(path, std::ios::trunc | std::ios::binary);
		original << savedText;
	}

	const std::unique_ptr<editor::Workspace> scripted = MakeFileWorkspace();
	scripted->m_Options.m_IsScripted = true;
	editor::EnableAutosave(*scripted, folder.m_Path.c_str(), 4);
	editor::FindRecoveryOffers(*scripted);
	CHECK(scripted->m_Autosave.m_RecoveryOffers.empty());
	CHECK(!editor::IsFileMissing(editor::RecoveryRecordPath(autosavePath).c_str()));
}

TEST_CASE("WorkThatASecondEditorSavedOverIsOfferedAndBothVersionsStay")
{
	const TestFolder folder;
	const std::string path = folder.File("wall.prismdoc");
	REQUIRE(editor::SaveDocumentToPath(*MakeFileWorkspace(), path.c_str()));
	const std::unique_ptr<editor::Workspace> crashed = MakeFileWorkspace();
	REQUIRE(editor::OpenDocumentFromPath(*crashed, path.c_str()));
	const std::string autosavePath = AutosaveChanges(*crashed, folder.m_Path, 1);
	REQUIRE(!autosavePath.empty());
	const std::string autosaveText = ReadTestText(autosavePath);

	// a second editor saves its own change to the file, later than the autosave
	const std::unique_ptr<editor::Workspace> second = MakeFileWorkspace();
	REQUIRE(editor::OpenDocumentFromPath(*second, path.c_str()));
	MoveFirstNode(*second);
	MoveFirstNode(*second);
	editor::SaveOpenDocument(*second);
	REQUIRE(!second->m_Document->IsModified());
	const std::string secondText = ReadTestText(path);
	REQUIRE(secondText != autosaveText);
	SetWriteTimeFrom(path, autosavePath, std::chrono::hours(1));

	const std::unique_ptr<editor::Workspace> next = MakeLaterRun(folder.m_Path, 2);
	REQUIRE(next->m_Autosave.m_RecoveryOffers.size() == 1);
	CHECK(next->m_Autosave.m_RecoveryOffers[0].m_IsDocumentSavedSince);
	CHECK(!next->m_Document->IsModified()); // offered, not applied

	REQUIRE(editor::RecoverAutosave(*next));
	const editor::MaterialDocument* recovered = dynamic_cast<const editor::MaterialDocument*>(next->m_Document.get());
	REQUIRE(recovered != nullptr);
	CHECK(editor::WriteDocumentText(FileTestRegistry(), editor::DescribeDocumentFile(*recovered)) == autosaveText);
	CHECK(next->m_Document->IsModified());
	CHECK(next->m_DocumentPath.empty()); // Save asks for a name
	editor::SaveOpenDocument(*next);
	CHECK(next->m_FileRequest == editor::FileRequest::SAVE_DOCUMENT);
	CHECK(ReadTestText(path) == secondText);
}

TEST_CASE("WorkOverADocumentThatCannotBeReadAsOneIsStillOffered")
{
	const TestFolder folder;
	const std::string path = folder.File("wall.prismdoc");
	const std::unique_ptr<editor::Workspace> crashed = MakeFileWorkspace();
	REQUIRE(editor::SaveDocumentToPath(*crashed, path.c_str()));
	const std::string autosavePath = AutosaveChanges(*crashed, folder.m_Path, 1);
	REQUIRE(!autosavePath.empty());
	REQUIRE(platform::WriteFileAtomically(path.c_str(), "half a docu") == platform::PlatformStatus::OK);
	SetWriteTimeFrom(path, autosavePath, std::chrono::hours(1));

	const std::unique_ptr<editor::Workspace> next = MakeLaterRun(folder.m_Path, 2);
	REQUIRE(next->m_Autosave.m_RecoveryOffers.size() == 1);
	CHECK(next->m_Autosave.m_RecoveryOffers[0].m_IsDocumentSavedSince);
}

TEST_CASE("AnOfferOfAnUntouchedDocumentDoesNotSayItWasSavedSince")
{
	const TestFolder folder;
	const std::string path = folder.File("wall.prismdoc");
	const std::unique_ptr<editor::Workspace> crashed = MakeFileWorkspace();
	REQUIRE(editor::SaveDocumentToPath(*crashed, path.c_str()));
	REQUIRE(!AutosaveChanges(*crashed, folder.m_Path, 1).empty());

	const std::unique_ptr<editor::Workspace> next = MakeLaterRun(folder.m_Path, 2);
	REQUIRE(next->m_Autosave.m_RecoveryOffers.size() == 1);
	CHECK(!next->m_Autosave.m_RecoveryOffers[0].m_IsDocumentSavedSince);
}

// A document out of an archive packed further east, or on a share whose clock is ahead, has a time in the future.
TEST_CASE("AnAutosaveIsOfferedWhenItsUnchangedDocumentHasALaterTime")
{
	const TestFolder folder;
	const std::string path = folder.File("wall.prismdoc");
	const std::unique_ptr<editor::Workspace> crashed = MakeFileWorkspace();
	REQUIRE(editor::SaveDocumentToPath(*crashed, path.c_str()));
	const std::string autosavePath = AutosaveChanges(*crashed, folder.m_Path, 1);
	REQUIRE(!autosavePath.empty());
	SetWriteTimeFrom(path, autosavePath, std::chrono::hours(1));
	const std::unique_ptr<editor::Workspace> next = MakeLaterRun(folder.m_Path, 2);
	REQUIRE(next->m_Autosave.m_RecoveryOffers.size() == 1);
	REQUIRE(editor::RecoverAutosave(*next));
	// Save writes to the file: nothing in it would be lost
	REQUIRE(!next->m_DocumentPath.empty());
	CHECK(std::filesystem::equivalent(LongPath(next->m_DocumentPath), LongPath(path)));
}

TEST_CASE("AfterTheAutoTourClosingWithChangesAsks")
{
	const TestFolder folder;
	const std::unique_ptr<editor::Workspace> workspace = MakeFileWorkspace();
	workspace->m_Options.m_IsTourAutoPlayed = true;
	workspace->m_Tour.m_Status = editor::TourStatus::RUNNING;

	// while the tour plays: no autosave file and no question
	CHECK(AutosaveChanges(*workspace, folder.m_Path, 1).empty());
	CHECK(editor::RequestDiscard(*workspace, editor::DiscardAction::QUIT, ""));

	workspace->m_Tour.m_Status = editor::TourStatus::FINISHED;
	CHECK(!editor::IsUnattendedRun(*workspace));
	CHECK(!AutosaveChanges(*workspace, folder.m_Path, 1).empty());
	CHECK(!editor::RequestDiscard(*workspace, editor::DiscardAction::QUIT, ""));
}

TEST_CASE("AUserWhoTakesOverAPlayingTourIsAsked")
{
	const std::unique_ptr<editor::Workspace> workspace = MakeFileWorkspace();
	workspace->m_Options.m_IsTourAutoPlayed = true;
	workspace->m_Tour.m_Status = editor::TourStatus::RUNNING;
	MoveFirstNode(*workspace);
	REQUIRE(editor::IsUnattendedRun(*workspace));

	// what the host does on the first press
	workspace->m_Options.m_IsTourAutoPlayed = false;
	CHECK(!editor::RequestDiscard(*workspace, editor::DiscardAction::NEW_SCENE, editor::NEW_DOCUMENT_SCENE));
}

TEST_CASE("DiscardedChangesAreNotOfferedAgain")
{
	const TestFolder folder;
	const std::unique_ptr<editor::Workspace> workspace = MakeFileWorkspace();
	const std::string autosavePath = AutosaveChanges(*workspace, folder.m_Path, 1);
	REQUIRE(!editor::IsFileMissing(editor::RecoveryRecordPath(autosavePath).c_str()));
	CHECK(!editor::RequestDiscard(*workspace, editor::DiscardAction::NEW_SCENE, editor::NEW_DOCUMENT_SCENE));
	editor::AnswerDiscardQuestion(*workspace, editor::DiscardAnswer::DISCARD);
	REQUIRE(editor::LoadScene(*workspace, editor::NEW_DOCUMENT_SCENE)); // what the next frame does with that answer
	CHECK(editor::IsFileMissing(editor::RecoveryRecordPath(autosavePath).c_str()));
	CHECK(!editor::IsFileMissing(autosavePath.c_str()));
	const std::unique_ptr<editor::Workspace> next = MakeLaterRun(folder.m_Path, 2);
	CHECK(next->m_Autosave.m_RecoveryOffers.empty());
}

TEST_CASE("ADocumentUndoneToItsSavedStateIsNotOfferedUntilItChangesAgain")
{
	const TestFolder folder;
	const std::unique_ptr<editor::Workspace> workspace = MakeFileWorkspace();
	const std::string autosavePath = AutosaveChanges(*workspace, folder.m_Path, 1);
	REQUIRE(!editor::IsFileMissing(editor::RecoveryRecordPath(autosavePath).c_str()));
	REQUIRE(workspace->m_Document->Undo());
	REQUIRE(!workspace->m_Document->IsModified());
	editor::UpdateAutosave(*workspace, 0.0f);
	CHECK(editor::IsFileMissing(editor::RecoveryRecordPath(autosavePath).c_str()));
	CHECK(editor::IsFileMissing(autosavePath.c_str()));
	const std::unique_ptr<editor::Workspace> next = MakeLaterRun(folder.m_Path, 2);
	CHECK(next->m_Autosave.m_RecoveryOffers.empty());

	REQUIRE(workspace->m_Document->Redo());
	editor::UpdateAutosave(*workspace, static_cast<f32>(TEST_INTERVAL_SECONDS));
	CHECK(workspace->m_Autosave.m_WrittenPath == autosavePath);
	CHECK(!editor::IsFileMissing(autosavePath.c_str()));
	CHECK(!editor::IsFileMissing(editor::RecoveryRecordPath(autosavePath).c_str()));
}

TEST_CASE("ARecoveryRecordThatCannotBeWrittenIsTriedAgain")
{
	const TestFolder folder;
	const std::unique_ptr<editor::Workspace> workspace = MakeFileWorkspace();
	const std::string autosavePath = editor::AutosaveFilePath(folder.m_Path, "", 1, workspace->m_DocumentSerial);

	const std::string recordPath = editor::RecoveryRecordPath(autosavePath);
	// A folder with something in it has the record's name.
	REQUIRE(std::filesystem::create_directories(recordPath + "/taken"));
	REQUIRE(AutosaveChanges(*workspace, folder.m_Path, 1) == autosavePath);
	CHECK(!workspace->m_Autosave.m_HasWritten);
	std::filesystem::remove_all(recordPath);

	editor::UpdateAutosave(*workspace, static_cast<f32>(TEST_INTERVAL_SECONDS));
	CHECK(workspace->m_Autosave.m_HasWritten);
	CHECK(workspace->m_Autosave.m_WrittenPath == autosavePath);
	CHECK(std::filesystem::is_regular_file(recordPath));
}

TEST_CASE("TheAutosaveIntervalGoesThroughTheSettingsFile")
{
	const std::unique_ptr<editor::Workspace> written = std::make_unique<editor::Workspace>();
	written->m_AutosaveIntervalSeconds = editor::AUTOSAVE_OFF;
	const std::string text = editor::WriteSettingsText(FileTestRegistry(), editor::ReadUserSettings(*written));
	editor::UserSettings loaded;
	std::string error;
	REQUIRE(editor::ReadSettingsText(FileTestRegistry(), text, loaded, &error));
	const std::unique_ptr<editor::Workspace> read = std::make_unique<editor::Workspace>();
	editor::ApplyUserSettings(loaded, *read);
	CHECK(read->m_AutosaveIntervalSeconds == editor::AUTOSAVE_OFF);

	// A settings file without the field gives the default.
	editor::UserSettings older;
	REQUIRE(editor::ReadSettingsText(FileTestRegistry(), R"({"m_Version": 1, "m_Settings": {}})", older, &error));

	CHECK(older.m_AutosaveIntervalSeconds == editor::DEFAULT_AUTOSAVE_INTERVAL_SECONDS);
}

TEST_CASE("ThePerfHUDFlagIsNotSavedToTheSettings")
{
	const std::unique_ptr<editor::Workspace> workspace = StartWithPerfHUDFlag();
	editor::ApplyUserSettings(editor::UserSettings{}, *workspace);
	CHECK(workspace->m_PerformancePanel.m_IsHUDVisible);
	CHECK(!editor::ReadUserSettings(*workspace).m_ShowPerformanceHUD);
}

TEST_CASE("ThePerfHUDFlagIsNotSavedOnARunWithoutASettingsFile")
{
	// no settings file yet: nothing is applied after the workspace starts
	const std::unique_ptr<editor::Workspace> workspace = StartWithPerfHUDFlag();
	CHECK(workspace->m_PerformancePanel.m_IsHUDVisible);
	CHECK(!editor::ReadUserSettings(*workspace).m_ShowPerformanceHUD);
}

TEST_CASE("TheTooltipSwitchGoesThroughTheSettingsFile")
{
	const std::unique_ptr<editor::Workspace> written = std::make_unique<editor::Workspace>();
	written->m_ShowTooltips = false;
	const std::string text = editor::WriteSettingsText(FileTestRegistry(), editor::ReadUserSettings(*written));
	editor::UserSettings loaded;
	std::string error;
	REQUIRE(editor::ReadSettingsText(FileTestRegistry(), text, loaded, &error));
	const std::unique_ptr<editor::Workspace> read = std::make_unique<editor::Workspace>();
	editor::ApplyUserSettings(loaded, *read);
	CHECK_FALSE(read->m_ShowTooltips);

	// A settings file without the field leaves tooltips on.
	editor::UserSettings older;
	REQUIRE(editor::ReadSettingsText(FileTestRegistry(), R"({"m_Version": 1, "m_Settings": {}})", older, &error));

	CHECK(older.m_ShowTooltips);
}

TEST_CASE("ControlWithNOrOOrSNamesAFileCommand")
{
	CHECK
	(
		editor::ChooseFileShortcut({ .m_IsControlDown = true, .m_WasNewPressed = true }) == editor::FileShortcut::NEW_DOCUMENT
	);

	CHECK
	(
		editor::ChooseFileShortcut({ .m_IsControlDown = true, .m_WasOpenPressed = true }) == editor::FileShortcut::OPEN_DOCUMENT
	);

	CHECK
	(
		editor::ChooseFileShortcut({ .m_IsControlDown = true, .m_WasSavePressed = true }) == editor::FileShortcut::SAVE_DOCUMENT
	);

	CHECK(editor::ChooseFileShortcut({ .m_IsControlDown = true }) == editor::FileShortcut::NONE);
	CHECK(editor::ChooseFileShortcut({ .m_WasSavePressed = true }) == editor::FileShortcut::NONE);
	const editor::FileShortcutKeys withShift
	{
		.m_IsControlDown = true,
		.m_IsShiftDown = true,
		.m_WasSavePressed = true,
	};

	CHECK(editor::ChooseFileShortcut(withShift) == editor::FileShortcut::NONE);
	const editor::FileShortcutKeys withAlt
	{
		.m_IsControlDown = true,
		.m_IsAltDown = true,
		.m_WasOpenPressed = true,
	};

	CHECK(editor::ChooseFileShortcut(withAlt) == editor::FileShortcut::NONE);
}

TEST_CASE("NoFileShortcutActsInATextFieldOrOverAQuestion")
{
	editor::FileShortcutKeys keys
	{
		.m_IsControlDown = true,
		.m_WasSavePressed = true,
		.m_IsTextInputActive = true,
	};

	CHECK(editor::ChooseFileShortcut(keys) == editor::FileShortcut::NONE);
	keys.m_IsTextInputActive = false;
	keys.m_IsQuestionOpen = true;
	CHECK(editor::ChooseFileShortcut(keys) == editor::FileShortcut::NONE);
	keys.m_IsQuestionOpen = false;
	CHECK(editor::ChooseFileShortcut(keys) == editor::FileShortcut::SAVE_DOCUMENT);
}

TEST_CASE("TheNewDocumentCompilesCanBeSavedAndIsUnmodified")
{
	const std::unique_ptr<editor::Workspace> workspace = MakeFileWorkspace();
	REQUIRE(workspace->m_Document != nullptr);
	CHECK(editor::CanSaveDocument(*workspace));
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
	const std::unique_ptr<editor::Workspace> workspace = MakeFileWorkspace();
	MoveFirstNode(*workspace);
	editor::SaveOpenDocument(*workspace);
	CHECK(workspace->m_FileRequest == editor::FileRequest::SAVE_DOCUMENT);
	CHECK(workspace->m_Document->IsModified());

	workspace->m_FileRequest = editor::FileRequest::NONE;
	REQUIRE(editor::SaveDocumentToPath(*workspace, path.c_str())); // what the answer of the dialog does
	CHECK(workspace->m_DocumentPath == path);
	MoveFirstNode(*workspace);
	REQUIRE(workspace->m_Document->IsModified());
	editor::SaveOpenDocument(*workspace);
	CHECK(workspace->m_FileRequest == editor::FileRequest::NONE);
	CHECK(!workspace->m_Document->IsModified());
}

TEST_CASE("SaveAsksForANameWhenTheFileCannotBeWritten")
{
	const TestFolder folder;
	const std::unique_ptr<editor::Workspace> workspace = MakeFileWorkspace();
	workspace->m_DocumentPath = folder.File("no-such-folder/wall.prismdoc");
	MoveFirstNode(*workspace);
	editor::SaveOpenDocument(*workspace);
	CHECK(workspace->m_FileRequest == editor::FileRequest::SAVE_DOCUMENT);
	CHECK(workspace->m_Document->IsModified());
}

TEST_CASE("SaveKeepsAChangeAnotherProgramMadeToTheOpenedFile")
{
	const TestFolder folder;
	const std::string path = folder.File("wall.prismdoc");
	REQUIRE(editor::SaveDocumentToPath(*MakeFileWorkspace(), path.c_str()));
	const std::unique_ptr<editor::Workspace> workspace = MakeFileWorkspace();
	REQUIRE(editor::OpenDocumentFromPath(*workspace, path.c_str()));

	// another editor saves its own change to the same file
	const std::unique_ptr<editor::Workspace> other = MakeFileWorkspace();
	REQUIRE(editor::OpenDocumentFromPath(*other, path.c_str()));
	MoveFirstNode(*other);
	editor::SaveOpenDocument(*other);
	REQUIRE(!other->m_Document->IsModified());
	const std::string changed = ReadTestText(path);

	MoveFirstNode(*workspace);
	MoveFirstNode(*workspace);
	editor::SaveOpenDocument(*workspace);
	CHECK(ReadTestText(path) == changed);
	CHECK(workspace->m_Document->IsModified());

	// Cancel writes nothing, and the next Save asks again
	REQUIRE(workspace->m_IsOverwriteQuestionOpen);
	editor::AnswerOverwriteQuestion(*workspace, editor::OverwriteAnswer::CANCEL);
	CHECK(!workspace->m_IsOverwriteQuestionOpen);
	CHECK(workspace->m_FileRequest == editor::FileRequest::NONE);
	CHECK(ReadTestText(path) == changed);

	editor::SaveOpenDocument(*workspace);
	REQUIRE(workspace->m_IsOverwriteQuestionOpen);
	editor::AnswerOverwriteQuestion(*workspace, editor::OverwriteAnswer::SAVE_AS);
	CHECK(workspace->m_FileRequest == editor::FileRequest::SAVE_DOCUMENT);
	CHECK(ReadTestText(path) == changed);
	workspace->m_FileRequest = editor::FileRequest::NONE;

	// Overwrite writes the document and keeps the other change as the backup; the file is then this editor's again
	editor::SaveOpenDocument(*workspace);
	editor::AnswerOverwriteQuestion(*workspace, editor::OverwriteAnswer::OVERWRITE);
	CHECK(ReadTestText(path) != changed);
	CHECK(ReadTestText(path + editor::BACKUP_FILE_SUFFIX) == changed);
	CHECK(!workspace->m_Document->IsModified());
	MoveFirstNode(*workspace);
	editor::SaveOpenDocument(*workspace);
	CHECK(!workspace->m_IsOverwriteQuestionOpen);
	CHECK(!workspace->m_Document->IsModified());
}

TEST_CASE("AScriptedSaveOverAChangedFileWritesNothingAndFailsTheRun")
{
	const TestFolder folder;
	const std::string path = folder.File("wall.prismdoc");
	const std::unique_ptr<editor::Workspace> workspace = MakeFileWorkspace();
	workspace->m_Options.m_IsScripted = true;
	REQUIRE(editor::SaveDocumentToPath(*workspace, path.c_str()));
	MoveFirstNode(*workspace);
	editor::SaveOpenDocument(*workspace);
	CHECK(workspace->m_StartupFailure.empty());
	CHECK(!workspace->m_Document->IsModified());

	const std::string changed = "another program's change";
	REQUIRE(platform::WriteFileAtomically(path.c_str(), changed) == platform::PlatformStatus::OK);
	MoveFirstNode(*workspace);
	editor::SaveOpenDocument(*workspace);
	CHECK(ReadTestText(path) == changed);
	CHECK(!workspace->m_IsOverwriteQuestionOpen);
	CHECK(workspace->m_FileRequest == editor::FileRequest::NONE);
	CHECK(workspace->m_StartupFailure.find(path) != std::string::npos);
}

TEST_CASE("OnlyTheContentOfTheFileMakesSaveAsk")
{
	const TestFolder folder;
	const std::string path = folder.File("wall.prismdoc");
	const std::unique_ptr<editor::Workspace> workspace = MakeFileWorkspace();
	REQUIRE(editor::SaveDocumentToPath(*workspace, path.c_str()));

	// touched only: nothing is lost
	SetWriteTimeFrom(path, path, std::chrono::hours(1));
	MoveFirstNode(*workspace);
	editor::SaveOpenDocument(*workspace);
	CHECK(!workspace->m_IsOverwriteQuestionOpen);
	CHECK(!workspace->m_Document->IsModified());

	// one letter changed, with the size and the time of the last write kept
	const std::filesystem::file_time_type written = std::filesystem::last_write_time(path);
	std::string changed = ReadTestText(path);
	const std::size_t letter = changed.find("material");
	REQUIRE(letter != std::string::npos);
	changed[letter] = 'M';
	REQUIRE(platform::WriteFileAtomically(path.c_str(), changed) == platform::PlatformStatus::OK);
	std::filesystem::last_write_time(path, written);
	MoveFirstNode(*workspace);
	editor::SaveOpenDocument(*workspace);
	CHECK(workspace->m_IsOverwriteQuestionOpen);
	editor::AnswerOverwriteQuestion(*workspace, editor::OverwriteAnswer::CANCEL);

	// a file that is gone has nothing to lose: Save writes it again
	std::filesystem::remove(path);
	editor::SaveOpenDocument(*workspace);
	CHECK(!workspace->m_IsOverwriteQuestionOpen);
	CHECK(!workspace->m_Document->IsModified());
	CHECK(std::filesystem::exists(path));
}

TEST_CASE("AQuitThatSavesOverAChangedFileWaitsForTheAnswer")
{
	const TestFolder folder;
	const std::string path = folder.File("wall.prismdoc");
	const std::unique_ptr<editor::Workspace> workspace = MakeFileWorkspace();
	REQUIRE(editor::SaveDocumentToPath(*workspace, path.c_str()));
	const std::string changed = "another program's change";
	REQUIRE(platform::WriteFileAtomically(path.c_str(), changed) == platform::PlatformStatus::OK);
	MoveFirstNode(*workspace);
	CHECK(!editor::RequestDiscard(*workspace, editor::DiscardAction::QUIT, ""));
	editor::AnswerDiscardQuestion(*workspace, editor::DiscardAnswer::SAVE);
	REQUIRE(workspace->m_IsOverwriteQuestionOpen);
	editor::FinishDiscardAfterSave(*workspace);
	CHECK(!workspace->m_IsQuitRequested);

	// Cancel: the question about the unsaved changes is there again and waits for no save
	editor::AnswerOverwriteQuestion(*workspace, editor::OverwriteAnswer::CANCEL);
	CHECK(workspace->m_PendingDiscard == editor::DiscardAction::QUIT);
	CHECK(!workspace->m_IsDiscardWaitingForSave);

	editor::AnswerDiscardQuestion(*workspace, editor::DiscardAnswer::CANCEL);
	editor::SaveOpenDocument(*workspace);
	REQUIRE(workspace->m_IsOverwriteQuestionOpen);

	// the window is closed while Save asks: the quit waits for the same answer
	CHECK(!editor::RequestDiscard(*workspace, editor::DiscardAction::QUIT, ""));
	editor::AnswerOverwriteQuestion(*workspace, editor::OverwriteAnswer::OVERWRITE);
	editor::FinishDiscardAfterSave(*workspace);
	CHECK(workspace->m_IsQuitRequested);
	CHECK(ReadTestText(path + editor::BACKUP_FILE_SUFFIX) == changed);
}

TEST_CASE("AQuitAskedWhileTheSaveDialogIsOpenRunsAfterItsSave")
{
	const TestFolder folder;
	const std::string path = folder.File("wall.prismdoc");
	const std::unique_ptr<editor::Workspace> workspace = MakeFileWorkspace();
	MoveFirstNode(*workspace);
	editor::SaveOpenDocument(*workspace);
	REQUIRE(editor::TakeFileRequest(*workspace, false) == editor::FileRequest::SAVE_DOCUMENT);

	// the window is closed while the dialog is up, and then the dialog is answered with a file
	CHECK(!editor::RequestDiscard(*workspace, editor::DiscardAction::QUIT, ""));
	editor::FinishDiscardAfterSave(*workspace);
	CHECK(!workspace->m_IsQuitRequested);
	REQUIRE(editor::SaveDocumentToPath(*workspace, path.c_str()));
	editor::FinishDiscardAfterSave(*workspace);
	CHECK(workspace->m_IsQuitRequested);
	CHECK(workspace->m_PendingDiscard == editor::DiscardAction::NONE);
}

TEST_CASE("AFileCommandGivenTwiceOpensOneDialog")
{
	const std::unique_ptr<editor::Workspace> workspace = MakeFileWorkspace();
	MoveFirstNode(*workspace);
	editor::SaveOpenDocument(*workspace);
	REQUIRE(editor::TakeFileRequest(*workspace, false) == editor::FileRequest::SAVE_DOCUMENT);

	// the dialog for it is open
	editor::SaveOpenDocument(*workspace);
	CHECK(editor::TakeFileRequest(*workspace, true) == editor::FileRequest::NONE);
	CHECK(workspace->m_FileRequest == editor::FileRequest::NONE);

	// another command waits for its turn
	workspace->m_FileRequest = editor::FileRequest::EXPORT_MATERIALX;
	CHECK(editor::TakeFileRequest(*workspace, true) == editor::FileRequest::NONE);
	CHECK(editor::TakeFileRequest(*workspace, false) == editor::FileRequest::EXPORT_MATERIALX);

	// so does the save of another document
	editor::SaveOpenDocument(*workspace);
	REQUIRE(editor::TakeFileRequest(*workspace, false) == editor::FileRequest::SAVE_DOCUMENT);
	++workspace->m_DocumentSerial;
	editor::SaveOpenDocument(*workspace);
	CHECK(editor::TakeFileRequest(*workspace, true) == editor::FileRequest::NONE);
	CHECK(editor::TakeFileRequest(*workspace, false) == editor::FileRequest::SAVE_DOCUMENT);
}

TEST_CASE("AnotherDocumentTakesTheQuestionAboutTheChangedFileAway")
{
	const TestFolder folder;
	const std::string path = folder.File("wall.prismdoc");
	const std::unique_ptr<editor::Workspace> workspace = MakeFileWorkspace();
	REQUIRE(editor::SaveDocumentToPath(*workspace, path.c_str()));
	const std::string changed = "another program's change";
	REQUIRE(platform::WriteFileAtomically(path.c_str(), changed) == platform::PlatformStatus::OK);
	editor::SaveOpenDocument(*workspace);
	REQUIRE(workspace->m_IsOverwriteQuestionOpen);
	REQUIRE(editor::LoadScene(*workspace, editor::NEW_DOCUMENT_SCENE));
	CHECK(!workspace->m_IsOverwriteQuestionOpen);
	editor::AnswerOverwriteQuestion(*workspace, editor::OverwriteAnswer::OVERWRITE); // answers nothing
	CHECK(ReadTestText(path) == changed);
}

TEST_CASE("ARecoveredDocumentAsksBeforeItReplacesALaterChangeOfItsFile")
{
	const TestFolder folder;
	const std::string path = folder.File("wall.prismdoc");
	const std::unique_ptr<editor::Workspace> crashed = MakeFileWorkspace();
	REQUIRE(editor::SaveDocumentToPath(*crashed, path.c_str()));
	const std::string autosavePath = AutosaveChanges(*crashed, folder.m_Path + "/", 1);
	REQUIRE(!autosavePath.empty());
	SetWriteTimeFrom(path, autosavePath, std::chrono::hours(-1)); // the autosave is the newer one
	const std::string savedText = ReadTestText(path);

	for (const bool isChanged : { false, true })
	{
		CAPTURE(isChanged);
		editor::RecoveryRecord record = ReadTestRecord(autosavePath);
		record.m_ProcessNumber = 0; // the run that wrote it is gone
		WriteTestRecord(autosavePath, record);
		const std::string autosaved = ReadTestText(autosavePath);
		const std::unique_ptr<editor::Workspace> next = MakeLaterRun(folder.m_Path + "/", 2);
		REQUIRE(next->m_Autosave.m_RecoveryOffers.size() == 1);
		REQUIRE(editor::RecoverAutosave(*next));
		REQUIRE(std::filesystem::equivalent(next->m_DocumentPath, path));

		if (isChanged)
		{
			const std::string changed = "another program's change";
			REQUIRE(platform::WriteFileAtomically(path.c_str(), changed) == platform::PlatformStatus::OK);
			editor::SaveOpenDocument(*next);
			CHECK(next->m_IsOverwriteQuestionOpen);
			CHECK(ReadTestText(path) == changed);

			break;
		}

		// the autosave again, for the second round, and the file without the work it holds
		REQUIRE(platform::WriteFileAtomically(autosavePath.c_str(), autosaved) == platform::PlatformStatus::OK);
		WriteTestRecord(autosavePath, record);
		editor::RemoveRecoveryRecords(*next);
		editor::SaveOpenDocument(*next);
		CHECK(!next->m_IsOverwriteQuestionOpen);
		CHECK(!next->m_Document->IsModified());
		REQUIRE(platform::WriteFileAtomically(path.c_str(), savedText) == platform::PlatformStatus::OK);
		SetWriteTimeFrom(path, autosavePath, std::chrono::hours(-1));
	}
}

TEST_CASE("TheFileStateInARecoveryRecordKeepsAllItsBits")
{
	constexpr u64 NUMBERS[] = { (1ull << 53) + 1, UINT64_MAX - 1, UINT64_MAX };
	const TestFolder folder;
	const std::string autosavePath = folder.File("wall.autosave.prismdoc");

	// a double holds whole numbers up to 2^53 only
	for (const u64 number : NUMBERS)
	{
		CAPTURE(number);
		editor::RecoveryRecord written;
		written.m_DocumentHash = number;
		written.m_DocumentSize = number;
		written.m_IsDocumentKnown = true;
		WriteTestRecord(autosavePath, written);
		const editor::RecoveryRecord record = ReadTestRecord(autosavePath);
		CHECK(record.m_DocumentHash == number);
		CHECK(record.m_DocumentSize == number);
		CHECK(record.m_IsDocumentKnown);
	}
}

TEST_CASE("ADocumentRecoveredFromARecordWithoutTheFileStateAsksBeforeSave")
{
	const TestFolder folder;
	const std::string path = folder.File("wall.prismdoc");
	const std::unique_ptr<editor::Workspace> crashed = MakeFileWorkspace();
	REQUIRE(editor::SaveDocumentToPath(*crashed, path.c_str()));
	const std::string saved = ReadTestText(path);
	const std::string autosavePath = AutosaveChanges(*crashed, folder.m_Path, 1);
	SetWriteTimeFrom(path, autosavePath, std::chrono::hours(-1));

	// a record without the state of the document file, as an older build wrote it: those fields are the last ones, so the text
	// is cut before them
	const std::string recordPath = editor::RecoveryRecordPath(autosavePath);
	std::string text = ReadTestText(recordPath);
	const size_t firstNewField = text.find("DocumentHash");
	REQUIRE(firstNewField != std::string::npos);
	const size_t lastOldComma = text.rfind(',', firstNewField);
	REQUIRE(lastOldComma != std::string::npos);
	text.resize(lastOldComma);
	text += "\n}\n";
	REQUIRE(platform::WriteFileAtomically(recordPath.c_str(), text) == platform::PlatformStatus::OK);

	const std::unique_ptr<editor::Workspace> next = MakeLaterRun(folder.m_Path, 2);
	REQUIRE(next->m_Autosave.m_RecoveryOffers.size() == 1);
	CHECK(!next->m_Autosave.m_RecoveryOffers[0].m_DocumentStamp.m_IsKnown);
	REQUIRE(editor::RecoverAutosave(*next));
	editor::SaveOpenDocument(*next);
	CHECK(next->m_IsOverwriteQuestionOpen);
	CHECK(ReadTestText(path) == saved);
}

// The change is older than the last autosave, so the times of the two files do not show it.
TEST_CASE("ARecoveredDocumentAsksBeforeItReplacesAChangeMadeBeforeTheCrash")
{
	const TestFolder folder;
	const std::string path = folder.File("wall.prismdoc");
	const std::unique_ptr<editor::Workspace> crashed = MakeFileWorkspace();
	REQUIRE(editor::SaveDocumentToPath(*crashed, path.c_str()));
	const std::string changed = "another program's change";
	REQUIRE(platform::WriteFileAtomically(path.c_str(), changed) == platform::PlatformStatus::OK);
	const std::string autosavePath = AutosaveChanges(*crashed, folder.m_Path, 1);
	SetWriteTimeFrom(path, autosavePath, std::chrono::hours(-1));

	// the first run after the crash ends the same way, so that the second one reads the record the first one wrote
	for (const u64 sessionId : { 2, 3 })
	{
		CAPTURE(sessionId);
		const std::unique_ptr<editor::Workspace> next = MakeLaterRun(folder.m_Path, sessionId);
		REQUIRE(next->m_Autosave.m_RecoveryOffers.size() == 1);
		REQUIRE(editor::RecoverAutosave(*next));
		REQUIRE(std::filesystem::equivalent(next->m_DocumentPath, path));
		editor::SaveOpenDocument(*next);
		CHECK(next->m_IsOverwriteQuestionOpen);
		REQUIRE(ReadTestText(path) == changed);
	}
}

TEST_CASE("AnotherDocumentForgetsTheFileOfSaveAndAnOpenedOneBringsItsOwn")
{
	const TestFolder folder;
	const std::string path = folder.File("wall.prismdoc");
	const std::unique_ptr<editor::Workspace> workspace = MakeFileWorkspace();
	REQUIRE(editor::SaveDocumentToPath(*workspace, path.c_str()));
	REQUIRE(editor::LoadScene(*workspace, editor::NEW_DOCUMENT_SCENE));
	CHECK(workspace->m_DocumentPath.empty());
	REQUIRE(editor::OpenDocumentFromPath(*workspace, path.c_str()));
	CHECK(workspace->m_DocumentPath == path);
	// Opened again through the workspace's own copy of the path, which the new document clears.
	REQUIRE(editor::OpenDocumentFromPath(*workspace, workspace->m_DocumentPath.c_str()));
	CHECK(workspace->m_DocumentPath == path);
}

TEST_CASE("ASaveDialogNameWithoutAnExtensionGetsIt")
{
	const TestFolder folder;
	const std::string typed = folder.File("wall");
	CHECK(editor::AddMissingExtension(typed, ".prismdoc") == typed + ".prismdoc");
	// a dot in a folder's name is not an extension
	const std::string inDottedFolder = folder.File("v1.2/wall");
	CHECK(editor::AddMissingExtension(inDottedFolder, ".mtlx") == inDottedFolder + ".mtlx");
	const std::string named = folder.File("wall.prismdoc");
	CHECK(editor::AddMissingExtension(named, ".prismdoc") == named);
	const std::string other = folder.File("wall.backup");
	CHECK(editor::AddMissingExtension(other, ".prismdoc") == other);
	// a version number is a part of the name: without the extension Open would not list the file
	const std::string numbered = folder.File("rust 1.2");
	CHECK(editor::AddMissingExtension(numbered, ".prismdoc") == numbered + ".prismdoc");
	const std::string numberInside = folder.File("rust 1.2 dark");
	CHECK(editor::AddMissingExtension(numberInside, ".prismdoc") == numberInside + ".prismdoc");
	const std::string letterBehind = folder.File("rust v1.2b");
	CHECK(editor::AddMissingExtension(letterBehind, ".prismdoc") == letterBehind + ".prismdoc");
	const std::string uri = "content://provider/document/42";
	CHECK(editor::AddMissingExtension(uri, ".prismdoc") == uri);
	CHECK(editor::AddMissingExtension("", ".prismdoc").empty());

	// the dialog did not ask about the longer name, so a file that has it is left alone
	const std::unique_ptr<editor::Workspace> workspace = MakeFileWorkspace();
	REQUIRE(editor::SaveDocumentToPath(*workspace, named.c_str()));
	CHECK(editor::AddMissingExtension(typed, ".prismdoc") == typed);
}

TEST_CASE("SaveInTheUnsavedQuestionWritesTheFileOfTheDocumentWithoutADialog")
{
	const TestFolder folder;
	const std::string path = folder.File("wall.prismdoc");
	const std::unique_ptr<editor::Workspace> workspace = MakeFileWorkspace();
	REQUIRE(editor::SaveDocumentToPath(*workspace, path.c_str()));
	MoveFirstNode(*workspace);
	CHECK(!editor::RequestDiscard(*workspace, editor::DiscardAction::NEW_SCENE, editor::NEW_DOCUMENT_SCENE));
	editor::AnswerDiscardQuestion(*workspace, editor::DiscardAnswer::SAVE);
	CHECK(workspace->m_FileRequest == editor::FileRequest::NONE);
	CHECK(!workspace->m_Document->IsModified());
	editor::FinishDiscardAfterSave(*workspace);
	CHECK(workspace->m_PendingScene == editor::NEW_DOCUMENT_SCENE);
}

TEST_CASE("UnsavedOutlinerEditsOfALostRunAreOffered")
{
	const TestFolder folder;
	const std::unique_ptr<editor::Workspace> crashed = MakeSceneWorkspace("");
	AutosaveSceneEdit(*crashed, folder.m_Path, 1);
	REQUIRE(crashed->m_OutlinerPanel.m_HasUnsavedEdits);
	CHECK(MakeLaterRun(folder.m_Path, 2)->m_Autosave.m_RecoveryOffers.size() == 1);
}

TEST_CASE("ARecoveredOutlinerSceneIsAnUnsavedEditOfThisRun")
{
	const TestFolder folder;
	const std::unique_ptr<editor::Workspace> crashed = MakeSceneWorkspace("");
	AutosaveSceneEdit(*crashed, folder.m_Path, 1);
	const std::string lostPath = crashed->m_SceneAutosave.m_WrittenPath;
	REQUIRE(!editor::IsFileMissing(lostPath.c_str()));

	const std::unique_ptr<editor::Workspace> next = MakeLaterSceneRun(folder.m_Path, 2, "");
	REQUIRE(next->m_Autosave.m_RecoveryOffers.size() == 1);
	CHECK(next->m_Autosave.m_RecoveryOffers[0].m_IsOutlinerScene);
	REQUIRE(editor::RecoverAutosave(*next));
	CHECK(next->m_Autosave.m_RecoveryOffers.empty());
	CHECK(HasRecoveredNode(*next));
	CHECK(next->m_OutlinerPanel.m_HasUnsavedEdits);
	CHECK(!next->m_Document->IsModified());

	// The file of the lost run is replaced by one of this run, which a third run is offered.
	CHECK(editor::IsFileMissing(lostPath.c_str()));
	CHECK(editor::IsFileMissing(editor::RecoveryRecordPath(lostPath).c_str()));
	const std::string ownPath = next->m_SceneAutosave.m_WrittenPath;
	CHECK(!editor::IsFileMissing(ownPath.c_str()));
	CHECK(MakeLaterRun(folder.m_Path, 3)->m_Autosave.m_RecoveryOffers.size() == 1);

	// The Outliner's Save takes it away.
	const std::string scenePath = folder.File("scene.json");
	std::snprintf(next->m_OutlinerPanel.m_ScenePath, sizeof next->m_OutlinerPanel.m_ScenePath, "%s", scenePath.c_str());
	REQUIRE(editor::OutlinerSave(next->m_OutlinerPanel));
	editor::UpdateAutosave(*next, 0.0f);
	CHECK(editor::IsFileMissing(ownPath.c_str()));
	CHECK(editor::IsFileMissing(editor::RecoveryRecordPath(ownPath).c_str()));
	CHECK(!editor::IsFileMissing(scenePath.c_str()));
}

TEST_CASE("ARecoveredOutlinerSceneKeepsItsFileName")
{
	constexpr const char* SCENE_NAME = "castle.json";
	const TestFolder folder;
	const std::unique_ptr<editor::Workspace> crashed = MakeSceneWorkspace("");
	std::snprintf(crashed->m_OutlinerPanel.m_ScenePath, sizeof crashed->m_OutlinerPanel.m_ScenePath, "%s", SCENE_NAME);
	AutosaveSceneEdit(*crashed, folder.m_Path, 1);

	const std::unique_ptr<editor::Workspace> next = MakeLaterSceneRun(folder.m_Path, 2, "");
	REQUIRE(editor::RecoverAutosave(*next));
	REQUIRE(HasRecoveredNode(*next));
	CHECK(std::string(next->m_OutlinerPanel.m_ScenePath) == SCENE_NAME);

	// the file this run wrote in place of the lost one names the scene file too
	const std::unique_ptr<editor::Workspace> third = MakeLaterSceneRun(folder.m_Path, 3, "");
	REQUIRE(editor::RecoverAutosave(*third));
	REQUIRE(HasRecoveredNode(*third));
	CHECK(std::string(third->m_OutlinerPanel.m_ScenePath) == SCENE_NAME);
}

TEST_CASE("AnOutlinerSceneRecordWithoutASceneFileNameStillRecovers")
{
	const TestFolder folder;
	const std::unique_ptr<editor::Workspace> crashed = MakeSceneWorkspace("");
	AutosaveSceneEdit(*crashed, folder.m_Path, 1);
	const std::string recordPath = editor::RecoveryRecordPath(crashed->m_SceneAutosave.m_WrittenPath);
	const std::string_view olderRecord = R"({ "m_Version": 1, "m_DocumentPath": "", "m_IsOutlinerScene": true })";
	REQUIRE(platform::WriteFileAtomically(recordPath.c_str(), olderRecord) == platform::PlatformStatus::OK);

	const std::unique_ptr<editor::Workspace> next = MakeLaterSceneRun(folder.m_Path, 2, "");
	REQUIRE(editor::RecoverAutosave(*next));
	CHECK(HasRecoveredNode(*next));
	CHECK(std::string(next->m_OutlinerPanel.m_ScenePath) == "scene.json");
}

TEST_CASE("ARecoveredOutlinerSceneKeepsTheFileItIsSavedTo")
{
	const TestFolder folder;
	const std::string scenePath = folder.File("castle.json");
	const std::unique_ptr<editor::Workspace> crashed = MakeSceneWorkspace("");
	editor::OutlinerPanel& lost = crashed->m_OutlinerPanel;
	std::snprintf(lost.m_ScenePath, sizeof lost.m_ScenePath, "%s", scenePath.c_str());
	REQUIRE(editor::OutlinerSave(lost));
	AutosaveSceneEdit(*crashed, folder.m_Path, 1);

	const std::unique_ptr<editor::Workspace> next = MakeLaterSceneRun(folder.m_Path, 2, "");
	REQUIRE(next->m_Autosave.m_RecoveryOffers.size() == 1);
	REQUIRE(editor::RecoverAutosave(*next));
	REQUIRE(HasRecoveredNode(*next));
	REQUIRE(std::string(next->m_OutlinerPanel.m_ScenePath) == scenePath); // else the save below writes to the default path

	// Another editor may have saved that file after the autosave: the recovered scene does not replace it without a question.
	CHECK(editor::OutlinerWouldReplaceForeignFile(next->m_OutlinerPanel));
	CHECK(!editor::OutlinerRequestSave(next->m_OutlinerPanel));
}

TEST_CASE("ASavedOutlinerSceneIsNotOfferedAfterACrash")
{
	const TestFolder folder;
	const std::string scenePath = folder.File("castle.json");
	const std::unique_ptr<editor::Workspace> crashed = MakeSceneWorkspace("");
	editor::OutlinerPanel& lost = crashed->m_OutlinerPanel;
	std::snprintf(lost.m_ScenePath, sizeof lost.m_ScenePath, "%s", scenePath.c_str());
	AutosaveSceneEdit(*crashed, folder.m_Path, 1);
	REQUIRE(MakeLaterRun(folder.m_Path, 2)->m_Autosave.m_RecoveryOffers.size() == 1);
	REQUIRE(editor::OutlinerSave(lost));
	editor::UpdateAutosave(*crashed, 0.0f); // the next frame
	CHECK(MakeLaterRun(folder.m_Path, 3)->m_Autosave.m_RecoveryOffers.empty());
}

TEST_CASE("ARecoveredOutlinerSceneWaitsForItsModel")
{
	constexpr const char* MODEL_KEY = "models/chair.glb";
	const TestFolder folder;
	const std::unique_ptr<editor::Workspace> crashed = MakeSceneWorkspace(MODEL_KEY);
	AutosaveSceneEdit(*crashed, folder.m_Path, 1);
	const std::string lostPath = crashed->m_SceneAutosave.m_WrittenPath;

	const std::unique_ptr<editor::Workspace> next = MakeLaterSceneRun(folder.m_Path, 2, "");
	REQUIRE(next->m_Autosave.m_RecoveryOffers.size() == 1);
	CHECK(next->m_Autosave.m_RecoveryOffers[0].m_DocumentPath == MODEL_KEY);
	REQUIRE(editor::RecoverAutosave(*next));
	CHECK(!HasRecoveredNode(*next));
	CHECK(std::string(next->m_ModelViewerPanel.m_Request.m_ModelPath).empty());
	// a relative name that no file holds, like a model of an app package, is not reported as missing
	CHECK(next->m_OutlinerPanel.m_Status.find("is missing") == std::string::npos);

	// The Model Viewer is drawn for the first time, and then its model is there.
	next->m_ModelViewerPanel.m_IsScanned = true;
	editor::UpdateSceneRecovery(*next);
	CHECK(std::string(next->m_ModelViewerPanel.m_Request.m_ModelPath) == MODEL_KEY);
	CHECK(!HasRecoveredNode(*next));
	CHECK(!editor::IsFileMissing(editor::RecoveryRecordPath(lostPath).c_str())); // still offered if this run ends now
	REQUIRE(editor::SetOutlinerModel(next->m_OutlinerPanel, render::MakeMaterialGridModel(2, 1), MODEL_KEY));
	editor::UpdateSceneRecovery(*next);
	CHECK(HasRecoveredNode(*next));
	CHECK(next->m_OutlinerPanel.m_HasUnsavedEdits);
	CHECK(editor::IsFileMissing(lostPath.c_str()));
}

// The model folder of a clone is relative to the working folder, and the next run may start in another one.
TEST_CASE("TheRecordOfAnOutlinerSceneNamesItsModelFromAnyFolder")
{
	const TestFolder folder;
	const std::string modelPath = folder.File("chair.glb");
	std::ofstream(LongPath(modelPath), std::ios::binary) << "model";
	REQUIRE(std::filesystem::path(modelPath).is_relative());
	const std::unique_ptr<editor::Workspace> crashed = MakeSceneWorkspace(modelPath.c_str());
	AutosaveSceneEdit(*crashed, folder.m_Path, 1);
	const std::unique_ptr<editor::Workspace> next = MakeLaterSceneRun(folder.m_Path, 2, "");
	REQUIRE(next->m_Autosave.m_RecoveryOffers.size() == 1);
	const std::filesystem::path recorded(next->m_Autosave.m_RecoveryOffers[0].m_DocumentPath);
	CHECK(recorded.is_absolute());
	CHECK(std::filesystem::equivalent(recorded, LongPath(modelPath)));

	// The list of the Model Viewer names the same file from the working folder. The choice is that entry, so that a click on
	// it is no change of the model.
	editor::ModelViewerPanel& viewer = next->m_ModelViewerPanel;
	std::snprintf(viewer.m_ModelFolder, sizeof viewer.m_ModelFolder, "%s", folder.m_Path.c_str());
	viewer.m_ModelFileNames = { "chair.glb" };
	viewer.m_IsScanned = true;
	REQUIRE(editor::RecoverAutosave(*next));
	REQUIRE(!HasRecoveredNode(*next));
	CHECK(viewer.m_ModelIndex == 0);
	CHECK(std::string(viewer.m_Request.m_ModelPath) == modelPath);
	REQUIRE(editor::SetOutlinerModel(next->m_OutlinerPanel, render::MakeMaterialGridModel(2, 1), modelPath));
	editor::UpdateSceneRecovery(*next);
	CHECK(HasRecoveredNode(*next));
}

// PRISMLAB_MODELS may end with a slash in one run and not in the next. Linux keeps the text of a path as it was given.
TEST_CASE("ARecoveredOutlinerSceneFindsItsModelUnderAnotherSpelling")
{
	const TestFolder folder;
	const std::string modelPath = folder.File("chair.glb");
	std::ofstream(LongPath(modelPath), std::ios::binary) << "model";
	const std::unique_ptr<editor::Workspace> crashed = MakeSceneWorkspace((folder.m_Path + "/./chair.glb").c_str());
	AutosaveSceneEdit(*crashed, folder.m_Path, 1);

	const std::unique_ptr<editor::Workspace> next = MakeLaterSceneRun(folder.m_Path, 2, "");
	editor::ModelViewerPanel& viewer = next->m_ModelViewerPanel;
	std::snprintf(viewer.m_ModelFolder, sizeof viewer.m_ModelFolder, "%s", folder.m_Path.c_str());
	viewer.m_ModelFileNames = { "chair.glb" };
	viewer.m_IsScanned = true;
	REQUIRE(editor::RecoverAutosave(*next));
	REQUIRE(viewer.m_ModelIndex == 0);
	REQUIRE(editor::SetOutlinerModel(next->m_OutlinerPanel, render::MakeMaterialGridModel(2, 1), modelPath));
	editor::UpdateSceneRecovery(*next);
	CHECK(HasRecoveredNode(*next));
}

// Such a scene cannot open by itself: the user has to hear where it is.
TEST_CASE("ARecoveredOutlinerSceneOfAMissingModelNamesItsAutosaveFile")
{
	const TestFolder folder;
	const std::string modelPath = folder.File("chair.glb");
	std::ofstream(modelPath, std::ios::binary) << "model";
	const std::unique_ptr<editor::Workspace> crashed = MakeSceneWorkspace(modelPath.c_str());
	AutosaveSceneEdit(*crashed, folder.m_Path, 1);
	const std::string lostPath = crashed->m_SceneAutosave.m_WrittenPath;
	REQUIRE(std::filesystem::remove(modelPath));

	const std::unique_ptr<editor::Workspace> next = MakeLaterSceneRun(folder.m_Path, 2, "");
	next->m_ModelViewerPanel.m_IsScanned = true;
	REQUIRE(editor::RecoverAutosave(*next));
	editor::UpdateSceneRecovery(*next);

	// by its name: the two runs may join the folder and the name with different separators
	const std::string lostName = std::filesystem::path(lostPath).filename().string();
	CHECK(next->m_OutlinerPanel.m_Status.find(lostName) != std::string::npos);
	CHECK(!editor::IsFileMissing(lostPath.c_str()));
}

// The message sends the user to the autosave file: once opened there, it is their scene file and stays.
TEST_CASE("ARecoveredOutlinerSceneOpenedByHandKeepsItsFile")
{
	const TestFolder folder;
	const std::string modelPath = folder.File("chair.glb");
	std::ofstream(modelPath, std::ios::binary) << "model";
	const std::unique_ptr<editor::Workspace> crashed = MakeSceneWorkspace(modelPath.c_str());
	AutosaveSceneEdit(*crashed, folder.m_Path, 1);
	const std::string lostPath = crashed->m_SceneAutosave.m_WrittenPath;
	REQUIRE(std::filesystem::remove(modelPath));

	const std::unique_ptr<editor::Workspace> next = MakeLaterSceneRun(folder.m_Path, 2, "");
	next->m_ModelViewerPanel.m_IsScanned = true;
	REQUIRE(editor::RecoverAutosave(*next));
	editor::OutlinerPanel& panel = next->m_OutlinerPanel;
	REQUIRE(lostPath.size() < sizeof panel.m_ScenePath);
	lostPath.copy(panel.m_ScenePath, sizeof panel.m_ScenePath - 1);
	panel.m_ScenePath[lostPath.size()] = '\0';
	REQUIRE(editor::OutlinerLoad(panel));
	editor::UpdateSceneRecovery(*next);

	// later the model file is back and the Outliner shows it
	std::ofstream(modelPath, std::ios::binary) << "model";
	editor::SetOutlinerModel(panel, render::MakeMaterialGridModel(2, 1), modelPath);
	editor::UpdateSceneRecovery(*next);
	CHECK(!editor::IsFileMissing(lostPath.c_str()));
	CHECK(next->m_SceneToRecover.m_AutosavePath.empty());
}

// Windows compares two plain paths only below 260 characters, while the Outliner loads and saves longer ones.
TEST_CASE("ARecoveredOutlinerSceneOpenedByHandKeepsItsFileUnderALongPath")
{
	constexpr size_t FOLDER_NAME_LENGTH = 120;
	constexpr size_t PLAIN_PATH_LIMIT = 260;
	const TestFolder folder;
	const std::string name(FOLDER_NAME_LENGTH, 'f');
	const std::string longFolder = folder.m_Path + "/" + name + "/" + name;
	REQUIRE(std::filesystem::create_directories(LongPath(longFolder)));
	const std::string modelPath = folder.File("chair.glb");
	std::ofstream(modelPath, std::ios::binary) << "model";
	const std::unique_ptr<editor::Workspace> crashed = MakeSceneWorkspace(modelPath.c_str());
	AutosaveSceneEdit(*crashed, longFolder, 1);
	const std::string lostPath = crashed->m_SceneAutosave.m_WrittenPath;
	REQUIRE(lostPath.size() > PLAIN_PATH_LIMIT);
	REQUIRE(std::filesystem::remove(modelPath));

	const std::unique_ptr<editor::Workspace> next = MakeLaterSceneRun(longFolder, 2, "");
	next->m_ModelViewerPanel.m_IsScanned = true;
	REQUIRE(editor::RecoverAutosave(*next));
	editor::OutlinerPanel& panel = next->m_OutlinerPanel;
	panel.m_SceneFolder = longFolder + "/";
	const std::string lostName = std::filesystem::path(lostPath).filename().string();
	std::snprintf(panel.m_ScenePath, sizeof panel.m_ScenePath, "%s", lostName.c_str());
	REQUIRE(editor::OutlinerLoad(panel));
	editor::UpdateSceneRecovery(*next);

	// later the model file is back and the Outliner shows it
	std::ofstream(modelPath, std::ios::binary) << "model";
	editor::SetOutlinerModel(panel, render::MakeMaterialGridModel(2, 1), modelPath);
	editor::UpdateSceneRecovery(*next);
	CHECK(!editor::IsFileMissing(lostPath.c_str()));
	CHECK(next->m_SceneToRecover.m_AutosavePath.empty());
}

TEST_CASE("ARecoveredOutlinerSceneDoesNotReplaceNewerEdits")
{
	const TestFolder folder;
	const std::unique_ptr<editor::Workspace> crashed = MakeSceneWorkspace("");
	AutosaveSceneEdit(*crashed, folder.m_Path, 1);
	const std::unique_ptr<editor::Workspace> next = MakeLaterSceneRun(folder.m_Path, 2, "");
	REQUIRE(editor::OutlinerAddNode(next->m_OutlinerPanel, {}, "newer").m_Generation != 0);
	REQUIRE(editor::RecoverAutosave(*next));
	CHECK(!HasRecoveredNode(*next));
	REQUIRE(editor::OutlinerUndo(next->m_OutlinerPanel));
	editor::UpdateSceneRecovery(*next);
	CHECK(HasRecoveredNode(*next));
}

TEST_CASE("AnOutlinerSceneThatDoesNotOpenIsOfferedAgain")
{
	const TestFolder folder;
	const std::unique_ptr<editor::Workspace> crashed = MakeSceneWorkspace("");
	AutosaveSceneEdit(*crashed, folder.m_Path, 1);
	REQUIRE
	(
		platform::WriteFileAtomically(crashed->m_SceneAutosave.m_WrittenPath.c_str(), std::string_view("{")) ==
		platform::PlatformStatus::OK
	);

	const std::unique_ptr<editor::Workspace> next = MakeLaterSceneRun(folder.m_Path, 2, "");
	const std::size_t nodeCount = next->m_OutlinerPanel.m_Scene.m_Names.size();
	REQUIRE(editor::RecoverAutosave(*next));
	CHECK(next->m_OutlinerPanel.m_Scene.m_Names.size() == nodeCount);
	CHECK(!next->m_OutlinerPanel.m_HasUnsavedEdits);
	CHECK(MakeLaterRun(folder.m_Path, 3)->m_Autosave.m_RecoveryOffers.size() == 1);
}

TEST_CASE("AnUndoneOrDiscardedOutlinerEditIsNotOffered")
{
	const TestFolder folder;
	const std::unique_ptr<editor::Workspace> undone = MakeSceneWorkspace("");
	AutosaveSceneEdit(*undone, folder.m_Path, 1);
	REQUIRE(editor::OutlinerUndo(undone->m_OutlinerPanel));
	editor::UpdateAutosave(*undone, 0.0f);
	CHECK(MakeLaterRun(folder.m_Path, 2)->m_Autosave.m_RecoveryOffers.empty());

	const std::unique_ptr<editor::Workspace> quit = MakeSceneWorkspace("");
	AutosaveSceneEdit(*quit, folder.m_Path, 3);
	quit->m_IsQuitRequested = true; // the user was asked
	editor::EndDocumentSession(*quit);
	CHECK(MakeLaterRun(folder.m_Path, 4)->m_Autosave.m_RecoveryOffers.empty());
}

// The device is gone and nobody can be asked: the work is written whatever the autosave setting is.
TEST_CASE("AForcedEndWritesTheUnsavedWorkAlsoWithAutosaveOff")
{
	const TestFolder folder;
	const std::unique_ptr<editor::Workspace> lost = MakeSceneWorkspace("");
	lost->m_AutosaveIntervalSeconds = editor::AUTOSAVE_OFF;
	editor::EnableAutosave(*lost, folder.m_Path.c_str(), 1);
	MoveFirstNode(*lost);
	editor::UpdateAutosave(*lost, 1000.0f); // off: nothing while it runs
	CHECK(MakeLaterRun(folder.m_Path, 2)->m_Autosave.m_RecoveryOffers.empty());

	editor::WriteRecoveryFilesNow(*lost);
	CHECK(lost->m_AutosaveIntervalSeconds == editor::AUTOSAVE_OFF);
	const std::unique_ptr<editor::Workspace> next = MakeLaterSceneRun(folder.m_Path, 3, "");
	REQUIRE(next->m_Autosave.m_RecoveryOffers.size() == 1);
	REQUIRE(editor::RecoverAutosave(*next));
	CHECK(next->m_Document->IsModified());
}

TEST_CASE("ARunThatEndsUnaskedWritesTheUnsavedWorkAlsoWithAutosaveOff")
{
	const TestFolder folder;
	const std::unique_ptr<editor::Workspace> ended = MakeSceneWorkspace("");
	ended->m_AutosaveIntervalSeconds = editor::AUTOSAVE_OFF;
	editor::EnableAutosave(*ended, folder.m_Path.c_str(), 1);
	MoveFirstNode(*ended);
	editor::EndDocumentSession(*ended); // nobody was asked

	const std::unique_ptr<editor::Workspace> next = MakeLaterSceneRun(folder.m_Path, 2, "");
	REQUIRE(next->m_Autosave.m_RecoveryOffers.size() == 1);
	REQUIRE(editor::RecoverAutosave(*next));
	CHECK(next->m_Document->IsModified());
}

TEST_CASE("ALostRunOffersItsDocumentAndItsOutlinerScene")
{
	const TestFolder folder;
	const std::unique_ptr<editor::Workspace> crashed = MakeSceneWorkspace("");
	crashed->m_AutosaveIntervalSeconds = TEST_INTERVAL_SECONDS;
	editor::EnableAutosave(*crashed, folder.m_Path.c_str(), 1);
	MoveFirstNode(*crashed);
	REQUIRE(editor::OutlinerAddNode(crashed->m_OutlinerPanel, {}, RECOVERED_NODE_NAME).m_Generation != 0);
	editor::EndDocumentSession(*crashed); // the system ends the run: nobody was asked

	const std::unique_ptr<editor::Workspace> next = MakeLaterSceneRun(folder.m_Path, 2, "");
	REQUIRE(next->m_Autosave.m_RecoveryOffers.size() == 2);
	REQUIRE(editor::RecoverAutosave(*next));
	REQUIRE(next->m_Autosave.m_RecoveryOffers.size() == 1);
	REQUIRE(editor::RecoverAutosave(*next));
	CHECK(next->m_Autosave.m_RecoveryOffers.empty());
	CHECK(next->m_Document->IsModified());
	CHECK(HasRecoveredNode(*next));
}

TEST_CASE("ASaveLeavesAFileThatOnlyHasTheNameOfAnUndoHistory")
{
	const TestFolder folder;
	const std::string path = folder.File("wall.prismdoc");
	const std::string undoPath = editor::UndoFilePath(path.c_str());
	std::ofstream(LongPath(undoPath), std::ios::binary) << "my notes";
	const std::unique_ptr<editor::Workspace> workspace = MakeFileWorkspace();
	MoveFirstNode(*workspace);
	REQUIRE(editor::SaveDocumentToPath(*workspace, path.c_str()));
	CHECK(ReadTestText(undoPath) == "my notes");
}

TEST_CASE("ARunThatEndsWhileItTakesAnAutosaveLeavesItOffered")
{
	const TestFolder folder;
	const std::unique_ptr<editor::Workspace> crashed = MakeFileWorkspace();
	const std::string autosavePath = AutosaveChanges(*crashed, folder.m_Path, 1);
	REQUIRE(!autosavePath.empty());
	const std::string takenPath = editor::AutosaveFilePath(folder.m_Path, "", 2, 0);
	REQUIRE(editor::MoveAutosaveWithRecord(autosavePath, takenPath)); // the run ends here
	CHECK(MakeLaterRun(folder.m_Path, 3)->m_Autosave.m_RecoveryOffers.size() == 1);
}

// A folder stands for a file that cannot be read (locked, or no permission).
TEST_CASE("ASaveSaysThatItCannotReadWhatStandsAtTheUndoPath")
{
	const TestFolder folder;
	const std::string path = folder.File("wall.prismdoc");
	const std::string undoPath = editor::UndoFilePath(path.c_str());
	REQUIRE(std::filesystem::create_directory(LongPath(undoPath)));
	const std::unique_ptr<editor::Workspace> workspace = MakeFileWorkspace();
	MoveFirstNode(*workspace);
	REQUIRE(editor::SaveDocumentToPath(*workspace, path.c_str()));
	bool isSaid = false;

	for (const editor::LogLine& line : workspace->m_Log)
	{
		isSaid = isSaid || line.m_Text.find("cannot be read") != std::string::npos;
	}

	CHECK(isSaid);
}

// The scene is written again in the new layout: the fields that layout lacks are only in the file of the lost run.
TEST_CASE("ARecoveredSceneOfAnotherLayoutKeepsItsFile")
{
	const TestFolder folder;
	const std::unique_ptr<editor::Workspace> crashed = MakeSceneWorkspace("");
	AutosaveSceneEdit(*crashed, folder.m_Path, 1);
	const std::string lostPath = crashed->m_SceneAutosave.m_WrittenPath;
	std::string text;
	REQUIRE(platform::ReadWholeFile(lostPath.c_str(), text) == platform::PlatformStatus::OK);
	const std::string key = "\"m_LocalsLayoutHash\":";
	const size_t found = text.find(key);
	REQUIRE(found != std::string::npos);
	const size_t start = text.find_first_of("0123456789", found + key.size());
	REQUIRE(start != std::string::npos);
	text.replace(start, text.find_first_not_of("0123456789", start) - start, "12345");
	std::ofstream(LongPath(lostPath), std::ios::binary) << text;

	const std::unique_ptr<editor::Workspace> next = MakeLaterSceneRun(folder.m_Path, 2, "");
	REQUIRE(editor::RecoverAutosave(*next));
	REQUIRE(HasRecoveredNode(*next));
	CHECK(!editor::IsFileMissing(lostPath.c_str()));
}

TEST_CASE("ARunWithoutAWindowAsksForNoFileDialog")
{
	const std::unique_ptr<editor::Workspace> workspace = MakeFileWorkspace();
	workspace->m_Options.m_IsWithoutWindow = true;
	workspace->m_FileRequest = editor::FileRequest::OPEN_DOCUMENT;

	CHECK(editor::TakeFileRequest(*workspace, false) == editor::FileRequest::NONE);
	CHECK(workspace->m_FileRequest == editor::FileRequest::NONE);
}
