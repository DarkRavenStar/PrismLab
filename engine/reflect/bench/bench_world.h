// engine/reflect/bench/bench_world.h - the container the JSON benchmark writes and reads: 10k fixture objects.
#pragma once

#include "fixture_200.h"

namespace bench
{
META_STRUCT()
struct World
{
    std::vector<fixture::F7> m_Items;
};
} // namespace bench
