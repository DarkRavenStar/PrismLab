// Source/Render/Tests/PipelineCacheGPUTest.cpp
// The native Vulkan backend's persistent VkPipelineCache and its tile-memory policy:
//
// Policy (no GPU needed):
//   - Load / store op mapping.
//   - The lazily-allocated-memory probe and its desktop fallback.
//   - The cache file's footer and header checks: a truncated, flipped, empty or foreign file is never usable.
//
// Cache runs:
//   - Cold start: a device with an empty cache folder creates the model viewer's pipelines (the PBR set).
//     At shutdown it saves a non-empty file. The milliseconds are printed.
//   - Warm start: a second device over that folder loads the same bytes and creates the same pipelines, again timed.
//   - Damaged files: a truncated file, one with a flipped body byte, an empty file and a garbage file.
//     Each starts an empty cache (0 loaded bytes). The pipelines still build and the next shutdown writes a valid file again.
//   - Atomic save: no `.tmp` file is left next to the cache.
//
//   PrismLabRenderPipelineCacheGPUTests --backend vulkan
//   exit 0 = pass, 1 = fail, 77 = skipped

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

#include "GPUTestSupport.h"

#include "Render/Device.h"
#include "Render/ModelViewer.h"
#include "Render/Renderer.h" // DefaultShaderDirectory
#include "Render/Vulkan/VulkanDevice.h"
#include "Render/Vulkan/VulkanPipelineCacheFile.h"
#include "Render/Vulkan/VulkanTilePolicy.h"

// 1 where the build has to make the shader blobs (Tests/CMakeLists.txt).
#ifndef PRISMLAB_HAS_SHADER_BLOBS
#define PRISMLAB_HAS_SHADER_BLOBS 0
#endif

namespace
{
	constexpr bool ARE_SHADER_BLOBS_REQUIRED = PRISMLAB_HAS_SHADER_BLOBS != 0;
	// characters of the compiled shaders' folder path
	constexpr u32 SHADER_DIRECTORY_CAPACITY = 512;
	constexpr u32 VIEWER_SIZE = 64; // the viewer's target; no frame is drawn
	constexpr f64 MILLISECONDS_PER_SECOND = 1000.0;
	constexpr u32 FLIPPED_BODY_DIVISOR = 2; // the flipped byte is in the middle of the body
	constexpr u32 TRUNCATED_DIVISOR = 2;
	constexpr u8 FLIP_MASK = 0xFF;
	constexpr u32 FAKE_VENDOR = 0x1234;
	constexpr u32 FAKE_DEVICE = 0x5678;

	u32 g_FailureCount = 0;
	std::atomic<u32> g_DirectoryCounter{ 0 };

	// A directory no other run (or earlier crashed run) shares: process id + a per-process counter.
	std::filesystem::path MakeUniqueTestDirectory()
	{
		std::error_code error;
#ifdef _WIN32
		const unsigned long long processId = static_cast<unsigned long long>(_getpid());
#else
		const unsigned long long processId = static_cast<unsigned long long>(getpid());
#endif
		const unsigned long long stamp =
			static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count());

