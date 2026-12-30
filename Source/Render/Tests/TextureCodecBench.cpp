// Source/Render/Tests/TextureCodecBench.cpp
// Measures the renderer's texture codecs on the images of one model.
//
// What it measures:
//   - Encoded bytes and encode time.
//   - Quality: peak signal to noise against the source after decoding with the library's own decoder.
//   - The mip residency of a 1920 x 1080 screen.
//
// Usage:
//   PrismLabTextureCodecBench <model.glb> [--quality fast|balanced|high] [--repeats N]
//
// What is compressed:
//   - Every image, with its full mip chain.
//   - Once for each distinct format that ChooseTextureFormat (TextureCompression.h) gives under four device descriptions.
//   - A desktop with BC7, BC5 and BC4 (the choice in use).
//   - A device with BC7 only.
//   - A mobile device with ASTC 4x4 only.
//   - One with no compressed format (RGBA8, lossless).
//
// Time:
//   - The encode time is the median of --repeats runs of CompressTexture on the calling thread (mip chain included).
//   - A warm-up pass before the table takes the one-time encoder set-up out of the first run.
//
// Quality is measured on level 0 over the channels the role uses:
//   - All four (COLOR, DATA).
//   - Red and green (NORMAL).
//   - Red (SINGLE_CHANNEL).
//
// Resident bytes:
//   - They are an estimate for a texture that fits the screen once: whole texture visible, no magnification, no partial view.
//   - A texture seen in part or magnified needs finer levels than the estimate keeps.
//
// Acceptance rule:
//   - Pick a format only if bytes fall at least 30 percent at PSNR within 1 dB.
//   - It is applied against the desktop choice, per image in the table and over the worst image in the totals.
//   - A policy whose totals are missing an image gets no verdict and no mean or worst figure.
//   - An image is missing when it failed to encode or decode, or the source image did not decode.

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

#include "Render/GLTFImport.h"
#include "Render/MipResidency.h"
#include "Render/TextureCompression.h"

namespace
{
	// The longer side of a 1920 x 1080 screen: a texture shown full width spans this many pixels at most (GetResidentMipBytes).
	constexpr u32 SCREEN_SIDE = 1920;
	constexpr u32 MINIMUM_REPEAT_COUNT = 1;
	constexpr u32 DEFAULT_REPEAT_COUNT = 3;
	constexpr u32 MAXIMUM_REPEAT_COUNT = 100;
	constexpr int DECIMAL_BASE = 10;
	// The acceptance rule: at least this many percent fewer bytes than the desktop choice, at no more than this many
	// decibels less PSNR.
	constexpr f64 GATE_MINIMUM_SAVING_PERCENT = 30.0;
	constexpr f64 GATE_MAXIMUM_LOSS_DECIBELS = 1.0;
	// A lossless result stands for this many decibels when a difference of two PSNR values is taken (PeakSignalToNoise returns
	// the same figure for identical data). Whether a result is lossless is decided from its samples, never from this value.
	constexpr f64 LOSSLESS_COMPARISON_DECIBELS = 99.0;
	// A lossy PSNR above this prints as this, so the column keeps its width (display only).
	constexpr f64 DISPLAY_MAXIMUM_DECIBELS = 999.99;
	constexpr u32 PIXEL_CHANNEL_COUNT = 4;
	constexpr f64 PERCENT = 100.0;
	// Channel masks for PeakSignalToNoise (bit 0 = red ... bit 3 = alpha).
	constexpr u32 CHANNELS_RGBA = 0xF;
	constexpr u32 CHANNELS_RG = 0x3;
	constexpr u32 CHANNELS_R = 0x1;
	// The warm-up image: one block of every format, so the encoders are set up before the first timed run.
	constexpr u32 WARM_UP_SIDE = 8;
	constexpr u32 WARM_UP_CHANNEL_COUNT = 4;
	constexpr u8 WARM_UP_VALUE = 128;
	constexpr u32 ROLE_COUNT = 4;
	constexpr char NO_VALUE[] = "n/a";

	// The device descriptions: what ChooseTextureFormat is asked for. DESKTOP is the choice in use and the rule's reference.
	enum class DevicePolicy : u32
	{
		DESKTOP,
		BC7_ONLY,
		ASTC_ONLY,
		UNCOMPRESSED,
	};

