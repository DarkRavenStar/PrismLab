// Tools/common/ParallelFor.h
// The small thread pool of the tools: workers pull indices from one atomic counter. Header-only, shared by metagen and codeformat.
#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <thread>
#include <vector>

namespace toolscommon
{
// requestedWorkerCount == 0 means one worker per hardware thread; never more workers than items, never fewer than one.
inline unsigned ResolveWorkerCount(unsigned requestedWorkerCount, std::size_t itemCount)
{
    const unsigned hardware = std::max(1u, std::thread::hardware_concurrency());
    const unsigned wanted = requestedWorkerCount == 0 ? hardware : requestedWorkerCount;
    return static_cast<unsigned>(std::max<std::size_t>(1, std::min<std::size_t>(wanted, itemCount)));
}

// Calls body(index, workerIndex) for every index in [0, count). One worker runs inline on the calling thread.
template <class Body>
void ParallelFor(std::size_t count, unsigned workers, Body&& body)
{
    std::atomic<std::size_t> nextIndex{ 0 };
    auto run = [&](unsigned workerIndex)
    {
        for (std::size_t i = nextIndex.fetch_add(1); i < count; i = nextIndex.fetch_add(1))
        {
            body(i, workerIndex);
        }
    };
    std::vector<std::thread> threads;
    for (unsigned w = 1; w < workers; ++w)
    {
        threads.emplace_back(run, w);
    }
    run(0);
    for (std::thread& t : threads)
    {
        t.join();
    }
}
}  // namespace toolscommon
