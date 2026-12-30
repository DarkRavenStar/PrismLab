// Source/Platform/Tests/FileWatcherTests.cpp
// File watcher against a real folder under the system temp directory: create, modify, rename, delete, new sub-folders,
// non-recursive mode, polling from a job, and the pure collapse step. Changes arrive asynchronously, so each test polls
// until the expected change shows up or a generous limit passes; it never asserts on how long that takes.

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "doctest/doctest.h"

#include "TestFolders.h"

#include "Jobs/JobSystem.h"
#include "Platform/FileWatcher.h"
#include "Test/TestSkip.h" // IWYU pragma: keep, used outside Windows

#if PLATFORM_HAS_LINUX_KERNEL
#include <unistd.h>
#endif

namespace
{
#if PLATFORM_IS_WINDOWS
	struct FailingWatcherAllocator
	{
		bool m_Fail = false;
		core::Allocator m_Parent = core::HeapAllocator();
	};

	const core::AllocatorFunctions FAILING_WATCHER_ALLOCATOR_FUNCTIONS
	{
		.m_Allocate = [](void* context, u64 size, u64 alignment) -> void*
		{
			auto& state = *static_cast<FailingWatcherAllocator*>(context);

			return state.m_Fail ? nullptr : core::Allocate(state.m_Parent, size, alignment);
		},
		.m_Resize = [](void* context, void* memory, u64 oldSize, u64 newSize, u64 alignment)
		{
			auto& state = *static_cast<FailingWatcherAllocator*>(context);

			if (state.m_Fail)
			{
				return false;
			}

			return core::Resize(state.m_Parent, memory, oldSize, newSize, alignment);
		},
		.m_Free = [](void* context, void* memory, u64 size, u64 alignment)
		{
			core::Free(static_cast<FailingWatcherAllocator*>(context)->m_Parent, memory, size, alignment);
		},
	};
#endif
	constexpr std::chrono::milliseconds POLL_INTERVAL{ 5 };
	constexpr std::chrono::seconds EVENT_TIMEOUT{ 10 };
	// for tests that check something does NOT arrive
	constexpr std::chrono::milliseconds QUIET_PERIOD
	{
		200,
	};
#if PLATFORM_HAS_LINUX_KERNEL
	// the overflow test creates one file per queue slot
	constexpr u32 MAXIMUM_TESTED_QUEUE_LIMIT = 100000;
#endif

	struct RecordedChange
	{
		platform::FileChangeType m_Type;
		std::string m_Path;
	};

	struct WatchedFolder
	{
		std::filesystem::path m_Path;
		platform::FileWatcher m_Watcher;
		std::vector<RecordedChange> m_Seen;

		WatchedFolder(const char* name, bool isRecursive)
		{
			m_Path = platform_test::MakeUniqueTemporaryFolder(name);
			std::error_code ignored;
			std::filesystem::remove_all(m_Path, ignored);
			std::filesystem::create_directories(m_Path);
			platform::FileWatcherDesc desc;
			const std::string root = m_Path.generic_string();
			desc.m_RootDirectory = root.c_str();
			desc.m_IsRecursive = isRecursive;
			REQUIRE(platform::CreateFileWatcher(desc, m_Watcher) == platform::PlatformStatus::OK);
		}

		~WatchedFolder()
		{
			platform::DestroyFileWatcher(m_Watcher);
			std::error_code ignored;
			std::filesystem::remove_all(m_Path, ignored);
		}

		WatchedFolder(const WatchedFolder&) = delete;
		WatchedFolder& operator=(const WatchedFolder&) = delete;

		void WriteFile(const char* relativePath, const std::string& contents) const
		{
			const std::filesystem::path full = m_Path / relativePath;
			// A path-based stream opens the wide path on Windows; `full.string()` would be read in the ANSI code
			// page.
			std::ofstream file(full, std::ios::binary);
			REQUIRE(file.is_open());
			file.write(contents.data(), static_cast<std::streamsize>(contents.size()));
		}

