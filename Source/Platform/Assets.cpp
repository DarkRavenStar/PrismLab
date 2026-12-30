// Source/Platform/Assets.cpp
// Path rules and plain-file asset access.

#include "Platform/Assets.h"

#include <cstdio>
#include <cstring>
#include <new>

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
	// A UTF-8 path never needs more UTF-16 code units than bytes; matches fullPath capacity (about 3 KB on stack).
	[[maybe_unused]] constexpr u32 WIDE_PATH_CAPACITY = MAX_ASSET_PATH_BYTES + platform::ASSET_ROOT_CAPACITY + 2;

	char ToASCIIUpper(char character)
	{
		if (character >= 'a' && character <= 'z')
		{
			return static_cast<char>(character - ('a' - 'A'));
		}

		return character;
	}

	// Windows reserves CON, PRN, AUX, NUL, COM1-9 and LPT1-9 as device names even with an extension (e.g. "nul.txt").
	// Refused on every platform so asset paths behave identically everywhere.
	bool IsReservedDeviceComponent(const char* component, u32 length)
	{
		constexpr u32 SHORT_DEVICE_NAME_LENGTH = 3; // CON, PRN, AUX, NUL
		constexpr u32 NUMBERED_DEVICE_NAME_LENGTH = 4; // COM1-9, LPT1-9

		u32 stemLength = 0;

		while (stemLength < length && component[stemLength] != '.')
		{
			++stemLength;
		}

		if (stemLength != SHORT_DEVICE_NAME_LENGTH && stemLength != NUMBERED_DEVICE_NAME_LENGTH)
		{
			return false;
		}

		char upper[NUMBERED_DEVICE_NAME_LENGTH] = {};

		for (u32 i = 0; i < stemLength; ++i)
		{
			upper[i] = ToASCIIUpper(component[i]);
		}

		if (stemLength == SHORT_DEVICE_NAME_LENGTH)
		{
			const bool isCon = std::memcmp(upper, "CON", SHORT_DEVICE_NAME_LENGTH) == 0;
			const bool isPrn = std::memcmp(upper, "PRN", SHORT_DEVICE_NAME_LENGTH) == 0;
			const bool isAux = std::memcmp(upper, "AUX", SHORT_DEVICE_NAME_LENGTH) == 0;
			const bool isNul = std::memcmp(upper, "NUL", SHORT_DEVICE_NAME_LENGTH) == 0;

			return isCon || isPrn || isAux || isNul;
		}

		const bool isDigitOneToNine = upper[3] >= '1' && upper[3] <= '9';

		if (!isDigitOneToNine)
		{
			return false;
		}

		const bool isCom = std::memcmp(upper, "COM", SHORT_DEVICE_NAME_LENGTH) == 0;
		const bool isLpt = std::memcmp(upper, "LPT", SHORT_DEVICE_NAME_LENGTH) == 0;

		return isCom || isLpt;
	}

	// Where IsValidAssetPath stands in the path: the current component and the bytes counted so far.
	struct AssetPathScan
	{
		const char* m_ComponentStart = nullptr;
		u32 m_ComponentLength = 0;
		u32 m_ComponentDots = 0; // characters of the current component that are '.'
		u32 m_TotalLength = 0;
	};

	enum class AssetPathStep
	{
		INVALID,
		DONE,
		CONTINUE,
	};

	// Takes the character at `cursor` into `scan`: INVALID when the path is refused, DONE at the NUL ending a valid path.
	AssetPathStep ScanAssetPathCharacter(const char* cursor, AssetPathScan& scan)
	{
		const char character = *cursor;

		if (character == '/' || character == '\0')
		{
			const bool isEmpty = scan.m_ComponentLength == 0;
			const bool isDotComponent =
				scan.m_ComponentLength > 0 && scan.m_ComponentDots == scan.m_ComponentLength && scan.m_ComponentLength <= 2;
			const bool isReservedDevice = IsReservedDeviceComponent(scan.m_ComponentStart, scan.m_ComponentLength);

			if (isEmpty || isDotComponent || isReservedDevice)
			{
				return AssetPathStep::INVALID; // "a//b", "a/", "./a", "a/../b", or a Windows reserved device name
			}

			if (character == '\0')
			{
				return AssetPathStep::DONE;
			}

			// The separator is a byte of the path too: the limit is on the whole path, as the constant name says.
			if (++scan.m_TotalLength > MAX_ASSET_PATH_BYTES)
			{
				return AssetPathStep::INVALID;
			}

			scan.m_ComponentStart = cursor + 1;
			scan.m_ComponentLength = 0;
			scan.m_ComponentDots = 0;

			return AssetPathStep::CONTINUE;
		}

		// Backslashes, drive colons and control characters would mean different things on different platforms.
		if (character == '\\' || character == ':' || static_cast<u8>(character) < 0x20)
		{
			return AssetPathStep::INVALID;
		}

		if (++scan.m_TotalLength > MAX_ASSET_PATH_BYTES)
		{
			return AssetPathStep::INVALID;
		}

		++scan.m_ComponentLength;
		scan.m_ComponentDots += character == '.' ? 1u : 0u;

		return AssetPathStep::CONTINUE;
	}

