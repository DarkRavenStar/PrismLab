// Source/Material/Bench/ShaderBlobCopyBench.cpp
// Not a CTest test: what handing a shader result to a caller costs as a copy and as a shared blob.
//
// What is compared:
//   - QueryShader and the cache hit path copy a material::ShaderResult, whose m_Blob is a std::vector<u8> of DXIL or SPIR-V.
//   - The comparison is a std::shared_ptr<const std::vector<u8>> that every reader shares.
//
// Per blob size (4 KiB, 64 KiB, 512 KiB) this prints the nanoseconds per operation of:
//   copy assign         `out = source` into one ShaderResult reused across iterations, as QueryShader does into its `out`
//                       (the bytes are copied into the capacity `out` already holds; a first assignment also allocates)
//   copy construct      `ShaderResult copy = source` into a new ShaderResult (allocation, copy of the bytes, copy of the error)
//   share handout       copy constructing a result that holds the blob as a shared_ptr (one atomic increment)
//   publish by move     building the shared blob by moving the compiled vector in (one small allocation)
//   publish by copy     building the shared blob from a copy of the vector, when the compiled bytes must stay in place
//
// Cache:
//   - All numbers are with a warm cache: the source blob was just touched, so large copies are not slowed by memory.
//   - A cold copy is slower, so the warm copy numbers understate what sharing saves.
//
// USAGE: PrismLabMaterialBlobCopyBench [--repeat N]     (build Release: cmake --build --preset msvc-release)

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "Material/ShaderService.h"

namespace
{
	constexpr u32 DEFAULT_REPEAT = 15; // timed samples per case; the median is printed
	constexpr u32 BLOB_SIZES[] = { 4u << 10, 64u << 10, 512u << 10 }; // bytes: a small pixel shader up to a large one
	// Each sample runs enough operations to take a measurable time: copies move this many bytes in total, the handouts below
	// the fixed operation count.
	constexpr u64 BYTES_PER_SAMPLE = 64ull << 20;
	constexpr u32 HANDOUT_OPERATIONS = 1000000;
	constexpr f64 NANOSECONDS_PER_SECOND = 1e9;
	constexpr u32 PATTERN_MULTIPLIER = 31; // fills the blob with bytes a compressor or the optimiser cannot fold away
	constexpr const char* TYPICAL_ERROR_TEXT = ""; // a good result carries no error text

	// A ShaderResult whose blob is shared instead of owned, with the other fields unchanged: what a reader would copy.
	struct SharedShaderResult
	{
		material::ShaderState m_State = material::ShaderState::NONE;
		std::shared_ptr<const std::vector<u8>> m_Blob{};
		u64 m_Hash = 0;
		std::string m_Error{};
		bool m_IsFromCache = false;
		f32 m_CompileMilliseconds = 0.0f;
		u64 m_Revision = 0;
	};

	// Written through after every operation so the copies cannot be optimised away.
	const u8* volatile g_SinkPointer = nullptr;
	volatile u64 g_SinkValue = 0;

	std::vector<u8> MakeBlob(u32 size)
	{
		std::vector<u8> blob(size);

		for (u32 i = 0; i < size; ++i)
		{
			blob[i] = static_cast<u8>(i * PATTERN_MULTIPLIER);
		}

		return blob;
	}

	// Median over `repeat` samples of the time per operation, in nanoseconds; `work(count)` runs `count` operations.
	template <typename Work>
	f64 MedianNanosecondsPerOperation(u32 repeat, u32 operationCount, Work work)
	{
		std::vector<f64> samples;

		for (u32 i = 0; i < repeat; ++i)
		{
			const auto start = std::chrono::steady_clock::now();
			work(operationCount);
			const f64 seconds = std::chrono::duration<f64>(std::chrono::steady_clock::now() - start).count();
			samples.push_back(seconds * NANOSECONDS_PER_SECOND / static_cast<f64>(operationCount));
		}

		std::sort(samples.begin(), samples.end());

		return samples[samples.size() / 2];
	}

	material::ShaderResult MakeResult(u32 size)
	{
		material::ShaderResult source;
		source.m_State = material::ShaderState::READY;
		source.m_Blob = MakeBlob(size);
		source.m_Error = TYPICAL_ERROR_TEXT;

		return source;
	}

	f64 CopyAssignNanoseconds(u32 repeat, u32 size)
	{
		const material::ShaderResult source = MakeResult(size);
		const u32 operationCount = static_cast<u32>(std::max<u64>(1, BYTES_PER_SAMPLE / size));
		material::ShaderResult out; // reused by every iteration, so it keeps its capacity like a caller that reuses `out`

		return MedianNanosecondsPerOperation
		(
			repeat,
			operationCount,
			[&](u32 count)
			{
				for (u32 i = 0; i < count; ++i)
				{
					out = source;
					g_SinkPointer = out.m_Blob.data();
					g_SinkValue = g_SinkValue + out.m_Blob[size / 2];
				}
			}
		);
	}

