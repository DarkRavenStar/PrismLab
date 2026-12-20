// Source/Platform/Assets.cpp
// Path rules and plain-file asset access.

#include "Platform/Assets.h"

#include <cstdio>
#include <cstring>

#include "Platform/PlatformContext.h"
#include "Platform/WidePath.h"

#if PLATFORM_IS_WINDOWS
#include <windows.h>
#elif !PLATFORM_IS_ANDROID && !PLATFORM_IS_HARMONY
#include <sys/stat.h>
#endif

namespace
{
	constexpr u32 MAX_ASSET_PATH_BYTES = 1024;
	constexpr u64 MAX_WHOLE_ASSET_BYTES = 1ull << 30; // ReadWholeAsset refuses anything above 1 GiB
	[[maybe_unused]] constexpr u32 WIDE_PATH_CAPACITY = 1024;

#if !PLATFORM_IS_ANDROID && !PLATFORM_IS_HARMONY
	// Plain-file back end (Windows, Linux, anything else). Paths are UTF-8; Windows converts them for the wide API.
	std::FILE* OpenFileForRead(const char* path)
	{
#if PLATFORM_IS_WINDOWS
		wchar_t widePath[WIDE_PATH_CAPACITY];

		if (!platform::detail::ConvertUTF8ToWidePath(path, widePath, static_cast<int>(WIDE_PATH_CAPACITY)))
		{
			return nullptr;
		}

		return _wfopen(widePath, L"rb");
#else
		return std::fopen(path, "rb");
#endif
	}

	bool SeekFile(std::FILE* file, u64 offset, int origin)
	{
#if PLATFORM_IS_WINDOWS
		return _fseeki64(file, static_cast<long long>(offset), origin) == 0;
#else
		return fseeko(file, static_cast<off_t>(offset), origin) == 0;
#endif
	}

	i64 TellFile(std::FILE* file)
	{
#if PLATFORM_IS_WINDOWS
		return static_cast<i64>(_ftelli64(file));
#else
		return static_cast<i64>(ftello(file));
#endif
	}
#endif
} // namespace

namespace platform
{
	bool IsValidAssetPath(const char* path)
	{
		if (path == nullptr || path[0] == '\0' || path[0] == '/')
		{
			return false;
		}

		u32 componentLength = 0;
		u32 componentDots = 0; // characters of the current component that are '.'
		u32 totalLength = 0;

		for (const char* cursor = path;; ++cursor)
		{
			const char character = *cursor;

			if (character == '/' || character == '\0')
			{
				const bool isEmpty = componentLength == 0;
				const bool isDotComponent = componentLength > 0 && componentDots == componentLength && componentLength <= 2;

				if (isEmpty || isDotComponent)
				{
					return false; // "a//b", "a/", "./a", "a/../b"
				}

				if (character == '\0')
				{
					return true;
				}

				// The separator is a byte of the path too: the limit is on the whole path, as the constant name says.
				if (++totalLength > MAX_ASSET_PATH_BYTES)
				{
					return false;
				}

				componentLength = 0;
				componentDots = 0;
				continue;
			}

			// Backslashes, drive colons and control characters would mean different things on different platforms.
			if (character == '\\' || character == ':' || static_cast<u8>(character) < 0x20)
			{
				return false;
			}

			if (++totalLength > MAX_ASSET_PATH_BYTES)
			{
				return false;
			}

			++componentLength;
			componentDots += character == '.' ? 1u : 0u;
		}
	}

	PlatformStatus JoinAssetPath(const char* root, const char* path, char* output, u32 outputCapacity)
	{
		if (!IsValidAssetPath(path) || root == nullptr || output == nullptr || outputCapacity == 0)
		{
			return PlatformStatus::INVALID_ARGUMENT;
		}

		std::size_t rootLength = std::strlen(root);

		while (rootLength > 0 && (root[rootLength - 1] == '/' || root[rootLength - 1] == '\\'))
		{
			--rootLength; // one separator is added below
		}

		const std::size_t pathLength = std::strlen(path);
		const bool hasRoot = rootLength > 0 || root[0] == '/' || root[0] == '\\';
		const std::size_t needed = rootLength + (hasRoot ? 1 : 0) + pathLength + 1;

		if (needed > outputCapacity)
		{
			return PlatformStatus::INVALID_ARGUMENT;
		}

		std::size_t position = 0;

		if (hasRoot)
		{
			// nothing to copy when the root is the separator itself
			std::memcpy(output, root, rootLength);

			position = rootLength;
			output[position++] = '/';
		}

		std::memcpy(output + position, path, pathLength + 1);

		return PlatformStatus::OK;
	}

#if PLATFORM_IS_ANDROID || PLATFORM_IS_HARMONY
	PlatformStatus OpenAsset(const PlatformContext&, const char* path, Asset& asset)
	{
		asset = Asset{};

		return IsValidAssetPath(path) ? PlatformStatus::UNAVAILABLE
			: PlatformStatus::INVALID_ARGUMENT;
	}

