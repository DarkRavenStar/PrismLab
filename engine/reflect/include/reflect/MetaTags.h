// engine/reflect/include/reflect/MetaTags.h
// Reflection tags read by tools/metagen. They expand to nothing: the compiler never sees them.
//
//   META_STRUCT(component, inspect)          // on its own line ABOVE the struct (reference engine style)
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
#pragma once

#define META_STRUCT(...)
#define META_ENUM(...)
#define META_PROPERTY(...)
