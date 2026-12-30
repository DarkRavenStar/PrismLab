// Tools/Common/FastWalk.h
// Lists every regular file below some folders together with its size and last-write time.
//
// How it works:
//   - Size and time are taken from the directory listing itself: no per-file open, no per-file stat.
//   - Every directory is one task of a small worker pool, so a deep folder is listed by several cores at once.
//
// Windows:
//   - FindFirstFileExW with FindExInfoBasic (no short names) and FIND_FIRST_EX_LARGE_FETCH (one big directory read).
//   - These fill WIN32_FIND_DATAW with everything a cache key needs.
//
// Elsewhere: std::filesystem's directory iterator.
//
// Paths:
//   - In and out they are UTF-8 on every platform.
//   - The walk works on UTF-16 names on Windows.
//
// Header-only.

#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iterator>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "FastRead.h"

namespace toolscommon
{
	// 100 ns FILETIME ticks to nanoseconds
	constexpr std::uint64_t NANOSECONDS_PER_FILETIME_TICK = 100;
	// A walk gains nothing from more listing threads than this: a directory listing is a short system call, and every extra
	// thread costs its start-up.
	constexpr unsigned WALK_WORKERS_MAX = 8;

	// Whether `path` names a folder: one attribute query on Windows (std::filesystem opens the folder to ask), a stat elsewhere.
	inline bool IsDirectory(const std::filesystem::path& path)
	{
#ifdef _WIN32
		const DWORD attributes = GetFileAttributesW(path.c_str());

		return attributes != INVALID_FILE_ATTRIBUTES &&
			(attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
#else
		std::error_code ignored;

		return std::filesystem::is_directory(path, ignored);
#endif
	}

	// Whether `path` names an existing file that is not a folder.
	inline bool IsFile(const std::filesystem::path& path)
	{
#ifdef _WIN32
		const DWORD attributes = GetFileAttributesW(path.c_str());

		return attributes != INVALID_FILE_ATTRIBUTES &&
			(attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
#else
		std::error_code ignored;

		return std::filesystem::is_regular_file(path, ignored);
#endif
	}

	// One regular file found by WalkFolders.
	struct WalkedEntry
	{
		std::uint32_t m_Top = 0; // index of the folder of `tops` it lies below
		std::string m_Path; // UTF-8, forward slashes, from the root
		std::uint64_t m_Size = 0; // bytes
		// last-write time in nanoseconds (an epoch of the platform: only equal / different is meaningful)
		std::uint64_t m_MtimeNs = 0;
	};

	namespace detail
	{
		// A directory still to list: its place in the walk and where it is on disk.
		struct WalkTask
		{
			std::uint32_t m_Top = 0;
			std::string m_Prefix; // UTF-8 path from the root, "" or ending in '/'
#ifdef _WIN32
			std::wstring m_Directory; // UTF-16, no trailing separator
#else
			std::filesystem::path m_Directory;
#endif
		};

#ifdef _WIN32
		constexpr std::uint64_t HIGH_DWORD_SHIFT = 32;

		inline std::uint64_t Combine(DWORD high, DWORD low)
		{
			return (static_cast<std::uint64_t>(high) << HIGH_DWORD_SHIFT) | low;
		}

		// A file that is a link: its size and time are those of what it names (the walk lists a link to a file as that file).
		inline bool ReadLinkedFile(const std::wstring& path, std::uint64_t& size, std::uint64_t& mtimeNs)
		{
			WIN32_FILE_ATTRIBUTE_DATA data = {};

			const bool isQueried = GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data) != 0;

			if (!isQueried || (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
			{
				return false;
			}

			size = Combine(data.nFileSizeHigh, data.nFileSizeLow);
			mtimeNs = Combine(data.ftLastWriteTime.dwHighDateTime, data.ftLastWriteTime.dwLowDateTime) *
				NANOSECONDS_PER_FILETIME_TICK;

			return true;
		}

		// Lists one directory: its files into `files`, its folders as tasks into `folders`. A linked folder (symlink, junction)
		// is not entered, like std::filesystem's recursive iterator.
		inline bool ListDirectory
		(
			const WalkTask& task,
			std::vector<WalkedEntry>& files,
			std::vector<WalkTask>& folders,
			std::string& error
		)
		{
			const std::wstring pattern = task.m_Directory + L"\\*";
			WIN32_FIND_DATAW data;
			const HANDLE find = FindFirstFileExW
			(
				pattern.c_str(),
				FindExInfoBasic,
				&data,
				FindExSearchNameMatch,
				nullptr,
				FIND_FIRST_EX_LARGE_FETCH
			);

			if (find == INVALID_HANDLE_VALUE)
			{
				error = "cannot list " + WideToUTF8(task.m_Directory.data(), task.m_Directory.size()) + ": Windows error " +
					std::to_string(GetLastError());

				return false;
			}

			do
			{
				const std::wstring_view name(data.cFileName);

				if (name == L"." || name == L"..")
				{
					continue;
				}

				const bool isLink = (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
				const std::string utf8 = WideToUTF8(name.data(), name.size());

				if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
				{
					if (!isLink)
					{
						folders.push_back
						(
							{
								task.m_Top,
								task.m_Prefix + utf8 + "/",
								task.m_Directory + L"\\" + std::wstring(name),
							}
						);
					}

					continue;
				}

				std::uint64_t size = Combine(data.nFileSizeHigh, data.nFileSizeLow);
				std::uint64_t mtimeNs = Combine(data.ftLastWriteTime.dwHighDateTime, data.ftLastWriteTime.dwLowDateTime) *
					NANOSECONDS_PER_FILETIME_TICK;

				const bool isEntryKnown =
					isLink ? ReadLinkedFile(task.m_Directory + L"\\" + std::wstring(name), size, mtimeNs) : true;

				if (isEntryKnown)
				{
					files.push_back({ task.m_Top, task.m_Prefix + utf8, size, mtimeNs });
				}
			} while (FindNextFileW(find, &data) != 0);

			const DWORD last = GetLastError();
			FindClose(find);

			if (last != ERROR_NO_MORE_FILES)
			{
				error = "cannot list " + WideToUTF8(task.m_Directory.data(), task.m_Directory.size()) + ": Windows error " +
					std::to_string(last);

				return false;
			}

			return true;
		}
#else
		inline bool ListDirectory
		(
			const WalkTask& task,
			std::vector<WalkedEntry>& files,
			std::vector<WalkTask>& folders,
			std::string& error
		)
		{
			std::error_code code;
			std::filesystem::directory_iterator it(task.m_Directory, code);

			for (const std::filesystem::directory_iterator end; !code && it != end; it.increment(code))
			{
				std::error_code entryCode;
				const std::u8string name8 = it->path().filename().u8string();
				const std::string name(name8.begin(), name8.end());

				if (it->is_directory(entryCode))
				{
					if (!it->is_symlink(entryCode))
					{
						folders.push_back({ task.m_Top, task.m_Prefix + name + "/", it->path() });
					}

					continue;
				}

				if (!it->is_regular_file(entryCode))
				{
					continue;
				}

				std::error_code sizeCode;
				std::error_code timeCode;
				const std::uintmax_t size = it->file_size(sizeCode);
				const auto time =
					std::chrono::duration_cast<std::chrono::nanoseconds>(it->last_write_time(timeCode).time_since_epoch());

				files.push_back
				(
					{
						task.m_Top,
						task.m_Prefix + name,
						sizeCode ? 0 : static_cast<std::uint64_t>(size),
						timeCode ? 0 : static_cast<std::uint64_t>(time.count()),
					}
				);
			}

			if (code)
			{
				error = "cannot list " + task.m_Directory.string() + ": " + code.message();

				return false;
			}

			return true;
		}
#endif

		// The directories to list, shared by the workers; the walk is over when none is pending and none is being listed.
		struct WalkQueue
		{
			std::mutex m_Mutex;
			std::condition_variable m_Wake;
			std::vector<WalkTask> m_Pending;
			std::size_t m_Active = 0;
			std::string m_Error; // the first failure; once set, the workers stop
		};

		inline void WalkWorker(WalkQueue& queue, std::vector<WalkedEntry>& files)
		{
			std::vector<WalkTask> folders;

			for (;;)
			{
				WalkTask task;

				{
					std::unique_lock<std::mutex> lock(queue.m_Mutex);
					queue.m_Wake.wait
					(
						lock,
						[&]
						{
							const bool hasPending = !queue.m_Pending.empty();
							const bool isIdle = queue.m_Active == 0;
							const bool hasError = !queue.m_Error.empty();

							return hasPending || isIdle || hasError;
						}
					);

					const bool isPendingEmpty = queue.m_Pending.empty();
					const bool hasWalkError = !queue.m_Error.empty();

					if (isPendingEmpty || hasWalkError)
					{
						// the walk is over (or failed): wake the others to leave too
						queue.m_Wake.notify_all();

						return;
					}

					task = std::move(queue.m_Pending.back());
					queue.m_Pending.pop_back();
					++queue.m_Active;
				}

				folders.clear();
				std::string error;
				const bool isListed = ListDirectory(task, files, folders, error);

				{
					const std::lock_guard<std::mutex> lock(queue.m_Mutex);
					--queue.m_Active;

					const bool isErrorEmpty = queue.m_Error.empty();

					if (!isListed && isErrorEmpty)
					{
						queue.m_Error = std::move(error);
					}

					for (WalkTask& folder : folders)
					{
						queue.m_Pending.push_back(std::move(folder));
					}
				}

				queue.m_Wake.notify_all();
			}
		}
	} // namespace detail

	// Lists the regular files below root/tops[i] for every i (a top is a UTF-8 path below the root with forward slashes, "" for the
	// root itself; it must exist) into `entries`, in no particular order. `workers` 0: as many as WALK_WORKERS_MAX and the cores
	// allow. False with `error` set when a folder cannot be listed.
	inline bool WalkFolders
	(
		const std::filesystem::path& root,
		const std::vector<std::string>& tops,
		unsigned workers,
		std::vector<WalkedEntry>& entries,
		std::string& error
	)
	{
		detail::WalkQueue queue;

		for (std::size_t i = 0; i < tops.size(); ++i)
		{
			detail::WalkTask task;
			task.m_Top = static_cast<std::uint32_t>(i);
			task.m_Prefix = tops[i].empty() ? std::string() : tops[i] + "/";
			const std::filesystem::path directory = root / std::filesystem::path(std::u8string(tops[i].begin(), tops[i].end()));
#ifdef _WIN32
			task.m_Directory = std::filesystem::path(directory).make_preferred().native();

			while (task.m_Directory.size() > 1)
			{
				const wchar_t lastCharacter = task.m_Directory.back();
				const wchar_t previousCharacter = task.m_Directory[task.m_Directory.size() - 2];

				if (lastCharacter != L'\\' || previousCharacter == L':')
				{
					break;
				}

				task.m_Directory.pop_back();
			}
#else
			task.m_Directory = directory;
#endif
			queue.m_Pending.push_back(std::move(task));
		}

		const unsigned count =
			workers != 0
				? workers
				: std::min(WALK_WORKERS_MAX, std::max(1u, std::thread::hardware_concurrency()));

		std::vector<std::vector<WalkedEntry>> found(count);
		std::vector<std::thread> threads;

		for (unsigned w = 1; w < count; ++w)
		{
			threads.emplace_back(detail::WalkWorker, std::ref(queue), std::ref(found[w]));
		}

		detail::WalkWorker(queue, found[0]);

		for (std::thread& thread : threads)
		{
			thread.join();
		}

		if (!queue.m_Error.empty())
		{
			error = queue.m_Error;

			return false;
		}

		std::size_t total = 0;

		for (const std::vector<WalkedEntry>& part : found)
		{
			total += part.size();
		}

		entries.reserve(entries.size() + total);

		for (std::vector<WalkedEntry>& part : found)
		{
			std::move(part.begin(), part.end(), std::back_inserter(entries));
		}

		return true;
	}
} // namespace toolscommon
