// Source/Scene/Bench/PermuteBench.cpp
// PrismLabScenePermuteBench: the row compaction of the scene tables (PermuteColumn in Scene.cpp).
// It compares the sequential loop against chunks on the job system.
//
// Usage: PrismLabScenePermuteBench [--repeat N] [--sizes 1000,10000,100000,1000000] [--workers 1,3,7] [--chunks 4096,32768]
//        PrismLabScenePermuteBench --selftest
//
// Running:
//   - Median of N runs (default 7) after 2 warm-up runs.
//   - Not a CTest test, but it exits with 1 when a chunked run writes other columns than the sequential one.
//   - So it also tests the chunked algorithm.
//   - Build in Release and run with nothing else running.
//   - --selftest checks the command-line parsing, the column comparison and the speed-up guard, and exits with 1 on a failure.
//
// The pattern:
//   - It is the compaction of a flush after deletions.
//   - DELETED_PERCENT of the rows are gone (new row NO_ROW) and the other rows keep their order.
//   - So out[newRow[row]] = column[row] and every destination row is written by exactly one source row.
//   - That is why chunks of source rows write disjoint slots and need no lock.
//   - The sequential variant copies PermuteColumn's loop.
//   - The chunked variant runs the same body per chunk of jobs::ParallelFor.
//
// Scratch columns:
//   - Like the flush, both write into one caller-owned scratch column per (row count, element size).
//   - PermuteColumn assigns newCount zeroed elements to the scratch, which keeps its capacity.
//   - So a flush after the first allocates nothing.
//   - The first flush, or one that grows the column, still allocates and is not measured here.
//
// Timed region:
//   - The scratch is allocated once outside it.
//   - The timed region holds that zero-fill (on the calling thread, also in the chunked variant) and the permutation only.
//   - The swap of the real flush is O(1) and left out so the input stays the same for every run.
//
// Element sizes:
//   - 4, 16 and 64 bytes stand for the scene columns.
//   - Those are u8 flags, u32 rows, slots and depths, the 40-byte local transform, the 48-byte world matrix.
//   - std::string stands for the names column, the one column whose move is not a plain copy.
//
// Before every run, outside the timed region:
//   - The scratch is refilled with poison elements to the old row count.
//   - That is what the swap hands the next flush: a column of the old size holding stale rows.
//   - A column of strings is copied back from a pristine one, because a move empties its source.
//   - A slot a variant leaves unwritten then shows as FAIL.
//
// The "fill" lines:
//   - They come after the table, one per row count and element size.
//   - Each compares the zero-fill by assign(newCount, T{}) with resize(newCount).
//   - resize keeps the old elements and relies on the permutation writing every slot.
//   - The row map is a bijection onto [0, newCount), so no slot is left stale.
//   - Both columns are the sequential variant.
//
// Free functions over plain vectors; the only class used is jobs::JobSystem.

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

#include "Core/BasicTypes.h"
#include "Jobs/JobSystem.h"
#include "Scene/Scene.h"

namespace
{
	constexpr u32 DEFAULT_REPEAT = 7;
	constexpr u32 WARM_UP_RUNS = 2;
	constexpr u32 MAXIMUM_REPEAT = 1000000;
	constexpr u32 DELETED_PERCENT = 25; // rows destroyed since the last flush
	constexpr u32 PERCENT_TOTAL = 100;
	constexpr f64 WIN_SPEED_UP = 1.10; // chunked "beats" sequential above this ratio (more than 10 percent faster)
	// Below this a time is not measurable: 1 us is ten ticks of the 100 ns steady_clock on Windows.
	constexpr f64 MINIMUM_MEASURABLE_MS = 0.001;
	constexpr u32 SPEED_UP_TEXT_SIZE = 16; // "1234.56x" or "n/a"
	constexpr f64 HALF = 0.5;
	constexpr u32 SEED = 20261221;
	constexpr u32 WORD_MULTIPLIER = 2654435761u; // spreads the row number over the 32-bit words of an element
	constexpr u32 POISON_ROW = UINT32_MAX; // the row number of the element a scratch is filled with before a run
	constexpr u32 SELFTEST_ROW_COUNT = 300;
	constexpr u32 ANY_WORKER_COUNT = 0; // summary filter: every worker count
	constexpr const char* USAGE =
		"usage: PrismLabScenePermuteBench [--repeat N] [--sizes a,b] [--workers a,b] [--chunks a,b] | --selftest\n";
	constexpr const char* SELFTEST_OPTION = "--selftest";

