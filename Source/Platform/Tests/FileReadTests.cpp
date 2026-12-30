// Source/Platform/Tests/FileReadTests.cpp
// Tests for platform::ReadWholeFile and the string_view overload of WriteFileAtomically, on the real file system.
// The folder name holds a non-ASCII character on purpose: on Windows a plain fopen reads the UTF-8 path in the ANSI code
// page and cannot reach it, while the wide API can (the case these tests cover).

#include <algorithm>
#include <filesystem>
#include <string>
#include <vector>

#include "doctest/doctest.h"

#include "TestFolders.h"

#include "Platform/ContentURI.h"
#include "Platform/FileRead.h"
#include "Platform/FileStamp.h"
#include "Platform/FileWrite.h"

#if PLATFORM_HAS_LINUX_KERNEL
#include <cstdio>
#include <thread>

#include <sys/stat.h>
#endif

namespace
{
	constexpr const char* TEST_CONTENT_URI = "content://prismlab.test/document/1";
	constexpr u64 MOCK_CHUNK_BYTES = 7;
	// not a multiple of the chunk, so the last piece is short
	constexpr size_t MOCK_CONTENT_BYTES = 100;

	// Puts the previous content:// handler back at the end of a test.
	struct ReadHandlerRestore
	{
		platform::ContentURIHandler m_Previous = platform::GetContentURIHandler();

		ReadHandlerRestore() = default;

		~ReadHandlerRestore()
		{
			platform::SetContentURIHandler(m_Previous);
		}

		ReadHandlerRestore(const ReadHandlerRestore&) = delete;
		ReadHandlerRestore& operator=(const ReadHandlerRestore&) = delete;
	};

	// Sends `m_Content` in small pieces, then returns `m_Status` (so a failure follows a partial content).
	struct MockContent
	{
		std::string m_Content;
		platform::PlatformStatus m_Status = platform::PlatformStatus::OK;
		std::string m_URI;
	};

	platform::PlatformStatus ReadMockContent
	(
		const char* uri,
		void* userData,
		platform::ContentURIAppendFn append,
		void* destination
	)
	{
		MockContent& mock = *static_cast<MockContent*>(userData);
		mock.m_URI = uri;
		const u8* bytes = reinterpret_cast<const u8*>(mock.m_Content.data());
		const u64 size = mock.m_Content.size();

		for (u64 offset = 0; offset < size; offset += MOCK_CHUNK_BYTES)
		{
			if (!append(destination, bytes + offset, std::min(MOCK_CHUNK_BYTES, size - offset)))
			{
				return platform::PlatformStatus::OUT_OF_MEMORY;
			}
		}

		return mock.m_Status;
	}

	// "prismlab_" + u-umlaut + "_test" as UTF-8 bytes (written as escapes so the source file stays ASCII).
	constexpr const char* NON_ASCII_FOLDER_NAME = "prismlab_read_\xC3\xBC_\xE6\x97\xA5_test";

	struct ReadTestFolder
	{
		std::filesystem::path m_Path;

		explicit ReadTestFolder(const char* utf8Name)
		{
			m_Path = platform_test::MakeUniqueTemporaryFolder(utf8Name);
			std::filesystem::create_directories(m_Path);
		}

		~ReadTestFolder()
		{
			std::error_code ignored;
			std::filesystem::remove_all(m_Path, ignored);
		}

		ReadTestFolder(const ReadTestFolder&) = delete;
		ReadTestFolder& operator=(const ReadTestFolder&) = delete;

		// The UTF-8 form of a file in the folder, as the application receives it from the SDL file dialogs.
		std::string FileUTF8(const char* name) const
		{
			const std::u8string path = (m_Path / name).u8string();

			return std::string(path.begin(), path.end());
		}
	};

#if PLATFORM_HAS_LINUX_KERNEL
	constexpr size_t PIPE_TEST_BYTES = 1024 * 1024; // 64 read chunks
	// doubling needs fewer, one growth per chunk needs about 64
	constexpr u32 MOST_PIPE_ALLOCATIONS = 16;

	// The heap, counting its allocations and never resizing in place, so that every growth of an array shows.
	struct CountedHeap
	{
		core::Allocator m_Heap;
		u32 m_AllocationCount = 0;
	};

