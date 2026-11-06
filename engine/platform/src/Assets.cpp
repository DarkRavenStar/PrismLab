// engine/platform/src/Assets.cpp
// Path rules (pure) and the three storage back ends: plain files, Android AAssetManager, HarmonyOS rawfile.
#include <platform/Assets.h>

#include <cstdio>
#include <cstring>

#include <platform/PlatformContext.h>

#if PLATFORM_IS_ANDROID
#include <android/asset_manager.h>
#elif PLATFORM_IS_HARMONY
#include <rawfile/raw_file.h>
#include <rawfile/raw_file_manager.h>
#endif

#if PLATFORM_IS_WINDOWS
#include <windows.h>
#endif

namespace
{
    constexpr u32 MAX_ASSET_PATH_BYTES = 1024;
    constexpr u64 MAX_WHOLE_ASSET_BYTES = 1ull << 30;  // ReadWholeAsset refuses anything above 1 GiB
    [[maybe_unused]] constexpr u32 WIDE_PATH_CAPACITY = 1024;

#if !PLATFORM_IS_ANDROID && !PLATFORM_IS_HARMONY
    // Plain-file back end (Windows, Linux, anything else). Paths are UTF-8; Windows converts them for the wide API.
    std::FILE* OpenFileForRead(const char* path)
    {
#if PLATFORM_IS_WINDOWS
        wchar_t widePath[WIDE_PATH_CAPACITY];
        const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, widePath, static_cast<int>(WIDE_PATH_CAPACITY));
        if (length <= 0)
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
}  // namespace

namespace platform
{
    bool IsValidAssetPath(const char* path)
    {
        if (path == nullptr || path[0] == '\0' || path[0] == '/')
        {
            return false;
        }
        u32 componentLength = 0;
        u32 componentDots = 0;  // characters of the current component that are '.'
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
                    return false;  // "a//b", "a/", "./a", "a/../b"
                }
                if (character == '\0')
                {
                    return true;
                }
                componentLength = 0;
                componentDots = 0;
                continue;
            }
            // Backslashes, drive colons and control characters would mean different things on different platforms.
            if (character == '\\' || character == ':' || static_cast<unsigned char>(character) < 0x20)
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
            --rootLength;  // one separator is added below
        }
        const std::size_t pathLength = std::strlen(path);
        const bool hasRoot = rootLength > 0;
        const std::size_t needed = rootLength + (hasRoot ? 1 : 0) + pathLength + 1;
        if (needed > outputCapacity)
        {
            return PlatformStatus::INVALID_ARGUMENT;
        }
        std::size_t position = 0;
        if (hasRoot)
        {
            std::memcpy(output, root, rootLength);
            position = rootLength;
            output[position++] = '/';
        }
        std::memcpy(output + position, path, pathLength + 1);
        return PlatformStatus::OK;
    }

#if PLATFORM_IS_ANDROID
    PlatformStatus OpenAsset(const PlatformContext& context, const char* path, Asset& asset)
    {
        asset = Asset{};
        if (!IsValidAssetPath(path))
        {
            return PlatformStatus::INVALID_ARGUMENT;
        }
        if (context.m_NativeAssetManager == nullptr)
        {
            return PlatformStatus::UNAVAILABLE;
        }
        AAsset* native = AAssetManager_open(static_cast<AAssetManager*>(context.m_NativeAssetManager), path, AASSET_MODE_RANDOM);
        if (native == nullptr)
        {
            return PlatformStatus::NOT_FOUND;
        }
        asset.m_Native = native;
        asset.m_SizeBytes = static_cast<u64>(AAsset_getLength64(native));
        return PlatformStatus::OK;
    }

    PlatformStatus ReadAsset(Asset& asset, u64 offset, std::span<u8> output, u64& bytesRead)
    {
        bytesRead = 0;
        if (asset.m_Native == nullptr)
        {
            return PlatformStatus::INVALID_ARGUMENT;
        }
        AAsset* native = static_cast<AAsset*>(asset.m_Native);
        if (offset >= asset.m_SizeBytes || output.empty())
        {
            return PlatformStatus::OK;
        }
        if (AAsset_seek64(native, static_cast<off64_t>(offset), SEEK_SET) < 0)
        {
            return PlatformStatus::IO_ERROR;
        }
        // AAsset_read returns an int: read in pieces below 1 GiB.
        constexpr u64 MAX_READ_PIECE_BYTES = 1ull << 30;
        while (bytesRead < output.size())
        {
            const u64 remaining = output.size() - bytesRead;
            const u64 piece = remaining < MAX_READ_PIECE_BYTES ? remaining : MAX_READ_PIECE_BYTES;
            const int count = AAsset_read(native, output.data() + bytesRead, static_cast<size_t>(piece));
            if (count < 0)
            {
                return PlatformStatus::IO_ERROR;
            }
            if (count == 0)
            {
                break;  // end of asset
            }
            bytesRead += static_cast<u64>(count);
        }
        return PlatformStatus::OK;
    }

    void CloseAsset(Asset& asset)
    {
        if (asset.m_Native != nullptr)
        {
            AAsset_close(static_cast<AAsset*>(asset.m_Native));
        }
        asset = Asset{};
    }

#elif PLATFORM_IS_HARMONY
    PlatformStatus OpenAsset(const PlatformContext& context, const char* path, Asset& asset)
    {
        asset = Asset{};
        if (!IsValidAssetPath(path))
        {
            return PlatformStatus::INVALID_ARGUMENT;
        }
        if (context.m_NativeAssetManager == nullptr)
        {
            return PlatformStatus::UNAVAILABLE;
        }
        RawFile64* native =
            OH_ResourceManager_OpenRawFile64(static_cast<const NativeResourceManager*>(context.m_NativeAssetManager), path);
        if (native == nullptr)
        {
            return PlatformStatus::NOT_FOUND;
        }
        asset.m_Native = native;
        asset.m_SizeBytes = static_cast<u64>(OH_ResourceManager_GetRawFileSize64(native));
        return PlatformStatus::OK;
    }

    PlatformStatus ReadAsset(Asset& asset, u64 offset, std::span<u8> output, u64& bytesRead)
    {
        bytesRead = 0;
        if (asset.m_Native == nullptr)
        {
            return PlatformStatus::INVALID_ARGUMENT;
        }
        const RawFile64* native = static_cast<const RawFile64*>(asset.m_Native);
        if (offset >= asset.m_SizeBytes || output.empty())
        {
            return PlatformStatus::OK;
        }
        if (OH_ResourceManager_SeekRawFile64(native, static_cast<i64>(offset), SEEK_SET) != 0)
        {
            return PlatformStatus::IO_ERROR;
        }
        while (bytesRead < output.size())
        {
            const i64 count =
                OH_ResourceManager_ReadRawFile64(native, output.data() + bytesRead, static_cast<i64>(output.size() - bytesRead));
            if (count < 0)
            {
                return PlatformStatus::IO_ERROR;
            }
            if (count == 0)
            {
                break;
            }
            bytesRead += static_cast<u64>(count);
        }
        return PlatformStatus::OK;
    }

    void CloseAsset(Asset& asset)
    {
        if (asset.m_Native != nullptr)
        {
            OH_ResourceManager_CloseRawFile64(static_cast<RawFile64*>(asset.m_Native));
        }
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
        if (!SeekFile(file, 0, SEEK_END))
        {
            std::fclose(file);
            return PlatformStatus::IO_ERROR;
        }
        const i64 size = TellFile(file);
        if (size < 0)
        {
            std::fclose(file);
            return PlatformStatus::IO_ERROR;  // a directory or a device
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
}  // namespace platform