	// Elements of the other sizes (u32 is the 4-byte one).
	struct Element16
	{
		u32 m_Words[4] = {};
	};

	struct Element64
	{
		u32 m_Words[16] = {};
	};

	static_assert(sizeof(Element16) == 16);
	static_assert(sizeof(Element64) == 64);

	struct Options
	{
		u32 m_Repeat = DEFAULT_REPEAT;
		std::vector<u32> m_Sizes = { 1000, 10000, 100000, 1000000 };
		std::vector<u32> m_Workers = { 1, 3, 7 };
		std::vector<u32> m_Chunks = { 4096, 32768 }; // rows per chunk: the minimumItemsPerJob of ParallelFor
	};

	// One timed cell of the table, kept for the summary.
	struct Measurement
	{
		u32 m_RowCount = 0;
		u32 m_ElementBytes = 0;
		u32 m_RowsPerChunk = 0;
		u32 m_WorkerCount = 0;
		f64 m_SequentialMs = 0.0;
		f64 m_ChunkedMs = 0.0;
	};

	f64 NowMs()
	{
		return std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
	}

	struct Rng
	{
		u32 m_State = SEED;

		u32 Next()
		{
			m_State ^= m_State << 13;
			m_State ^= m_State >> 17;
			m_State ^= m_State << 5;

			return m_State;
		}
	};

	// The median of the samples (the mean of the two middle ones for an even count). Sorts the vector.
	f64 Median(std::vector<f64>& samples)
	{
		std::sort(samples.begin(), samples.end());
		const size_t middle = samples.size() / 2;

		if (samples.size() % 2 == 1)
		{
			return samples[middle];
		}

		return (samples[middle - 1] + samples[middle]) * HALF;
	}

	// The speed-up of chunked over sequential; false (no ratio) when a time is below the timer resolution, so a fast run never
	// prints inf or nan and never counts as a win.
	bool TryGetSpeedUp(f64 sequentialMs, f64 chunkedMs, f64& speedUp)
	{
		if (sequentialMs < MINIMUM_MEASURABLE_MS || chunkedMs < MINIMUM_MEASURABLE_MS)
		{
			return false;
		}

		speedUp = sequentialMs / chunkedMs;

		return true;
	}

	bool IsWin(f64 sequentialMs, f64 chunkedMs)
	{
		f64 speedUp = 0.0;

		return TryGetSpeedUp(sequentialMs, chunkedMs, speedUp) && speedUp > WIN_SPEED_UP;
	}

	// An element whose every word depends on the row, so a wrong destination shows in the comparison. A name is a short
	// string, like the scene's ("Node 123456" fits the small-string buffer).
	template <typename T>
		requires std::is_same_v<T, std::string>
	T MakeElement(u32 row)
	{
		return "Node " + std::to_string(row);
	}

	template <typename T>
		requires(!std::is_same_v<T, std::string>)
	T MakeElement(u32 row)
	{
		constexpr u32 WORD_COUNT = static_cast<u32>(sizeof(T) / sizeof(u32));
		u32 words[WORD_COUNT];

		for (u32 word = 0; word < WORD_COUNT; ++word)
		{
			words[word] = row * WORD_MULTIPLIER + word + 1;
		}

		T element{};
		std::memcpy(&element, words, sizeof(T));

		return element;
	}

	// The compaction of one flush: where every row goes (NO_ROW for a destroyed row) and which old row lands on each new row.
	struct RowMap
	{
		std::vector<u32> m_NewRow;
		std::vector<u32> m_SurvivorRows; // m_SurvivorRows[newRow[row]] = row
	};

	RowMap MakeRowMap(u32 rowCount)
	{
		Rng rng;
		RowMap map;
		map.m_NewRow.resize(rowCount);
		map.m_SurvivorRows.reserve(rowCount);

		for (u32 row = 0; row < rowCount; ++row)
		{
			const u32 draw = rng.Next() % PERCENT_TOTAL;

			if (draw < DELETED_PERCENT)
			{
				map.m_NewRow[row] = scene::NO_ROW;
			}
			else
			{
				map.m_NewRow[row] = static_cast<u32>(map.m_SurvivorRows.size());
				map.m_SurvivorRows.push_back(row);
			}
		}

		return map;
	}