	constexpr u32 POLICY_COUNT = 4;
	constexpr u32 DESKTOP_POLICY = static_cast<u32>(DevicePolicy::DESKTOP);
	static_assert(static_cast<u32>(DevicePolicy::UNCOMPRESSED) + 1 == POLICY_COUNT);

	struct PolicyInfo
	{
		const char* m_Name = "";
		render::TextureCodecSupport m_Support;
	};

	// In DevicePolicy order.
	constexpr PolicyInfo POLICIES[POLICY_COUNT] =
	{
		{
			.m_Name = "desktop",
			.m_Support =
			{
				.m_HasBC7 = true,
				.m_HasBC5 = true,
				.m_HasBC4 = true,
				.m_HasASTC4x4 = false,
			},
		},
		{
			.m_Name = "bc7",
			.m_Support =
			{
				.m_HasBC7 = true,
				.m_HasBC5 = false,
				.m_HasBC4 = false,
				.m_HasASTC4x4 = false,
			},
		},
		{
			.m_Name = "astc",
			.m_Support =
			{
				.m_HasBC7 = false,
				.m_HasBC5 = false,
				.m_HasBC4 = false,
				.m_HasASTC4x4 = true,
			},
		},
		{
			.m_Name = "rgba8",
			.m_Support =
			{
				.m_HasBC7 = false,
				.m_HasBC5 = false,
				.m_HasBC4 = false,
				.m_HasASTC4x4 = false,
			},
		},
	};

	struct BenchOptions
	{
		const char* m_ModelPath = nullptr;
		render::CompressionQuality m_Quality = render::CompressionQuality::BALANCED;
		u32 m_RepeatCount = DEFAULT_REPEAT_COUNT;
	};

	// One image in one format.
	struct FormatResult
	{
		render::TextureFormat m_Format = render::TextureFormat::NONE;
		bool m_IsEncoded = false;
		u64 m_Bytes = 0; // the full chain
		u64 m_ResidentBytes = 0; // the chain cut for SCREEN_SIDE
		f64 m_EncodeMilliseconds = 0.0;
		bool m_IsQualityMeasured = false;
		bool m_IsLossless = false; // no compared sample differs from the source
		f64 m_SignalToNoise = 0.0; // decibels, level 0
	};

	// One image in every distinct format the policies give.
	struct ImageMeasurements
	{
		std::vector<FormatResult> m_Results;
		u32 m_ResultOfPolicy[POLICY_COUNT] = {};
	};

	// What one policy adds up to over the images.
	struct PolicyTotals
	{
		u64 m_Bytes = 0;
		u64 m_ResidentBytes = 0;
		f64 m_EncodeMilliseconds = 0.0;
		u32 m_ImageCount = 0; // images encoded under this policy
		u32 m_FailedCount = 0;
		u32 m_ComparedCount = 0; // images whose quality is measured under this policy and under the desktop one
		f64 m_DeltaSum = 0.0;
		f64 m_WorstDelta = std::numeric_limits<f64>::max();
	};

	const char* GetRoleName(render::TextureRole role)
	{
		switch (role)
		{
			case render::TextureRole::COLOR: return "COLOR";
			case render::TextureRole::DATA: return "DATA";
			case render::TextureRole::NORMAL: return "NORMAL";
			case render::TextureRole::SINGLE_CHANNEL: return "SINGLE_CHANNEL";
			case render::TextureRole::OPAQUE_COLOR: return "OPAQUE_COLOR";
		}

		return "?";
	}

	u32 GetQualityChannels(render::TextureRole role)
	{
		switch (role)
		{
			case render::TextureRole::NORMAL: return CHANNELS_RG;
			case render::TextureRole::SINGLE_CHANNEL: return CHANNELS_R;
			case render::TextureRole::COLOR:
			case render::TextureRole::OPAQUE_COLOR:
			case render::TextureRole::DATA: break;
		}

		return CHANNELS_RGBA;
	}

	const char* GetQualityName(render::CompressionQuality quality)
	{
		switch (quality)
		{
			case render::CompressionQuality::FAST: return "fast";
			case render::CompressionQuality::BALANCED: return "balanced";
			case render::CompressionQuality::HIGH: return "high";
		}

		return "?";
	}

	bool ParseQuality(const char* text, render::CompressionQuality& quality)
	{
		for (const render::CompressionQuality candidate :
			 { render::CompressionQuality::FAST, render::CompressionQuality::BALANCED, render::CompressionQuality::HIGH })
		{
			if (std::strcmp(text, GetQualityName(candidate)) == 0)
			{
				quality = candidate;

				return true;
			}
		}

		return false;
	}

