// source/material/NodeRecord.h
// The typed rows of the node catalogue: nodes/material_nodes.meta declares its schema (`@schema node`), metagen turns every
// `@node` record into one NodeRecord initializer in the generated file, and BuildNodeCatalog (NodeCatalog.h) reads the rows.
// Nothing parses record text at start-up; an unknown op, socket type, attribute, builtin or MaterialX form is a C++ compile error.
// EXTENDING: a new record key is a member here (in the schema's order, designated initializers need it) and a `key: [type, member, ...]`
//   line in the schema of nodes/material_nodes.meta; tools/metagen/src/TypedRecords.cpp lists the field types.
#pragma once

#include <span>

#include <core/BasicTypes.h>
#include <material/Ir.h>

namespace material
{
// How a kind maps to MaterialX (MaterialX.h): which code path writes and reads it. The names and types come from the
// kind's `mtlx*` entries in nodes/*.meta (category, type, input and output names), so a new node is exported and
// imported by declaring them, not by editing a table in C++.
enum class MaterialXForm : u8
{
    NONE,  // no MaterialX equivalent
    CONSTANT,  // constant
    TEXCOORD,  // texcoord, index 0
    GEOMETRY,  // normal / viewdirection, space world
    DIRECT,  // one MaterialX node, input i = mtlx input i, one output
    CLAMP,  // clamp with low 0, high 1
    SEPARATE,  // multioutput node with named outputs
    IMAGE,  // image with texcoord = uv * scale, the slot in the file name
    CHECKER,  // checkerboard
    FRESNEL,  // a nodedef with a nodegraph of standard nodes
    SURFACE,  // the OpenPBR surface shader
    OUTPUT,  // surfacematerial
    STRING_COUNT,
};

// `op: ADD` or `op: EXTRACT.1` (an op and its immediate).
struct OpRecord
{
    Op m_Op = Op::STRING_COUNT;  // STRING_COUNT: the record did not name one
    u32 m_Immediate = 0;
};

// One `name: type = default` item of `inputs` or `outputs`.
struct SocketRecord
{
    const char* m_Name = "";
    SocketType m_Type = SocketType::STRING_COUNT;
    f32 m_DefaultValue = 0.0f;  // repeated over the components
    Attribute m_DefaultAttribute = Attribute::STRING_COUNT;  // `= attr.uv`: the shader input itself; STRING_COUNT = none
};

// One `socket: name` item of `mtlx_inputs` / `mtlx_outputs`.
struct NameRecord
{
    const char* m_Name = "";
    const char* m_Text = "";
};

// One `@node Name { ... }` record. Members after m_Line follow the schema's key order.
struct NodeRecord
{
    const char* m_Name = "";
    const char* m_SourceFile = "";
    u32 m_Line = 0;
    const char* m_Category = "";
    const char* m_Description = "";  // `doc`
    std::span<const SocketRecord> m_Inputs;
    std::span<const SocketRecord> m_Outputs;
    OpRecord m_Op;  // `op`: one op for every output
    std::span<const OpRecord> m_Ops;  // `ops`: one op per output instead
    Attribute m_Attribute = Attribute::STRING_COUNT;  // `attr`, for op ATTRIBUTE
    const char* m_Hlsl = "";  // `hlsl`, for op CALL
    Builtin m_Builtin = Builtin::STRING_COUNT;  // `cpu`, for op CALL
    const char* m_MaterialXCategory = "";  // `mtlx`
    const char* m_MaterialXType = "";  // `mtlx_type`
    MaterialXForm m_MaterialXForm = MaterialXForm::NONE;  // `mtlx_form`
    std::span<const NameRecord> m_MaterialXInputs;
    std::span<const NameRecord> m_MaterialXOutputs;
};
}  // namespace material
