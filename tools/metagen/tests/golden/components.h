// components.h - golden input: every construct metagen must read (or walk over) in a header.
#pragma once

#include <array>
#include <string>
#include <vector>

#define NOT_A_TAG(x) x // META_STRUCT in a macro body is not a tag
/* META_STRUCT() inside a block comment is not a tag either */
inline const char* g_Text = "META_ENUM() in a string is not a tag";
inline const char* g_Raw = R"x(META_STRUCT() in a raw string { } )x";

namespace geo
{
META_ENUM(flags)
enum class SocketType : u8
{
    FLOAT,
    VECTOR = 4,
    COLOR = VECTOR + 1,
};

META_STRUCT()
struct Vec3
{
    f32 m_X = 0.0f;
    f32 m_Y = 0.0f;
    f32 m_Z = 0.0f;
};

namespace detail
{
struct Untagged
{
    int m_Ignored;
};
} // namespace detail
} // namespace geo

namespace scene::nodes
{
META_STRUCT(component, inspect, category = "Scene")
struct Transform
{
public:
    Transform() = default;
    Transform(f32 scale)
        : m_Scale(scale)
        , m_Layer { 1 }
    {
    }

    META_PROPERTY(ui.drag, min = 0.01f, tooltip = "Uniform scale")
    f32 m_Scale = 1.0f;
    geo::Vec3 m_Position {};
    std::array<geo::Vec3, 2> m_Bounds {};
    i32 m_Layer = 0;
    u8 m_Weights[4] = { 1, 2, 3, 4 };
    std::vector<geo::SocketType> m_Sockets;
    std::string m_Name = "node";

    META_PROPERTY(skip)
    void* m_UserData = nullptr;
    META_PROPERTY(transient)
    u32 m_CacheKey = 0;

    static constexpr u32 VERSION = 3;
    using Self = Transform;
    struct Scratch
    {
        int m_A;
    };
    enum class Mode
    {
        A,
        B,
    };

    f32 Length() const { return m_Scale * 2.0f; }
    bool operator==(const Transform& other) const = default;
    template <typename T>
    T As() const
    {
        return T {};
    }

private:
    static int s_Count;
};

META_ENUM()
enum Legacy
{
    LEGACY_A,
    LEGACY_B
};
} // namespace scene::nodes
