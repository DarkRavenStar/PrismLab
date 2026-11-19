// engine/undo/tests/UndoTestTypes.h
// Reflected types for the undo tests: every kind of field RecordReflectedDiff handles (builtin, bool, enum, nested struct,
// fixed array, string, vector of plain data) and one it must skip (vector of strings).
#pragma once

#include <string>
#include <vector>

#include <core/BasicTypes.h>
#include <reflect/MetaTags.h>

namespace undo_test
{
META_ENUM()
enum class Blend : u8
{
    MIX,
    ADD,
    MULTIPLY,
};

META_STRUCT()
struct Color
{
    f32 m_Red = 0.0f;
    f32 m_Green = 0.0f;
    f32 m_Blue = 0.0f;
};

META_STRUCT()
struct Material
{
    f32 m_Roughness = 0.5f;
    bool m_IsVisible = true;
    Blend m_Blend = Blend::MIX;
    Color m_Base;
    f32 m_Weights[3] = { 1.0f, 0.0f, 0.0f };
    std::string m_Name = "copper";
    std::vector<u32> m_Layers;
    std::vector<std::string> m_Tags;
};
}  // namespace undo_test
