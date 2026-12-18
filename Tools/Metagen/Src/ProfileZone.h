// Tools/Metagen/Src/ProfileZone.h
// METAGEN_ZONE("name"): a profiler zone for the rest of the scope. With the CMake option METAGEN_PROFILE it maps to
// Source/Profile's PROFILE_ZONE (Tracy, and the zone statistics behind profile::WriteZoneSummary); without it, to
// nothing, so the shipped tool has no engine dependency. Names must be string literals.
// USAGE: metagen_bench --scaling <dir> <count> <zones.tsv> writes the per-zone table (Docs/Metagen/BENCHMARKS.md, "Profiles").

#pragma once

#if defined(METAGEN_PROFILE)
#include "Profile/Profile.h"
#define METAGEN_ZONE(name) PROFILE_ZONE(name)
#else
#define METAGEN_ZONE(name) ((void)0)
#endif
