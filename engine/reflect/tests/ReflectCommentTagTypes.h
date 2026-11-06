// engine/reflect/tests/ReflectCommentTagTypes.h
// Types tagged with //[[meta::...]] comment tags (and one macro-tagged type beside them): the generated file compiles
// the designators against the structs in reflect/MetaTags.h, so building this test is the type check.
#pragma once

#include <core/BasicTypes.h>
#include <reflect/MetaTags.h>

namespace reflect_test::comment
{
//[[meta::enum[.Flags = true]]]
enum class Mode : u8
{
    OFF,
    ON,
};

//[[meta::struct[.Component = true, .DebugName = "Light settings"]]]
struct Light
{
    //[[meta::property[.Serialize = true]]]
    //[[meta::property[.DebugName = "Intensity"]]]
    f32 m_Intensity = 1.0f;
    //[[meta::property[.Label = "Radius", .Widget = "slider", .Step = 0.5f, .Min = 0.0f, .Max = 10.0f, .Tooltip = "Radius, in metres, with a comma"]]]
    f32 m_Radius = 2.0f;
    //[[meta::property[.Transient = true]]]
    u32 m_CacheKey = 0;
    //[[meta::property[.Skip = true]]]
    u32 m_Skipped = 0;
    Mode m_Mode = Mode::OFF;  // untagged members are reflected too
};

META_STRUCT()
struct Vec3
{
    f32 m_X = 0.0f;
    f32 m_Y = 0.0f;
    f32 m_Z = 0.0f;
};

// A GPU constant buffer struct: metagen computes the HLSL layout, writes the HLSL text as the type attribute
// HlslSource and static_asserts that these offsets and this size match it (hence the explicit padding).
//[[meta::struct[.Hlsl = true, .HlslName = "LightData"]]]
struct Lighting
{
    Vec3 m_Color;
    f32 m_Intensity = 1.0f;
    u32 m_Flags = 0;
    Vec3 m_Position;
    f32 m_Pad0 = 0.0f;
    f32 m_Pad1 = 0.0f;
    f32 m_Pad2 = 0.0f;
    f32 m_Pad3 = 0.0f;
};

META_STRUCT()
struct MacroBeside
{
    f32 m_Value = 0.0f;
};
}  // namespace reflect_test::comment
