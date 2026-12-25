// Source/Platform/Tests/FileWriteTests.cpp
// Tests for platform::WriteFileAtomically on the real file system: a new file, replacing an old one, and the failure cases
// that must leave the old content intact (the reason the function exists).

#include <atomic>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "doctest/doctest.h"

#include "TestFolders.h"

#include "Platform/ContentURI.h"
#include "Platform/FileLock.h"
#include "Platform/FilePath.h"
#include "Platform/FileRead.h"
#include "Platform/FileWrite.h"

#if PLATFORM_IS_WINDOWS
#include <windows.h>
#include <process.h>
#else
#include <csignal>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace
{
	constexpr const char* TEST_CONTENT_URI = "content://prismlab.test/document/2";

	// Puts the previous content:// handler back at the end of a test.
	struct WriteHandlerRestore
	{
		platform::ContentURIHandler m_Previous = platform::GetContentURIHandler();

		WriteHandlerRestore() = default;

		~WriteHandlerRestore()
		{
			platform::SetContentURIHandler(m_Previous);
		}

		WriteHandlerRestore(const WriteHandlerRestore&) = delete;
		WriteHandlerRestore& operator=(const WriteHandlerRestore&) = delete;
	};

	// Keeps what it was asked to write and returns `m_Status`.
	struct MockTarget
	{
		std::string m_URI;
		std::string m_Received;
		platform::PlatformStatus m_Status = platform::PlatformStatus::OK;
	};

	platform::PlatformStatus WriteMockTarget(const char* uri, std::span<const u8> bytes, void* userData)
	{
		MockTarget& mock = *static_cast<MockTarget*>(userData);
		mock.m_URI = uri;
		mock.m_Received.assign(bytes.begin(), bytes.end());

		return mock.m_Status;
	}

	// A document that a write truncates before it can fail, like a content provider that runs out of room half way.
	struct TruncatingTarget
	{
		std::string m_Content;
		bool m_IsNextWriteFailing = false; // half of the bytes arrive
		bool m_IsNextFlushFailing = false; // all of them arrive and the write still reports a failure
		bool m_IsNextOpenRefused = false; // nothing changes
		u32 m_WriteCount = 0;
	};

	platform::PlatformStatus ReadTruncatingTarget(
		const char* uri,
		void* userData,
		platform::ContentURIAppendFn append,
		void* destination
	)
	{
		MARK_UNUSED(uri);
		const TruncatingTarget& target = *static_cast<TruncatingTarget*>(userData);
		const u8* bytes = reinterpret_cast<const u8*>(target.m_Content.data());

		const bool isAppended = append(destination, bytes, target.m_Content.size());

		return isAppended ? platform::PlatformStatus::OK : platform::PlatformStatus::OUT_OF_MEMORY;
	}

	platform::PlatformStatus WriteTruncatingTarget(const char* uri, std::span<const u8> bytes, void* userData)
	{
		MARK_UNUSED(uri);
		TruncatingTarget& target = *static_cast<TruncatingTarget*>(userData);
		++target.m_WriteCount;

		if (target.m_IsNextOpenRefused)
		{
			target.m_IsNextOpenRefused = false;

			return platform::PlatformStatus::IO_ERROR;
		}

		if (target.m_IsNextFlushFailing)
		{
			target.m_IsNextFlushFailing = false;
			target.m_Content.assign(bytes.begin(), bytes.end());

			return platform::PlatformStatus::IO_ERROR;
		}

		if (target.m_IsNextWriteFailing)
		{
			target.m_IsNextWriteFailing = false;
			target.m_Content.assign(bytes.begin(), bytes.begin() + bytes.size() / 2);

			return platform::PlatformStatus::IO_ERROR;
		}

		target.m_Content.assign(bytes.begin(), bytes.end());

		return platform::PlatformStatus::OK;
	}

	// A fresh folder under the system temp directory, removed at the end of the test.
	struct WriteTestFolder
	{
		std::filesystem::path m_Path;

		explicit WriteTestFolder(const char* name)
		{
			m_Path = platform_test::MakeUniqueTemporaryFolder(name);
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

	// How many entries the folder holds: a temporary file left beside the target is one more.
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

	constexpr u32 SAVES_PER_THREAD = 100;
	constexpr size_t LONG_CONTENT_BYTES = 256 * 1024;
	constexpr size_t SHORT_CONTENT_BYTES = 64 * 1024;
	// above the number of saves this test program makes
	constexpr u32 OCCUPIED_SEQUENCE_LIMIT = 4096;

	u32 CurrentProcessNumber()
	{
#if PLATFORM_IS_WINDOWS
		return static_cast<u32>(_getpid());
#else
		return static_cast<u32>(getpid());
#endif
	}
} // namespace

TEST_CASE("WriteFileAtomically skips an existing next temporary name")
{
	WriteTestFolder folder("prismlab_filewrite_collision");
	const std::filesystem::path target = folder.m_Path / "collision.txt";

	// The next sequence number of the process is not visible from here, so every even one is taken: of two saves in a
	// row, at least one starts on a taken name.
	std::vector<std::filesystem::path> occupied;

	for (u32 sequence = 0; sequence < OCCUPIED_SEQUENCE_LIMIT; sequence += 2)
	{
		std::filesystem::path name = target;
		name += "." + std::to_string(CurrentProcessNumber()) + "-" + std::to_string(sequence) +
			platform::ATOMIC_WRITE_TEMPORARY_SUFFIX;
		WriteText(name, "keep this file");
		occupied.push_back(name);
	}

	CHECK(Save(target, "first") == platform::PlatformStatus::OK);
	CHECK(Save(target, "second") == platform::PlatformStatus::OK);
	CHECK(ReadText(target) == "second");

	for (const std::filesystem::path& name : occupied)
	{
		CHECK(ReadText(name) == "keep this file");
	}
}

TEST_CASE("WriteFileAtomically creates a new file and leaves no temporary file")
{
	WriteTestFolder folder("prismlab_filewrite_new");
	const std::filesystem::path target = folder.m_Path / "new.txt";
	CHECK(Save(target, "hello") == platform::PlatformStatus::OK);
	CHECK(ReadText(target) == "hello");
	CHECK(CountEntries(folder.m_Path) == 1);
}

// The temporary name must not be longer than the system allows where the target itself still is.
TEST_CASE("WriteFileAtomically saves a file whose name leaves no room to lengthen it")
{
	WriteTestFolder folder("prismlab_filewrite_long");
	constexpr size_t LONG_LENGTH = 250; // below the limit of 260 for a Windows path and of 255 for a file name
#if PLATFORM_IS_WINDOWS
	const size_t folderLength = folder.m_Path.string().size() + 1;
	REQUIRE(folderLength < LONG_LENGTH);
	const std::string name(LONG_LENGTH - folderLength, 'a');
#else
	const std::string name(LONG_LENGTH, 'a');
#endif
	const std::filesystem::path target = folder.m_Path / name;
	CHECK(Save(target, "first") == platform::PlatformStatus::OK);
	CHECK(Save(target, "second") == platform::PlatformStatus::OK);
	CHECK(ReadText(target) == "second");
	CHECK(CountEntries(folder.m_Path) == 1);
}

TEST_CASE("two threads saving one path")
{
	WriteTestFolder folder("prismlab_filewrite_two_threads");
	const std::filesystem::path target = folder.m_Path / "shared.txt";
	const std::string longContent(LONG_CONTENT_BYTES, 'a');
	const std::string shortContent(SHORT_CONTENT_BYTES, 'b');
	u32 longSaves = 0;
	u32 shortSaves = 0;

	// A save may be refused here (Windows, while the other thread replaces the target), so successes are counted.
	const auto saveRepeatedly = [&target](const std::string& content, u32& successes)
	{
		for (u32 i = 0; i < SAVES_PER_THREAD; ++i)
		{
			successes += Save(target, content) == platform::PlatformStatus::OK ? 1 : 0;
		}
	};

	std::thread other(saveRepeatedly, std::cref(shortContent), std::ref(shortSaves));
	saveRepeatedly(longContent, longSaves);
	other.join();

	CHECK(longSaves + shortSaves > 0);
	const std::string written = ReadText(target);
	const bool isOneOfThem = written == longContent || written == shortContent;
	CHECK(isOneOfThem);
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
	CHECK(CountEntries(folder.m_Path) == 2); // the blocked folder and the kept temporary file

	const std::string utf8Path = blocked.generic_string();
	const std::vector<u8> bytes = { 'n' };
	CHECK
	(
		platform::WriteFileAtomically(utf8Path.c_str(), bytes, platform::FailedReplaceOp::REMOVE_TEMPORARY) !=
		platform::PlatformStatus::OK
	);

	CHECK(CountEntries(folder.m_Path) == 2); // this attempt left nothing behind
}

// A link to a file (settings kept in another folder, a shared material) stays a link, and the file it names is saved.
TEST_CASE("WriteFileAtomically through a symbolic link saves the file it names and keeps the link")
{
	WriteTestFolder folder("prismlab_filewrite_link");
	const std::filesystem::path shared = folder.m_Path / "shared";
	std::filesystem::create_directories(shared);
	const std::filesystem::path target = shared / "material.txt";
	const std::filesystem::path link = folder.m_Path / "link.txt";
	WriteText(target, "old");

	std::error_code linkError;
	std::filesystem::create_symlink(std::filesystem::path("shared") / "material.txt", link, linkError);

	if (linkError)
	{
		MESSAGE("this account may not create symbolic links, nothing was tested");

		return;
	}

	CHECK(Save(link, "new") == platform::PlatformStatus::OK);
	CHECK(std::filesystem::is_symlink(link));
	CHECK(ReadText(target) == "new");
	CHECK(ReadText(link) == "new");
	CHECK(CountEntries(folder.m_Path) == 2);
	CHECK(CountEntries(shared) == 1);

	// A link whose file is gone names nothing to save into: the save must still succeed and be readable at the path.
	std::filesystem::remove(target);
	CHECK(Save(link, "again") == platform::PlatformStatus::OK);
	CHECK(ReadText(link) == "again");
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

// Without the signal held back, the write to a pipe nobody reads any more ends the process.
TEST_CASE("WriteFileAtomically reports a pipe whose reader leaves (POSIX)")
{
	WriteTestFolder folder("prismlab_filewrite_pipe_left");
	const std::filesystem::path target = folder.m_Path / "pipe";
	REQUIRE(mkfifo(target.c_str(), 0600) == 0);
	const auto previous = std::signal(SIGPIPE, SIG_DFL); // a parent process may have left it ignored
	std::thread reader
	(
		[&target]
		{
			const int descriptor = open(target.c_str(), O_RDONLY);
			char first = 0;
			MARK_UNUSED(read(descriptor, &first, 1));
			close(descriptor);
		}
	);

	const std::string moreThanThePipeHolds(1 << 20, 'a');
	CHECK(Save(target, moreThanThePipeHolds) == platform::PlatformStatus::IO_ERROR);
	reader.join();
	std::signal(SIGPIPE, previous);
}

TEST_CASE("WriteFileAtomically through a symbolic link writes the file it points at")
{
	WriteTestFolder folder("prismlab_filewrite_link");
	std::filesystem::create_directory(folder.m_Path / "kept");
	const std::filesystem::path target = folder.m_Path / "kept" / "real.txt";
	const std::filesystem::path link = folder.m_Path / "link.txt";
	WriteText(target, "old");
	std::filesystem::create_symlink("kept/real.txt", link);

	CHECK(Save(link, "new") == platform::PlatformStatus::OK);
	CHECK(std::filesystem::is_symlink(link));
	CHECK(ReadText(target) == "new");
}

TEST_CASE("WriteFileAtomically refuses a chain of more links than it follows and leaves every link alone")
{
	WriteTestFolder folder("prismlab_filewrite_long_chain");
	const std::filesystem::path target = folder.m_Path / "real.txt";
	WriteText(target, "old");

	// one more than the 40 the save follows (and Linux itself): link0 -> link1 -> ... -> link40 -> real.txt
	constexpr u32 LINK_COUNT = 41;

	for (u32 index = 0; index < LINK_COUNT; ++index)
	{
		const bool isLast = index == LINK_COUNT - 1;
		const std::string next = isLast ? std::string("real.txt") : "link" + std::to_string(index + 1);
		std::filesystem::create_symlink(next, folder.m_Path / ("link" + std::to_string(index)));
	}

	CHECK(Save(folder.m_Path / "link0", "new") == platform::PlatformStatus::IO_ERROR);
	CHECK(ReadText(target) == "old");

	for (u32 index = 0; index < LINK_COUNT; ++index)
	{
		CAPTURE(index);
		CHECK(std::filesystem::is_symlink(folder.m_Path / ("link" + std::to_string(index))));
	}

	CHECK(CountEntries(folder.m_Path) == LINK_COUNT + 1); // no temporary file left behind

	// the longest chain that is still followed to its end
	CHECK(Save(folder.m_Path / "link1", "new") == platform::PlatformStatus::OK);
	CHECK(ReadText(target) == "new");
	CHECK(std::filesystem::is_symlink(folder.m_Path / "link40"));
}

TEST_CASE("WriteFileAtomically onto a symbolic link loop reports an error that is not a refusal")
{
	WriteTestFolder folder("prismlab_filewrite_loop");
	std::filesystem::create_symlink("second", folder.m_Path / "first");
	std::filesystem::create_symlink("first", folder.m_Path / "second");
	std::filesystem::create_symlink("self", folder.m_Path / "self");

	// the path itself loops
	CHECK(Save(folder.m_Path / "first", "new") == platform::PlatformStatus::IO_ERROR);
	CHECK(std::filesystem::is_symlink(folder.m_Path / "first"));
	CHECK(std::filesystem::is_symlink(folder.m_Path / "second"));

	// a folder on the way loops
	CHECK(Save(folder.m_Path / "self" / "file.txt", "new") == platform::PlatformStatus::IO_ERROR);
	CHECK(CountEntries(folder.m_Path) == 3);
}

// A rename would put a file in the place of the pipe or of a device such as /dev/null.
TEST_CASE("WriteFileAtomically onto a named pipe writes into it (POSIX)")
{
	const WriteTestFolder folder("prismlab_filewrite_pipe");
	const std::filesystem::path pipe = folder.m_Path / "pipe";
	constexpr mode_t OWNER_ONLY = 0600;
	REQUIRE(mkfifo(pipe.c_str(), OWNER_ONLY) == 0);

	// a reader that is there already: the open of the writer then does not wait
	const int reader = open(pipe.c_str(), O_RDONLY | O_NONBLOCK);
	REQUIRE(reader >= 0);
	CHECK(Save(pipe, "through the pipe") == platform::PlatformStatus::OK);
	CHECK(std::filesystem::is_fifo(pipe));
	CHECK(CountEntries(folder.m_Path) == 1);

	constexpr size_t TEXT_CAPACITY = 64;
	char text[TEXT_CAPACITY] = {};
	const ssize_t length = read(reader, text, sizeof text);
	close(reader);
	CHECK(std::string(text, length > 0 ? static_cast<size_t>(length) : 0) == "through the pipe");
}

// A shell hands over such a path for >(command), and /dev/stdout is one when the output goes to another program.
TEST_CASE("WriteFileAtomically onto the path of an open pipe writes into it (POSIX)")
{
	int ends[2] = { -1, -1 };
	REQUIRE(pipe(ends) == 0);

	const std::string path = "/dev/fd/" + std::to_string(ends[1]);
	CHECK(Save(path, "through the pipe") == platform::PlatformStatus::OK);
	close(ends[1]);

	constexpr size_t TEXT_CAPACITY = 64;
	char text[TEXT_CAPACITY] = {};
	const ssize_t length = read(ends[0], text, sizeof text);
	close(ends[0]);
	CHECK(std::string(text, length > 0 ? static_cast<size_t>(length) : 0) == "through the pipe");
}

TEST_CASE("WriteFileAtomically onto a read-only file keeps the old content (POSIX)")
{
	// root writes in spite of the permissions
	if (geteuid() == 0)
	{
		return;
	}

	WriteTestFolder folder("prismlab_filewrite_readonly_posix");
	const std::filesystem::path target = folder.m_Path / "readonly.txt";
	WriteText(target, "old");
	std::filesystem::permissions(target, std::filesystem::perms::owner_read);

	CHECK(Save(target, "new") == platform::PlatformStatus::PERMISSION_DENIED);
	CHECK(ReadText(target) == "old");
}
#endif

#if PLATFORM_IS_WINDOWS
TEST_CASE("WriteFileAtomically refuses a path that is not valid UTF-8 (Windows)")
{
	const std::vector<u8> none;
	CHECK(platform::WriteFileAtomically("\xff.txt", none) == platform::PlatformStatus::INVALID_ARGUMENT);
}

// Windows opens a plain path only below 260 characters. The temporary file of a save has a longer name than its target, so a
// file that opened could not be saved.
TEST_CASE("ListFolder names what is in a folder with a long path (Windows)")
{
	constexpr size_t NAME_LENGTH = 120;
	const WriteTestFolder folder("prismlab_list_long_folder");
	const std::wstring name(NAME_LENGTH, L'n');
	const std::filesystem::path parent =
		L"\\\\?\\" + (std::filesystem::absolute(folder.m_Path) / name).make_preferred().native();

	const std::filesystem::path longFolder = parent / name;
	REQUIRE(std::filesystem::create_directories(longFolder));
	std::vector<std::filesystem::path> entries;
	CHECK(platform::ListFolder(longFolder, entries));
	CHECK(entries.empty());

	std::ofstream(longFolder / "inside.txt", std::ios::binary) << "text";
	CHECK(platform::ListFolder(longFolder, entries));
	REQUIRE(entries.size() == 1);
	CHECK(entries[0] == longFolder / "inside.txt");
	CHECK(platform::ListFolder(parent, entries));
	REQUIRE(entries.size() == 1);
	CHECK(entries[0] == longFolder);
	CHECK_FALSE(platform::ListFolder(longFolder / "missing", entries));

	// the clean-up of the test folder does not reach a path this long
	std::error_code ignored;
	std::filesystem::remove(longFolder / "inside.txt", ignored);
	std::filesystem::remove(longFolder, ignored);
	std::filesystem::remove(parent, ignored);
}

TEST_CASE("WriteFileAtomically saves a file whose path is as long as Windows allows, and longer (Windows)")
{
	const WriteTestFolder folder("prismlab_file_write_long_path");
	const std::string folderPath = folder.m_Path.generic_string();
	constexpr size_t LONGEST_PLAIN_PATH = 259; // MAX_PATH of windows.h without the terminator
	constexpr size_t LONGEST_FILE_NAME = 200;
	REQUIRE(folderPath.size() + 1 < LONGEST_PLAIN_PATH);

	for (const size_t length : { LONGEST_PLAIN_PATH, folderPath.size() + 1 + LONGEST_FILE_NAME })
	{
		CAPTURE(length);
		const std::string path = folderPath + '/' + std::string(length - folderPath.size() - 1, 'n');
		const std::string text = "saved";
		const std::vector<u8> bytes(text.begin(), text.end());
		CHECK(platform::WriteFileAtomically(path.c_str(), bytes) == platform::PlatformStatus::OK);

		std::vector<u8> read;
		CHECK(platform::ReadWholeFile(path.c_str(), read) == platform::PlatformStatus::OK);
		CHECK(read == bytes);

		// the clean-up of the test folder does not reach a path this long
		std::error_code ignored;
		std::filesystem::remove(L"\\\\?\\" + std::filesystem::path(path).make_preferred().native(), ignored);
		CHECK(CountEntries(folder.m_Path) == 0);
	}
}

// Windows counts the whole path, not the text a program passes.
TEST_CASE("WriteFileAtomically saves by a relative path in a deep folder (Windows)")
{
	const WriteTestFolder folder("prismlab_file_write_deep_folder");
	constexpr size_t DEEP_FOLDER_LENGTH = 240; // with the file and temporary name behind it past 259 characters
	const std::string folderPath = folder.m_Path.generic_string();
	REQUIRE(folderPath.size() + 1 < DEEP_FOLDER_LENGTH);
	const std::filesystem::path deep = folder.m_Path / std::string(DEEP_FOLDER_LENGTH - folderPath.size() - 1, 'd');
	REQUIRE(std::filesystem::create_directory(deep));
	const std::filesystem::path before = std::filesystem::current_path();
	std::filesystem::current_path(deep);

	const std::string text = "saved";
	const std::vector<u8> bytes(text.begin(), text.end());
	const platform::PlatformStatus written = platform::WriteFileAtomically("out.txt", bytes);
	std::vector<u8> read;
	const platform::PlatformStatus readBack = platform::ReadWholeFile("out.txt", read);
	std::filesystem::current_path(before); // a folder in use cannot be removed

	CHECK(written == platform::PlatformStatus::OK);
	CHECK(readBack == platform::PlatformStatus::OK);
	CHECK(read == bytes);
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

// `--screenshot NUL` measures a run without keeping its picture: no file can take the place of the device.
TEST_CASE("WriteFileAtomically onto NUL throws the bytes away (Windows)")
{
	const WriteTestFolder folder("prismlab_filewrite_nul");
	const std::filesystem::path before = std::filesystem::current_path();
	std::filesystem::current_path(folder.m_Path); // where a leftover file would be
	const platform::PlatformStatus upper = platform::WriteFileAtomically("NUL", "text");
	const platform::PlatformStatus lower = platform::WriteFileAtomically("nul", "text");
	const platform::PlatformStatus device = platform::WriteFileAtomically("//./NUL", "text");
	const size_t leftoverCount = CountEntries(folder.m_Path);
	std::filesystem::current_path(before);

	CHECK(upper == platform::PlatformStatus::OK);
	CHECK(lower == platform::PlatformStatus::OK);
	CHECK(device == platform::PlatformStatus::OK);
	CHECK(leftoverCount == 0);
}

// The prefix of a device also stands before the full path of a plain file, which is still replaced as a whole.
TEST_CASE("WriteFileAtomically replaces a file that is named through the device prefix (Windows)")
{
	const WriteTestFolder folder("prismlab_filewrite_prefix");
	const std::filesystem::path target = folder.m_Path / "file.txt";
	WriteText(target, "old");
	const std::filesystem::path hardLink = folder.m_Path / "link.txt";
	std::filesystem::create_hard_link(target, hardLink); // keeps the old file when the name gets a new one
	const std::string name = "\\\\.\\" + std::filesystem::absolute(target).make_preferred().string();

	CHECK(platform::WriteFileAtomically(name.c_str(), "new") == platform::PlatformStatus::OK);
	CHECK(ReadText(target) == "new");
	CHECK(ReadText(hardLink) == "old");
}

TEST_CASE("WriteFileAtomically onto a named pipe writes into it (Windows)")
{
	constexpr DWORD BUFFER_BYTES = 256;
	const std::string name = "\\\\.\\pipe\\prismlab_filewrite_" + std::to_string(_getpid());
	const HANDLE pipe = CreateNamedPipeA(name.c_str(), PIPE_ACCESS_INBOUND, PIPE_TYPE_BYTE, 1, 0, BUFFER_BYTES, 0, nullptr);
	REQUIRE(pipe != INVALID_HANDLE_VALUE);

	// the few bytes fit the pipe's buffer, so the writer does not wait for a reader
	CHECK(platform::WriteFileAtomically(name.c_str(), "through the pipe") == platform::PlatformStatus::OK);

	char text[BUFFER_BYTES] = {};
	DWORD length = 0;
	const BOOL isRead = ReadFile(pipe, text, BUFFER_BYTES, &length, nullptr);
	CloseHandle(pipe);
	CHECK(isRead != 0);
	CHECK(std::string(text, length) == "through the pipe");
}
#endif

TEST_CASE("WriteFileAtomically on a content:// URI without a handler is not supported")
{
	const WriteHandlerRestore restore;
	platform::SetContentURIHandler({});
	const std::vector<u8> bytes = { 'x' };
	CHECK(platform::WriteFileAtomically(TEST_CONTENT_URI, bytes) == platform::PlatformStatus::NOT_SUPPORTED);

	CHECK(platform::WriteFileAtomically(TEST_CONTENT_URI, std::string_view("x")) == platform::PlatformStatus::NOT_SUPPORTED);
}

TEST_CASE("WriteFileAtomically hands a content:// URI to the handler and passes on its status")
{
	const WriteHandlerRestore restore;
	MockTarget mock;
	platform::SetContentURIHandler(
	{
		.m_Write = WriteMockTarget,
		.m_UserData = &mock,
	});

	const std::vector<u8> bytes = { 'a', 0, 'b' };
	CHECK(platform::WriteFileAtomically(TEST_CONTENT_URI, bytes) == platform::PlatformStatus::OK);
	CHECK(mock.m_URI == TEST_CONTENT_URI);
	CHECK(mock.m_Received == std::string(bytes.begin(), bytes.end()));
	CHECK(platform::WriteFileAtomically(TEST_CONTENT_URI, std::string_view("text")) == platform::PlatformStatus::OK);

	CHECK(mock.m_Received == "text");

	for (const platform::PlatformStatus status : {
			 platform::PlatformStatus::NOT_FOUND,
			 platform::PlatformStatus::PERMISSION_DENIED,
			 platform::PlatformStatus::IO_ERROR,
		 })
	{
		mock.m_Status = status;
		CHECK(platform::WriteFileAtomically(TEST_CONTENT_URI, bytes) == status);
		CHECK(platform::WriteFileAtomically(TEST_CONTENT_URI, std::string_view("text")) == status);
	}
}

TEST_CASE("AFailedWriteToAContentURIKeepsThePreviousContent")
{
	const WriteHandlerRestore restore;
	TruncatingTarget target;
	target.m_Content = "the saved document";
	platform::SetContentURIHandler(
	{
		.m_Read = ReadTruncatingTarget,
		.m_Write = WriteTruncatingTarget,
		.m_UserData = &target,
	});

	target.m_IsNextWriteFailing = true;
	CHECK
	(
		platform::WriteFileAtomically(TEST_CONTENT_URI, std::string_view("a newer and longer document")) ==
		platform::PlatformStatus::IO_ERROR
	);

	CHECK(target.m_Content == "the saved document");

	CHECK(platform::WriteFileAtomically(TEST_CONTENT_URI, std::string_view("newer")) == platform::PlatformStatus::OK);
	CHECK(target.m_Content == "newer");
}

TEST_CASE("AFailureThatLeftAWholeDocumentWritesNothingMore")
{
	const WriteHandlerRestore restore;
	TruncatingTarget target;
	target.m_Content = "the saved document";
	platform::SetContentURIHandler(
	{
		.m_Read = ReadTruncatingTarget,
		.m_Write = WriteTruncatingTarget,
		.m_UserData = &target,
	});

	target.m_IsNextFlushFailing = true;
	CHECK(platform::WriteFileAtomically(TEST_CONTENT_URI, std::string_view("newer")) == platform::PlatformStatus::IO_ERROR);
	CHECK(target.m_Content == "newer");
	CHECK(target.m_WriteCount == 1);

	target.m_IsNextOpenRefused = true;
	CHECK(platform::WriteFileAtomically(TEST_CONTENT_URI, std::string_view("newest")) == platform::PlatformStatus::IO_ERROR);
	CHECK(target.m_Content == "newer");
	CHECK(target.m_WriteCount == 2);
}

TEST_CASE("OnlyOneHolderHasTheLockOfAFile")
{
	const WriteTestFolder folder("prismlab_file_lock_test");
	const std::u8string name = (folder.m_Path / u8"einstellungen_\u00e4.json").u8string();
	const std::string path(name.begin(), name.end());
	const std::filesystem::path lockPath = folder.m_Path / u8"einstellungen_\u00e4.json.lock";
	platform::FileLock first = platform::AcquireFileLock(path, 0);
	REQUIRE(platform::IsFileLockHeld(first));
	CHECK(std::filesystem::exists(lockPath));
	platform::FileLock second = platform::AcquireFileLock(path, 20);
	CHECK(!platform::IsFileLockHeld(second));
	platform::ReleaseFileLock(second); // nothing: the first one keeps it
	CHECK(!platform::IsFileLockHeld(platform::AcquireFileLock(path, 0)));

	platform::ReleaseFileLock(first);
	CHECK(!platform::IsFileLockHeld(first));
	CHECK(!std::filesystem::exists(lockPath)); // no file is left behind
	second = platform::AcquireFileLock(path, 0);
	CHECK(platform::IsFileLockHeld(second));
	platform::ReleaseFileLock(second);
}

TEST_CASE("AFileInAFolderThatIsNotThereHasNoLock")
{
	const WriteTestFolder folder("prismlab_file_lock_missing_test");
	const std::string path = (folder.m_Path / "missing" / "settings.json").string();
	CHECK(!platform::IsFileLockHeld(platform::AcquireFileLock(path, 0)));
}

TEST_CASE("AReplaceKeepsTheReplacedFileAsTheBackup")
{
	const std::filesystem::path folder = "file_write_backup_tests";
	std::filesystem::remove_all(folder);
	REQUIRE(std::filesystem::create_directory(folder));
	const std::string path = (folder / "document.txt").generic_string();
	const std::string backupPath = path + ".bak";
	const std::string otherName = path + ".link";

	const auto write = [&path, &backupPath](std::string_view text)
	{
		const std::span<const u8> bytes(reinterpret_cast<const u8*>(text.data()), text.size());

		return platform::WriteFileAtomicallyWithBackup(path.c_str(), bytes, backupPath.c_str());
	};

	const auto read = [](const std::string& file)
	{
		std::string text;
		MARK_UNUSED(platform::TryReadWholeFile(file.c_str(), text));

		return text;
	};

	// no file yet: nothing to keep
	platform::BackupWriteResult result = write("first");
	CHECK(result.m_Status == platform::PlatformStatus::OK);
	CHECK(!result.m_HasBackup);
	CHECK(!std::filesystem::exists(backupPath));

	// a second name for the file: it is the backup's too where the system swaps the files and does not copy them
	std::error_code linkError;
	std::filesystem::create_hard_link(path, otherName, linkError);

	result = write("second");
	CHECK(result.m_Status == platform::PlatformStatus::OK);
	CHECK(result.m_HasBackup);
	CHECK(read(path) == "second");
	CHECK(read(backupPath) == "first");

	if (!linkError)
	{
		CHECK(read(otherName) == "first");
#if !PLATFORM_IS_WINDOWS
		MESSAGE("the backup is the replaced file itself: " << std::filesystem::equivalent(backupPath, otherName));
#endif
		std::filesystem::remove(otherName);
	}

	// a backup that is there is replaced
	result = write("third");
	CHECK(result.m_HasBackup);
	CHECK(read(backupPath) == "second");

	// a backup that cannot be written: the file stays as it is
	std::filesystem::remove(backupPath);
	REQUIRE(std::filesystem::create_directories(backupPath + "/taken"));
	result = write("fourth");
	CHECK(result.m_Status != platform::PlatformStatus::OK);
	CHECK(result.m_IsBackupRefused);
	CHECK(!result.m_HasBackup);
	CHECK(read(path) == "third");
	std::filesystem::remove_all(backupPath);

	// a read-only file is refused and nothing changes
	std::filesystem::permissions
	(
		path,
		std::filesystem::perms::owner_write | std::filesystem::perms::group_write |
			std::filesystem::perms::others_write,
		std::filesystem::perm_options::remove
	);

	bool canWrite = false;
#if !PLATFORM_IS_WINDOWS
	canWrite = geteuid() == 0; // root writes in spite of the permissions
#endif

	if (!canWrite)
	{
		result = write("fifth");
		CHECK(result.m_Status != platform::PlatformStatus::OK);
		CHECK(read(path) == "third");
		// where the content is copied before the refused rename, the result says that a backup is there
		CHECK(std::filesystem::exists(backupPath) == result.m_HasBackup);
	}

	std::filesystem::permissions(path, std::filesystem::perms::owner_write, std::filesystem::perm_options::add);

#if !PLATFORM_IS_WINDOWS
	// through a link: the link stays, and the backup beside it holds what the file held
	const std::string linkPath = (folder / "link.txt").generic_string();
	std::filesystem::create_symlink("document.txt", linkPath);
	const std::string linkBackup = linkPath + ".bak";
	const std::string text = "through the link";
	result = platform::WriteFileAtomicallyWithBackup
	(
		linkPath.c_str(),
		std::span<const u8>(reinterpret_cast<const u8*>(text.data()), text.size()),
		linkBackup.c_str()
	);

	CHECK(result.m_Status == platform::PlatformStatus::OK);
	CHECK(std::filesystem::is_symlink(linkPath));
	CHECK(read(path) == text);
	CHECK(read(linkBackup) == "third");
#endif

	std::filesystem::remove_all(folder);
}

TEST_CASE("ASaveThatKeepsABackupNeverLeavesThePathWithoutAFile")
{
	const std::filesystem::path folder = "file_write_presence_tests";
	std::filesystem::remove_all(folder);
	REQUIRE(std::filesystem::create_directory(folder));
	const std::string path = (folder / "document.txt").generic_string();
	const std::string backupPath = path + ".bak";
	const std::vector<u8> bytes(1024, u8{ 'x' });
	REQUIRE(platform::WriteFileAtomically(path.c_str(), "first") == platform::PlatformStatus::OK);

	std::atomic<bool> isDone = false;
	u32 missingCount = 0;
	std::thread looker
	(
		[&path, &isDone, &missingCount]()
		{
			while (!isDone.load())
			{
				std::error_code error;

				if (std::filesystem::status(path, error).type() == std::filesystem::file_type::not_found)
				{
					++missingCount;
				}
			}
		}
	);

	constexpr u32 SAVE_COUNT = 300;
	constexpr u32 LEAST_SAVED_COUNT = 270; // a virus scanner can refuse single saves
	u32 savedCount = 0;

	for (u32 save = 0; save < SAVE_COUNT; ++save)
	{
		const platform::BackupWriteResult result =
			platform::WriteFileAtomicallyWithBackup(path.c_str(), bytes, backupPath.c_str());

		savedCount += result.m_Status == platform::PlatformStatus::OK ? 1 : 0;
	}

	isDone.store(true);
	looker.join();
	CHECK(savedCount >= LEAST_SAVED_COUNT);
	CHECK(missingCount == 0);
	std::filesystem::remove_all(folder);
}