	void PrintUsage()
	{
		std::fprintf
		(
			stderr,
			"usage: PrismLabTextureCodecBench <model.glb> [--quality fast|balanced|high] [--repeats N]\n"
			"  N is a whole number from %u to %u\n",
			MINIMUM_REPEAT_COUNT,
			MAXIMUM_REPEAT_COUNT
		);
	}

	// Reads the whole text as a decimal whole number in [minimum, maximum]. A sign, a space, a trailing character, an empty text
	// or a number too large for `unsigned long` is refused and `value` stays as it was.
	bool ParseBoundedCount(const char* text, u32 minimum, u32 maximum, u32& value)
	{
		const bool isDigitFirst = text[0] >= '0' && text[0] <= '9';

		if (!isDigitFirst)
		{
			return false;
		}

		char* end = nullptr;
		errno = 0;
		const unsigned long parsed = std::strtoul(text, &end, DECIMAL_BASE);
		const bool isWholeText = *end == '\0';
		const bool isInRange = errno == 0 && parsed >= minimum && parsed <= maximum;

		if (!isWholeText || !isInRange)
		{
			return false;
		}

		value = static_cast<u32>(parsed);

		return true;
	}

	// The median of the samples; for an even count the mean of the two middle ones. 0 for no samples.
	f64 GetMedian(std::vector<f64> samples)
	{
		if (samples.empty())
		{
			return 0.0;
		}

		std::sort(samples.begin(), samples.end());
		const size_t middle = samples.size() / 2;
		const bool isOddCount = (samples.size() % 2) == 1;

		return isOddCount ? samples[middle] : (samples[middle - 1] + samples[middle]) * 0.5;
	}

	// True when no sample of the channels in `channelMask` (bit 0 = red ... bit 3 = alpha) differs between the two images.
	bool AreSamplesIdentical(const u8* expected, const u8* actual, u64 pixelCount, u32 channelMask)
	{
		for (u64 pixel = 0; pixel < pixelCount; ++pixel)
		{
			for (u32 channel = 0; channel < PIXEL_CHANNEL_COUNT; ++channel)
			{
				const bool isCompared = (channelMask & (1u << channel)) != 0;
				const u64 sample = pixel * PIXEL_CHANNEL_COUNT + channel;

				if (isCompared && expected[sample] != actual[sample])
				{
					return false;
				}
			}
		}

		return true;
	}

	bool ParseArguments(int argumentCount, char** arguments, BenchOptions& options)
	{
		for (int index = 1; index < argumentCount; ++index)
		{
			const char* argument = arguments[index];
			const bool isFlag = std::strncmp(argument, "--", 2) == 0;
			const bool hasValue = index + 1 < argumentCount;

			if (!isFlag && options.m_ModelPath == nullptr)
			{
				options.m_ModelPath = argument;
			}
			else if (std::strcmp(argument, "--quality") == 0 && hasValue)
			{
				index += 1; // the value; clang rejects ++ here, the loop header already steps

				if (!ParseQuality(arguments[index], options.m_Quality))
				{
					return false;
				}
			}
			else if (std::strcmp(argument, "--repeats") == 0 && hasValue)
			{
				index += 1; // the value; clang rejects ++ here, the loop header already steps

				if (!ParseBoundedCount(arguments[index], MINIMUM_REPEAT_COUNT, MAXIMUM_REPEAT_COUNT, options.m_RepeatCount))
				{
					return false;
				}
			}
			else
			{
				return false;
			}
		}

		return options.m_ModelPath != nullptr;
	}

	f64 SavingPercent(u64 reference, u64 value)
	{
		if (reference == 0)
		{
			return 0.0;
		}

		return (1.0 - static_cast<f64>(value) / static_cast<f64>(reference)) * PERCENT;
	}

	bool PassesGate(f64 savingPercent, f64 signalToNoiseDelta)
	{
		const bool areBytesLowEnough = savingPercent >= GATE_MINIMUM_SAVING_PERCENT;
		const bool isQualityCloseEnough = signalToNoiseDelta >= -GATE_MAXIMUM_LOSS_DECIBELS;

		return areBytesLowEnough && isQualityCloseEnough;
	}

