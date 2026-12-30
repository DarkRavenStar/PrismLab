// Source/Editor/Tests/DocumentSaveTests.cpp
// What a save keeps when another program works on the same file while it runs (SaveDocumentFile, DocumentSave.h).

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <thread>

#include "doctest/doctest.h"

#include "Editor/DocumentSave.h"
#include "Editor/FileHandling.h"
#include "Editor/MaterialDocument.h"
#include "Editor/NodeSettingsInspector.h"
#include "Material/NodeCatalog.h"
#include "Platform/ProcessNumber.h"

namespace
{
	// A folder name no other run uses: two runs at once must not delete each other's files.
	std::string UniqueSaveTestFolder(const char* prefix)
	{
		const u64 ticks = static_cast<u64>(std::chrono::steady_clock::now().time_since_epoch().count());

		return std::string(prefix) + "_" + std::to_string(platform::CurrentProcessNumber()) + "_" + std::to_string(ticks);
	}

	// One registry for all tests, built the way the application builds it.
	reflect::Registry& SaveTestRegistry()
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

	std::unique_ptr<editor::MaterialDocument> MakeSaveTestDocument()
	{
		std::unique_ptr<editor::IDocument> scene = editor::MakeMaterialScene("pbr");

		return std::unique_ptr<editor::MaterialDocument>(static_cast<editor::MaterialDocument*>(scene.release()));
	}

	// Empty for a file that cannot be read.
	std::string ReadSavedFile(const std::string& path)
	{
		std::ifstream file(path, std::ios::binary);

		return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
	}