	void* CountedAllocate(void* context, u64 size, u64 alignment)
	{
		CountedHeap& counted = *static_cast<CountedHeap*>(context);
		++counted.m_AllocationCount;

		return core::Allocate(counted.m_Heap, size, alignment);
	}

	bool CountedResize(void*, void*, u64, u64, u64)
	{
		return false;
	}

	void CountedFree(void* context, void* memory, u64 size, u64 alignment)
	{
		core::Free(static_cast<CountedHeap*>(context)->m_Heap, memory, size, alignment);
	}

	constexpr core::AllocatorFunctions COUNTED_HEAP_FUNCTIONS =
	{
		.m_Allocate = CountedAllocate,
		.m_Resize = CountedResize,
		.m_Free = CountedFree,
	};
#endif
} // namespace

TEST_CASE("ReadWholeFile reads back what WriteFileAtomically wrote under a non-ASCII folder")
{
	ReadTestFolder folder(NON_ASCII_FOLDER_NAME);
	const std::string path = folder.FileUTF8("round_trip.txt");
	const std::string text = "line one\nline two\n";
	REQUIRE(platform::WriteFileAtomically(path.c_str(), std::string_view(text)) == platform::PlatformStatus::OK);

	std::string readText;
	CHECK(platform::ReadWholeFile(path.c_str(), readText) == platform::PlatformStatus::OK);
	CHECK(readText == text);

	std::vector<u8> readBytes;
	CHECK(platform::ReadWholeFile(path.c_str(), readBytes) == platform::PlatformStatus::OK);
	CHECK(std::string(readBytes.begin(), readBytes.end()) == text);

	core::Array<u8> readArray(core::HeapAllocator());
	CHECK(platform::ReadWholeFile(path.c_str(), readArray) == platform::PlatformStatus::OK);
	CHECK(std::string(readArray.begin(), readArray.end()) == text);
}

TEST_CASE("HasFileChanged compares the content of a file with what was read or written last")
{
	ReadTestFolder folder(NON_ASCII_FOLDER_NAME);
	const std::string path = folder.FileUTF8("stamp.txt");
	const platform::FileStamp first = platform::MakeFileStamp("first");
	CHECK(!platform::HasFileChanged(path.c_str(), first)); // no file: nothing to lose
	REQUIRE(platform::WriteFileAtomically(path.c_str(), std::string_view("first")) == platform::PlatformStatus::OK);
	CHECK(!platform::HasFileChanged(path.c_str(), first));
	CHECK(platform::HasFileChanged(path.c_str(), {})); // never read or written by this program
	REQUIRE(platform::WriteFileAtomically(path.c_str(), std::string_view("First")) == platform::PlatformStatus::OK);
	CHECK(platform::HasFileChanged(path.c_str(), first));
	REQUIRE(platform::WriteFileAtomically(path.c_str(), std::string_view()) == platform::PlatformStatus::OK);
	CHECK(platform::HasFileChanged(path.c_str(), first));
	CHECK(!platform::HasFileChanged(path.c_str(), platform::MakeFileStamp("")));
}

TEST_CASE("ReadWholeFile reads an empty file and a file larger than one read chunk")
{
	ReadTestFolder folder(NON_ASCII_FOLDER_NAME);
	const std::string emptyPath = folder.FileUTF8("empty.bin");
	REQUIRE(platform::WriteFileAtomically(emptyPath.c_str(), std::string_view()) == platform::PlatformStatus::OK);

	std::vector<u8> bytes = { 1, 2, 3 };
	CHECK(platform::ReadWholeFile(emptyPath.c_str(), bytes) == platform::PlatformStatus::OK);
	CHECK(bytes.empty());

	std::vector<u8> big(100000);

	for (size_t i = 0; i < big.size(); ++i)
	{
		big[i] = static_cast<u8>(i * 31u);
	}

	const std::string bigPath = folder.FileUTF8("big.bin");
	REQUIRE(platform::WriteFileAtomically(bigPath.c_str(), big) == platform::PlatformStatus::OK);
	std::vector<u8> readBack;
	CHECK(platform::ReadWholeFile(bigPath.c_str(), readBack) == platform::PlatformStatus::OK);
	CHECK(readBack == big);
}