		void PollOnce()
		{
			platform::FileChangeBatch batch;
			REQUIRE(platform::PollFileWatcher(m_Watcher, batch) == platform::PlatformStatus::OK);

			for (u32 i = 0; i < batch.m_Count; ++i)
			{
				CHECK(batch.m_Changes[i].m_PathLength == std::char_traits<char>::length(batch.m_Changes[i].m_RelativePath));

				m_Seen.push_back({ .m_Type = batch.m_Changes[i].m_Type, .m_Path = batch.m_Changes[i].m_RelativePath });
			}
		}

		bool HasSeen(platform::FileChangeType type, const char* path) const
		{
			for (const RecordedChange& change : m_Seen)
			{
				if (change.m_Type == type && change.m_Path == path)
				{
					return true;
				}
			}

			return false;
		}

		bool HasSeenPath(const char* path) const
		{
			for (const RecordedChange& change : m_Seen)
			{
				if (change.m_Path == path)
				{
					return true;
				}
			}

			return false;
		}

		bool WaitFor(platform::FileChangeType type, const char* path)
		{
			const auto deadline = std::chrono::steady_clock::now() + EVENT_TIMEOUT;

			while (!HasSeen(type, path) && std::chrono::steady_clock::now() < deadline)
			{
				PollOnce();
				std::this_thread::sleep_for(POLL_INTERVAL);
			}

			return HasSeen(type, path);
		}

		void PollQuietly()
		{
			const auto deadline = std::chrono::steady_clock::now() + QUIET_PERIOD;

			while (std::chrono::steady_clock::now() < deadline)
			{
				PollOnce();
				std::this_thread::sleep_for(POLL_INTERVAL);
			}
		}
	};

#if PLATFORM_HAS_LINUX_KERNEL
	// Overflows the watcher's event queue: one event per new file and no poll in between. False, with the reason as a
	// message, when the queue limit does not allow that.
	bool FillEventQueue(const WatchedFolder& folder)
	{
		u32 queueLimit = 0;
		std::FILE* limitFile = std::fopen("/proc/sys/fs/inotify/max_queued_events", "rb");

		if (limitFile != nullptr)
		{
			if (std::fscanf(limitFile, "%u", &queueLimit) != 1)
			{
				queueLimit = 0;
			}

			std::fclose(limitFile);
		}

		if (queueLimit == 0 || queueLimit > MAXIMUM_TESTED_QUEUE_LIMIT)
		{
			MESSAGE("skipped: the inotify queue limit is unknown or too large to fill");
			engine::test::MarkTestSkipped();

			return false;
		}

		for (u32 i = 0; i <= queueLimit; ++i)
		{
			folder.WriteFile(("filler" + std::to_string(i)).c_str(), "");
		}

		return true;
	}
#endif
} // namespace

TEST_CASE("file watcher: bad roots are reported")
{
	platform::FileWatcher watcher;
	platform::FileWatcherDesc desc;
	CHECK(platform::CreateFileWatcher(desc, watcher) == platform::PlatformStatus::INVALID_ARGUMENT);

	const std::string missing = (std::filesystem::temp_directory_path() / "prismlab_watcher_no_such_folder").generic_string();

	desc.m_RootDirectory = missing.c_str();
	CHECK(platform::CreateFileWatcher(desc, watcher) == platform::PlatformStatus::NOT_FOUND);
	CHECK(watcher.m_Native == nullptr);

	platform::FileChangeBatch batch;
	CHECK(platform::PollFileWatcher(watcher, batch) == platform::PlatformStatus::INVALID_ARGUMENT);
}

