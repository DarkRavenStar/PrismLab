// comment_tags.h - golden input: the //[[meta::...]] comment tags (one property per line, or combined), beside macro tags.
#pragma once

#include <string>

//[[ not_ours: other tools may use this comment form, metagen ignores it ]]
namespace tagged
{
//[[meta::enum[.Flags = true]]]
enum class Channel : unsigned char
{
    RED,
    //[[ not_ours: a note of another tool inside the enum ]]
    GREEN,
};

//[[meta::struct[.Inspect = true, .DebugName = "Light, with a comma"]]]
struct Light
{
    //[[meta::property[.EditorOnly = true]]]
    //[[meta::property[.Serialize = true]]]
    //[[meta::property[.DebugName = "Test"]]]
    float m_Intensity = 1.0f;
    //[[meta::property[.Serialize = true, .EditorOnly = true, .DebugName = "Test"]]]
    float m_Radius = 2.0f;
    //[[meta::property]]
    float m_Plain = 0.0f;
    //[[meta::property[.Transient = true]]]
    unsigned m_CacheKey = 0;
    //[[meta::property[.Skip = true]]]
    void* m_UserData = nullptr;
    //[[meta::property[.Type = "float"]]]
    float m_Alias = 0.0f;
    Channel m_Channel = Channel::RED;
    std::string m_Name;

    //[[nodiscard]] bool IsLit() const;
};

//[[meta::struct[.Hlsl = true]]]
struct Constants
{
    Vec3 m_Color;
    float m_Intensity;
    Vec3 m_Position;
    unsigned m_Flags;
    Mat4 m_Transform;
};

META_STRUCT(component)
struct MacroBeside
{
    META_PROPERTY(ui.drag)
    float m_Value = 0.0f;
};
}  // namespace tagged
