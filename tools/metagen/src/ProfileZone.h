// tools/metagen/src/ProfileZone.h
// METAGEN_ZONE("name"): a profiler zone for the rest of the scope. With the CMake option METAGEN_PROFILE it maps to
// engine/profile's PROFILE_ZONE (Chrome-trace JSON, plus Tracy when METAGEN_TRACY_SOURCE_DIR is set); without it,
// to nothing, so the shipped tool has no engine dependency. Names must be string literals.
// USAGE: metagen_bench --profile writes build/<preset>/metagen_trace.json (BENCHMARKS.md, "Profiles").
#pragma once

#if defined(METAGEN_PROFILE)
#include <profile/Profile.h>
#define METAGEN_ZONE(name) PROFILE_ZONE(name)
#else
#define METAGEN_ZONE(name) ((void)0)
#endif
