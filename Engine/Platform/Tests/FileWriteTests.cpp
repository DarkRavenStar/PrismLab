// Engine/Platform/Tests/FileWriteTests.cpp
// Tests for platform::WriteFileAtomically on the real file system: a new file, replacing an old one, and the failure cases
// that must leave the old content intact (the reason the function exists).
// Paradigm: DOD. Plain TEST_CASEs over files in a folder under the system temp directory.
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "doctest/doctest.h"

#include "Platform/FileWrite.h"

namespace
{
	// A fresh folder under the system temp directory, removed at the end of the test.
	struct WriteTestFolder
	{
		std::filesystem::path m_Path;

		explicit WriteTestFolder(const char* name)
		{
			m_Path = std::filesystem::temp_directory_path() / name;
			std::error_code ignored;
			std::filesystem::permissions(m_Path / "readonly.txt", std::filesystem::perms::all, ignored);
			std::filesystem::remove_all(m_Path, ignored);
			std::filesystem::create_directories(m_Path);
		}

		~WriteTestFolder()
		{
			std::error_code ignored;
			std::filesystem::permissions(m_Path / "readonly.txt", std::filesystem::perms::all, ignored);
			std::filesystem::remove_all(m_Path, ignored);
		}

		WriteTestFolder(const WriteTestFolder&) = delete;
		WriteTestFolder& operator=(const WriteTestFolder&) = delete;
	};

	std::string ReadText(const std::filesystem::path& path)
	{
		std::ifstream stream(path, std::ios::binary);
		return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
	}

	void WriteText(const std::filesystem::path& path, const std::string& text)
	{
		std::ofstream stream(path, std::ios::binary | std::ios::trunc);
		stream << text;
	}

	platform::PlatformStatus Save(const std::filesystem::path& path, const std::string& text)
	{
		const std::string utf8Path = path.generic_string();
		const std::vector<u8> bytes(text.begin(), text.end());
		return platform::WriteFileAtomically(utf8Path.c_str(), bytes);
	}
} // namespace

TEST_CASE("WriteFileAtomically creates a new file and leaves no temporary file")
{
	WriteTestFolder folder("prismlab_filewrite_new");
	const std::filesystem::path target = folder.m_Path / "new.txt";
	CHECK(Save(target, "hello") == platform::PlatformStatus::OK);
	CHECK(ReadText(target) == "hello");
	CHECK(!std::filesystem::exists(target.string() + platform::ATOMIC_WRITE_TEMPORARY_SUFFIX));
}

TEST_CASE("WriteFileAtomically replaces an existing file, also with an empty content")
{
	WriteTestFolder folder("prismlab_filewrite_replace");
	const std::filesystem::path target = folder.m_Path / "old.txt";
	WriteText(target, "old content that is longer than the new one");
	CHECK(Save(target, "new") == platform::PlatformStatus::OK);
	CHECK(ReadText(target) == "new");
	CHECK(Save(target, "") == platform::PlatformStatus::OK);
	CHECK(std::filesystem::file_size(target) == 0);
}

TEST_CASE("WriteFileAtomically reports a missing folder and an empty path")
{
	WriteTestFolder folder("prismlab_filewrite_missing");
	CHECK(Save(folder.m_Path / "no_such_folder" / "file.txt", "x") == platform::PlatformStatus::NOT_FOUND);
	const std::vector<u8> none;
	CHECK(platform::WriteFileAtomically("", none) == platform::PlatformStatus::INVALID_ARGUMENT);
	CHECK(platform::WriteFileAtomically(nullptr, none) == platform::PlatformStatus::INVALID_ARGUMENT);
}

TEST_CASE("WriteFileAtomically onto a target that cannot be replaced keeps the old file and reports an error")
{
	WriteTestFolder folder("prismlab_filewrite_blocked");
	// A non-empty folder at the target path cannot be replaced by a file on any platform.
	const std::filesystem::path blocked = folder.m_Path / "blocked";
	std::filesystem::create_directories(blocked);
	WriteText(blocked / "inside.txt", "keep");
	CHECK(Save(blocked, "new") != platform::PlatformStatus::OK);
	CHECK(ReadText(blocked / "inside.txt") == "keep");
}

#if !PLATFORM_IS_WINDOWS
TEST_CASE("WriteFileAtomically keeps the target's permissions (POSIX)")
{
	WriteTestFolder folder("prismlab_filewrite_permissions");
	const std::filesystem::path target = folder.m_Path / "private.txt";
	WriteText(target, "old");
	const std::filesystem::perms ownerOnly = std::filesystem::perms::owner_read | std::filesystem::perms::owner_write;
	std::filesystem::permissions(target, ownerOnly);
	CHECK(Save(target, "new") == platform::PlatformStatus::OK);
	CHECK(ReadText(target) == "new");
	CHECK(std::filesystem::status(target).permissions() == ownerOnly);
}
#endif

#if PLATFORM_IS_WINDOWS
TEST_CASE("WriteFileAtomically refuses a path that is not valid UTF-8 (Windows)")
{
	const std::vector<u8> none;
	CHECK(platform::WriteFileAtomically("\xff.txt", none) == platform::PlatformStatus::INVALID_ARGUMENT);
}

TEST_CASE("WriteFileAtomically onto a read-only file keeps the old content (Windows)")
{
	WriteTestFolder folder("prismlab_filewrite_readonly");
	const std::filesystem::path target = folder.m_Path / "readonly.txt";
	WriteText(target, "old");
	std::filesystem::permissions
	(
		target,
		std::filesystem::perms::owner_read | std::filesystem::perms::group_read | std::filesystem::perms::others_read
	);
	CHECK(Save(target, "new") == platform::PlatformStatus::PERMISSION_DENIED);
	CHECK(ReadText(target) == "old");
}
#endif
