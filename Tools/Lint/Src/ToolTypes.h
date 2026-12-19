// Tools/Lint/Src/ToolTypes.h
// The fixed-width integer aliases of Source/Core/BasicTypes.h for prismlab_lint, which does not link the engine.
// Same names and same types, so a tool that also includes Core/BasicTypes.h sees one declaration twice, which C++ allows.

#pragma once

#include <cstdint>

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using i32 = std::int32_t;
using i64 = std::int64_t;
