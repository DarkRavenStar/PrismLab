// Source/Core/BasicTypes.h
// Fixed-width integer and float aliases used across the engine and PrismLab.

#pragma once

#include <cstdint>

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using i8 = std::int8_t;
using i16 = std::int16_t;
using i32 = std::int32_t;
using i64 = std::int64_t;
using f32 = float;
using f64 = double;

// Marks a parameter or variable as deliberately unused (no -Wunused-* warning); use instead of (void)x.
#define MARK_UNUSED(value) static_cast<void>(value)

#if defined(_MSC_VER)
#define PRISMLAB_RESTRICT __restrict
#elif defined(__GNUC__) || defined(__clang__)
#define PRISMLAB_RESTRICT __restrict__
#else
#define PRISMLAB_RESTRICT
#endif
