// docs/style/StyleExampleTypes.h - small shared types for the coding standard examples (also shows a real project header)
#pragma once

#include <cstdint>

// [file.name] PascalCase file name that says what the file holds: StyleExampleTypes.h (BAD -> style_example_types.h, types.h).
// [file.header] The first line is a comment with the path and a one-line summary; the long explanation lives in the
//   generated annotated copy. [header.guard] The second block is #pragma once, no include guards (BAD -> #ifndef STYLE_EXAMPLE_TYPES_H).

// [basic.types] Fixed-width aliases for sized data; plain int/float/bool where the size does not matter.
using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using i32 = std::int32_t;

// [color.float] Colours are float RGBA in 0..1 (see CodingStandard.h).
struct Color
{
    float m_R = 0.0f;
    float m_G = 0.0f;
    float m_B = 0.0f;
    float m_A = 1.0f;
};