	// Compresses the image `repeatCount` times and fills `result`; the figures come from the last run, the time is the median.
	bool MeasureFormat
	(
		const render::ModelImage& image,
		render::TextureRole role,
		render::TextureFormat format,
		const BenchOptions& options,
		FormatResult& result
	)
	{
		result = {};
		result.m_Format = format;
		const render::CompressOptions compressOptions = { .m_Quality = options.m_Quality };
		render::CompressedTexture texture;
		std::vector<f64> samples;

		for (u32 repeat = 0; repeat < options.m_RepeatCount; ++repeat)
		{
			const auto start = std::chrono::steady_clock::now();
			const bool didCompress =
				render::CompressTexture(image.m_Rgba, image.m_Width, image.m_Height, role, format, compressOptions, texture);

			const auto elapsed = std::chrono::steady_clock::now() - start;

			if (!didCompress)
			{
				return false;
			}

			samples.push_back(std::chrono::duration<f64, std::milli>(elapsed).count());
		}

		result.m_IsEncoded = true;
		result.m_Bytes = static_cast<u64>(texture.m_Data.size());
		result.m_ResidentBytes = render::GetResidentMipBytes(image.m_Width, image.m_Height, format, SCREEN_SIDE);
		result.m_EncodeMilliseconds = GetMedian(samples);
		const u64 expectedBytes = render::GetMipChainBytes(image.m_Width, image.m_Height, format, 0);

		if (expectedBytes != result.m_Bytes)
		{
			std::fprintf
			(
				stderr,
				"warning: %s chain is %llu bytes, GetMipChainBytes says %llu\n",
				render::GetTextureFormatInfo(format).m_Name,
				static_cast<unsigned long long>(result.m_Bytes),
				static_cast<unsigned long long>(expectedBytes)
			);
		}

		std::vector<u8> decoded;

		const bool didDecode = render::DecompressLevel(texture, 0, decoded);
		const u64 pixelCount = static_cast<u64>(image.m_Width) * image.m_Height;
		const u64 sampleCount = pixelCount * PIXEL_CHANNEL_COUNT;
		const bool isSizeMatching = decoded.size() >= sampleCount && image.m_Rgba.size() >= sampleCount;

		if (didDecode && isSizeMatching)
		{
			const u32 channels = GetQualityChannels(role);
			result.m_IsQualityMeasured = true;
			result.m_IsLossless = AreSamplesIdentical(image.m_Rgba.data(), decoded.data(), pixelCount, channels);
			result.m_SignalToNoise = render::PeakSignalToNoise(image.m_Rgba.data(), decoded.data(), pixelCount, channels);
		}

		return true;
	}

	// One compression of a tiny image in every format, outside the timing.
	void WarmUpEncoders()
	{
		const std::vector<u8> pixels(static_cast<size_t>(WARM_UP_SIDE) * WARM_UP_SIDE * WARM_UP_CHANNEL_COUNT, WARM_UP_VALUE);
		const render::TextureRole roles[ROLE_COUNT] =
		{
			render::TextureRole::COLOR,
			render::TextureRole::DATA,
			render::TextureRole::NORMAL,
			render::TextureRole::SINGLE_CHANNEL,
		};

		for (const render::TextureRole role : roles)
		{
			for (const PolicyInfo& policy : POLICIES)
			{
				const render::TextureFormat format =
					render::ChooseTextureFormat(policy.m_Support, role, false, WARM_UP_SIDE, WARM_UP_SIDE);

				render::CompressedTexture texture;
				render::CompressTexture(pixels, WARM_UP_SIDE, WARM_UP_SIDE, role, format, {}, texture);
			}
		}
	}

	u32 FindResult(const ImageMeasurements& measurements, render::TextureFormat format)
	{
		for (u32 index = 0; index < measurements.m_Results.size(); ++index)
		{
			if (measurements.m_Results[index].m_Format == format)
			{
				return index;
			}
		}

		return static_cast<u32>(measurements.m_Results.size());
	}

	void MeasureImage
	(
		const render::ModelImage& image,
		render::TextureRole role,
		const BenchOptions& options,
		ImageMeasurements& measurements
	)
	{
		for (u32 policy = 0; policy < POLICY_COUNT; ++policy)
		{
			const render::TextureFormat format =
				render::ChooseTextureFormat(POLICIES[policy].m_Support, role, image.m_IsSrgb, image.m_Width, image.m_Height);

			const u32 resultIndex = FindResult(measurements, format);

			if (resultIndex == measurements.m_Results.size())
			{
				FormatResult result;
				MeasureFormat(image, role, format, options, result);
				measurements.m_Results.push_back(result);
			}

			measurements.m_ResultOfPolicy[policy] = resultIndex;
		}
	}