#if PLATFORM_IS_WINDOWS
TEST_CASE("file watcher: allocation failure while consuming events reports overflow on recovery")
{
	const std::filesystem::path path = platform_test::MakeUniqueTemporaryFolder("prismlab_watcher_failure");
	REQUIRE(std::filesystem::create_directories(path));
	FailingWatcherAllocator allocator;
	const std::u8string rootUtf8 = path.generic_u8string();
	const std::string root(rootUtf8.begin(), rootUtf8.end());
	platform::FileWatcher watcher;
	const platform::FileWatcherDesc desc
	{
		.m_RootDirectory = root.c_str(),
		.m_IsRecursive = false,
		.m_Allocator = { .m_Context = &allocator, .m_Functions = &FAILING_WATCHER_ALLOCATOR_FUNCTIONS },
	};

	REQUIRE(platform::CreateFileWatcher(desc, watcher) == platform::PlatformStatus::OK);
	{
		std::ofstream file(path / "change.txt", std::ios::binary);
		REQUIRE(file.is_open());
	}
	allocator.m_Fail = true;
	platform::FileChangeBatch batch;
	platform::PlatformStatus status = platform::PlatformStatus::OK;
	const auto deadline = std::chrono::steady_clock::now() + EVENT_TIMEOUT;

	while (status == platform::PlatformStatus::OK && std::chrono::steady_clock::now() < deadline)
	{
		status = platform::PollFileWatcher(watcher, batch);
		std::this_thread::sleep_for(POLL_INTERVAL);
	}

	CHECK(status == platform::PlatformStatus::OUT_OF_MEMORY);
	allocator.m_Fail = false;
	CHECK(platform::PollFileWatcher(watcher, batch) == platform::PlatformStatus::OK);
	bool sawOverflow = false;

	for (u32 index = 0; index < batch.m_Count; ++index)
	{
		sawOverflow |= batch.m_Changes[index].m_Type == platform::FileChangeType::OVERFLOWED;
	}

	CHECK(sawOverflow);
	platform::DestroyFileWatcher(watcher);
	std::filesystem::remove_all(path);
}
#endif

TEST_CASE("file watcher: create, modify, rename and delete in a real folder")
{
	WatchedFolder folder("prismlab_watcher_basic", true);

	SUBCASE("nothing happened: an empty batch")
	{
		platform::FileChangeBatch batch;
		CHECK(platform::PollFileWatcher(folder.m_Watcher, batch) == platform::PlatformStatus::OK);
		CHECK(batch.m_Count == 0);
	}

	SUBCASE("a file's life")
	{
		folder.WriteFile("a.txt", "one");
		CHECK(folder.WaitFor(platform::FileChangeType::ADDED, "a.txt"));

		folder.m_Seen.clear();
		folder.WriteFile("a.txt", "two, longer");
		CHECK(folder.WaitFor(platform::FileChangeType::MODIFIED, "a.txt"));

		folder.m_Seen.clear();
		std::filesystem::rename(folder.m_Path / "a.txt", folder.m_Path / "b.txt");
		CHECK(folder.WaitFor(platform::FileChangeType::RENAMED_FROM, "a.txt"));
		CHECK(folder.WaitFor(platform::FileChangeType::RENAMED_TO, "b.txt"));

		folder.m_Seen.clear();
		std::filesystem::remove(folder.m_Path / "b.txt");
		CHECK(folder.WaitFor(platform::FileChangeType::REMOVED, "b.txt"));
	}

	SUBCASE("non-ASCII file names arrive as UTF-8")
	{
		const char* name = "caf\xC3\xA9.txt";
		const std::filesystem::path full = folder.m_Path / std::filesystem::path(u8"caf\u00E9.txt");
		std::FILE* file = nullptr;
#if PLATFORM_IS_WINDOWS
		file = _wfopen(full.c_str(), L"wb");
#else
		file = std::fopen(full.c_str(), "wb");
#endif
		REQUIRE(file != nullptr);
		std::fclose(file);
		CHECK(folder.WaitFor(platform::FileChangeType::ADDED, name));
	}
}