TEST_CASE("ReadWholeFile refuses a file above the maximum before reading it and leaves the buffer empty")
{
	constexpr u64 FILE_BYTES = 100;
	ReadTestFolder folder(NON_ASCII_FOLDER_NAME);
	const std::string path = folder.FileUTF8("limited.bin");
	const std::string content(FILE_BYTES, 'x');
	REQUIRE(platform::WriteFileAtomically(path.c_str(), std::string_view(content)) == platform::PlatformStatus::OK);

	// One byte over the limit is refused, exactly the limit is read.
	std::string text = "stale";
	CHECK(platform::ReadWholeFile(path.c_str(), text, FILE_BYTES - 1) == platform::PlatformStatus::OUT_OF_MEMORY);
	CHECK(text.empty());
	CHECK(platform::ReadWholeFile(path.c_str(), text, FILE_BYTES) == platform::PlatformStatus::OK);
	CHECK(text == content);

	std::vector<u8> bytes = { 1 };
	CHECK(platform::ReadWholeFile(path.c_str(), bytes, FILE_BYTES - 1) == platform::PlatformStatus::OUT_OF_MEMORY);
	CHECK(bytes.empty());
	CHECK(platform::ReadWholeFile(path.c_str(), bytes, FILE_BYTES) == platform::PlatformStatus::OK);
	CHECK(bytes.size() == FILE_BYTES);

	core::Array<u8> array(core::HeapAllocator());
	CHECK(platform::ReadWholeFile(path.c_str(), array, FILE_BYTES - 1) == platform::PlatformStatus::OUT_OF_MEMORY);
	CHECK(array.m_Count == 0);
	CHECK(platform::TryReadWholeFile(path.c_str(), array, FILE_BYTES));
	CHECK(array.m_Count == FILE_BYTES);
	CHECK_FALSE(platform::TryReadWholeFile(path.c_str(), array, 0));

	// A limit of 0 still reads an empty file.
	const std::string emptyPath = folder.FileUTF8("empty_limited.bin");
	REQUIRE(platform::WriteFileAtomically(emptyPath.c_str(), std::string_view()) == platform::PlatformStatus::OK);
	CHECK(platform::ReadWholeFile(emptyPath.c_str(), text, 0) == platform::PlatformStatus::OK);
	CHECK(text.empty());
}

TEST_CASE("ReadWholeFile reports a missing file, a folder and a bad path, and leaves the buffer empty")
{
	ReadTestFolder folder(NON_ASCII_FOLDER_NAME);
	std::string text = "stale";
	CHECK(platform::ReadWholeFile(folder.FileUTF8("missing.txt").c_str(), text) == platform::PlatformStatus::NOT_FOUND);

	CHECK(text.empty());
	CHECK
	(
		platform::ReadWholeFile(folder.FileUTF8("no_folder/missing.txt").c_str(), text) == platform::PlatformStatus::NOT_FOUND
	);

	CHECK(platform::ReadWholeFile("", text) == platform::PlatformStatus::INVALID_ARGUMENT);
	CHECK(platform::ReadWholeFile(nullptr, text) == platform::PlatformStatus::INVALID_ARGUMENT);
	// A folder opens on some platforms and fails on others; it must never report OK with a bogus file.
	CHECK(platform::ReadWholeFile(folder.FileUTF8("").c_str(), text) != platform::PlatformStatus::OK);
}

#if PLATFORM_HAS_LINUX_KERNEL
TEST_CASE("ReadWholeFile reads a /proc file that reports size 0 (Linux)")
{
	// The kernel makes this content on read. /proc/self/status cannot seek to its end at all;
	// /proc/sys/kernel/osrelease seeks to the end and reports 0 bytes, which is the case the size > 0 guard exists for.
	std::string text;
	CHECK(platform::ReadWholeFile("/proc/self/status", text) == platform::PlatformStatus::OK);
	CHECK(text.rfind("Name:", 0) == 0);

	std::string release;
	CHECK(platform::ReadWholeFile("/proc/sys/kernel/osrelease", release) == platform::PlatformStatus::OK);
	CHECK(!release.empty());
}