	f64 CopyConstructNanoseconds(u32 repeat, u32 size)
	{
		const material::ShaderResult source = MakeResult(size);
		const u32 operationCount = static_cast<u32>(std::max<u64>(1, BYTES_PER_SAMPLE / size));

		return MedianNanosecondsPerOperation
		(
			repeat,
			operationCount,
			[&](u32 count)
			{
				for (u32 i = 0; i < count; ++i)
				{
					const material::ShaderResult copy = source;
					g_SinkPointer = copy.m_Blob.data();
					g_SinkValue = g_SinkValue + copy.m_Blob[size / 2];
				}
			}
		);
	}

	f64 ShareHandoutNanoseconds(u32 repeat, u32 size)
	{
		SharedShaderResult source;
		source.m_State = material::ShaderState::READY;
		source.m_Blob = std::make_shared<const std::vector<u8>>(MakeBlob(size));
		source.m_Error = TYPICAL_ERROR_TEXT;

		return MedianNanosecondsPerOperation
		(
			repeat,
			HANDOUT_OPERATIONS,
			[&](u32 count)
			{
				for (u32 i = 0; i < count; ++i)
				{
					const SharedShaderResult copy = source;
					g_SinkPointer = copy.m_Blob->data();
					g_SinkValue = g_SinkValue + static_cast<u64>(copy.m_Blob.use_count());
				}
			}
		);
	}

	f64 PublishByMoveNanoseconds(u32 repeat, u32 size)
	{
		std::shared_ptr<std::vector<u8>> published = std::make_shared<std::vector<u8>>(MakeBlob(size));

		return MedianNanosecondsPerOperation
		(
			repeat,
			HANDOUT_OPERATIONS,
			[&](u32 count)
			{
				for (u32 i = 0; i < count; ++i)
				{
					// The bytes move from one shared object to the next; only the small allocation of the new object is paid.
					std::vector<u8> compiled = std::move(*published);
					published = std::make_shared<std::vector<u8>>(std::move(compiled));
					const std::shared_ptr<const std::vector<u8>> handout = published;
					g_SinkPointer = handout->data();
				}
			}
		);
	}

	f64 PublishByCopyNanoseconds(u32 repeat, u32 size)
	{
		const u32 operationCount = static_cast<u32>(std::max<u64>(1, BYTES_PER_SAMPLE / size));
		const std::vector<u8> blob = MakeBlob(size);

		return MedianNanosecondsPerOperation
		(
			repeat,
			operationCount,
			[&](u32 count)
			{
				for (u32 i = 0; i < count; ++i)
				{
					const std::shared_ptr<const std::vector<u8>> shared = std::make_shared<const std::vector<u8>>(blob);
					g_SinkPointer = shared->data();
				}
			}
		);
	}

	// Reads a whole decimal number above zero (a zero repeat would leave no sample to take the median of); false otherwise.
	bool ParsePositiveCount(const char* text, u32& count)
	{
		const char* const textEnd = text + std::strlen(text);
		u32 parsed = 0;
		const auto [end, error] = std::from_chars(text, textEnd, parsed);

		if (error != std::errc{} || end != textEnd || parsed == 0)
		{
			return false;
		}

		count = parsed;

		return true;
	}
} // namespace

int main(int argc, char** argv)
{
	u32 repeat = DEFAULT_REPEAT;

	// the only option takes one value, so each pass reads a flag and its value
	for (int i = 1; i < argc; i += 2)
	{
		const bool isRepeatFlag = std::strcmp(argv[i], "--repeat") == 0;
		const bool hasValue = i + 1 < argc;
		bool isValueValid = false;

		if (isRepeatFlag && hasValue)
		{
			isValueValid = ParsePositiveCount(argv[i + 1], repeat);
		}

		// an unknown flag, a flag with no value and a value that is not a positive number are all a usage error
		if (!isValueValid)
		{
			std::printf("Usage: PrismLabMaterialBlobCopyBench [--repeat N]\n");

			return 1;
		}
	}

	std::printf("repeat %u; ns per operation (median); blob = std::vector<u8> of the given size\n", repeat);
	std::printf
	(
		"%10s %13s %15s %15s %18s %18s\n",
		"blob KiB",
		"copy assign",
		"copy construct",
		"share handout",
		"publish by move",
		"publish by copy"
	);

	for (const u32 size : BLOB_SIZES)
	{
		std::printf
		(
			"%10u %13.1f %15.1f %15.1f %18.1f %18.1f\n",
			size >> 10,
			CopyAssignNanoseconds(repeat, size),
			CopyConstructNanoseconds(repeat, size),
			ShareHandoutNanoseconds(repeat, size),
			PublishByMoveNanoseconds(repeat, size),
			PublishByCopyNanoseconds(repeat, size)
		);
	}

	return 0;
}
