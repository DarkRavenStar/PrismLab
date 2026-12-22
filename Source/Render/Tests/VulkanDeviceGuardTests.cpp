// Source/Render/Tests/VulkanDeviceGuardTests.cpp
// Host-free tests of physical device rejection formatting, SDL GPU open-pass upload guards and the log line of a Vulkan
// library that cannot be opened. No GPU device or window is created.

#include <cstring>
#include <string>

#include "doctest/doctest.h"

#include "Core/Log.h"
#include "Render/Device.h"
#include "Render/Vulkan/VulkanDevice.h"
#include "Render/Vulkan/VulkanLoader.h"

namespace
{
	constexpr u32 REJECTION_BUFFER_SIZE = 128;
	constexpr u32 SMALL_BUFFER_SIZE = 24;
	constexpr u32 TEST_TEXTURE_POOL_CAPACITY = 4;
	constexpr u32 TEST_TEXTURE_SIDE = 4;
	constexpr u32 RGBA8_BYTES_PER_PIXEL = 4;
	constexpr u32 TEST_TEXTURE_BYTES = TEST_TEXTURE_SIDE * TEST_TEXTURE_SIDE * RGBA8_BYTES_PER_PIXEL;
	constexpr const char* MISSING_DRIVER_NAME = "prismlab_no_such_vulkan_driver";

	// Every log line, one after another.
	void AppendLogLine(void* userData, core::LogLevel level, const char* message)
	{
		MARK_UNUSED(level);
		std::string& lines = *static_cast<std::string*>(userData);
		lines += message;
		lines += '\n';
	}
} // namespace

TEST_CASE("PhysicalDeviceRejectionsAccumulateAcrossCandidates")
{
	char buffer[REJECTION_BUFFER_SIZE] = {};
	render::vulkan::AppendPhysicalDeviceRejection(buffer, REJECTION_BUFFER_SIZE, "AdapterA", "missing baseline features");
	render::vulkan::AppendPhysicalDeviceRejection(buffer, REJECTION_BUFFER_SIZE, "AdapterB", "API below 1.3");

	CHECK(std::strstr(buffer, "AdapterA: missing baseline features") != nullptr);
	CHECK(std::strstr(buffer, "; ") != nullptr);
	CHECK(std::strstr(buffer, "AdapterB: API below 1.3") != nullptr);

	// Truncation stays null-terminated and keeps the earliest device's reason instead of overwriting it.
	char smallBuffer[SMALL_BUFFER_SIZE] = {};
	render::vulkan::AppendPhysicalDeviceRejection(smallBuffer, SMALL_BUFFER_SIZE, "AdapterA", "missing features");
	render::vulkan::AppendPhysicalDeviceRejection(smallBuffer, SMALL_BUFFER_SIZE, "AdapterB", "API below 1.3");
	CHECK(std::strlen(smallBuffer) < SMALL_BUFFER_SIZE);
	CHECK(std::strstr(smallBuffer, "AdapterA") != nullptr);

	// Null or empty inputs do not crash or alter the buffer.
	render::vulkan::AppendPhysicalDeviceRejection(nullptr, REJECTION_BUFFER_SIZE, "AdapterA", "reason");
	render::vulkan::AppendPhysicalDeviceRejection(buffer, 0, "AdapterA", "reason");
	const size_t lengthBeforeEmpty = std::strlen(buffer);
	render::vulkan::AppendPhysicalDeviceRejection(buffer, REJECTION_BUFFER_SIZE, "AdapterC", "");
	CHECK(std::strlen(buffer) == lengthBeforeEmpty);
}

TEST_CASE("SDLPassGuardsRefuseUploadsAndFlushesWhilePassIsOpen")
{
	render::Device device;
	device.m_Backend = render::DeviceBackend::SDL_GPU;
	device.m_Textures = core::CreateHandlePool<render::TextureResource>(TEST_TEXTURE_POOL_CAPACITY, core::HeapAllocator());

	const render::TextureHandle texture = core::AllocateHandle
	(
		device.m_Textures,
		render::TextureResource
		{
			.m_Width = TEST_TEXTURE_SIDE,
			.m_Height = TEST_TEXTURE_SIDE,
			.m_MipLevels = 1,
			.m_Format = render::TextureFormat::RGBA8,
			.m_Type = render::TextureType::TEXTURE_2D,
			.m_SampleCount = render::SINGLE_SAMPLE,
		}
	);

	REQUIRE(!core::IsNullHandle(texture));

	u8 pixels[TEST_TEXTURE_BYTES] = {};
	i32 passSentinel = 0;

	CHECK_FALSE(render::HasOpenSDLPass(device));

	// An open render pass refuses texture uploads and upload flushes without touching SDL.
	device.m_RenderPass = reinterpret_cast<SDL_GPURenderPass*>(&passSentinel);
	CHECK(render::HasOpenSDLPass(device));
	const bool uploadedInRenderPass =
		render::UploadToTextureLevel(device, texture, pixels, TEST_TEXTURE_BYTES, TEST_TEXTURE_SIDE, TEST_TEXTURE_SIDE, 0, 0);

	CHECK_FALSE(uploadedInRenderPass);
	CHECK(device.m_PendingCopies.empty());

	device.m_PendingCopies.push_back({});
	render::FlushUploads(device);
	CHECK(device.m_PendingCopies.size() == 1);

	// An open compute pass refuses texture uploads and upload flushes the same way.
	device.m_RenderPass = nullptr;
	device.m_ComputePass = reinterpret_cast<SDL_GPUComputePass*>(&passSentinel);
	CHECK(render::HasOpenSDLPass(device));
	const bool uploadedInComputePass =
		render::UploadToTextureLevel(device, texture, pixels, TEST_TEXTURE_BYTES, TEST_TEXTURE_SIDE, TEST_TEXTURE_SIDE, 0, 0);

	CHECK_FALSE(uploadedInComputePass);
	render::FlushUploads(device);
	CHECK(device.m_PendingCopies.size() == 1);

	device.m_ComputePass = nullptr;
	CHECK_FALSE(render::HasOpenSDLPass(device));
	core::DestroyHandlePool(device.m_Textures);
}

TEST_CASE("AVulkanDriverThatCannotBeOpenedLogsTheCallThatFailed")
{
	std::string logLines;
	const core::LogLevel previousLevel = core::GetMinimumLogLevel();
	core::SetLogSink(AppendLogLine, &logLines);
	core::SetMinimumLogLevel(core::LogLevel::WARNING);
	render::vulkan::SetDirectDriver(MISSING_DRIVER_NAME);

	const bool isLoaded = render::vulkan::LoadGlobalFunctions();

	render::vulkan::SetDirectDriver(nullptr);
	core::SetMinimumLogLevel(previousLevel);
	core::SetLogSink(nullptr, nullptr);

	if (isLoaded)
	{
		render::vulkan::UnloadFunctions(); // another user held the loader, so the driver name was ignored
	}

	REQUIRE_FALSE(isLoaded);
	CAPTURE(logLines);
	// the line names the call and the library, not "no Vulkan loader"
	CHECK(logLines.find("SDL_LoadObject") != std::string::npos);
	CHECK(logLines.find(MISSING_DRIVER_NAME) != std::string::npos);
}