TEST_CASE("ReadWholeFile refuses a stream of unknown size once it passes the maximum (Linux)")
{
	// This /proc file reports size 0, so it goes through the chunked path (Linux only; not checked inside an Android app).
	constexpr u64 ONE_BYTE_LIMIT = 1;
	const char* osReleasePath = "/proc/sys/kernel/osrelease";
	std::string text = "stale";
	const platform::PlatformStatus status = platform::ReadWholeFile(osReleasePath, text, ONE_BYTE_LIMIT);
	CHECK(status == platform::PlatformStatus::OUT_OF_MEMORY);
	CHECK(text.empty());
}

TEST_CASE("ReadWholeFile grows an array geometrically while reading a pipe (Linux)")
{
	ReadTestFolder folder("prismlab_read_pipe");
	const std::string path = folder.FileUTF8("pipe");
	REQUIRE(mkfifo(path.c_str(), S_IRUSR | S_IWUSR) == 0);
	const std::vector<u8> sent(PIPE_TEST_BYTES, u8{ 7 });

	// Opening either end of a pipe waits for the other one, so the writer runs beside the read.
	std::thread writer
	(
		[&path, &sent]
		{
			std::FILE* file = std::fopen(path.c_str(), "wb");

			if (file != nullptr)
			{
				std::fwrite(sent.data(), 1, sent.size(), file);
				std::fclose(file);
			}
		}
	);

	CountedHeap counted{ .m_Heap = core::HeapAllocator() };
	core::Array<u8> received(core::Allocator{ &counted, &COUNTED_HEAP_FUNCTIONS });
	const platform::PlatformStatus status = platform::ReadWholeFile(path.c_str(), received);
	writer.join();

	CHECK(status == platform::PlatformStatus::OK);
	CHECK(std::vector<u8>(received.begin(), received.end()) == sent);
	CHECK(counted.m_AllocationCount <= MOST_PIPE_ALLOCATIONS);
}
#endif

#if PLATFORM_IS_WINDOWS
TEST_CASE("ReadWholeFile rejects a path that is not valid UTF-8 (Windows)")
{
	std::string text;
	CHECK(platform::ReadWholeFile("bad_\xFF_name.txt", text) == platform::PlatformStatus::INVALID_ARGUMENT);
}
#endif

TEST_CASE("IsContentURI accepts only the content:// prefix")
{
	CHECK(platform::IsContentURI("content://prismlab.test/document/1"));
	CHECK(platform::IsContentURI("content://"));
	CHECK_FALSE(platform::IsContentURI(""));
	CHECK_FALSE(platform::IsContentURI(nullptr));
	CHECK_FALSE(platform::IsContentURI("folder/file.txt"));
	CHECK_FALSE(platform::IsContentURI("file:///folder/file.txt"));
	CHECK_FALSE(platform::IsContentURI("content:/"));
	CHECK_FALSE(platform::IsContentURI("content:/file"));
}

TEST_CASE("ReadWholeFile on a content:// URI without a handler is not supported")
{
	const ReadHandlerRestore restore;
	platform::SetContentURIHandler({});

	std::string text = "stale";
	CHECK(platform::ReadWholeFile(TEST_CONTENT_URI, text) == platform::PlatformStatus::NOT_SUPPORTED);

	CHECK(text.empty());
	std::vector<u8> bytes = { 1 };
	CHECK(platform::ReadWholeFile(TEST_CONTENT_URI, bytes) == platform::PlatformStatus::NOT_SUPPORTED);

	CHECK(bytes.empty());
	core::Array<u8> array(core::HeapAllocator());
	CHECK(platform::ReadWholeFile(TEST_CONTENT_URI, array) == platform::PlatformStatus::NOT_SUPPORTED);

	CHECK(array.m_Count == 0);
}

TEST_CASE("ReadWholeFile collects the pieces of a content:// handler")
{
	const ReadHandlerRestore restore;
	MockContent mock;

	for (size_t i = 0; i < MOCK_CONTENT_BYTES; ++i)
	{
		mock.m_Content.push_back(static_cast<char>(i));
	}

	platform::SetContentURIHandler
	(
		{
			.m_Read = ReadMockContent,
			.m_UserData = &mock,
		}
	);

	std::string text = "stale";
	CHECK(platform::ReadWholeFile(TEST_CONTENT_URI, text) == platform::PlatformStatus::OK);
	CHECK(text == mock.m_Content);
	CHECK(mock.m_URI == TEST_CONTENT_URI);
	std::vector<u8> bytes = { 1 };
	CHECK(platform::ReadWholeFile(TEST_CONTENT_URI, bytes) == platform::PlatformStatus::OK);
	CHECK(std::string(bytes.begin(), bytes.end()) == mock.m_Content);
	core::Array<u8> array(core::HeapAllocator());
	CHECK(platform::ReadWholeFile(TEST_CONTENT_URI, array) == platform::PlatformStatus::OK);
	CHECK(std::string(array.begin(), array.end()) == mock.m_Content);
}