#if !PLATFORM_IS_ANDROID && !PLATFORM_IS_HARMONY
	// Plain-file back end (Windows, Linux, anything else). Paths are UTF-8; Windows converts them for the wide API.
	[[nodiscard]] platform::PlatformStatus OpenFileForRead(const char* path, std::FILE*& file)
	{
		file = nullptr;
#if PLATFORM_IS_WINDOWS
		wchar_t widePath[WIDE_PATH_CAPACITY];

		if (!platform::detail::ConvertUTF8ToWidePath(path, widePath, static_cast<int>(WIDE_PATH_CAPACITY)))
		{
			return platform::PlatformStatus::INVALID_ARGUMENT;
		}

		file = _wfopen(widePath, L"rb");
#else
		file = std::fopen(path, "rb");
#endif
		if (file == nullptr)
		{
			return platform::PlatformStatus::NOT_FOUND;
		}

		return platform::PlatformStatus::OK;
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

		AssetPathScan scan;
		scan.m_ComponentStart = path;

		for (const char* cursor = path;; ++cursor)
		{
			const AssetPathStep step = ScanAssetPathCharacter(cursor, scan);

			if (step == AssetPathStep::INVALID)
			{
				return false;
			}

			if (step == AssetPathStep::DONE)
			{
				return true;
			}
		}
	}

	PlatformStatus JoinAssetPath(const char* root, const char* path, char* output, u32 outputCapacity)
	{
		const bool isPathValid = IsValidAssetPath(path);

		if (!isPathValid || root == nullptr || output == nullptr || outputCapacity == 0)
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

		return IsValidAssetPath(path)
			? PlatformStatus::UNAVAILABLE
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

		std::FILE* file = nullptr;
		const PlatformStatus opened = OpenFileForRead(fullPath, file);

		if (opened != PlatformStatus::OK)
		{
			return opened;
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

		const bool isOutputEmpty = output.empty();

		if (offset >= asset.m_SizeBytes || isOutputEmpty)
		{
			return PlatformStatus::OK;
		}

		if (!SeekFile(file, offset, SEEK_SET))
		{
			return PlatformStatus::IO_ERROR;
		}

		bytesRead = std::fread(output.data(), 1, output.size(), file);

		const bool isShortRead = bytesRead < output.size();

		const bool hasStreamError = std::ferror(file) != 0;

		if (isShortRead && hasStreamError)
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

#if defined(__cpp_exceptions)
		try
		{
			bytes.resize(static_cast<std::size_t>(asset.m_SizeBytes));
		}
		catch (const std::bad_alloc&)
		{
			CloseAsset(asset);
			bytes.clear();

			return PlatformStatus::OUT_OF_MEMORY;
		}
#else
		bytes.resize(static_cast<std::size_t>(asset.m_SizeBytes));
#endif
		u64 bytesRead = 0;
		const PlatformStatus read = ReadAsset(asset, 0, std::span<u8>(bytes.data(), bytes.size()), bytesRead);

		CloseAsset(asset);

		const bool isSizeMismatch = bytesRead != bytes.size();

		if (read != PlatformStatus::OK || isSizeMismatch)
		{
			bytes.clear();

			return read != PlatformStatus::OK ? read : PlatformStatus::IO_ERROR;
		}

		return PlatformStatus::OK;
	}
} // namespace platform