	// The algorithm of PermuteColumn in Scene.cpp: out.assign(newCount, T{}), then out[newRow[r]] = in[r] for the rows that
	// survive. `out` is the caller's scratch, so a run after the first allocates nothing. The final column.swap(out) of the
	// original is O(1) and left out, so the input stays for the next run (a trivial move is a copy).
	template <typename T>
	void PermuteSequential(std::vector<T>& column, std::vector<T>& out, const std::vector<u32>& newRow, u32 newCount)
	{
		out.assign(newCount, T{});

		for (u32 row = 0; row < newRow.size(); ++row)
		{
			if (newRow[row] != scene::NO_ROW)
			{
				out[newRow[row]] = std::move(column[row]);
			}
		}
	}

	// PermuteSequential with out.resize(newCount) in place of the zero-fill: the elements the scratch already holds stay and
	// every one of them is overwritten below, because the new rows of the survivors are exactly 0 .. newCount - 1.
	template <typename T>
	void PermuteSequentialResize(std::vector<T>& column, std::vector<T>& out, const std::vector<u32>& newRow, u32 newCount)
	{
		out.resize(newCount);

		for (u32 row = 0; row < newRow.size(); ++row)
		{
			if (newRow[row] != scene::NO_ROW)
			{
				out[newRow[row]] = std::move(column[row]);
			}
		}
	}

	// The same moves in chunks of source rows on the job system, after the same zero-fill of the scratch. Destinations
	// newRow[row] are unique, so chunks write disjoint slots of out.
	template <typename T>
	void PermuteChunked
	(
		std::vector<T>& column,
		std::vector<T>& out,
		const std::vector<u32>& newRow,
		u32 newCount,
		jobs::JobSystem& jobSystem,
		u32 rowsPerChunk
	)
	{
		out.assign(newCount, T{});
		T* source = column.data();
		T* destination = out.data();
		const u32* newRows = newRow.data();
		jobs::ParallelFor
		(
			jobSystem,
			"bench.permute",
			static_cast<u32>(newRow.size()),
			rowsPerChunk,
			[source, destination, newRows](u32 begin, u32 end, u32)
			{
				for (u32 row = begin; row < end; ++row)
				{
					if (newRows[row] != scene::NO_ROW)
					{
						destination[newRows[row]] = std::move(source[row]);
					}
				}
			}
		);
	}

	// Two columns of the same size hold the same elements: by bytes for a trivially copyable type, by == otherwise.
	template <typename T>
		requires std::is_trivially_copyable_v<T>
	bool HaveSameElements(const std::vector<T>& actual, const std::vector<T>& expected)
	{
		// Two empty columns are the same; memcmp on the data() of an empty vector (maybe null) is undefined.
		if (actual.empty())
		{
			return true;
		}

		return std::memcmp(actual.data(), expected.data(), actual.size() * sizeof(T)) == 0;
	}

	template <typename T>
		requires(!std::is_trivially_copyable_v<T>)
	bool HaveSameElements(const std::vector<T>& actual, const std::vector<T>& expected)
	{
		return actual == expected;
	}

	template <typename T>
	bool IsSameColumn(const std::vector<T>& actual, const std::vector<T>& expected)
	{
		if (actual.size() != expected.size())
		{
			return false;
		}

		return HaveSameElements(actual, expected);
	}

	// Median time of `permute` (a callable that writes the permuted column into `output`) after the warm-up runs; `output` is
	// compared with `expected` outside the timed region and isSame turns false on the first difference. `prepare` runs before
	// every run, outside the timed region.
	template <typename T, typename Prepare, typename Function>
	f64 MeasurePermute
	(
		u32 repeat,
		const std::vector<T>& output,
		const std::vector<T>& expected,
		bool& isSame,
		Prepare prepare,
		Function permute
	)
	{
		std::vector<f64> samples;

		for (u32 run = 0; run < WARM_UP_RUNS + repeat; ++run)
		{
			prepare();
			const f64 start = NowMs();
			permute();
			const f64 elapsed = NowMs() - start;
			const bool isRunSame = IsSameColumn(output, expected);
			isSame = isSame && isRunSame;

			if (run >= WARM_UP_RUNS)
			{
				samples.push_back(elapsed);
			}
		}

		return Median(samples);
	}

