// Source/Render/Vulkan/VulkanPipelineCacheFile.cpp

#include "VulkanPipelineCacheFile.h"

#include <cstring>

#include "SDL3/SDL.h"

#include "Core/Hash.h"
#include "Core/Log.h"
#include "Platform/FileRead.h"
#include "Platform/FileWrite.h"

namespace render::vulkan
{
	// `directory` + the file name, with a separator between them when missing.
	static std::string JoinDirectory(const char* directory)
	{
		std::string path = directory;
		const bool hasPath = !path.empty();
		const char lastCharacter = hasPath ? path.back() : '\0';

		// Only Windows treats a backslash as a separator; on POSIX it is a valid file-name character.
#ifdef _WIN32
		const bool isSeparator = lastCharacter == '/' || lastCharacter == '\\';
#else
		const bool isSeparator = lastCharacter == '/';
#endif

		if (hasPath && !isSeparator)
		{
			path += '/';
		}

		return path + PIPELINE_CACHE_FILE_NAME;
	}

	std::string MakePipelineCachePath(const char* directory)
	{
		if (directory != nullptr && directory[0] != '\0')
		{
			// A failure surfaces as a failed save: the cache then lives for this run only.
			SDL_CreateDirectory(directory);

			return JoinDirectory(directory);
		}

		char* folder = SDL_GetPrefPath("PrismLab", "PrismLab");

		if (folder == nullptr)
		{
			return {};
		}

		std::string path = JoinDirectory(folder);
		SDL_free(folder);

		return path;
	}

	bool IsPipelineCacheBlobUsable(std::span<const u8> blob, const VkPhysicalDeviceProperties& properties)
	{
		if (blob.size() < sizeof(VkPipelineCacheHeaderVersionOne))
		{
			return false;
		}

		VkPipelineCacheHeaderVersionOne header = {};
		std::memcpy(&header, blob.data(), sizeof header);

		const size_t blobSize = blob.size();
		const bool isSizeValid = header.headerSize >= sizeof header && header.headerSize <= blobSize;
		const bool isSameUuid = std::memcmp(header.pipelineCacheUUID, properties.pipelineCacheUUID, VK_UUID_SIZE) == 0;

		return isSizeValid &&
			header.headerVersion == VK_PIPELINE_CACHE_HEADER_VERSION_ONE &&
			header.vendorID == properties.vendorID &&
			header.deviceID == properties.deviceID &&
			isSameUuid;
	}

	std::vector<u8> EncodePipelineCacheFile(std::span<const u8> blob)
	{
		std::vector<u8> file(blob.size() + PIPELINE_CACHE_FOOTER_BYTES);
		std::memcpy(file.data(), blob.data(), blob.size());
		const u64 hash = core::HashBytes64(blob.data(), blob.size());
		std::memcpy(file.data() + blob.size(), &hash, sizeof hash);

		return file;
	}

	std::span<const u8> DecodePipelineCacheFile(std::span<const u8> file)
	{
		if (file.size() <= PIPELINE_CACHE_FOOTER_BYTES)
		{
			return {};
		}

		const std::span<const u8> blob = file.first(file.size() - PIPELINE_CACHE_FOOTER_BYTES);
		u64 stored = 0;
		std::memcpy(&stored, file.data() + blob.size(), sizeof stored);

		return stored == core::HashBytes64(blob.data(), blob.size()) ? blob : std::span<const u8>{};
	}

	std::vector<u8> LoadPipelineCacheBlob(const std::string& path, const VkPhysicalDeviceProperties& properties)
	{
		std::vector<u8> blob;

		if (path.empty())
		{
			return blob;
		}

		std::vector<u8> file;

		if (platform::TryReadWholeFile(path.c_str(), file, MAXIMUM_PIPELINE_CACHE_FILE_BYTES))
		{
			const std::span<const u8> bytes = DecodePipelineCacheFile(file);

			if (IsPipelineCacheBlobUsable(bytes, properties))
			{
				blob.assign(bytes.begin(), bytes.end());
			}
		}

		return blob;
	}

	bool SavePipelineCacheBlob(const std::string& path, std::span<const u8> blob)
	{
		const bool isPathEmpty = path.empty();
		const bool isBlobEmpty = blob.empty();

		if (isPathEmpty || isBlobEmpty)
		{
			return false;
		}

		const std::vector<u8> file = EncodePipelineCacheFile(blob);

		return platform::WriteFileAtomically(path.c_str(), file, platform::FailedReplaceOp::REMOVE_TEMPORARY) ==
			platform::PlatformStatus::OK;
	}
} // namespace render::vulkan