	std::string FormatQualityText(const FormatResult& result)
	{
		if (!result.m_IsQualityMeasured)
		{
			return NO_VALUE;
		}

		if (result.m_IsLossless)
		{
			return "lossless";
		}

		char text[32];
		std::snprintf(text, sizeof(text), "%.2f", std::min(result.m_SignalToNoise, DISPLAY_MAXIMUM_DECIBELS));

		return text;
	}

	// The PSNR of `result` minus the PSNR of `reference`. A lossless result counts as LOSSLESS_COMPARISON_DECIBELS; a lossless
	// result is never taken as worse than a lossy reference and a lossy result never as better than a lossless one.
	f64 GetSignalToNoiseDelta(const FormatResult& result, const FormatResult& reference)
	{
		const f64 resultDecibels = result.m_IsLossless ? LOSSLESS_COMPARISON_DECIBELS : result.m_SignalToNoise;
		const f64 referenceDecibels = reference.m_IsLossless ? LOSSLESS_COMPARISON_DECIBELS : reference.m_SignalToNoise;
		const f64 delta = resultDecibels - referenceDecibels;

		if (result.m_IsLossless)
		{
			return std::max(delta, 0.0);
		}

		if (reference.m_IsLossless)
		{
			return std::min(delta, 0.0);
		}

		return delta;
	}

	std::string JoinPolicyNames(const ImageMeasurements& measurements, u32 resultIndex)
	{
		std::string names;

		for (u32 policy = 0; policy < POLICY_COUNT; ++policy)
		{
			if (measurements.m_ResultOfPolicy[policy] != resultIndex)
			{
				continue;
			}

			names += names.empty() ? "" : ",";
			names += POLICIES[policy].m_Name;
		}

		return names;
	}

	// "baseline" for the desktop choice, else PASS / FAIL of the rule against it; "unmeasured" when a quality figure is
	// missing.
	const char* GetGateText(const ImageMeasurements& measurements, u32 resultIndex)
	{
		const FormatResult& reference = measurements.m_Results[measurements.m_ResultOfPolicy[DESKTOP_POLICY]];
		const FormatResult& result = measurements.m_Results[resultIndex];

		if (resultIndex == measurements.m_ResultOfPolicy[DESKTOP_POLICY])
		{
			return "baseline";
		}

		if (!result.m_IsQualityMeasured || !reference.m_IsQualityMeasured)
		{
			return "unmeasured";
		}

		const f64 saving = SavingPercent(reference.m_Bytes, result.m_Bytes);

		return PassesGate(saving, GetSignalToNoiseDelta(result, reference)) ? "PASS" : "FAIL";
	}

	void PrintTableHeader()
	{
		std::printf
		(
			"%5s %-14s %-11s %-13s %-16s %12s %12s %9s %10s %9s %10s %10s  %s\n",
			"image",
			"role",
			"size",
			"format",
			"policies",
			"bytes",
			"resident",
			"cut %",
			"encode ms",
			"PSNR dB",
			"best %",
			"vs desk %",
			"gate"
		);
	}

