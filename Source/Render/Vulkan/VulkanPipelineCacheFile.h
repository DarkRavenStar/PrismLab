// Source/Render/Vulkan/VulkanPipelineCacheFile.h
// The on-disk form of the native Vulkan backend's VkPipelineCache: `<directory>/vk_pipeline_cache.bin`.
//
// Format:
//   - The driver's blob, followed by an 8-byte footer, the XXH3 64 hash of the blob.
//
// Loading:
//   - A file is handed to the driver only when its footer matches and its header names this device.
//   - A cut or damaged file never reaches the driver: some drivers do not survive a damaged body.
//   - The header names the device by vendor, device, pipeline cache UUID.
//   - Anything else starts an empty cache.
//
// Saving:
//   - It writes `<file>.tmp` and renames it (platform::WriteFileAtomically).
//   - So a crash leaves the old file or the new one.

#pragma once

#include <span>
#include <string>
#include <vector>

#include "volk.h"

#include "Core/BasicTypes.h"

namespace render::vulkan
{
	inline constexpr const char* PIPELINE_CACHE_FILE_NAME = "vk_pipeline_cache.bin";
	inline constexpr u32 PIPELINE_CACHE_FOOTER_BYTES = sizeof(u64);
	// A larger file counts as damaged and is not read into memory.
	inline constexpr u64 MAXIMUM_PIPELINE_CACHE_FILE_BYTES = 256ull << 20;

	// `directory` (with or without a trailing separator) + the file name; an empty or null directory means the per-user
	// preference folder of the application (SDL_GetPrefPath), which is empty when the platform has none. A given directory
	// is created when missing.
	std::string MakePipelineCachePath(const char* directory);

	// True when the blob is a Vulkan pipeline cache header version one of this device (vendor, device, UUID) with the
	// header's own size inside the blob. The driver validates the rest.
	bool IsPipelineCacheBlobUsable(std::span<const u8> blob, const VkPhysicalDeviceProperties& properties);

	// blob + footer, the bytes of the file
	std::vector<u8> EncodePipelineCacheFile(std::span<const u8> blob);

	// The blob inside a file's bytes; empty when the footer does not match or the file is shorter than the footer.
	std::span<const u8> DecodePipelineCacheFile(std::span<const u8> file);

	// The usable blob of the file at `path`, empty when it is missing, damaged or another device's.
	std::vector<u8> LoadPipelineCacheBlob(const std::string& path, const VkPhysicalDeviceProperties& properties);

	// False when `path` is empty, the blob is empty or the atomic write failed.
	bool SavePipelineCacheBlob(const std::string& path, std::span<const u8> blob);
} // namespace render::vulkan