	PlatformStatus ReadAsset(Asset&, u64, std::span<u8>, u64& bytesRead)
	{
		bytesRead = 0;

		return PlatformStatus::INVALID_ARGUMENT;
	}

	void CloseAsset(Asset& asset)
	{
		asset = Asset{};
	}

#else
	PlatformStatus OpenAsset(const PlatformContext& context, const char* path, Asset& asset)
	{
		asset = Asset{};
		char fullPath[MAX_ASSET_PATH_BYTES + ASSET_ROOT_CAPACITY + 2];
		const PlatformStatus joined = JoinAssetPath(context.m_AssetRootDirectory, path, fullPath, sizeof(fullPath));

		if (joined != PlatformStatus::OK)
		{
			return joined;
		}

		std::FILE* file = OpenFileForRead(fullPath);

		if (file == nullptr)
		{
			return PlatformStatus::NOT_FOUND;
		}
#if !PLATFORM_IS_WINDOWS
		// POSIX fopen opens a folder and then reports an absurd size. A folder is no asset, as on the other back ends.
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

			return PlatformStatus::NOT_FOUND;
		}
#endif
		if (!SeekFile(file, 0, SEEK_END))
		{
			std::fclose(file);

			return PlatformStatus::IO_ERROR;
		}

		const i64 size = TellFile(file);

		if (size < 0)
		{
			std::fclose(file);

			return PlatformStatus::IO_ERROR; // a device or a pipe
		}

		asset.m_Native = file;
		asset.m_SizeBytes = static_cast<u64>(size);

		return PlatformStatus::OK;
	}

	PlatformStatus ReadAsset(Asset& asset, u64 offset, std::span<u8> output, u64& bytesRead)
	{
		bytesRead = 0;

		if (asset.m_Native == nullptr)
		{
			return PlatformStatus::INVALID_ARGUMENT;
		}

		std::FILE* file = static_cast<std::FILE*>(asset.m_Native);

		if (offset >= asset.m_SizeBytes || output.empty())
		{
			return PlatformStatus::OK;
		}

		if (!SeekFile(file, offset, SEEK_SET))
		{
			return PlatformStatus::IO_ERROR;
		}

		bytesRead = std::fread(output.data(), 1, output.size(), file);

		if (bytesRead < output.size() && std::ferror(file) != 0)
		{
			return PlatformStatus::IO_ERROR;
		}

		return PlatformStatus::OK;
	}

	void CloseAsset(Asset& asset)
	{
		if (asset.m_Native != nullptr)
		{
			std::fclose(static_cast<std::FILE*>(asset.m_Native));
		}

		asset = Asset{};
	}
#endif

	PlatformStatus ReadWholeAsset(const PlatformContext& context, const char* path, std::vector<u8>& bytes)
	{
		bytes.clear();
		Asset asset;
		const PlatformStatus opened = OpenAsset(context, path, asset);

		if (opened != PlatformStatus::OK)
		{
			return opened;
		}

		if (asset.m_SizeBytes > MAX_WHOLE_ASSET_BYTES)
		{
			CloseAsset(asset);

			return PlatformStatus::OUT_OF_MEMORY;
		}

		bytes.resize(static_cast<std::size_t>(asset.m_SizeBytes));
		u64 bytesRead = 0;
		const PlatformStatus read = ReadAsset(asset, 0, std::span<u8>(bytes.data(), bytes.size()), bytesRead);

		CloseAsset(asset);

		if (read != PlatformStatus::OK || bytesRead != bytes.size())
		{
			bytes.clear();

			return read != PlatformStatus::OK ? read : PlatformStatus::IO_ERROR;
		}

		return PlatformStatus::OK;
	}
} // namespace platform
