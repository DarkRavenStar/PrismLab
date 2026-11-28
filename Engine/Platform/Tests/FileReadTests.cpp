// Engine/Platform/Tests/FileReadTests.cpp
// Tests for platform::ReadWholeFile and the string_view overload of WriteFileAtomically, on the real file system.
// The folder name holds a non-ASCII character on purpose: on Windows a plain fopen reads the UTF-8 path in the ANSI code
// page and cannot reach it, while the wide API can (the bug these tests pin down).
// Paradigm: DOD. Plain TEST_CASEs over files in a folder under the system temp directory.
#include <filesystem>
#include <string>
#include <vector>

#include "doctest/doctest.h"

#include "Platform/FileRead.h"
#include "Platform/FileWrite.h"

#if PLATFORM_HAS_LINUX_KERNEL
#include <cstdio>
#include <thread>

#include <sys/stat.h>
#endif

namespace
{
	// "prismlab_" + u-umlaut + "_test" as UTF-8 bytes (written as escapes so the source file stays ASCII).
	constexpr const char* NON_ASCII_FOLDER_NAME = "prismlab_read_\xC3\xBC_\xE6\x97\xA5_test";

	struct ReadTestFolder
	{
		std::filesystem::path m_Path;

		explicit ReadTestFolder(const char* utf8Name)
		{
			m_Path = std::filesystem::temp_directory_path() /
				std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(utf8Name)));
			std::error_code ignored;
			std::filesystem::remove_all(m_Path, ignored);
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
		std::string FileUtf8(const char* name) const
		{
			const std::u8string path = (m_Path / name).u8string();
			return std::string(path.begin(), path.end());
		}
	};

#if PLATFORM_HAS_LINUX_KERNEL
	constexpr size_t PIPE_TEST_BYTES = 1024 * 1024; // 64 read chunks
	constexpr u32 MOST_PIPE_ALLOCATIONS = 16;       // doubling needs fewer, one growth per chunk needs about 64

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
	const std::string path = folder.FileUtf8("round_trip.txt");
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

TEST_CASE("ReadWholeFile reads an empty file and a file larger than one read chunk")
{
	ReadTestFolder folder(NON_ASCII_FOLDER_NAME);
	const std::string emptyPath = folder.FileUtf8("empty.bin");
	REQUIRE(platform::WriteFileAtomically(emptyPath.c_str(), std::string_view()) == platform::PlatformStatus::OK);
	std::vector<u8> bytes = { 1, 2, 3 };
	CHECK(platform::ReadWholeFile(emptyPath.c_str(), bytes) == platform::PlatformStatus::OK);
	CHECK(bytes.empty());

	std::vector<u8> big(100000);
	for (size_t i = 0; i < big.size(); ++i)
	{
		big[i] = static_cast<u8>(i * 31u);
	}
	const std::string bigPath = folder.FileUtf8("big.bin");
	REQUIRE(platform::WriteFileAtomically(bigPath.c_str(), big) == platform::PlatformStatus::OK);
	std::vector<u8> readBack;
	CHECK(platform::ReadWholeFile(bigPath.c_str(), readBack) == platform::PlatformStatus::OK);
	CHECK(readBack == big);
}

TEST_CASE("ReadWholeFile reports a missing file, a folder and a bad path, and leaves the buffer empty")
{
	ReadTestFolder folder(NON_ASCII_FOLDER_NAME);
	std::string text = "stale";
	CHECK(platform::ReadWholeFile(folder.FileUtf8("missing.txt").c_str(), text) == platform::PlatformStatus::NOT_FOUND);
	CHECK(text.empty());
	CHECK
	(
		platform::ReadWholeFile(folder.FileUtf8("no_folder/missing.txt").c_str(), text) ==
		platform::PlatformStatus::NOT_FOUND
	);
	CHECK(platform::ReadWholeFile("", text) == platform::PlatformStatus::INVALID_ARGUMENT);
	CHECK(platform::ReadWholeFile(nullptr, text) == platform::PlatformStatus::INVALID_ARGUMENT);
	// A folder opens on some platforms and fails on others; it must never report OK with a bogus file.
	CHECK(platform::ReadWholeFile(folder.FileUtf8("").c_str(), text) != platform::PlatformStatus::OK);
}

#if PLATFORM_HAS_LINUX_KERNEL
TEST_CASE("ReadWholeFile grows an array geometrically while reading a pipe (Linux)")
{
	ReadTestFolder folder("prismlab_read_pipe");
	const std::string path = folder.FileUtf8("pipe");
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