TEST_CASE("file watcher: sub-folders are recursive by default, and new ones are picked up")
{
	WatchedFolder folder("prismlab_watcher_recursive", true);
	std::filesystem::create_directories(folder.m_Path / "shaders");
	CHECK(folder.WaitFor(platform::FileChangeType::ADDED, "shaders"));

	SUBCASE("a file in a folder created after the watcher")
	{
		folder.PollQuietly(); // lets the watch on the new folder be set up first
		folder.WriteFile("shaders/pbr.hlsl", "float4 main() {}");
		CHECK(folder.WaitFor(platform::FileChangeType::ADDED, "shaders/pbr.hlsl"));
	}

	SUBCASE("a whole tree created in one go")
	{
		std::filesystem::create_directories(folder.m_Path / "materials" / "metal" / "steel");
		folder.WriteFile("materials/metal/steel/base.json", "{}");
		CHECK(folder.WaitFor(platform::FileChangeType::ADDED, "materials"));
		CHECK(folder.WaitFor(platform::FileChangeType::ADDED, "materials/metal/steel/base.json"));
	}

	SUBCASE("a folder renamed: files report under the new path")
	{
		folder.PollQuietly();
		std::filesystem::rename(folder.m_Path / "shaders", folder.m_Path / "programs");
		CHECK(folder.WaitFor(platform::FileChangeType::RENAMED_TO, "programs"));
		folder.PollQuietly();
		folder.m_Seen.clear();
		folder.WriteFile("programs/new.hlsl", "x");
		CHECK(folder.WaitFor(platform::FileChangeType::ADDED, "programs/new.hlsl"));
	}
}

#if PLATFORM_HAS_LINUX_KERNEL
TEST_CASE("file watcher: folders created during a queue overflow are watched")
{
	WatchedFolder folder("prismlab_watcher_overflow", true);

	if (!FillEventQueue(folder))
	{
		return;
	}

	std::filesystem::create_directories(folder.m_Path / "late");
	REQUIRE(folder.WaitFor(platform::FileChangeType::OVERFLOWED, ""));
	// The later inotify event proves the overflow and all earlier queued events were consumed.
	folder.WriteFile("sentinel.txt", "x");
	REQUIRE(folder.WaitFor(platform::FileChangeType::ADDED, "sentinel.txt"));
	CHECK_FALSE(folder.HasSeenPath("late"));

	folder.m_Seen.clear();
	folder.WriteFile("late/inside.txt", "x");
	CHECK(folder.WaitFor(platform::FileChangeType::ADDED, "late/inside.txt"));
}

TEST_CASE("file watcher: a folder moved out of the root during a queue overflow is no longer watched")
{
	const std::filesystem::path outside = platform_test::MakeUniqueTemporaryFolder("prismlab_watcher_overflow_moved_out");

	std::error_code ignored;
	std::filesystem::remove_all(outside, ignored); // left by an interrupted run
	WatchedFolder folder("prismlab_watcher_overflow_moved", true);
	std::filesystem::create_directories(folder.m_Path / "moved");
	REQUIRE(folder.WaitFor(platform::FileChangeType::ADDED, "moved"));
	folder.PollQuietly(); // lets the watch on the folder be set up first

	if (!FillEventQueue(folder))
	{
		return;
	}

	// its event is dropped: the queue is full
	std::filesystem::rename(folder.m_Path / "moved", outside);

	REQUIRE(folder.WaitFor(platform::FileChangeType::OVERFLOWED, ""));
	folder.PollQuietly();
	folder.m_Seen.clear();

	std::FILE* file = std::fopen((outside / "inside.txt").string().c_str(), "wb");
	REQUIRE(file != nullptr);
	std::fclose(file);
	// inotify orders events on this descriptor, so the later root event fences all events of the moved folder.
	folder.WriteFile("sentinel.txt", "x");
	REQUIRE(folder.WaitFor(platform::FileChangeType::ADDED, "sentinel.txt"));
	CHECK_FALSE(folder.HasSeenPath("moved/inside.txt"));
	std::filesystem::remove_all(outside, ignored);
}

TEST_CASE("file watcher: a queue overflow survives a root that may no longer be read")
{
	if (geteuid() == 0)
	{
		MESSAGE("skipped: the root user may read every folder");
		engine::test::MarkTestSkipped();

		return;
	}

	const char* name = "prismlab_watcher_overflow_unreadable";
	WatchedFolder folder(name, true);

	if (!FillEventQueue(folder))
	{
		return;
	}

	std::filesystem::permissions(folder.m_Path, std::filesystem::perms::none);
	// Every poll requires OK, the one that rescans the root after the overflow included.
	CHECK(folder.WaitFor(platform::FileChangeType::OVERFLOWED, ""));
	std::error_code ignored;
	std::filesystem::permissions(folder.m_Path, std::filesystem::perms::owner_all, ignored);
}