		return std::filesystem::temp_directory_path(error) /
			("prismlab_pipeline_cache_test_" + std::to_string(processId) + "_" +
			 std::to_string(g_DirectoryCounter.fetch_add(1)) + "_" + std::to_string(stamp));
	}

	// True when `directory` holds any `*.tmp` file (a leaked atomic-save temp).
	bool HasLeftoverTemp(const std::filesystem::path& directory)
	{
		std::error_code error;

		for (const auto& entry : std::filesystem::directory_iterator(directory, error))
		{
			if (entry.path().extension() == ".tmp")
			{
				return true;
			}
		}

		return false;
	}

	void Check(bool ok, const char* what)
	{
		std::printf("  %s: %s\n", what, ok ? "ok" : "FAIL");
		g_FailureCount += ok ? 0u : 1u;
	}

	// ------------------------------------------------------------------------------------------------ policy
	VkPipelineCacheHeaderVersionOne MakeHeader(const VkPhysicalDeviceProperties& properties)
	{
		VkPipelineCacheHeaderVersionOne header = {};
		header.headerSize = sizeof header;
		header.headerVersion = VK_PIPELINE_CACHE_HEADER_VERSION_ONE;
		header.vendorID = properties.vendorID;
		header.deviceID = properties.deviceID;
		std::memcpy(header.pipelineCacheUUID, properties.pipelineCacheUUID, VK_UUID_SIZE);

		return header;
	}

	std::vector<u8> MakeBlob(const VkPipelineCacheHeaderVersionOne& header, size_t bodyBytes)
	{
		std::vector<u8> blob(sizeof header + bodyBytes, 0x5A);
		std::memcpy(blob.data(), &header, sizeof header);

		return blob;
	}

	void CheckLoadStoreOps()
	{
		std::printf("Load and store ops\n");

		Check(render::vulkan::ToVulkanLoadOp(render::LoadOp::LOAD) == VK_ATTACHMENT_LOAD_OP_LOAD, "LOAD");
		Check(render::vulkan::ToVulkanLoadOp(render::LoadOp::CLEAR) == VK_ATTACHMENT_LOAD_OP_CLEAR, "CLEAR");
		Check(render::vulkan::ToVulkanLoadOp(render::LoadOp::DONT_CARE) == VK_ATTACHMENT_LOAD_OP_DONT_CARE, "DONT_CARE load");

		Check(render::vulkan::ToVulkanStoreOp(render::StoreOp::STORE) == VK_ATTACHMENT_STORE_OP_STORE, "STORE");
		Check
		(
			render::vulkan::ToVulkanStoreOp(render::StoreOp::DONT_CARE) == VK_ATTACHMENT_STORE_OP_DONT_CARE,
			"DONT_CARE store"
		);

		// A depth attachment is created with the DONT_CARE store of Device.h's default: never stored unless the graph says so.
		Check(render::DepthAttachment{}.m_StoreOp == render::StoreOp::DONT_CARE, "depth attachment stores nothing by default");
	}

	void CheckLazyMemoryFallback()
	{
		std::printf("Lazily allocated memory\n");

		VkPhysicalDeviceMemoryProperties desktop = {};
		desktop.memoryTypeCount = 2;
		desktop.memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
		desktop.memoryTypes[1].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
		VkPhysicalDeviceMemoryProperties tiler = desktop;
		tiler.memoryTypeCount = 3;
		tiler.memoryTypes[2].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT;

		Check(!render::vulkan::HasLazilyAllocatedMemory(desktop), "desktop memory layout has no lazy type");
		Check(render::vulkan::HasLazilyAllocatedMemory(tiler), "tile GPU memory layout has a lazy type");
		Check
		(
			!render::vulkan::IsLazilyAllocated(true, render::vulkan::HasLazilyAllocatedMemory(desktop)),
			"transient falls back to device-local on desktop"
		);

		Check
		(
			render::vulkan::IsLazilyAllocated(true, render::vulkan::HasLazilyAllocatedMemory(tiler)),
			"transient is lazy on a tile GPU"
		);

		Check(!render::vulkan::IsLazilyAllocated(false, true), "a texture that is read later is never lazy");
	}

	void CheckCacheFileFormat()
	{
		std::printf("Cache file format\n");

		VkPhysicalDeviceProperties properties = {};
		properties.vendorID = FAKE_VENDOR;
		properties.deviceID = FAKE_DEVICE;
		properties.pipelineCacheUUID[0] = 7;
		const VkPipelineCacheHeaderVersionOne header = MakeHeader(properties);
		const std::vector<u8> blob = MakeBlob(header, 256);

		Check(render::vulkan::IsPipelineCacheBlobUsable(blob, properties), "a blob of this device is usable");
		Check(!render::vulkan::IsPipelineCacheBlobUsable({}, properties), "an empty blob is not");
		Check
		(
			!render::vulkan::IsPipelineCacheBlobUsable(std::span<const u8>(blob).first(8), properties),
			"a blob shorter than the header is not"
		);

		VkPhysicalDeviceProperties other = properties;
		other.deviceID = FAKE_DEVICE + 1;
		Check(!render::vulkan::IsPipelineCacheBlobUsable(blob, other), "another device's blob is not");
		other = properties;
		other.pipelineCacheUUID[0] = 8;
		Check(!render::vulkan::IsPipelineCacheBlobUsable(blob, other), "another driver's blob (UUID) is not");

		const std::vector<u8> file = render::vulkan::EncodePipelineCacheFile(blob);
		Check(file.size() == blob.size() + render::vulkan::PIPELINE_CACHE_FOOTER_BYTES, "footer is 8 bytes");
		const std::span<const u8> decoded = render::vulkan::DecodePipelineCacheFile(file);
		Check(decoded.size() == blob.size() &&
			std::memcmp(decoded.data(), blob.data(), blob.size()) == 0, "round trip");

		Check
		(
			render::vulkan::DecodePipelineCacheFile(std::span<const u8>(file).first(file.size() / TRUNCATED_DIVISOR)).empty(),
			"truncated file rejected"
		);

		std::vector<u8> flipped = file;
		flipped[sizeof header + 3] ^= FLIP_MASK;
		Check(render::vulkan::DecodePipelineCacheFile(flipped).empty(), "flipped body byte rejected");
		Check(render::vulkan::DecodePipelineCacheFile({}).empty(), "empty file rejected");
		Check(!render::vulkan::SavePipelineCacheBlob("", blob), "no path, no save");
		Check(!render::vulkan::SavePipelineCacheBlob("unused.bin", {}), "an empty blob is not saved");
	}

	// ------------------------------------------------------------------------------------------------ device runs
	struct RunResult
	{
		bool m_IsDeviceCreated = false;
		bool m_IsViewerCreated = false;
		f64 m_PipelineMilliseconds = 0.0;
		u64 m_LoadedBytes = 0;
		u64 m_SavedBytes = 0;
	};

	// One device over `directory`: creates the viewer's pipelines (timed), destroys everything (the cache is saved).
	RunResult RunOnce(const render::gputest::CommonOptions& options, const std::string& directory, const char* shaderDirectory)
	{
		RunResult result;
		render::Device device;
		const bool isCreated = render::CreateDevice
		(
			device,
			{
				.m_Backend = options.m_Backend,
				.m_DisabledTiers = options.m_DisabledTiers,
				.m_FrameSlotCount = options.m_FrameSlotCount,
				.m_PipelineCacheDirectory = directory.c_str(),
			}
		);

		if (!isCreated || device.m_Vulkan == nullptr)
		{
			return result;
		}

		result.m_IsDeviceCreated = true;
		result.m_LoadedBytes = device.m_Vulkan->m_PipelineCacheLoadedBytes;
		render::ModelViewer viewer;
		const auto start = std::chrono::steady_clock::now();
		result.m_IsViewerCreated = render::CreateModelViewer(viewer, device, VIEWER_SIZE, VIEWER_SIZE, shaderDirectory);

		const auto stop = std::chrono::steady_clock::now();
		result.m_PipelineMilliseconds = std::chrono::duration<f64>(stop - start).count() * MILLISECONDS_PER_SECOND;

		if (result.m_IsViewerCreated)
		{
			render::DestroyModelViewer(viewer);
		}

		render::vulkan::VulkanDevice* vk = device.m_Vulkan;
		render::DestroyDevice(device);
		MARK_UNUSED(vk); // freed by DestroyDevice; the saved size is read from the file below

		return result;
	}

	std::vector<u8> ReadAll(const std::filesystem::path& path)
	{
		std::vector<u8> bytes;
		FILE* file = std::fopen(path.string().c_str(), "rb");

		if (file != nullptr)
		{
			std::fseek(file, 0, SEEK_END);
			bytes.resize(static_cast<size_t>(std::ftell(file)));
			std::fseek(file, 0, SEEK_SET);
			const size_t read = std::fread(bytes.data(), 1, bytes.size(), file);
			bytes.resize(read);
			std::fclose(file);
		}

		return bytes;
	}

	void WriteAll(const std::filesystem::path& path, const std::vector<u8>& bytes)
	{
		FILE* file = std::fopen(path.string().c_str(), "wb");

		if (file != nullptr)
		{
			std::fwrite(bytes.data(), 1, bytes.size(), file);
			std::fclose(file);
		}
	}

	void CheckDamagedStart
	(
		const render::gputest::CommonOptions& options,
		const std::filesystem::path& directory,
		const std::filesystem::path& file,
		const char* shaderDirectory,
		const std::vector<u8>& damaged,
		const char* what
	)
	{
		std::printf("Damaged cache: %s\n", what);
		WriteAll(file, damaged);
		const RunResult run = RunOnce(options, directory.string(), shaderDirectory);
		Check(run.m_IsDeviceCreated, "device created");
		Check(run.m_IsViewerCreated, "pipelines created");
		Check(run.m_LoadedBytes == 0, "no damaged byte reached the driver");
		const std::vector<u8> after = ReadAll(file);
		Check(!render::vulkan::DecodePipelineCacheFile(after).empty(), "shutdown wrote a valid file again");
	}
} // namespace