	// One element size over every row count, chunk size and worker count; prints the rows of the table. Returns true when a
	// run wrote other columns than the expected ones.
	template <typename T>
	[[nodiscard]] bool RunElementSize
	(
		const Options& options,
		const std::vector<std::unique_ptr<jobs::JobSystem>>& jobSystems,
		std::vector<Measurement>& results
	)
	{
		const u32 elementBytes = static_cast<u32>(sizeof(T));
		bool hasWrongResult = false;

		for (u32 rowCount : options.m_Sizes)
		{
			const RowMap map = MakeRowMap(rowCount);
			const u32 newCount = static_cast<u32>(map.m_SurvivorRows.size());
			std::vector<T> column(rowCount);
			std::vector<T> expected(newCount);
			std::vector<T> scratch; // the output column of the flush: allocated once here, reused by every run below
			scratch.reserve(rowCount);

			for (u32 row = 0; row < rowCount; ++row)
			{
				column[row] = MakeElement<T>(row);
			}

			for (u32 newRow = 0; newRow < newCount; ++newRow)
			{
				expected[newRow] = MakeElement<T>(map.m_SurvivorRows[newRow]);
			}

			// A move empties its source, so the input of a non-trivial element is copied back before every run.
			std::vector<T> pristine;

			if constexpr (!std::is_trivially_copyable_v<T>)
			{
				pristine = column;
			}

			const T poison = MakeElement<T>(POISON_ROW);
			auto prepare = [&]()
			{
				if constexpr (!std::is_trivially_copyable_v<T>)
				{
					column = pristine;
				}

				scratch.assign(rowCount, poison);
			};

			bool isSequentialSame = true;
			const f64 sequentialMs = MeasurePermute
			(
				options.m_Repeat,
				scratch,
				expected,
				isSequentialSame,
				prepare,
				[&]()
				{
					PermuteSequential(column, scratch, map.m_NewRow, newCount);
				}
			);

			bool isResizeSame = true;
			const f64 resizeMs = MeasurePermute
			(
				options.m_Repeat,
				scratch,
				expected,
				isResizeSame,
				prepare,
				[&]()
				{
					PermuteSequentialResize(column, scratch, map.m_NewRow, newCount);
				}
			);

			for (u32 rowsPerChunk : options.m_Chunks)
			{
				// per chunk size, so a later passing chunk size does not print the failure of an earlier one
				bool isSame = isSequentialSame;
				std::printf("%9u %5u %9u %12.4f |", rowCount, elementBytes, rowsPerChunk, sequentialMs);

				for (size_t workerIndex = 0; workerIndex < options.m_Workers.size(); ++workerIndex)
				{
					jobs::JobSystem& jobSystem = *jobSystems[workerIndex];
					const f64 chunkedMs = MeasurePermute
					(
						options.m_Repeat,
						scratch,
						expected,
						isSame,
						prepare,
						[&]()
						{
							PermuteChunked(column, scratch, map.m_NewRow, newCount, jobSystem, rowsPerChunk);
						}
					);

					char speedUpText[SPEED_UP_TEXT_SIZE];
					f64 speedUp = 0.0;

					if (TryGetSpeedUp(sequentialMs, chunkedMs, speedUp))
					{
						std::snprintf(speedUpText, sizeof(speedUpText), "%.2fx", speedUp);
					}
					else
					{
						std::snprintf(speedUpText, sizeof(speedUpText), "n/a");
					}

					std::printf(" %2uw %10.4f ms %7s |", options.m_Workers[workerIndex], chunkedMs, speedUpText);
					results.push_back
					(
						{
							.m_RowCount = rowCount,
							.m_ElementBytes = elementBytes,
							.m_RowsPerChunk = rowsPerChunk,
							.m_WorkerCount = options.m_Workers[workerIndex],
							.m_SequentialMs = sequentialMs,
							.m_ChunkedMs = chunkedMs,
						}
					);
				}

				std::printf(" %s\n", isSame ? "same" : "FAIL");
				hasWrongResult = hasWrongResult || !isSame;
			}

			// the sequential zero-fill by assign against resize, over the same poisoned scratch
			char fillRatioText[SPEED_UP_TEXT_SIZE];
			f64 fillRatio = 0.0;

			if (TryGetSpeedUp(sequentialMs, resizeMs, fillRatio))
			{
				std::snprintf(fillRatioText, sizeof(fillRatioText), "%.2fx", fillRatio);
			}
			else
			{
				std::snprintf(fillRatioText, sizeof(fillRatioText), "n/a");
			}

			std::printf
			(
				"fill %9u rows %5u bytes: assign %10.4f ms, resize %10.4f ms, assign over resize %7s %s\n",
				rowCount,
				elementBytes,
				sequentialMs,
				resizeMs,
				fillRatioText,
				isResizeSame ? "same" : "FAIL"
			);

			hasWrongResult = hasWrongResult || !isResizeSame;
		}

		return hasWrongResult;
	}