	u32 CountSaveFolderEntries(const std::filesystem::path& folder)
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

TEST_CASE("AWriteBetweenTheReadAndTheReplaceOfASaveIsKept")
{
	std::unique_ptr<editor::MaterialDocument> document = MakeSaveTestDocument();
	REQUIRE(document != nullptr);
	const reflect::Registry& registry = SaveTestRegistry();
	std::string error;
	const std::string folder = UniqueSaveTestFolder("document_tests_other_write");
	std::string path = folder + "/shared.prismdoc";
	const std::string backupPath = path + editor::BACKUP_FILE_SUFFIX;
	const std::string keptPath = path + editor::REPLACED_FILE_SUFFIX;
	const bool wasCreated = std::filesystem::create_directory(folder);
	REQUIRE(wasCreated);
	REQUIRE(editor::SaveDocumentFile(registry, *document, path.c_str(), &error));
	const std::string newText = ReadSavedFile(path);
	// what the file holds when the save begins, unlike what the save writes
	std::ofstream(path, std::ios::trunc | std::ios::binary) << "the earlier version";

	// stands in for another program that writes while the save runs
	const editor::SaveStep otherProgram
	{
		.m_Run = [](void* userData)
		{
			std::ofstream other(*static_cast<const std::string*>(userData), std::ios::trunc | std::ios::binary);
			other << "another program's work";
		},
		.m_UserData = &path,
	};

#if !defined(_WIN32)
	// a document only its owner can read: the copies of it must not be open to more
	constexpr std::filesystem::perms OWNER_ONLY = std::filesystem::perms::owner_read | std::filesystem::perms::owner_write;
	std::filesystem::permissions(path, OWNER_ONLY);
	// some file systems keep no permissions
	const bool isRestricted = std::filesystem::status(path).permissions() == OWNER_ONLY;
#endif

	std::string otherWritePath = "stale";
	REQUIRE(editor::SaveDocumentFile(registry, *document, path.c_str(), &error, nullptr, &otherWritePath, otherProgram));
	CHECK(ReadSavedFile(path) == newText);
	CHECK(ReadSavedFile(backupPath) == "the earlier version");
	CHECK(otherWritePath == keptPath);
	CHECK(ReadSavedFile(keptPath) == "another program's work");
#if !defined(_WIN32)
	if (isRestricted)
	{
		CHECK(std::filesystem::status(backupPath).permissions() == OWNER_ONLY);
		CHECK(std::filesystem::status(keptPath).permissions() == OWNER_ONLY);
	}
#endif
	CHECK(editor::LoadDocumentFile(registry, path.c_str(), &error) != nullptr);

	// the next save replaces the backup, not the copy; a second such write gets a name of its own
	REQUIRE(editor::SaveDocumentFile(registry, *document, path.c_str(), &error, nullptr, &otherWritePath));
	CHECK(otherWritePath.empty());
	CHECK(ReadSavedFile(keptPath) == "another program's work");
	REQUIRE(editor::SaveDocumentFile(registry, *document, path.c_str(), &error, nullptr, &otherWritePath, otherProgram));
	CHECK(otherWritePath == keptPath + "-2");
	CHECK(CountSaveFolderEntries(folder) == 4);
	std::filesystem::remove_all(folder);
}

TEST_CASE("AFileCutToNothingWhileASaveRunsLosesNothing")
{
	std::unique_ptr<editor::MaterialDocument> document = MakeSaveTestDocument();
	REQUIRE(document != nullptr);
	const reflect::Registry& registry = SaveTestRegistry();
	std::string error;
	const std::string folder = UniqueSaveTestFolder("document_tests_cut_file");
	std::string path = folder + "/cut.prismdoc";
	const std::string backupPath = path + editor::BACKUP_FILE_SUFFIX;
	const std::string keptPath = path + editor::REPLACED_FILE_SUFFIX;
	const bool wasCreated = std::filesystem::create_directory(folder);
	REQUIRE(wasCreated);
	REQUIRE(editor::SaveDocumentFile(registry, *document, path.c_str(), &error));
	const std::string newText = ReadSavedFile(path);
	std::ofstream(path, std::ios::trunc | std::ios::binary) << "the earlier version";

	// another program that has cut the file and not written it yet
	const editor::SaveStep otherProgram
	{
		.m_Run = [](void* userData)
		{
			const std::ofstream other(*static_cast<const std::string*>(userData), std::ios::trunc | std::ios::binary);
		},
		.m_UserData = &path,
	};

	std::string otherWritePath;
	REQUIRE(editor::SaveDocumentFile(registry, *document, path.c_str(), &error, nullptr, &otherWritePath, otherProgram));
	CHECK(ReadSavedFile(path) == newText);
	CHECK(ReadSavedFile(backupPath) == "the earlier version");
	CHECK(otherWritePath == keptPath);
	CHECK(std::filesystem::exists(keptPath));
	CHECK(ReadSavedFile(keptPath).empty());
	std::filesystem::remove_all(folder);
}

#if defined(_WIN32)
TEST_CASE("ASaveOverAFileAnotherProgramHoldsOpenFailsAndKeepsTheFileAndItsBackup")
{
	std::unique_ptr<editor::MaterialDocument> document = MakeSaveTestDocument();
	REQUIRE(document != nullptr);
	const reflect::Registry& registry = SaveTestRegistry();
	std::string error;
	const std::string folder = UniqueSaveTestFolder("document_tests_held_open");
	const std::string path = folder + "/held.prismdoc";
	const std::string backupPath = path + editor::BACKUP_FILE_SUFFIX;
	const bool wasCreated = std::filesystem::create_directory(folder);
	REQUIRE(wasCreated);
	REQUIRE(editor::SaveDocumentFile(registry, *document, path.c_str(), &error));
	REQUIRE(editor::SaveDocumentFile(registry, *document, path.c_str(), &error));
	std::ofstream(backupPath, std::ios::trunc | std::ios::binary) << "the old backup";
	const std::string before = ReadSavedFile(path);

	{
		// shares reading and writing, not renaming over
		const std::ofstream holder(path, std::ios::app | std::ios::binary);
		REQUIRE(holder.is_open());
		CHECK(!editor::SaveDocumentFile(registry, *document, path.c_str(), &error));
		CHECK(error.find("held.prismdoc") != std::string::npos);
	}

	CHECK(ReadSavedFile(path) == before);
	CHECK(ReadSavedFile(backupPath) == "the old backup");
	std::filesystem::remove_all(folder);
}

TEST_CASE("AThreadThatWritesDuringSavesLosesNothing")
{
	std::unique_ptr<editor::MaterialDocument> document = MakeSaveTestDocument();
	REQUIRE(document != nullptr);
	const reflect::Registry& registry = SaveTestRegistry();
	std::string error;
	const std::string folder = UniqueSaveTestFolder("document_tests_writing_thread");
	const std::string path = folder + "/busy.prismdoc";
	const std::string backupPath = path + editor::BACKUP_FILE_SUFFIX;
	const std::string keptPath = path + editor::REPLACED_FILE_SUFFIX;
	const bool wasCreated = std::filesystem::create_directory(folder);
	REQUIRE(wasCreated);

	constexpr int ROUND_COUNT = 100;
	constexpr int DELAY_STEPS = 40;
	static constexpr std::chrono::microseconds DELAY_STEP{ 250 }; // the writes land all through a save
	int lostCount = 0;

	for (int round = 0; round < ROUND_COUNT; ++round)
	{
		std::filesystem::remove(keptPath);
		REQUIRE(editor::SaveDocumentFile(registry, *document, path.c_str(), &error));
		const std::string written = "written in round " + std::to_string(round);
		bool isWritten = false;

		std::thread writer
		(
			[&path, &written, &isWritten, round]()
			{
				std::this_thread::sleep_for(DELAY_STEP * (round % DELAY_STEPS));
				std::ofstream other(path, std::ios::trunc | std::ios::binary);
				other << written;
				other.close();
				isWritten = !other.fail();
			}
		);

		// it may be refused while the writer has the file open
		MARK_UNUSED(editor::SaveDocumentFile(registry, *document, path.c_str(), &error));
		writer.join();

		const bool isFound =
			ReadSavedFile(path) == written ||
			ReadSavedFile(backupPath) == written ||
			ReadSavedFile(keptPath) == written;

		lostCount += isWritten && !isFound ? 1 : 0;
	}

	CHECK(lostCount == 0);
	std::filesystem::remove_all(folder);
}
#endif
