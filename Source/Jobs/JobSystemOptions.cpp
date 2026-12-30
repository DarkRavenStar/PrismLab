// Source/Jobs/JobSystemOptions.cpp
// The default job policy, the names of the policy's methods, and parsing and writing a policy as text.

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>

#include "Jobs/JobSystem.h"

// ---- Default policy and names -------------------------------------------------------------------------------------------
// The default policy is a function-local static: it is read from a JobSystemDesc default member initialiser, which can run
// during another translation unit's static initialisation, and a function-local static is built on first use.

namespace
{
	// The environment variable the first DefaultJobPolicy() read applies, so any test or tool can run under another method with
	// no rebuild (`PRISMLAB_JOB_POLICY=pfor=lazy,blocking=0 EngineJobsTests`).
	constexpr const char* JOB_POLICY_ENVIRONMENT_VARIABLE = "PRISMLAB_JOB_POLICY";

	// One row of a name table: the text ParseJobPolicy reads and DescribeJobPolicy writes, and the enumerator's number.
	// Rows of a method that JOBS_ENABLE_VARIANTS leaves out are absent, so a name this build lacks is "unknown" and unparsable.
	struct PolicyName
	{
		std::string_view m_Name;
		u8 m_Value;
	};

	constexpr PolicyName QUEUE_NAMES[] =
	{
#if JOBS_ENABLE_VARIANTS
		{ .m_Name = "spin", .m_Value = static_cast<u8>(jobs::JobQueueType::SPIN_LOCKED_DEQUE) },
		{
			.m_Name = "shared_ring",
			.m_Value = static_cast<u8>(jobs::JobQueueType::SHARED_RING_BUFFER),
		},
#endif
		{ .m_Name = "chase_lev", .m_Value = static_cast<u8>(jobs::JobQueueType::CHASE_LEV_DEQUE) },
	};

	constexpr PolicyName WAKE_NAMES[] =
	{
#if JOBS_ENABLE_VARIANTS
		{ .m_Name = "condvar", .m_Value = static_cast<u8>(jobs::JobWakeType::CONDITION_VARIABLE) },
#endif
		{ .m_Name = "futex", .m_Value = static_cast<u8>(jobs::JobWakeType::WAIT_ON_ADDRESS) },
	};

	constexpr PolicyName PARALLEL_FOR_NAMES[] =
	{
#if JOBS_ENABLE_VARIANTS
{
	.m_Name = "per_chunk",
	.m_Value = static_cast<u8>(jobs::ParallelForType::ONE_JOB_PER_CHUNK),
},
		{
			.m_Name = "batched",
			.m_Value = static_cast<u8>(jobs::ParallelForType::ONE_JOB_PER_CHUNK_BATCHED),
		},
#endif
{
	.m_Name = "lazy",
	.m_Value = static_cast<u8>(jobs::ParallelForType::LAZY_BINARY_SPLITTING),
},
	};

	constexpr PolicyName WAIT_NAMES[] =
	{
		{ .m_Name = "help", .m_Value = static_cast<u8>(jobs::JobWaitType::HELP) },
#if JOBS_ENABLE_VARIANTS
		{ .m_Name = "fiber", .m_Value = static_cast<u8>(jobs::JobWaitType::SUSPEND_FIBER) },
#endif
	};

	template <std::size_t RowCount>
	const char* NameOf(const PolicyName (&names)[RowCount], u8 value)
	{
		for (const PolicyName& row : names)
		{
			if (row.m_Value == value)
			{
				return row.m_Name.data(); // every name is a string literal, so it is terminated
			}
		}

		return "unknown";
	}

	template <std::size_t RowCount>
	bool ValueOf(const PolicyName (&names)[RowCount], std::string_view name, u8& value)
	{
		for (const PolicyName& row : names)
		{
			if (row.m_Name == name)
			{
				value = row.m_Value;

				return true;
			}
		}

		return false;
	}

	// A plain decimal number of at most 9 digits (no sign, no space): what `blocking` and `background` take.
	bool ParseCount(std::string_view text, u32& count)
	{
		// 999,999,999 fits in u32; longer is a typo, not a thread count
		constexpr std::size_t MAXIMUM_DIGIT_COUNT = 9;

		const std::size_t textSize = text.size();

		if (textSize == 0 || textSize > MAXIMUM_DIGIT_COUNT)
		{
			return false;
		}

		u32 value = 0;

		for (const char digit : text)
		{
			if (digit < '0' || digit > '9')
			{
				return false;
			}

			value = value * 10 + static_cast<u32>(digit - '0');
		}

		count = value;

		return true;
	}

