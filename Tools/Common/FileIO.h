// Tools/Common/FileIO.h
// The file helpers metagen and codeformat share: read a whole file or stream, write a file, write only when the bytes differ.
// Header-only, no engine dependency (the tools build without the engine). Paths are as the C runtime takes them.

#pragma once

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace toolscommon
{
	// Number of this process; part of a temp file name, so two tools running at once never share one.
	inline unsigned long CurrentProcessID()
	{
#ifdef _WIN32
		return static_cast<unsigned long>(_getpid());
#else
		return static_cast<unsigned long>(getpid());
#endif
	}

	// Size of one read when the stream has no size (a pipe).
	constexpr std::size_t READ_CHUNK_BYTES = 1 << 16;

	// Reads a stream to its end; false on a read error (fread returns 0 at the end and on an error alike, ferror tells them apart).
	inline bool ReadStream(std::FILE* file, std::string& out)
	{
		out.clear();
		char buffer[READ_CHUNK_BYTES];
		std::size_t got = 0;

		while ((got = std::fread(buffer, 1, sizeof(buffer), file)) > 0)
		{
			out.append(buffer, got);
		}

		return !std::ferror(file);
	}

	inline bool ReadFileContents(const std::string& path, std::string& out)
	{
		std::FILE* file = std::fopen(path.c_str(), "rb");

		if (file == nullptr)
		{
			return false;
		}

		const bool isRead = ReadStream(file, out);
		std::fclose(file);

		return isRead;
	}

	// Writes `data` into the open file and closes it; false when a byte did not arrive.
	inline bool WriteAndClose(std::FILE* file, std::string_view data)
	{
		const std::size_t writtenCount = data.empty() ? 0 : std::fwrite(data.data(), 1, data.size(), file);
		const bool isWritten = writtenCount == data.size();
		const bool isClosed = std::fclose(file) == 0;

		return isClosed && isWritten;
	}

	// Replaces the file's bytes in one step: they go to a temporary file beside it which is then renamed over it, so a killed
	// process or a full disk leaves the old file whole. A link is followed to the file it names; permissions are kept; a
	// file that cannot be opened for writing stays as it is. Something that exists and is no regular file (a device, a pipe)
	// is written directly. Further hard links to the old file keep the old bytes.
	inline bool WriteFileContents(const std::string& path, std::string_view data)
	{
		std::error_code error;
		std::filesystem::path target(path);

		if (std::filesystem::is_symlink(target, error))
		{
			target = std::filesystem::canonical(target, error);

			if (error)
			{
				return false;
			}
		}

		const std::filesystem::file_status status = std::filesystem::status(target, error);
		const bool isExisting = std::filesystem::exists(status);

		const bool isRegularFile = std::filesystem::is_regular_file(status);

		if (isExisting && !isRegularFile)
		{
			std::FILE* device = std::fopen(target.string().c_str(), "wb");

			if (device == nullptr)
			{
				return false;
			}

			return WriteAndClose(device, data);
		}

		if (isExisting)
		{
			std::FILE* writable = std::fopen(target.string().c_str(), "r+b");

			if (writable == nullptr)
			{
				return false;
			}

			std::fclose(writable);
		}

		static std::atomic<unsigned> counter{ 0 };
		std::filesystem::path temporary = target;
		temporary += "." + std::to_string(CurrentProcessID()) + "-" + std::to_string(counter.fetch_add(1)) + ".tmp";
		std::FILE* file = std::fopen(temporary.string().c_str(), "wb");

		if (file == nullptr)
		{
			return false;
		}

		bool isReplaced = WriteAndClose(file, data);

		if (isReplaced && isExisting)
		{
			std::filesystem::permissions(temporary, status.permissions(), error);
			isReplaced = !error;
		}

		if (isReplaced)
		{
			std::filesystem::rename(temporary, target, error);
			isReplaced = !error;
		}

		if (!isReplaced)
		{
			std::filesystem::remove(temporary, error);
		}

		return isReplaced;
	}

	// Writes only when the bytes differ, so the build system recompiles nothing spuriously. Returns 1 written (or stale in a
	// check-only run), 0 unchanged, -1 error.
	inline int WriteIfChanged(const std::string& path, std::string_view data, bool isCheckOnly)
	{
		std::string old;

		const bool isOldRead = ReadFileContents(path, old);

		if (isOldRead && old == data)
		{
			return 0;
		}

		if (isCheckOnly)
		{
			return 1;
		}

		return WriteFileContents(path, data) ? 1 : -1;
	}
} // namespace toolscommon
