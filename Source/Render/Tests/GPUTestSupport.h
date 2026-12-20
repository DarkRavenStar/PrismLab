// Source/Render/Tests/GPUTestSupport.h
// What every GPU test program and the prismlab_render tool shared as copies: the skip exit code, the
// --backend / --disable-tier options, device creation with the skip message, SavePNG, picture comparison and the closing
// PASS / FAIL line. Linked as prismlab_render_gpu_test_support (Source/Render/CMakeLists.txt).

#pragma once

#include <string>
#include <vector>

#include "Core/BasicTypes.h"
#include "Render/Device.h"

namespace render::gputest
{
	// Exit code of a program that could not run (no device, shaders not compiled): CTest SKIP_RETURN_CODE in Source/Render/Tests/CMakeLists.txt.
	inline constexpr int EXIT_SKIPPED = 77;

	// The options every program takes: --backend <name>, --frame-slots 1|2, --disable-tier <list|all> (repeatable; native Vulkan
	// only) and --max-draw-indirect <n> (DeviceDesc::m_MaxDrawIndirectCount; 1 = the Mali-G78 draw path).
	struct CommonOptions
	{
		const char* m_Backend = nullptr;
		u32 m_DisabledTiers = 0;
		u32 m_FrameSlotCount = 0;
		u32 m_MaxDrawIndirectCount = 0; // 0 = the device's limit
	};

	// Consumes argv[i] (and its value, advancing `i`) when it is one of the common options; false when it is the program's own.
	bool ParseCommonOption(int argc, char** argv, int& i, CommonOptions& options);

	// Creates the device the options ask for. On failure prints "SKIP: no GPU device ..." and returns false: the caller returns EXIT_SKIPPED.
	// With PRISMLAB_REQUIRE_GPU set (not empty, not 0) it prints "FAIL: no GPU device ..." and exits with 1 instead, without
	// running destructors (a device created earlier may still be alive).
	bool CreateTestDevice(Device& device, const CommonOptions& options);

	// True when PRISMLAB_REQUIRE_GPU is set (not empty, not 0): a device that cannot be created is a failure, not a skip.
	bool IsGPURequired();

	// True when the device's validation layer reported no message. When the layer is not loaded (native Vulkan loads it with
	// PRISMLAB_VULKAN_VALIDATION=1) "no messages" proves nothing: the first call prints that once, so the log says so.
	bool HasNoValidationMessages(const Device& device);

	// Closing line "PASS (n failed checks)" or "FAIL (...)"; returns the process exit code (0 pass, 1 fail).
	int FinishTest(u32 failureCount);

	// Writes RGBA8 pixels as a PNG; false (with the SDL message on stderr) when the file cannot be written.
	bool SavePNG(const std::string& path, const std::vector<u8>& rgba, u32 width, u32 height);

	// Largest possible difference of one 8-bit channel.
	constexpr f64 MAXIMUM_CHANNEL_DIFFERENCE = 255.0;

	// Difference of two RGBA8 pictures over their colour channels (alpha is ignored).
	// An empty picture or two pictures of different sizes count as completely different (mean 255, bad fraction 1).
	struct PictureDifference
	{
		f64 m_Mean = 0.0; // mean absolute channel difference, 0..255
		// share of pixels whose worst channel differs by more than the threshold
		f64 m_BadFraction = 0.0;
		u32 m_MaxDifference = 0; // worst single channel difference
	};

	PictureDifference ComparePictures(const std::vector<u8>& a, const std::vector<u8>& b, u32 badThreshold);
} // namespace render::gputest
