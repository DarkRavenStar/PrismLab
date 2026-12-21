// Source/Platform/ContentURI.cpp
// The registered content:// handler (see ContentURI.h).

#include "Platform/ContentURI.h"

#include <atomic>
#include <cstring>

namespace
{
	constexpr const char CONTENT_URI_PREFIX[] = "content://";
	// without the terminator
	constexpr size_t CONTENT_URI_PREFIX_LENGTH = sizeof CONTENT_URI_PREFIX - 1;

	// The current handler, guarded by a sequence lock: an odd s_Sequence means a writer is mid-update. Each field is its own atomic,
	// so a reader that overlaps a write only retries; nothing is allocated however often a handler is set.
	std::atomic<u64> s_Sequence{ 0 };
	std::atomic<platform::ContentURIReadFn> s_Read{ nullptr };
	std::atomic<platform::ContentURIWriteFn> s_Write{ nullptr };
	std::atomic<void*> s_UserData{ nullptr };
} // namespace

namespace platform
{
	bool IsContentURI(const char* path)
	{
		if (path == nullptr)
		{
			return false;
		}

		const bool hasPrefix = std::strncmp(path, CONTENT_URI_PREFIX, CONTENT_URI_PREFIX_LENGTH) == 0;

		return hasPrefix;
	}

	void SetContentURIHandler(const ContentURIHandler& handler)
	{
		u64 sequence = s_Sequence.load(std::memory_order_relaxed);

		// take the write side (even -> odd) so concurrent writers serialise
		for (;;)
		{
			const bool isWriterActive = (sequence & 1) != 0;

			if (isWriterActive)
			{
				sequence = s_Sequence.load(std::memory_order_relaxed);

				continue;
			}

			const bool isTaken =
				s_Sequence.compare_exchange_weak(sequence, sequence + 1, std::memory_order_acquire, std::memory_order_relaxed);

			if (isTaken)
			{
				break;
			}

			sequence = s_Sequence.load(std::memory_order_relaxed);
		}

		// Publish the odd sequence before any handler field can become visible to a reader.
		std::atomic_thread_fence(std::memory_order_release);
		s_Read.store(handler.m_Read, std::memory_order_relaxed);
		s_Write.store(handler.m_Write, std::memory_order_relaxed);
		s_UserData.store(handler.m_UserData, std::memory_order_relaxed);
		s_Sequence.store(sequence + 2, std::memory_order_release);
	}

	ContentURIHandler GetContentURIHandler()
	{
		for (;;)
		{
			const u64 before = s_Sequence.load(std::memory_order_acquire);

			if ((before & 1) != 0)
			{
				continue; // a writer is mid-update
			}

			ContentURIHandler handler;
			handler.m_Read = s_Read.load(std::memory_order_relaxed);
			handler.m_Write = s_Write.load(std::memory_order_relaxed);
			handler.m_UserData = s_UserData.load(std::memory_order_relaxed);
			std::atomic_thread_fence(std::memory_order_acquire);

			if (s_Sequence.load(std::memory_order_relaxed) == before)
			{
				return handler;
			}
		}
	}
} // namespace platform