TEST_CASE("file watcher: a folder that becomes readable is watched")
{
	if (geteuid() == 0)
	{
		MESSAGE("skipped: the root user may read every folder");
		engine::test::MarkTestSkipped();

		return;
	}

	const char* name = "prismlab_watcher_readable_later";
	WatchedFolder folder(name, true);
	const std::filesystem::path closed = folder.m_Path / "closed";
	std::filesystem::create_directories(closed);
	std::filesystem::permissions(closed, std::filesystem::perms::none);
	// The folder cannot be read when its creation is polled, so it gets no watch here.
	REQUIRE(folder.WaitFor(platform::FileChangeType::ADDED, "closed"));
	folder.PollQuietly();
	folder.m_Seen.clear();

	std::filesystem::permissions(closed, std::filesystem::perms::owner_all);
	REQUIRE(folder.WaitFor(platform::FileChangeType::MODIFIED, "closed"));
	folder.m_Seen.clear();
	folder.WriteFile("closed/inside.txt", "x");
	CHECK(folder.WaitFor(platform::FileChangeType::ADDED, "closed/inside.txt"));
}

TEST_CASE("file watcher: an unreadable folder is skipped")
{
	if (geteuid() == 0)
	{
		MESSAGE("skipped: the root user may read every folder");
		engine::test::MarkTestSkipped();

		return;
	}

	const std::filesystem::path root = platform_test::MakeUniqueTemporaryFolder("prismlab_watcher_unreadable");

	const std::filesystem::path locked = root / "locked";
	std::error_code ignored;
	// left by an interrupted run
	std::filesystem::permissions(locked, std::filesystem::perms::owner_all, ignored);

	std::filesystem::remove_all(root, ignored);
	std::filesystem::create_directories(locked);
	std::filesystem::permissions(locked, std::filesystem::perms::none);

	platform::FileWatcher watcher;
	platform::FileWatcherDesc desc;
	const std::string rootText = root.generic_string();
	desc.m_RootDirectory = rootText.c_str();
	CHECK(platform::CreateFileWatcher(desc, watcher) == platform::PlatformStatus::OK);

	// A second unreadable folder, created while watching, must not fail the poll either.
	std::filesystem::create_directories(root / "locked_later");
	std::filesystem::permissions(root / "locked_later", std::filesystem::perms::none);
	platform::FileChangeBatch batch;
	CHECK(platform::PollFileWatcher(watcher, batch) == platform::PlatformStatus::OK);
	CHECK(batch.m_Count > 0);

	platform::DestroyFileWatcher(watcher);
	std::filesystem::permissions(locked, std::filesystem::perms::owner_all, ignored);
	std::filesystem::permissions(root / "locked_later", std::filesystem::perms::owner_all, ignored);
	std::filesystem::remove_all(root, ignored);
}
#endif

#if PLATFORM_HAS_LINUX_KERNEL
TEST_CASE("file watcher: recursive setup handles a deep directory tree")
{
	const std::filesystem::path root = platform_test::MakeUniqueTemporaryFolder("prismlab_watcher_deep");

	std::filesystem::create_directories(root);
	std::filesystem::path nested = root;
	std::string relative;

	for (u32 depth = 0; depth < 120; ++depth)
	{
		nested /= "d";
		relative += relative.empty() ? "d" : "/d";
	}

	std::error_code error;
	std::filesystem::create_directories(nested, error);

	if (error)
	{
		MESSAGE("skipped: this filesystem does not allow the nested path");
		engine::test::MarkTestSkipped();

		return;
	}

	platform::FileWatcher watcher;
	platform::FileWatcherDesc desc;
	const std::string rootText = root.generic_string();
	desc.m_RootDirectory = rootText.c_str();
	REQUIRE(platform::CreateFileWatcher(desc, watcher) == platform::PlatformStatus::OK);
	std::FILE* stream = std::fopen((nested / "deep.txt").string().c_str(), "wb");
	REQUIRE(stream != nullptr);
	std::fclose(stream);
	const auto deadline = std::chrono::steady_clock::now() + EVENT_TIMEOUT;
	bool found = false;

	while (!found && std::chrono::steady_clock::now() < deadline)
	{
		platform::FileChangeBatch batch;
		REQUIRE(platform::PollFileWatcher(watcher, batch) == platform::PlatformStatus::OK);

		for (u32 index = 0; index < batch.m_Count; ++index)
		{
			found = found || std::string(batch.m_Changes[index].m_RelativePath) == relative + "/deep.txt";
		}

		std::this_thread::sleep_for(POLL_INTERVAL);
	}

	CHECK(found);
	platform::DestroyFileWatcher(watcher);
	std::error_code ignored;
	std::filesystem::remove_all(root, ignored);
}
#endif

