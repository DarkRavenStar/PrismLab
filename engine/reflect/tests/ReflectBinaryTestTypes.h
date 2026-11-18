// engine/reflect/tests/ReflectBinaryTestTypes.h
// Tagged types for the binary format tests. The *Before / *After pairs model one document at two points in its
// history: a file written from a Before type is read into its After type, so fields can differ without changing a
// header between two builds. The reader matches fields by name, so the two struct names may differ.
#pragma once

#include <array>
#include <string>
#include <vector>

#include <core/BasicTypes.h>
#include <reflect/MetaTags.h>

namespace reflect_test::binary
{
    META_ENUM()
    enum class ModeBefore : u8
    {
        OFF,
        ON,
        AUTO,
    };

    // The same names with other numbers and another size.
    META_ENUM()
    enum class ModeAfter : u16
    {
        AUTO = 10,
        OFF = 20,
        ON = 30,
        EXTRA = 40,
    };

    // ON and AUTO no longer exist.
    META_ENUM()
    enum class ModeRemoved : u8
    {
        OFF,
    };

    META_STRUCT()
    struct InnerBefore
    {
        f32 m_Kept = 0.0f;
        i32 m_RemovedInner = 0;
    };

    META_STRUCT()
    struct InnerAfter
    {
        i32 m_AddedInner = 77;
        f32 m_Kept = 0.0f;
    };

    META_STRUCT()
    struct DocumentBefore
    {
        u8 m_Widened = 0;
        i32 m_IntegerToFloat = 0;
        f32 m_WholeFloatToInteger = 0.0f;
        std::string m_Name;
        std::string m_RemovedText;
        std::vector<std::string> m_RemovedList;
        std::vector<InnerBefore> m_Items;
        InnerBefore m_Single{};
        std::array<i32, 4> m_ShrinkingArray{};
        std::array<i32, 2> m_GrowingArray{};
        std::vector<u16> m_VectorToArray;
        std::array<u16, 3> m_ArrayToVector{};
        ModeBefore m_Mode = ModeBefore::OFF;

        META_PROPERTY(transient)
        u32 m_Cache = 0;
    };

    META_STRUCT()
    struct DocumentAfter
    {
        ModeAfter m_Mode = ModeAfter::OFF;
        i64 m_Widened = 0;
        std::array<u16, 2> m_VectorToArray{};
        std::vector<u16> m_ArrayToVector;
        f64 m_IntegerToFloat = 0.0;
        i32 m_WholeFloatToInteger = 0;
        std::string m_Added = "default";
        std::string m_Name;
        std::vector<InnerAfter> m_Items;
        InnerAfter m_Single{};
        std::array<i32, 2> m_ShrinkingArray = { 9, 9 };
        std::array<i32, 4> m_GrowingArray = { 8, 8, 8, 8 };

        META_PROPERTY(transient)
        u32 m_Cache = 123;
    };

    META_STRUCT()
    struct TextValue
    {
        std::string m_Value;
    };

    META_STRUCT()
    struct IntegerValue
    {
        i32 m_Value = 0;
    };

    META_STRUCT()
    struct ByteValue
    {
        u8 m_Value = 0;
    };

    META_STRUCT()
    struct FloatValue
    {
        f32 m_Value = 0.0f;
    };

    META_STRUCT()
    struct ListValue
    {
        std::vector<i32> m_Value;
    };

    META_STRUCT()
    struct ModeBeforeValue
    {
        ModeBefore m_Value = ModeBefore::OFF;
    };

    META_STRUCT()
    struct ModeRemovedValue
    {
        ModeRemoved m_Value = ModeRemoved::OFF;
    };

    META_STRUCT()
    struct FloatSet
    {
        f32 m_Infinity = 0.0f;
        f32 m_NegativeInfinity = 0.0f;
        f32 m_NotANumber = 0.0f;
        f64 m_Smallest = 0.0;
        f32 m_NegativeZero = 0.0f;
    };

    META_STRUCT()
    struct TreeNode
    {
        std::string m_Name;
        std::vector<TreeNode> m_Children;
    };

    // Memory equals the stored form, so runs of these are copied in one call.
    META_STRUCT()
    struct PackedPoint
    {
        f32 m_X = 0.0f;
        f32 m_Y = 0.0f;
        f32 m_Z = 0.0f;
        u32 m_Tag = 0;
    };

    // Same field names with a narrower m_Tag: reading falls back to one element at a time.
    META_STRUCT()
    struct PackedPointNarrow
    {
        f32 m_X = 0.0f;
        f32 m_Y = 0.0f;
        f32 m_Z = 0.0f;
        u16 m_Tag = 0;
    };

    META_STRUCT()
    struct PointCloud
    {
        std::vector<PackedPoint> m_Points;
        std::vector<f32> m_Weights;
        std::vector<u8> m_Flags;
    };

    META_STRUCT()
    struct PointCloudNarrow
    {
        std::vector<PackedPointNarrow> m_Points;
        std::vector<f64> m_Weights;
        std::vector<u8> m_Flags;
    };

    META_STRUCT()
    struct EmptyThing
    {
    };

    META_STRUCT()
    struct HoldsEmpty
    {
        std::vector<EmptyThing> m_Items;
        u32 m_Tail = 0;
    };

    // A 1 KiB element: a file may describe it as an empty struct, which costs no bytes on the wire, so the reader has to
    // bound the local bytes a vector of it allocates, not only the wire bytes.
    META_STRUCT()
    struct KilobyteElement
    {
        std::array<u64, 128> m_Words{};
    };

    META_STRUCT()
    struct HoldsKilobytes
    {
        std::vector<KilobyteElement> m_Items;
    };

    META_STRUCT()
    struct Mixed
    {
        std::string m_Text;
        bool m_Flag = false;
        ModeBefore m_Mode = ModeBefore::OFF;
        std::vector<std::string> m_Words;
        std::vector<InnerBefore> m_Inner;
        u64 m_Big = 0;
        i8 m_Tiny = 0;
    };
}  // namespace reflect_test::binary
