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

#include "Platform/ContentUri.h"
#include "Platform/FileWrite.h"

#if PLATFORM_IS_WINDOWS
#include <process.h>
#else
#include <unistd.h>
#endif

namespace
{
	constexpr const char* TEST_CONTENT_URI = "content://prismlab.test/document/2";

	// Puts the previous content:// handler back at the end of a test.
	struct WriteHandlerRestore
	{
		platform::ContentUriHandler m_Previous = platform::GetContentUriHandler();

		WriteHandlerRestore() = default;

		~WriteHandlerRestore()
		{
			platform::SetContentUriHandler(m_Previous);
		}

		WriteHandlerRestore(const WriteHandlerRestore&) = delete;
		WriteHandlerRestore& operator=(const WriteHandlerRestore&) = delete;
	};

	// Keeps what it was asked to write and returns `m_Status`.
	struct MockTarget
	{
		std::string m_Uri;
		std::string m_Received;
		platform::PlatformStatus m_Status = platform::PlatformStatus::OK;
	};

	platform::PlatformStatus WriteMockTarget(
		const char* uri,
		std::span<const u8> bytes,
		void* userData
	)
	{
		MockTarget& mock = *static_cast<MockTarget*>(userData);
		mock.m_Uri = uri;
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
			std::filesystem::permissions
			(
				m_Path / "readonly.txt",
				std::filesystem::perms::all,
				ignored
			);

			std::filesystem::remove_all(m_Path, ignored);
			std::filesystem::create_directories(m_Path);
		}

		~WriteTestFolder()
		{
			std::error_code ignored;
			std::filesystem::permissions
			(
				m_Path / "readonly.txt",
				std::filesystem::perms::all,
				ignored
			);

			std::filesystem::remove_all(m_Path, ignored);
		}

		WriteTestFolder(const WriteTestFolder&) = delete;
		WriteTestFolder& operator=(const WriteTestFolder&) = delete;
	};

	std::string ReadText(const std::filesystem::path& path)
	{
		std::ifstream stream(path, std::ios::binary);

		return std::string
		(
			std::istreambuf_iterator<char>(stream),
			std::istreambuf_iterator<char>()
		);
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

		for (const std::filesystem::directory_entry& entry :
			 std::filesystem::directory_iterator(folder))
		{
			static_cast<void>(entry);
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
	CHECK
	(
		Save(folder.m_Path / "no_such_folder" / "file.txt", "x") ==
		platform::PlatformStatus::NOT_FOUND
	);

	const std::vector<u8> none;
	CHECK(platform::WriteFileAtomically("", none) == platform::PlatformStatus::INVALID_ARGUMENT);
	CHECK
	(
		platform::WriteFileAtomically(nullptr, none) == platform::PlatformStatus::INVALID_ARGUMENT
	);
}

TEST_CASE(
	"WriteFileAtomically onto a target that cannot be replaced keeps the old file and reports an error"
)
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
		platform::WriteFileAtomically
		(
			utf8Path.c_str(),
			bytes,
			platform::FailedReplaceOp::REMOVE_TEMPORARY
		) != platform::PlatformStatus::OK
	);

	CHECK(CountEntries(folder.m_Path) == 2); // this attempt left nothing behind
}

#if !PLATFORM_IS_WINDOWS
TEST_CASE("WriteFileAtomically keeps the target's permissions (POSIX)")
{
	WriteTestFolder folder("prismlab_filewrite_permissions");
	const std::filesystem::path target = folder.m_Path / "private.txt";
	WriteText(target, "old");
	const std::filesystem::perms ownerOnly =
		std::filesystem::perms::owner_read | std::filesystem::perms::owner_write;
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
	CHECK
	(
		platform::WriteFileAtomically("\xff.txt", none) ==
		platform::PlatformStatus::INVALID_ARGUMENT
	);
}

TEST_CASE("WriteFileAtomically onto a read-only file keeps the old content (Windows)")
{
	WriteTestFolder folder("prismlab_filewrite_readonly");
	const std::filesystem::path target = folder.m_Path / "readonly.txt";
	WriteText(target, "old");
	std::filesystem::permissions
	(
		target,
		std::filesystem::perms::owner_read | std::filesystem::perms::group_read |
			std::filesystem::perms::others_read
	);

	CHECK(Save(target, "new") == platform::PlatformStatus::PERMISSION_DENIED);
	CHECK(ReadText(target) == "old");
}
#endif

TEST_CASE("WriteFileAtomically on a content:// URI without a handler is not supported")
{
	const WriteHandlerRestore restore;
	platform::SetContentUriHandler({});
	const std::vector<u8> bytes = { 'x' };
	CHECK
	(
		platform::WriteFileAtomically(TEST_CONTENT_URI, bytes) ==
		platform::PlatformStatus::NOT_SUPPORTED
	);

	CHECK
	(
		platform::WriteFileAtomically(TEST_CONTENT_URI, std::string_view("x")) ==
		platform::PlatformStatus::NOT_SUPPORTED
	);
}

TEST_CASE("WriteFileAtomically hands a content:// URI to the handler and passes on its status")
{
	const WriteHandlerRestore restore;
	MockTarget mock;
	platform::SetContentUriHandler({
		.m_Write = WriteMockTarget,
		.m_UserData = &mock,
	});

	const std::vector<u8> bytes = { 'a', 0, 'b' };
	CHECK(platform::WriteFileAtomically(TEST_CONTENT_URI, bytes) == platform::PlatformStatus::OK);
	CHECK(mock.m_Uri == TEST_CONTENT_URI);
	CHECK(mock.m_Received == std::string(bytes.begin(), bytes.end()));
	CHECK
	(
		platform::WriteFileAtomically(TEST_CONTENT_URI, std::string_view("text")) ==
		platform::PlatformStatus::OK
	);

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