int main(int argc, char** argv)
{
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	render::gputest::CommonOptions options;

	for (int i = 1; i < argc; ++i)
	{
		render::gputest::ParseCommonOption(argc, argv, i, options);
	}

	CheckLoadStoreOps();
	CheckLazyMemoryFallback();
	CheckCacheFileFormat();

	// The checks above need no device: a failure there is a failure, never a skip.
	if (g_FailureCount != 0)
	{
		return render::gputest::FinishTest(g_FailureCount);
	}

	if (options.m_Backend == nullptr || std::strcmp(options.m_Backend, "vulkan") != 0)
	{
		std::printf("SKIP: the pipeline cache belongs to native Vulkan (--backend vulkan)\n");

		return render::gputest::EXIT_SKIPPED;
	}

	char shaderDirectory[SHADER_DIRECTORY_CAPACITY];
	render::DefaultShaderDirectory(shaderDirectory, sizeof shaderDirectory);
	std::error_code error;
	const std::filesystem::path directory = MakeUniqueTestDirectory();
	const std::filesystem::path file = directory / render::vulkan::PIPELINE_CACHE_FILE_NAME;

	// The blobs are probed apart from the viewer: where they are missing the run skips (or fails where the build has to
	// make them); a viewer that fails to build with the blobs present is a failure.
	render::ShaderBlobs probedBlobs;
	const bool hasBlobs = render::LoadShaderBlobs(shaderDirectory, true, probedBlobs); // native Vulkan takes SPIR-V

	if (!hasBlobs)
	{
		std::printf("%s: shader blobs not built\n", ARE_SHADER_BLOBS_REQUIRED ? "FAIL" : "SKIP");

		return ARE_SHADER_BLOBS_REQUIRED ? 1 : render::gputest::EXIT_SKIPPED;
	}

	std::printf("Cold start\n");
	const RunResult cold = RunOnce(options, directory.string(), shaderDirectory);

	if (!cold.m_IsDeviceCreated)
	{
		const bool isGpuRequired = render::gputest::IsGPURequired();
		std::printf("%s: no GPU device for backend vulkan\n", isGpuRequired ? "FAIL" : "SKIP");
		std::filesystem::remove_all(directory, error);

		return isGpuRequired ? 1 : render::gputest::EXIT_SKIPPED;
	}

	if (!cold.m_IsViewerCreated)
	{
		Check(false, "viewer pipelines created although the shader blobs load");
		std::filesystem::remove_all(directory, error);

		return render::gputest::FinishTest(g_FailureCount);
	}

	const std::vector<u8> saved = ReadAll(file);
	Check(cold.m_LoadedBytes == 0, "cold start loaded nothing");
	Check(saved.size() > render::vulkan::PIPELINE_CACHE_FOOTER_BYTES, "shutdown saved a non-empty file");
	Check(!render::vulkan::DecodePipelineCacheFile(saved).empty(), "saved file passes the footer check");
	Check(!HasLeftoverTemp(directory), "no .tmp left behind");

	std::printf("Warm start\n");
	const RunResult warm = RunOnce(options, directory.string(), shaderDirectory);
	Check(warm.m_IsViewerCreated, "pipelines created");
	Check(warm.m_LoadedBytes > 0, "the saved blob was loaded");
	Check(warm.m_LoadedBytes + render::vulkan::PIPELINE_CACHE_FOOTER_BYTES == saved.size(), "the whole blob was loaded");

	std::printf
	(
		"MEASURE cold_pipeline_ms=%.3f warm_pipeline_ms=%.3f blob_bytes=%llu\n",
		cold.m_PipelineMilliseconds,
		warm.m_PipelineMilliseconds,
		static_cast<unsigned long long>(warm.m_LoadedBytes)
	);

	const std::vector<u8> good = ReadAll(file);
	// a driver's cache blob can be a few dozen bytes (llvmpipe: 32), so the byte is chosen inside the body, whatever its size
	const u64 bodyBytes = good.size() > render::vulkan::PIPELINE_CACHE_FOOTER_BYTES
		? good.size() - render::vulkan::PIPELINE_CACHE_FOOTER_BYTES
		: 0;
	Check(bodyBytes > 0, "saved file has a body to damage");

	if (bodyBytes == 0)
	{
		std::filesystem::remove_all(directory, error);

		return render::gputest::FinishTest(g_FailureCount);
	}

	std::vector<u8> truncated(good.begin(), good.begin() + static_cast<std::ptrdiff_t>(good.size() / TRUNCATED_DIVISOR));

	CheckDamagedStart(options, directory, file, shaderDirectory, truncated, "truncated");
	std::vector<u8> flipped = good;
	flipped[bodyBytes / FLIPPED_BODY_DIVISOR] ^= FLIP_MASK;
	CheckDamagedStart(options, directory, file, shaderDirectory, flipped, "flipped byte");
	CheckDamagedStart(options, directory, file, shaderDirectory, {}, "empty file");
	CheckDamagedStart(options, directory, file, shaderDirectory, std::vector<u8>(512, 0xAB), "garbage");

	std::filesystem::remove_all(directory, error);

	return render::gputest::FinishTest(g_FailureCount);
}