	bool IsSummaryMatch(const Measurement& measurement, u32 elementBytes, u32 workerCount)
	{
		const bool isElementMatch = measurement.m_ElementBytes == elementBytes;
		const bool isWorkerMatch = workerCount == ANY_WORKER_COUNT || measurement.m_WorkerCount == workerCount;

		return isElementMatch && isWorkerMatch;
	}

	// The smallest row count at which some chunk size beats sequential by more than WIN_SPEED_UP for this element size (and
	// worker count, unless ANY_WORKER_COUNT); 0 when it never does.
	u32 SmallestWinningRows(const std::vector<Measurement>& results, u32 elementBytes, u32 workerCount)
	{
		u32 smallest = 0;

		for (const Measurement& measurement : results)
		{
			const bool isMatch = IsSummaryMatch(measurement, elementBytes, workerCount);
			const bool isWin = IsWin(measurement.m_SequentialMs, measurement.m_ChunkedMs);

			if (isMatch && isWin && (smallest == 0 || measurement.m_RowCount < smallest))
			{
				smallest = measurement.m_RowCount;
			}
		}

		return smallest;
	}

	// True when at least one matching measurement had both times above the timer resolution, so "no win" is a result and not a
	// lack of data.
	bool HasMeasurableTime(const std::vector<Measurement>& results, u32 elementBytes, u32 workerCount)
	{
		for (const Measurement& measurement : results)
		{
			f64 speedUp = 0.0;
			const bool isMatch = IsSummaryMatch(measurement, elementBytes, workerCount);

			if (isMatch && TryGetSpeedUp(measurement.m_SequentialMs, measurement.m_ChunkedMs, speedUp))
			{
				return true;
			}
		}

		return false;
	}

	// `rows` 0 means no win: "never (measured)" when some time could be measured, "n/a" when none could.
	void PrintThreshold(const char* label, u32 rows, bool isMeasurable)
	{
		if (rows != 0)
		{
			std::printf("%s: from %u rows\n", label, rows);
		}
		else if (isMeasurable)
		{
			std::printf("%s: never (measured)\n", label);
		}
		else
		{
			std::printf("%s: n/a (times below the timer resolution)\n", label);
		}
	}

	void PrintSummary(const std::vector<Measurement>& results, const Options& options)
	{
		std::printf("\nSmallest row count where chunked beats sequential by more than 10 percent (best chunk size):\n");
		const u32 elementSizes[] = { sizeof(u32), sizeof(Element16), sizeof(Element64), sizeof(std::string) };

		for (u32 elementBytes : elementSizes)
		{
			char label[64];
			std::snprintf(label, sizeof(label), "%2u bytes per element, any worker count", elementBytes);
			PrintThreshold
			(
				label,
				SmallestWinningRows(results, elementBytes, ANY_WORKER_COUNT),
				HasMeasurableTime(results, elementBytes, ANY_WORKER_COUNT)
			);

			for (u32 workerCount : options.m_Workers)
			{
				std::snprintf(label, sizeof(label), "%2u bytes per element, %u workers", elementBytes, workerCount);
				PrintThreshold
				(
					label,
					SmallestWinningRows(results, elementBytes, workerCount),
					HasMeasurableTime(results, elementBytes, workerCount)
				);
			}
		}
	}