TEST_CASE("file watcher: non-recursive mode ignores sub-folders")
{
	WatchedFolder folder("prismlab_watcher_flat", false);
	std::filesystem::create_directories(folder.m_Path / "inner");
	REQUIRE(folder.WaitFor(platform::FileChangeType::ADDED, "inner"));
	folder.m_Seen.clear();

	folder.WriteFile("inner/hidden.txt", "x");
	folder.WriteFile("top.txt", "x");
	REQUIRE(folder.WaitFor(platform::FileChangeType::ADDED, "top.txt"));
	CHECK_FALSE(folder.HasSeenPath("inner/hidden.txt"));
}

TEST_CASE("file watcher: polled from a job, with no thread of its own")
{
	WatchedFolder folder("prismlab_watcher_jobs", true);
	jobs::JobSystemDesc desc;
	desc.m_WorkerThreadCount = 2;
	jobs::JobSystem jobSystem(desc);
	folder.WriteFile("from_job.txt", "x");

	const auto deadline = std::chrono::steady_clock::now() + EVENT_TIMEOUT;

	while (!folder.HasSeen(platform::FileChangeType::ADDED, "from_job.txt") &&
		std::chrono::steady_clock::now() < deadline)
	{
		jobs::Counter counter;
		WatchedFolder* watched = &folder;
		jobs::Submit
		(
			jobSystem,
			"PollFileWatcher",
			&counter,
			[watched]
			{
				watched->PollOnce();
			}
		);

		jobs::Wait(jobSystem, counter);
		std::this_thread::sleep_for(POLL_INTERVAL);
	}

	CHECK(folder.HasSeen(platform::FileChangeType::ADDED, "from_job.txt"));
}

TEST_CASE("file watcher: collapsing keeps the first of each path and kind, in order")
{
	platform::FileChange changes[] =
	{
		{
			.m_RelativePath = "a",
			.m_PathLength = 1,
			.m_Type = platform::FileChangeType::MODIFIED,
		},
		{
			.m_RelativePath = "b",
			.m_PathLength = 1,
			.m_Type = platform::FileChangeType::MODIFIED,
		},
		{
			.m_RelativePath = "a",
			.m_PathLength = 1,
			.m_Type = platform::FileChangeType::MODIFIED,
		},
		{
			.m_RelativePath = "a",
			.m_PathLength = 1,
			.m_Type = platform::FileChangeType::REMOVED,
		},
		{
			.m_RelativePath = "ab",
			.m_PathLength = 2,
			.m_Type = platform::FileChangeType::MODIFIED,
		},
	};

	platform::FileChangeBatch batch{ .m_Changes = changes, .m_Count = 5 };
	platform::CollapseFileChanges(batch);
	REQUIRE(batch.m_Count == 4);
	CHECK(std::string(batch.m_Changes[0].m_RelativePath) == "a");
	CHECK(std::string(batch.m_Changes[1].m_RelativePath) == "b");
	CHECK(batch.m_Changes[2].m_Type == platform::FileChangeType::REMOVED);
	CHECK(std::string(batch.m_Changes[3].m_RelativePath) == "ab");
}
