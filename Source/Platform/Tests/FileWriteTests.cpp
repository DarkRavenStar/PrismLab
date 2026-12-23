// Source/Platform/Tests/FileWriteTests.cpp
// Tests for platform::WriteFileAtomically on the real file system: a new file, replacing an old one, and the failure cases
// that must leave the old content intact (the reason the function exists).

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
#include "Platform/FileWrite.h"

#if PLATFORM_IS_WINDOWS
#include <process.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <csignal>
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

// A rename onto a pipe or a device puts a plain file in its place: run as root, onto /dev/null, for everybody.
TEST_CASE("WriteFileAtomically writes into a named pipe and leaves it one (POSIX)")
{
	WriteTestFolder folder("prismlab_filewrite_pipe");
	const std::filesystem::path target = folder.m_Path / "pipe";
	REQUIRE(mkfifo(target.c_str(), 0600) == 0);
	const int reader = open(target.c_str(), O_RDONLY | O_NONBLOCK); // without a reader the writer's open would wait
	REQUIRE(reader >= 0);
	CHECK(Save(target, "through") == platform::PlatformStatus::OK);
	char received[16] = {};
	const ssize_t receivedBytes = read(reader, received, sizeof received - 1);
	close(reader);
	CHECK(receivedBytes == 7);
	CHECK(std::string(received) == "through");
	CHECK(std::filesystem::is_fifo(target));
}

// A write to a pipe nobody reads raises SIGPIPE, which by default ends the process with whatever it had not saved.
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