	// Parses the whole of [first, last) as a decimal number in [minimum, maximum]. A sign, a space, trailing characters and a
	// number past u64 are all rejected (from_chars does not take a '-' for an unsigned type and reports out of range).
	bool ParseNumber(const char* first, const char* last, u32 minimum, u32 maximum, u32& value)
	{
		u64 parsed = 0;
		const std::from_chars_result result = std::from_chars(first, last, parsed);

		if (result.ec != std::errc() || result.ptr != last || parsed < minimum || parsed > maximum)
		{
			return false;
		}

		value = static_cast<u32>(parsed);

		return true;
	}

	bool ParseRepeat(const char* text, u32& repeat)
	{
		return ParseNumber(text, text + std::strlen(text), 1, MAXIMUM_REPEAT, repeat);
	}

	// A comma-separated list of numbers from 1 to UINT32_MAX; an empty result means the text is invalid.
	std::vector<u32> ParseList(const char* text)
	{
		std::vector<u32> values;
		const char* const textEnd = text + std::strlen(text);

		for (const char* first = text; first < textEnd;)
		{
			const char* const comma = std::find(first, textEnd, ',');
			u32 value = 0;

			if (!ParseNumber(first, comma, 1, UINT32_MAX, value))
			{
				return {};
			}

			values.push_back(value);
			first = comma == textEnd ? textEnd : comma + 1;

			if (comma != textEnd && first == textEnd)
			{
				return {}; // a trailing comma
			}
		}

		return values;
	}

	// Counts a failed check of the self-test and prints which one.
	void Expect(bool isTrue, const char* what, u32& failureCount)
	{
		if (!isTrue)
		{
			std::printf("selftest FAIL: %s\n", what);
			++failureCount;
		}
	}

	// Runs both sequential fills over a poisoned scratch of the old size, in a new size smaller and in one larger than the
	// scratch, and checks that each writes exactly the expected column: the resize variant relies on every slot being written.
	template <typename T>
	void CheckFillVariants(u32& failureCount)
	{
		const RowMap map = MakeRowMap(SELFTEST_ROW_COUNT);
		const u32 newCount = static_cast<u32>(map.m_SurvivorRows.size());
		std::vector<T> input(SELFTEST_ROW_COUNT);
		std::vector<T> expected(newCount);

		for (u32 row = 0; row < SELFTEST_ROW_COUNT; ++row)
		{
			input[row] = MakeElement<T>(row);
		}

		for (u32 newRow = 0; newRow < newCount; ++newRow)
		{
			expected[newRow] = MakeElement<T>(map.m_SurvivorRows[newRow]);
		}

		Expect
		(
			newCount > 0 && newCount < SELFTEST_ROW_COUNT,
			"the self-test row map deletes some rows and keeps some",
			failureCount
		);

		const T poison = MakeElement<T>(POISON_ROW);
		const u32 scratchSizes[] = { SELFTEST_ROW_COUNT, newCount / 2, SELFTEST_ROW_COUNT * 2 };

		for (u32 scratchSize : scratchSizes)
		{
			std::vector<T> column = input;
			std::vector<T> scratch(scratchSize, poison);
			PermuteSequential(column, scratch, map.m_NewRow, newCount);
			Expect(IsSameColumn(scratch, expected), "the assign fill writes the expected column", failureCount);

			column = input;
			scratch.assign(scratchSize, poison);
			PermuteSequentialResize(column, scratch, map.m_NewRow, newCount);
			Expect(IsSameColumn(scratch, expected), "the resize fill writes every slot of a poisoned scratch", failureCount);
		}
	}

