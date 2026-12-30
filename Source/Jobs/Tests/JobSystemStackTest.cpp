// Source/Jobs/Tests/JobSystemStackTest.cpp
// A stack overflow ends this process, so CTest sees a failure on either job thread.

#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>

#include "Jobs/JobSystem.h"

namespace
{
	constexpr u32 STACK_PROBE_BYTES = 1536u * 1024u;
	constexpr u32 STACK_TOUCH_INTERVAL = 4096;
	constexpr u32 TEST_TIMEOUT_SECONDS = 30;
	constexpr u32 WORKER_SLOT = 1;
	constexpr u32 BLOCKING_SLOT = 2;

	struct Result
	{
		jobs::JobSystem* m_System = nullptr;
		std::atomic<u32> m_WorkerSlot{ 0 };
		std::atomic<u32> m_BlockingSlot{ 0 };
	};

	// Touch every page as well as both ends, so the whole frame has to be backed by stack memory.
#if defined(_MSC_VER)
	__declspec(noinline)
#else
	__attribute__((noinline))
#endif
	void
	ProbeStack()
	{
		volatile u8 bytes[STACK_PROBE_BYTES];

		for (u32 i = 0; i < STACK_PROBE_BYTES; i += STACK_TOUCH_INTERVAL)
		{
			bytes[i] = 1;
		}

		bytes[STACK_PROBE_BYTES - 1] = bytes[0]; // GCC counts only a read as a use
	}
} // namespace

int main()
{
	Result result;
	jobs::JobSystem system
	(
		{
			.m_WorkerThreadCount = 1,
			.m_BlockingThreadCount = 1,
		}
	);

	result.m_System = &system;
	jobs::Submit
	(
		system,
		"worker stack",
		nullptr,
		[&result]()
		{
			ProbeStack();
			result.m_WorkerSlot.store(jobs::CurrentScratchSlot(*result.m_System));
		}
	);

	jobs::SubmitBlocking
	(
		system,
		"blocking stack",
		nullptr,
		[&result]()
		{
			ProbeStack();
			result.m_BlockingSlot.store(jobs::CurrentScratchSlot(*result.m_System));
		}
	);

	// Do not call Wait: it can execute a worker job on the creator's stack.
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(TEST_TIMEOUT_SECONDS);

	while (std::chrono::steady_clock::now() < deadline)
	{
		const bool isWorkerDone = result.m_WorkerSlot.load() != 0;
		const bool isBlockingDone = result.m_BlockingSlot.load() != 0;

		if (isWorkerDone && isBlockingDone)
		{
			break;
		}

		std::this_thread::yield();
	}

	const bool isWorkerCorrect = result.m_WorkerSlot.load() == WORKER_SLOT;
	const bool isBlockingCorrect = result.m_BlockingSlot.load() == BLOCKING_SLOT;

	if (!isWorkerCorrect || !isBlockingCorrect)
	{
		std::printf
		(
			"incorrect or missing thread slots: worker %u, blocking %u\n",
			result.m_WorkerSlot.load(),
			result.m_BlockingSlot.load()
		);

		return 1;
	}

	return 0;
}
