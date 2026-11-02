// engine/ui/src/color.cpp
// Operations on packed colours (see color.h).
#include <algorithm>

#include <ui/color.h>

namespace ui
{
u32 Mix(u32 a, u32 b, f32 t)
{
    u32 out = a & 0xff000000u;
    for (u32 shift = 0; shift < 24; shift += 8)
    {
        const f32 ca = static_cast<f32>((a >> shift) & 0xffu);
        const f32 cb = static_cast<f32>((b >> shift) & 0xffu);
        out |= static_cast<u32>(ca + (cb - ca) * t + 0.5f) << shift;
    }
    return out;
}

u32 Scale(u32 packed, f32 factor)
{
    u32 out = packed & 0xff000000u;
    for (u32 shift = 0; shift < 24; shift += 8)
    {
        const f32 c = static_cast<f32>((packed >> shift) & 0xffu) * factor;
        out |= static_cast<u32>(std::clamp(c, 0.0f, 255.0f) + 0.5f) << shift;
    }
    return out;
}
}  // namespace ui
