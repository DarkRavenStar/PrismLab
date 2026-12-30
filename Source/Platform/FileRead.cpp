// Source/Platform/FileRead.cpp
// Whole-file reading (see FileRead.h). Windows opens through the wide API with UTF-8 paths; everything else uses stdio.

#include "Platform/FileRead.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <new>

#include "Platform/ContentURI.h"
#include "Platform/WidePath.h"

#if !PLATFORM_IS_WINDOWS
#include <sys/stat.h>
#endif

namespace
{

	// Size of the chunk used when the stream cannot report its size (a pipe).
	constexpr size_t UNSEEKABLE_CHUNK_BYTES = 1 << 14;

	platform::PlatformStatus StatusFromOpenError(int error)
	{
		switch (error)
		{
			case ENOENT:
			case ENOTDIR: return platform::PlatformStatus::NOT_FOUND;
			case EACCES:
			case EPERM:
			case EISDIR: return platform::PlatformStatus::PERMISSION_DENIED;
			default: return platform::PlatformStatus::IO_ERROR;
		}
	}

	// Opens for binary reading; null with errno set (EINVAL for a path that is not valid UTF-8) on failure.
	std::FILE* OpenForRead(const char* path)
	{
#if PLATFORM_IS_WINDOWS
		std::wstring widePath;

		if (!platform::detail::ConvertUTF8ToWidePath(path, widePath))
		{
			errno = EINVAL;

			return nullptr;
		}

		return _wfopen(widePath.c_str(), L"rb");
#else
		return std::fopen(path, "rb");
#endif
	}

	// Size in bytes; false when the stream cannot seek, in which case the caller reads in chunks.
	bool GetFileSize(std::FILE* file, u64& size)
	{
#if PLATFORM_IS_WINDOWS
		if (_fseeki64(file, 0, SEEK_END) != 0)
		{
			return false;
		}

		const long long end = _ftelli64(file);

		if (end < 0)
		{
			return false;
		}

		const bool isRewound = _fseeki64(file, 0, SEEK_SET) == 0;

		if (!isRewound)
		{
			return false;
		}
#else
		if (fseeko(file, 0, SEEK_END) != 0)
		{
			return false;
		}

		const off_t end = ftello(file);

		if (end < 0)
		{
			return false;
		}

		const bool isRewound = fseeko(file, 0, SEEK_SET) == 0;

		if (!isRewound)
		{
			return false;
		}
#endif
		size = static_cast<u64>(end);

		return true;
	}

	// What the content:// append callback writes through: the destination, its accessors and the running total.
	template <typename Destination, typename ResizeFunction, typename DataFunction>
	struct AppendState
	{
		Destination* m_Destination = nullptr;
		ResizeFunction* m_Resize = nullptr;
		DataFunction* m_Data = nullptr;
		u64 m_Total = 0;
		bool m_IsOutOfMemory = false;
	};

	// The content:// form of ReadInto: the registered handler supplies the bytes. `destination` is already empty.
	template <typename Destination, typename ResizeFunction, typename DataFunction>
	platform::PlatformStatus ReadContentURIInto
	(
		const char* uri,
		Destination& destination,
		ResizeFunction Resize,
		DataFunction Data
	)
	{
		const platform::ContentURIHandler handler = platform::GetContentURIHandler();

		if (handler.m_Read == nullptr)
		{
			return platform::PlatformStatus::NOT_SUPPORTED;
		}

		using AppendContext = AppendState<Destination, ResizeFunction, DataFunction>;

		AppendContext context
		{
			.m_Destination = &destination,
			.m_Resize = &Resize,
			.m_Data = &Data,
		};

		const platform::ContentURIAppendFn append = [](void* opaque, const u8* bytes, u64 count)
		{
			AppendContext& target = *static_cast<AppendContext*>(opaque);

			if (target.m_IsOutOfMemory)
			{
				return false;
			}

			if (count == 0)
			{
				return true;
			}

			if (!(*target.m_Resize)(*target.m_Destination, target.m_Total + count))
			{
				target.m_IsOutOfMemory = true;

				return false;
			}

			std::memcpy((*target.m_Data)(*target.m_Destination) + target.m_Total, bytes, static_cast<size_t>(count));

			target.m_Total += count;

			return true;
		};

		platform::PlatformStatus status = handler.m_Read(uri, handler.m_UserData, append, &context);

		// A refused append means a partial content, whatever the handler reports.
		if (context.m_IsOutOfMemory)
		{
			status = platform::PlatformStatus::OUT_OF_MEMORY;
		}

		if (status != platform::PlatformStatus::OK)
		{
			Resize(destination, 0);
		}

		return status;
	}