	void PrintImageRows
	(
		u32 imageIndex,
		const render::ModelImage& image,
		render::TextureRole role,
		const ImageMeasurements& measurements
	)
	{
		u64 bestBytes = std::numeric_limits<u64>::max();

		for (const FormatResult& result : measurements.m_Results)
		{
			if (result.m_IsEncoded)
			{
				bestBytes = std::min(bestBytes, result.m_Bytes);
			}
		}

		const FormatResult& reference = measurements.m_Results[measurements.m_ResultOfPolicy[DESKTOP_POLICY]];

		for (u32 index = 0; index < measurements.m_Results.size(); ++index)
		{
			const FormatResult& result = measurements.m_Results[index];
			char size[24];
			std::snprintf(size, sizeof(size), "%ux%u", image.m_Width, image.m_Height);
			const char* formatName = render::GetTextureFormatInfo(result.m_Format).m_Name;
			const std::string policies = JoinPolicyNames(measurements, index);

			if (!result.m_IsEncoded)
			{
				std::printf
				(
					"%5u %-14s %-11s %-13s %-16s  not encoded\n",
					imageIndex,
					GetRoleName(role),
					size,
					formatName,
					policies.c_str()
				);

				continue;
			}

			const std::string quality = FormatQualityText(result);
			const f64 residentCut = SavingPercent(result.m_Bytes, result.m_ResidentBytes);
			const f64 bestSaves = SavingPercent(result.m_Bytes, bestBytes);
			const f64 versusDesktop = SavingPercent(reference.m_Bytes, result.m_Bytes);
			std::printf
			(
				"%5u %-14s %-11s %-13s %-16s %12llu %12llu %9.1f %10.2f %9s %10.1f %10.1f  %s\n",
				imageIndex,
				GetRoleName(role),
				size,
				formatName,
				policies.c_str(),
				static_cast<unsigned long long>(result.m_Bytes),
				static_cast<unsigned long long>(result.m_ResidentBytes),
				residentCut,
				result.m_EncodeMilliseconds,
				quality.c_str(),
				bestSaves,
				versusDesktop,
				GetGateText(measurements, index)
			);
		}
	}

	void AddToTotals(const ImageMeasurements& measurements, PolicyTotals (&totals)[POLICY_COUNT])
	{
		const FormatResult& reference = measurements.m_Results[measurements.m_ResultOfPolicy[DESKTOP_POLICY]];

		for (u32 policy = 0; policy < POLICY_COUNT; ++policy)
		{
			const FormatResult& result = measurements.m_Results[measurements.m_ResultOfPolicy[policy]];
			PolicyTotals& total = totals[policy];

			if (!result.m_IsEncoded)
			{
				++total.m_FailedCount;

				continue;
			}

			++total.m_ImageCount;
			total.m_Bytes += result.m_Bytes;
			total.m_ResidentBytes += result.m_ResidentBytes;
			total.m_EncodeMilliseconds += result.m_EncodeMilliseconds;
			const bool areBothMeasured = result.m_IsQualityMeasured && reference.m_IsQualityMeasured;

			if (areBothMeasured)
			{
				const f64 delta = GetSignalToNoiseDelta(result, reference);
				++total.m_ComparedCount;
				total.m_DeltaSum += delta;
				total.m_WorstDelta = std::min(total.m_WorstDelta, delta);
			}
		}
	}

	std::string FormatPercent(f64 percent)
	{
		char text[32];
		std::snprintf(text, sizeof(text), "%.1f", percent);

		return text;
	}

	// "n/a" for a figure that cannot be given.
	std::string FormatDecibels(bool isAvailable, f64 decibels)
	{
		if (!isAvailable)
		{
			return NO_VALUE;
		}

		char text[32];
		std::snprintf(text, sizeof(text), "%.2f", decibels);

		return text;
	}