TEST_CASE("ReadWholeFile refuses a content:// handler's content above the maximum")
{
	const ReadHandlerRestore restore;
	MockContent mock;
	mock.m_Content.assign(MOCK_CONTENT_BYTES, 'y');
	const platform::ContentURIHandler handler
	{
		.m_Read = ReadMockContent,
		.m_UserData = &mock,
	};

	platform::SetContentURIHandler(handler);

	std::string text = "stale";
	CHECK(platform::ReadWholeFile(TEST_CONTENT_URI, text, MOCK_CONTENT_BYTES - 1) == platform::PlatformStatus::OUT_OF_MEMORY);
	CHECK(text.empty());
	CHECK(platform::ReadWholeFile(TEST_CONTENT_URI, text, MOCK_CONTENT_BYTES) == platform::PlatformStatus::OK);
	CHECK(text == mock.m_Content);

	core::Array<u8> array(core::HeapAllocator());
	CHECK(platform::ReadWholeFile(TEST_CONTENT_URI, array, MOCK_CONTENT_BYTES - 1) == platform::PlatformStatus::OUT_OF_MEMORY);
	CHECK(array.m_Count == 0);
}

TEST_CASE("ReadWholeFile passes on a content:// handler's error and leaves the buffer empty")
{
	const ReadHandlerRestore restore;
	MockContent mock;
	mock.m_Content = "partial content";
	platform::SetContentURIHandler
	(
		{
			.m_Read = ReadMockContent,
			.m_UserData = &mock,
		}
	);

	for (const platform::PlatformStatus status : {
			 platform::PlatformStatus::NOT_FOUND,
			 platform::PlatformStatus::IO_ERROR,
			 platform::PlatformStatus::OUT_OF_MEMORY,
		 })
	{
		mock.m_Status = status;
		std::string text = "stale";
		CHECK(platform::ReadWholeFile(TEST_CONTENT_URI, text) == status);
		CHECK(text.empty());
		std::vector<u8> bytes = { 1 };
		CHECK(platform::ReadWholeFile(TEST_CONTENT_URI, bytes) == status);
		CHECK(bytes.empty());
		core::Array<u8> array(core::HeapAllocator());
		CHECK(platform::ReadWholeFile(TEST_CONTENT_URI, array) == status);
		CHECK(array.m_Count == 0);
	}
}

// A sanitizer allocator aborts on an impossible size instead of letting operator new throw.
#if defined(__cpp_exceptions) && !defined(PRISMLAB_SANITIZE_BUILD)
TEST_CASE("ReadWholeFile std::vector and std::string report OUT_OF_MEMORY when the allocation throws")
{
	const ReadHandlerRestore restore;
	platform::SetContentURIHandler
	(
		{
			.m_Read = [](const char*, void*, platform::ContentURIAppendFn append, void* destination)
			{
				// Below std::vector::max_size() and std::string::max_size() on 64-bit platforms, so resize throws
				// std::bad_alloc instead of failing the max_size() check.
				constexpr u64 HUGE_ALLOCATION_BYTES = u64{ 1 } << 61;
				const u8 placeholder = 0;

				const bool isAppended = append(destination, &placeholder, HUGE_ALLOCATION_BYTES);

				if (!isAppended)
				{
					return platform::PlatformStatus::OUT_OF_MEMORY;
				}

				return platform::PlatformStatus::OK;
			},
			.m_UserData = nullptr,
		}
	);

	std::vector<u8> bytes = { 1, 2, 3 };
	CHECK(platform::ReadWholeFile(TEST_CONTENT_URI, bytes) == platform::PlatformStatus::OUT_OF_MEMORY);
	CHECK(bytes.empty());

	std::string text = "stale";
	CHECK(platform::ReadWholeFile(TEST_CONTENT_URI, text) == platform::PlatformStatus::OUT_OF_MEMORY);
	CHECK(text.empty());
}
#endif
