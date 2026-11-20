// engine/reflect/MetaTags.h
// Reflection tags read by tools/metagen. They expand to nothing: the compiler never sees them.
//
//   META_STRUCT(inspect)                     // on its own line ABOVE the struct (reference engine style)
//   struct Transform
//   {
//       META_PROPERTY(ui.drag, min = 0.01f)  // on its own line ABOVE the member; optional (members are reflected
//       f32 m_Scale = 1.0f;                  // by default); META_PROPERTY(skip) drops one, (transient) keeps it
//   };                                       // out of serialisation, (type = Vec4) names an alias's real type
//
//   META_ENUM()
//   enum class SocketType : u8 { FLOAT, VECTOR, COLOR, };
//
// Arguments are free-form `flag` or `key = value` items; metagen stores them as strings in the type tables
// (reflect::Attribute). Why macros and not [[meta::...]] attributes: tools/metagen/HOW_IT_WORKS.md, "Attribute syntax".
//
// The preferred form is a comment tag, one property per line unless the combined line stays short:
//
//   //[[meta::struct[.Inspect = true]]]
//   struct Transform
//   {
//       //[[meta::property[.Serialize = true]]]
//       //[[meta::property[.DebugName = "Scale"]]]
//       f32 m_Scale = 1.0f;
//       //[[meta::property[.Transient = true, .EditorOnly = true]]]
//       u32 m_CacheKey = 0;
//   };
//
// The designators are fields of the structs below: metagen emits a compile-time check per tag, so a misspelled name or
// a value of the wrong type fails to compile in the generated file. Tags reach the type tables as the same string
// attributes as the macro form (`Serialize = true` stores key `Serialize`, value `true`); Skip, Transient and
// Type = "Alias" map onto the macro flags `skip`, `transient` and `type = Alias`. Grammar and rules: tools/metagen/README.md.
// entity store components are not tagged here: they carry the markers ENTITIES_COMPONENT() / ENTITIES_TAG() / ENTITIES_SINGLETON()
// (engine/entities/ComponentCategory.h), whose arguments are the designators of meta::Struct below.
#pragma once

#define META_STRUCT(...)
#define META_ENUM(...)
#define META_PROPERTY(...)

// Fields a //[[meta::...]] comment tag may set. Add a field here to allow a new designator (metagen needs no change).
namespace meta
{
struct Struct
{
    bool Inspect = false;
    bool Hlsl = false;           // a GPU constant-buffer struct: a generator emits the matching HLSL struct (see tools/metagen/README.md)
    const char* HlslName = "";   // name of that HLSL struct; empty: the C++ name
    bool HlslStructured = false; // an element of a StructuredBuffer, not a constant buffer: 4-byte packing, no 16-byte rows (Hlsl = true too)
    const char* DebugName = "";
    // entity store markers only: the type is also a plain value of non-entity store code, so metagen --lint-components does not report it
    // held in a variable or created outside a creation call (positional initialisers are still reported). The value
    // says why, e.g. "the DOD scene's transform rows".
    const char* CreationLintExempt = "";
};

struct Enum
{
    bool Flags = false;
    const char* DebugName = "";
};

struct Property
{
    bool Skip = false;       // not reflected at all
    bool Transient = false;  // reflected, but kept out of serialisation
    bool Serialize = false;
    bool EditorOnly = false;
    const char* DebugName = "";
    const char* Type = "";   // the real type of an alias the registry cannot see, e.g. "Vec4"
    const char* Tooltip = "";
    const char* Label = "";  // editor label; empty: the member name
    float Min = 0.0f;        // editor range, step and the slider/drag widget choice are read from the attributes
    float Max = 0.0f;
    float Step = 0.0f;
    const char* Widget = "";  // "slider", "drag", "color", ...: a hint, the editor decides what it knows
};
}  // namespace meta
