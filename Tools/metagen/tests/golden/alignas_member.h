// alignas_member.h - golden input: members with a leading alignas(...) and an array, the usual spelling on SIMD and GPU structs.
// Before the fix every such member looked like a function (the '(' of alignas) and was dropped without a message.
#pragma once

META_STRUCT()
struct Aligned
{
    alignas(16) f32 m_Values[4] = {};
    f32 m_After = 1.0f;
    alignas(8) u64 m_Wide = 0;
};