	// Wraps `Resize` so that a size above `maximumBytes` is refused (false) before the destination allocates anything.
	template <typename Destination, typename ResizeFunction>
	auto WithMaximumBytes(ResizeFunction Resize, u64 maximumBytes)
	{
		return [Resize, maximumBytes](Destination& destination, u64 count) -> bool
		{
			if (count > maximumBytes)
			{
				return false;
			}

			return Resize(destination, count);
		};
	}

	// Reads a file of known `size` in one call. OUT_OF_MEMORY when the destination cannot hold it, IO_ERROR on a short read.
	template <typename Destination, typename ResizeFunction, typename DataFunction>
	platform::PlatformStatus ReadSizedFile
	(
		std::FILE* file,
		Destination& destination,
		u64 size,
		ResizeFunction Resize,
		DataFunction Data
	)
	{
		const bool isResized = Resize(destination, size);

		if (!isResized)
		{
			return platform::PlatformStatus::OUT_OF_MEMORY;
		}

		const size_t bytesRead = std::fread(Data(destination), 1, static_cast<size_t>(size), file);

		if (bytesRead != size)
		{
			return platform::PlatformStatus::IO_ERROR; // a short read is not a whole file
		}

		return platform::PlatformStatus::OK;
	}

	// Reads a file of unknown size chunk by chunk (files under /proc and /sys, pipes).
	template <typename Destination, typename ResizeFunction, typename DataFunction>
	platform::PlatformStatus ReadInChunks(std::FILE* file, Destination& destination, ResizeFunction Resize, DataFunction Data)
	{
		// fread returns 0 at the end of the file and on an error alike, so ferror decides which it was.
		u8 chunk[UNSEEKABLE_CHUNK_BYTES];
		u64 total = 0;

		for (;;)
		{
			const size_t count = std::fread(chunk, 1, sizeof chunk, file);

			if (count == 0)
			{
				break;
			}

			const bool isResized = Resize(destination, total + count);

			if (!isResized)
			{
				return platform::PlatformStatus::OUT_OF_MEMORY;
			}

			std::memcpy(Data(destination) + total, chunk, count);
			total += count;
		}

		const bool hasStreamError = std::ferror(file) != 0;

		return hasStreamError ? platform::PlatformStatus::IO_ERROR : platform::PlatformStatus::OK;
	}