	// Checks the helpers above without running a benchmark; returns the exit code of main.
	int RunSelfTest()
	{
		u32 failureCount = 0;
		const std::vector<u32> oneTwo = { 1, 2 };
		u32 repeat = 0;

		Expect(ParseList("1,2") == oneTwo, "list 1,2 parses", failureCount);
		Expect(ParseList("4294967295").size() == 1, "list of the largest u32 parses", failureCount);
		Expect(ParseList("-1").empty(), "list -1 is rejected", failureCount);
		Expect(ParseList("4294967296").empty(), "list 4294967296 is rejected", failureCount);
		Expect(ParseList("99999999999999999999999").empty(), "list past u64 is rejected", failureCount);
		Expect(ParseList("1x").empty(), "list 1x is rejected", failureCount);
		Expect(ParseList("1,").empty(), "list with a trailing comma is rejected", failureCount);
		Expect(ParseList("1,,2").empty(), "list with an empty entry is rejected", failureCount);
		Expect(ParseList("0").empty(), "list 0 is rejected", failureCount);
		Expect(ParseRepeat("7", repeat) && repeat == 7, "repeat 7 parses", failureCount);
		Expect(!ParseRepeat("-1", repeat), "repeat -1 is rejected", failureCount);
		Expect(!ParseRepeat("4294967296", repeat), "repeat 4294967296 is rejected", failureCount);
		Expect(!ParseRepeat("1000001", repeat), "repeat past the maximum is rejected", failureCount);
		Expect(IsSameColumn(std::vector<u32>(), std::vector<u32>()), "two empty columns are the same", failureCount);
		Expect(!IsSameColumn(std::vector<u32>(), std::vector<u32>(1)), "columns of other sizes differ", failureCount);
		Expect(IsSameColumn(std::vector<u32>{ 5 }, std::vector<u32>{ 5 }), "equal columns are the same", failureCount);
		Expect(!IsSameColumn(std::vector<u32>{ 5 }, std::vector<u32>{ 6 }), "other columns differ", failureCount);

		f64 speedUp = 0.0;
		Expect(!TryGetSpeedUp(1.0, 0.0, speedUp), "a zero chunked time has no speed-up (n/a)", failureCount);
		Expect(!TryGetSpeedUp(0.0, 0.0, speedUp), "two zero times have no speed-up (n/a)", failureCount);
		Expect(!IsWin(1.0, 0.0), "a zero chunked time is never a win", failureCount);
		Expect(!IsWin(1.0, MINIMUM_MEASURABLE_MS * HALF), "a time below the timer resolution is never a win", failureCount);
		Expect(IsWin(2.0, 1.0), "twice as fast is a win", failureCount);
		Expect(!IsWin(1.0, 1.0), "equal times are no win", failureCount);
		Expect(TryGetSpeedUp(2.0, 1.0, speedUp) && speedUp == 2.0, "the ratio of 2 ms over 1 ms is 2", failureCount);

		constexpr u32 CHECKED_BYTES = sizeof(u32);
		constexpr u32 OTHER_BYTES = sizeof(Element16);
		constexpr u32 CHECKED_WORKER_COUNT = 2;
		const std::vector<Measurement> unmeasurable =
		{
			{
				.m_ElementBytes = CHECKED_BYTES,
				.m_WorkerCount = CHECKED_WORKER_COUNT,
				.m_SequentialMs = 0.0,
				.m_ChunkedMs = 0.0,
			},
		};

		const std::vector<Measurement> measuredLoss =
		{
			{
				.m_ElementBytes = CHECKED_BYTES,
				.m_WorkerCount = CHECKED_WORKER_COUNT,
				.m_SequentialMs = 1.0,
				.m_ChunkedMs = 2.0,
			},
		};

		Expect(!HasMeasurableTime(unmeasurable, CHECKED_BYTES, ANY_WORKER_COUNT), "zero times are unmeasurable", failureCount);
		Expect(HasMeasurableTime(measuredLoss, CHECKED_BYTES, ANY_WORKER_COUNT), "a measured loss is measurable", failureCount);
		Expect(!HasMeasurableTime(measuredLoss, OTHER_BYTES, ANY_WORKER_COUNT), "another size has no data", failureCount);
		Expect(SmallestWinningRows(measuredLoss, CHECKED_BYTES, CHECKED_WORKER_COUNT) == 0, "a loss is no win", failureCount);

		Expect
		(
			IsSameColumn(std::vector<std::string>{ "a" }, std::vector<std::string>{ "a" }),
			"equal names are the same",
			failureCount
		);

		Expect
		(
			!IsSameColumn(std::vector<std::string>{ "a" }, std::vector<std::string>{ "b" }),
			"other names differ",
			failureCount
		);

		Expect(MakeElement<std::string>(1) != MakeElement<std::string>(2), "two rows make two names", failureCount);
		Expect
		(
			MakeElement<std::string>(POISON_ROW) != MakeElement<std::string>(0),
			"the poison name is no row's name",
			failureCount
		);

		Expect(MakeElement<u32>(POISON_ROW) != MakeElement<u32>(0), "the poison word is no row's word", failureCount);
		CheckFillVariants<u32>(failureCount);
		CheckFillVariants<Element64>(failureCount);
		CheckFillVariants<std::string>(failureCount);

		std::printf("selftest: %s\n", failureCount == 0 ? "ok" : "FAILED");

		return failureCount == 0 ? 0 : 1;
	}