	// Applies one `key=value` item to `result`; false when the key, the value or the number is not accepted.
	bool ApplyPolicyItem(jobs::JobPolicy& result, std::string_view key, std::string_view value)
	{
		u8 method = 0;
		u32 count = 0;

		if (key == "queue")
		{
			const bool isNameKnown = ValueOf(QUEUE_NAMES, value, method);

			if (isNameKnown)
			{
				result.m_QueueType = static_cast<jobs::JobQueueType>(method);
			}

			return isNameKnown;
		}

		if (key == "wake")
		{
			const bool isNameKnown = ValueOf(WAKE_NAMES, value, method);

			if (isNameKnown)
			{
				result.m_WakeType = static_cast<jobs::JobWakeType>(method);
			}

			return isNameKnown;
		}

		if (key == "pfor")
		{
			const bool isNameKnown = ValueOf(PARALLEL_FOR_NAMES, value, method);

			if (isNameKnown)
			{
				result.m_ParallelForType = static_cast<jobs::ParallelForType>(method);
			}

			return isNameKnown;
		}

		if (key == "wait")
		{
			const bool isNameKnown = ValueOf(WAIT_NAMES, value, method);

			if (isNameKnown)
			{
				result.m_WaitType = static_cast<jobs::JobWaitType>(method);
			}

			return isNameKnown;
		}

		const bool isCountParsed = ParseCount(value, count);

		if (!isCountParsed)
		{
			return false;
		}

		if (key == "blocking" && count <= jobs::MAXIMUM_BLOCKING_THREAD_COUNT)
		{
			result.m_BlockingThreadCount = count;

			return true;
		}

		if (key == "background" && count <= jobs::MAXIMUM_LANE_QUEUE_CAPACITY)
		{
			result.m_BackgroundQueueCapacity = count;

			return true;
		}

		if (key == "backstop" && count <= jobs::MAXIMUM_WAKE_BACKSTOP_MILLISECONDS)
		{
			result.m_WakeBackstopMilliseconds = count;

			return true;
		}

		// unknown key, unknown or unavailable value, empty value
		return false;
	}

	jobs::JobPolicy& MutableDefaultJobPolicy()
	{
		static jobs::JobPolicy policy = []
		{
			jobs::JobPolicy initial;
			const char* text = std::getenv(JOB_POLICY_ENVIRONMENT_VARIABLE);

			bool isPolicyValid = true;

			if (text != nullptr)
			{
				isPolicyValid = ParseJobPolicy(text, initial, initial);
			}

			if (!isPolicyValid)
			{
				std::fprintf
				(
					stderr,
					"%s=\"%s\" is not a job policy; using the defaults\n",
					JOB_POLICY_ENVIRONMENT_VARIABLE,
					text
				);
			}

			return initial;
		}();

		return policy;
	}
} // namespace

namespace jobs
{
	const jobs::JobPolicy& DefaultJobPolicy()
	{
		return MutableDefaultJobPolicy();
	}

	void SetDefaultJobPolicy(const jobs::JobPolicy& policy)
	{
		MutableDefaultJobPolicy() = policy;
	}

	const char* JobQueueTypeName(jobs::JobQueueType type)
	{
		return NameOf(QUEUE_NAMES, static_cast<u8>(type));
	}

	const char* JobWakeTypeName(jobs::JobWakeType type)
	{
		return NameOf(WAKE_NAMES, static_cast<u8>(type));
	}

	const char* ParallelForTypeName(jobs::ParallelForType type)
	{
		return NameOf(PARALLEL_FOR_NAMES, static_cast<u8>(type));
	}

	const char* JobWaitTypeName(jobs::JobWaitType type)
	{
		return NameOf(WAIT_NAMES, static_cast<u8>(type));
	}

	const char* DescribeJobPolicy(const jobs::JobPolicy& policy, char* buffer, u32 capacity)
	{
		if (capacity == 0)
		{
			return buffer;
		}

		std::snprintf
		(
			buffer,
			capacity,
			"queue=%s,wake=%s,pfor=%s,wait=%s,blocking=%u,background=%u",
			JobQueueTypeName(policy.m_QueueType),
			JobWakeTypeName(policy.m_WakeType),
			ParallelForTypeName(policy.m_ParallelForType),
			JobWaitTypeName(policy.m_WaitType),
			policy.m_BlockingThreadCount,
			policy.m_BackgroundQueueCapacity
		);

		// the backstop is named only when it is on, so the default text does not name it
		const u32 length = static_cast<u32>(std::strlen(buffer));

		if (policy.m_WakeBackstopMilliseconds != 0 && length < capacity)
		{
			std::snprintf(buffer + length, capacity - length, ",backstop=%u", policy.m_WakeBackstopMilliseconds);
		}

		return buffer;
	}

	bool ParseJobPolicy(const char* text, const jobs::JobPolicy& base, jobs::JobPolicy& policy)
	{
		jobs::JobPolicy result = base;
		const std::string_view all = text != nullptr ? std::string_view(text) : std::string_view();
		std::size_t position = 0;

		while (position < all.size())
		{
			std::size_t end = all.find(',', position);
			end = end == std::string_view::npos ? all.size() : end;
			const std::string_view item = all.substr(position, end - position);
			position = end + 1;
			const std::size_t equals = item.find('=');

			if (equals == std::string_view::npos)
			{
				return false;
			}

			const std::string_view key = item.substr(0, equals);
			const std::string_view value = item.substr(equals + 1);

			if (!ApplyPolicyItem(result, key, value))
			{
				// unknown key, unknown or unavailable value, empty value; `policy` stays as it was
				return false;
			}
		}

		policy = result;

		return true;
	}
} // namespace jobs