	void PrintTotals(const PolicyTotals (&totals)[POLICY_COUNT], u32 measuredImageCount, u32 skippedImageCount)
	{
		const PolicyTotals& reference = totals[DESKTOP_POLICY];
		std::printf
		(
			"\nTotals over the images (bytes of the full chain; resident = chain cut for a %u pixel screen, the estimate for a "
			"texture that fits the screen once)\n",
			SCREEN_SIDE
		);

		std::printf
		(
			"Images: %u measured, %u skipped (the source image did not decode)\n",
			measuredImageCount,
			skippedImageCount
		);

		std::printf
		(
			"%-9s %6s %14s %14s %9s %12s %10s %12s %12s  %s\n",
			"policy",
			"images",
			"bytes",
			"resident",
			"cut %",
			"encode ms",
			"vs desk %",
			"mean dPSNR",
			"worst dPSNR",
			"gate"
		);

		for (u32 policy = 0; policy < POLICY_COUNT; ++policy)
		{
			const PolicyTotals& total = totals[policy];
			const f64 residentCut = SavingPercent(total.m_Bytes, total.m_ResidentBytes);
			// The bytes of two policies compare only when both hold every measured image.
			const bool areBytesComparable =
				total.m_ImageCount == measuredImageCount && reference.m_ImageCount == measuredImageCount;
			const f64 versusDesktop = SavingPercent(reference.m_Bytes, total.m_Bytes);
			const std::string versusDesktopText = areBytesComparable ? FormatPercent(versusDesktop) : std::string(NO_VALUE);
			// A mean, a worst figure and a verdict stand for all images or for none: a source image that did not decode is one
			// the policy was never measured on.
			const bool isEveryImageSeen = skippedImageCount == 0;
			const bool isComplete = isEveryImageSeen && measuredImageCount > 0 && total.m_ComparedCount == measuredImageCount;
			const f64 meanDelta = isComplete ? total.m_DeltaSum / static_cast<f64>(total.m_ComparedCount) : 0.0;
			const std::string meanText = FormatDecibels(isComplete, meanDelta);
			const std::string worstText = FormatDecibels(isComplete, total.m_WorstDelta);
			char incompleteText[64];
			std::snprintf
			(
				incompleteText,
				sizeof(incompleteText),
				"%s (%u of %u images compared, %u skipped)",
				NO_VALUE,
				total.m_ComparedCount,
				measuredImageCount,
				skippedImageCount
			);

			const char* gate = incompleteText;

			if (policy == DESKTOP_POLICY)
			{
				gate = "baseline";
			}
			else if (isComplete && areBytesComparable)
			{
				gate = PassesGate(versusDesktop, total.m_WorstDelta) ? "PASS" : "FAIL";
			}

			std::printf
			(
				"%-9s %6u %14llu %14llu %9.1f %12.1f %10s %12s %12s  %s\n",
				POLICIES[policy].m_Name,
				total.m_ImageCount,
				static_cast<unsigned long long>(total.m_Bytes),
				static_cast<unsigned long long>(total.m_ResidentBytes),
				residentCut,
				total.m_EncodeMilliseconds,
				versusDesktopText.c_str(),
				meanText.c_str(),
				worstText.c_str(),
				gate
			);
		}

		std::printf
		(
			"\nAcceptance rule: pick a format only if bytes fall at least %.0f percent at PSNR within %.0f dB "
			"(against the desktop choice; the totals use the worst image; a policy missing an image gets no verdict).\n",
			GATE_MINIMUM_SAVING_PERCENT,
			GATE_MAXIMUM_LOSS_DECIBELS
		);

		std::printf
		(
			"PSNR: level 0 after decoding with the codec library's own decoder; lossless = no compared sample differs.\n"
		);
	}
} // namespace

int main(int argumentCount, char** arguments)
{
	BenchOptions options;

	if (!ParseArguments(argumentCount, arguments, options))
	{
		PrintUsage();

		return 2;
	}

	// Only the images are needed: no mesh reordering or tangents.
	render::GLTFImportOptions importOptions;
	importOptions.m_AreTangentsGenerated = false;
	importOptions.m_IsMeshOptimized = false;
	render::ModelAsset model;
	render::GLTFReport report;

	if (!render::ImportGLTFFile(options.m_ModelPath, model, report, importOptions))
	{
		std::fprintf(stderr, "PrismLabTextureCodecBench: %s\n", report.m_Error.c_str());

		return 1;
	}

	const std::vector<render::TextureRole> roles = render::ClassifyModelImages(model);
	std::printf
	(
		"PrismLabTextureCodecBench: %s, %zu image(s), quality %s, %u run(s) per format, one thread\n",
		options.m_ModelPath,
		model.m_Images.size(),
		GetQualityName(options.m_Quality),
		options.m_RepeatCount
	);

	std::printf
	(
		"resident = the chain cut for a %u pixel screen: the estimate for a texture that fits the screen once (whole texture "
		"visible, no magnification, no partial view); a texture seen in part or magnified needs finer levels\n",
		SCREEN_SIDE
	);

	WarmUpEncoders();
	PrintTableHeader();
	PolicyTotals totals[POLICY_COUNT];
	u32 measuredImageCount = 0;
	u32 skippedImageCount = 0;

	for (u32 index = 0; index < model.m_Images.size(); ++index)
	{
		const render::ModelImage& image = model.m_Images[index];

		if (image.m_Rgba.empty())
		{
			std::printf("%5u skipped: the image did not decode\n", index);
			++skippedImageCount;

			continue;
		}

		ImageMeasurements measurements;
		MeasureImage(image, roles[index], options, measurements);
		PrintImageRows(index, image, roles[index], measurements);
		AddToTotals(measurements, totals);
		++measuredImageCount;
	}

	PrintTotals(totals, measuredImageCount, skippedImageCount);

	return 0;
}