	// Reads the command line into options; returns -1 to go on, otherwise the exit code of main.
	int ParseOptions(int argc, char** argv, Options& options)
	{
		for (int i = 1; i < argc; i += 2)
		{
			const bool wantsHelp = std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0;

			if (wantsHelp)
			{
				std::printf("%s", USAGE);

				return 0;
			}

			if (std::strcmp(argv[i], SELFTEST_OPTION) == 0)
			{
				return RunSelfTest();
			}

			if (i + 1 >= argc)
			{
				std::printf("option %s needs a value\n%s", argv[i], USAGE);

				return 1;
			}

			std::vector<u32>* list = nullptr;

			if (std::strcmp(argv[i], "--repeat") == 0)
			{
				if (!ParseRepeat(argv[i + 1], options.m_Repeat))
				{
					std::printf("invalid --repeat '%s' (a whole number from 1 to %u)\n", argv[i + 1], MAXIMUM_REPEAT);

					return 1;
				}
			}
			else if (std::strcmp(argv[i], "--sizes") == 0)
			{
				list = &options.m_Sizes;
			}
			else if (std::strcmp(argv[i], "--workers") == 0)
			{
				list = &options.m_Workers;
			}
			else if (std::strcmp(argv[i], "--chunks") == 0)
			{
				list = &options.m_Chunks;
			}
			else
			{
				std::printf("unknown option %s\n%s", argv[i], USAGE);

				return 1;
			}

			if (list != nullptr)
			{
				*list = ParseList(argv[i + 1]);

				if (list->empty())
				{
					std::printf
					(
						"invalid %s list '%s' (whole numbers from 1 to %u separated by commas)\n",
						argv[i],
						argv[i + 1],
						UINT32_MAX
					);

					return 1;
				}
			}
		}

		return -1;
	}
} // namespace

int main(int argc, char** argv)
{
	Options options;
	const int parseResult = ParseOptions(argc, argv, options);

	if (parseResult >= 0)
	{
		return parseResult;
	}

	std::vector<std::unique_ptr<jobs::JobSystem>> jobSystems;

	for (u32 workerCount : options.m_Workers)
	{
		jobs::JobSystemDesc desc;
		desc.m_WorkerThreadCount = workerCount;
		jobSystems.push_back(std::make_unique<jobs::JobSystem>(desc));
	}

	std::printf
	(
		"Column permutation, %u percent of the rows deleted, the others keep order (median of %u after %u warm-up runs)\n",
		DELETED_PERCENT,
		options.m_Repeat,
		WARM_UP_RUNS
	);

	std::printf
	(
		"%9s %5s %9s %12s | chunked per worker count: time (ms) and speed-up over sequential (x)\n",
		"rows",
		"bytes",
		"chunk",
		"sequential ms"
	);

	std::vector<Measurement> results;
	bool hasWrongResult = false;
	hasWrongResult = RunElementSize<u32>(options, jobSystems, results) || hasWrongResult;
	hasWrongResult = RunElementSize<Element16>(options, jobSystems, results) || hasWrongResult;
	hasWrongResult = RunElementSize<Element64>(options, jobSystems, results) || hasWrongResult;
	hasWrongResult = RunElementSize<std::string>(options, jobSystems, results) || hasWrongResult;
	PrintSummary(results, options);

	if (hasWrongResult)
	{
		std::printf("FAIL: a chunked run wrote other columns than the sequential one\n");

		return 1;
	}

	return 0;
}
