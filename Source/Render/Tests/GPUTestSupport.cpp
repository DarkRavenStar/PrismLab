// Source/Render/Tests/GPUTestSupport.cpp
// See GPUTestSupport.h.

#include "GPUTestSupport.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "SDL3/SDL.h"

namespace
{
	// Environment variable that turns "no device" from a skip into a failure (Docs/Modules/Test.md).
	constexpr const char* REQUIRE_GPU_VARIABLE = "PRISMLAB_REQUIRE_GPU";
} // namespace

namespace render::gputest
{
	bool ParseCommonOption(int argc, char** argv, int& i, CommonOptions& options)
	{
		if (i + 1 >= argc)
		{
			return false;
		}

		if (std::strcmp(argv[i], "--backend") == 0)
		{
			options.m_Backend = argv[++i];

			return true;
		}

		if (std::strcmp(argv[i], "--frame-slots") == 0)
		{
			options.m_FrameSlotCount = static_cast<u32>(std::strtoul(argv[++i], nullptr, 10));

			return true;
		}

		if (std::strcmp(argv[i], "--disable-tier") == 0)
		{
			options.m_DisabledTiers |= ParseTierList(argv[++i]);

			return true;
		}

		if (std::strcmp(argv[i], "--max-draw-indirect") == 0)
		{
			options.m_MaxDrawIndirectCount = static_cast<u32>(std::strtoul(argv[++i], nullptr, 10));

			return true;
		}

		return false;
	}

	bool CreateTestDevice(Device& device, const CommonOptions& options)
	{
		if (!CreateDevice
			(
				device,
				{
					.m_Backend = options.m_Backend,
					.m_DisabledTiers = options.m_DisabledTiers,
					.m_IsDebugMode = false,
					.m_FrameSlotCount = options.m_FrameSlotCount,
					.m_MaxDrawIndirectCount = options.m_MaxDrawIndirectCount,
				}
			))
		{
			const bool isGpuRequired = IsGPURequired();
			std::printf
			(
				"%s: no GPU device%s%s\n",
				isGpuRequired ? "FAIL" : "SKIP",
				options.m_Backend ? " for backend " : "",
				options.m_Backend ? options.m_Backend : ""
			);

			if (isGpuRequired)
			{
				// _Exit skips the static destructors, which could crash with a device the caller created before this one
				std::fflush(nullptr);
				std::_Exit(EXIT_FAILURE);
			}

			return false;
		}

		return true;
	}

	bool IsGPURequired()
	{
		// A machine that has a GPU sets PRISMLAB_REQUIRE_GPU.
		const char* requireGpu = SDL_getenv(REQUIRE_GPU_VARIABLE);

		return requireGpu != nullptr && requireGpu[0] != '\0' && requireGpu[0] != '0';
	}

	bool HasNoValidationMessages(const Device& device)
	{
		static bool hasNoted = false;
		const bool isLayerActive = IsValidationActive(device);

		if (!isLayerActive && !hasNoted)
		{
			std::printf
			(
				"  note: the validation layer is not active on this device; the validation message checks prove nothing\n"
			);

			hasNoted = true;
		}

		return GetValidationMessageCount(device) == 0;
	}

	int FinishTest(u32 failureCount)
	{
		std::printf("%s (%u failed checks)\n", failureCount == 0 ? "PASS" : "FAIL", failureCount);

		return failureCount == 0 ? 0 : 1;
	}

	bool SavePNG(const std::string& path, const std::vector<u8>& rgba, u32 width, u32 height)
	{
		SDL_Surface* surface = SDL_CreateSurfaceFrom
		(
			static_cast<int>(width),
			static_cast<int>(height),
			SDL_PIXELFORMAT_RGBA32,
			const_cast<u8*>(rgba.data()),
			static_cast<int>(width * 4)
		);

		if (surface == nullptr)
		{
			return false;
		}

		const bool ok = SDL_SavePNG(surface, path.c_str());
		SDL_DestroySurface(surface);

		if (!ok)
		{
			std::fprintf(stderr, "cannot write %s: %s\n", path.c_str(), SDL_GetError());
		}

		return ok;
	}

	PictureDifference ComparePictures(const std::vector<u8>& a, const std::vector<u8>& b, u32 badThreshold)
	{
		PictureDifference result;
		const size_t pixels = a.size() / 4;

		// Pictures that cannot be compared (a failed readback is empty, a wrong size differs) count as entirely different,
		// so a check for "the same picture" fails instead of passing on nothing.
		if (pixels == 0 || a.size() != b.size())
		{
			result.m_Mean = MAXIMUM_CHANNEL_DIFFERENCE;
			result.m_BadFraction = 1.0;
			result.m_MaxDifference = static_cast<u32>(MAXIMUM_CHANNEL_DIFFERENCE);

			return result;
		}

		f64 sum = 0.0;
		u32 badCount = 0;

		for (size_t p = 0; p < pixels; ++p)
		{
			u32 worst = 0;

			for (u32 c = 0; c < 3; ++c) // alpha is always 255
			{
				const u32 d = static_cast<u32>(std::abs(static_cast<int>(a[p * 4 + c]) - static_cast<int>(b[p * 4 + c])));

				sum += d;
				worst = std::max(worst, d);
			}
			result.m_MaxDifference = std::max(result.m_MaxDifference, worst);
			badCount += worst > badThreshold ? 1u : 0u;
		}

		result.m_Mean = sum / (static_cast<f64>(pixels) * 3.0);
		result.m_BadFraction = static_cast<f64>(badCount) / static_cast<f64>(pixels);

		return result;
	}
} // namespace render::gputest