	// `Resize(destination, count)` makes the destination hold `count` bytes (false when it cannot); `Data(destination)` is
	// its storage. One body for the three destination types, so the read loop exists once.
	// A file or content above `maximumBytes` ends with OUT_OF_MEMORY and an empty destination.
	template <typename Destination, typename ResizeFunction, typename DataFunction>
	platform::PlatformStatus ReadInto
	(
		const char* path,
		Destination& destination,
		u64 maximumBytes,
		ResizeFunction Resize,
		DataFunction Data
	)
	{
		Resize(destination, 0);
		const auto LimitedResize = WithMaximumBytes<Destination>(Resize, maximumBytes);

		if (path == nullptr || path[0] == '\0')
		{
			return platform::PlatformStatus::INVALID_ARGUMENT;
		}

		if (platform::IsContentURI(path))
		{
			return ReadContentURIInto(path, destination, LimitedResize, Data);
		}

		errno = 0;
		std::FILE* file = OpenForRead(path);

		if (file == nullptr)
		{
			return errno == EINVAL ? platform::PlatformStatus::INVALID_ARGUMENT : StatusFromOpenError(errno);
		}
#if !PLATFORM_IS_WINDOWS
		// POSIX fopen succeeds on a folder and then reports an absurd size; a folder is not a file that can be read.
		struct stat fileInfo;

		const bool hasFileInfo = fstat(fileno(file), &fileInfo) == 0;
		bool isDirectory = false;

		if (hasFileInfo)
		{
			isDirectory = S_ISDIR(fileInfo.st_mode);
		}

		if (isDirectory)
		{
			std::fclose(file);

			return platform::PlatformStatus::PERMISSION_DENIED;
		}
#endif
		u64 size = 0;
		const bool hasSize = GetFileSize(file, size);
		// A size of 0 is not trusted: files under /proc and /sys report 0 and still hold content.
		// They take the chunked path; an empty regular file takes it too and ends with the same empty result.
		const bool isSizeTrusted = hasSize && size > 0;
		platform::PlatformStatus status = platform::PlatformStatus::OK;

		if (isSizeTrusted)
		{
			status = ReadSizedFile(file, destination, size, LimitedResize, Data);
		}
		else
		{
			status = ReadInChunks(file, destination, LimitedResize, Data);
		}

		std::fclose(file);

		if (status != platform::PlatformStatus::OK)
		{
			Resize(destination, 0);
		}

		return status;
	}
} // namespace

namespace platform
{
	platform::PlatformStatus ReadWholeFile(const char* path, core::Array<u8>& bytes, u64 maximumBytes)
	{
		return ReadInto
		(
			path,
			bytes,
			maximumBytes,
			[](core::Array<u8>& array, u64 count)
			{
				// A stream of unknown size grows chunk by chunk and SetCount reserves exactly what it is asked for, so a
				// partly filled array doubles its capacity here instead of being copied once per chunk.
				if (array.m_Count > 0 && count > array.m_Capacity)
				{
					const u64 doubled = array.m_Capacity * 2;

					if (!core::Reserve(array, count > doubled ? count : doubled))
					{
						return false;
					}
				}

				return core::SetCount(array, count);
			},
			[](core::Array<u8>& array)
			{
				return array.m_Items;
			}
		);
	}

	platform::PlatformStatus ReadWholeFile(const char* path, std::vector<u8>& bytes, u64 maximumBytes)
	{
		return ReadInto
		(
			path,
			bytes,
			maximumBytes,
			[](std::vector<u8>& vector, u64 count)
			{
				if (count > vector.max_size())
				{
					return false;
				}

#if defined(__cpp_exceptions)
				try
				{
					vector.resize(static_cast<size_t>(count));
				}
				catch (const std::bad_alloc&)
				{
					return false;
				}
#else
				vector.resize(static_cast<size_t>(count));
#endif

				return true;
			},
			[](std::vector<u8>& vector)
			{
				return vector.data();
			}
		);
	}

	platform::PlatformStatus ReadWholeFile(const char* path, std::string& text, u64 maximumBytes)
	{
		return ReadInto
		(
			path,
			text,
			maximumBytes,
			[](std::string& string, u64 count)
			{
				if (count > string.max_size())
				{
					return false;
				}

#if defined(__cpp_exceptions)
				try
				{
					string.resize(static_cast<size_t>(count));
				}
				catch (const std::bad_alloc&)
				{
					return false;
				}
#else
				string.resize(static_cast<size_t>(count));
#endif

				return true;
			},
			[](std::string& string)
			{
				return reinterpret_cast<u8*>(string.data());
			}
		);
	}
} // namespace platform
