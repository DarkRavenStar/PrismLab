// source/material/NodeCatalog.h
// Node catalogue: one row per node kind, built from the .meta records metagen generated (nodes/*.meta).
// USAGE:
//   reflect::Registry registry = reflect::MakeRegistry(); MetaRegister_prismlab_material(registry);
//   material::Catalogue catalogue; std::string errors;
//   if (!material::BuildNodeCatalog(registry, catalogue, &errors)) { ... }   // unknown op, type, builtin: one line each
//   u32 mix = material::FindNodeType(catalogue, "MixColor");                   // graph node kind = catalogue row
//   graph::Graph g = graph::CreateGraph({ .rules = material::MakeTypeRules() });
// EXTENDING: a node that lowers to existing ops is a new record in nodes/*.meta; a new op needs Ir.h, the lowering
//   switch, the interpreter, the HLSL emitter (and a name in kOps in NodeCatalog.cpp).
#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <graph/Graph.h>
#include <graph/GraphTypes.h>
#include <material/Ir.h>

namespace reflect
{
struct Registry;
}  // namespace reflect

namespace material
{
constexpr u32 INVALID_TYPE = 0xffffffffu;

enum class DefaultType : u8
{
    VALUE,  // m_Default
    ATTRIBUTE,  // the shader input m_Attribute
    LINK_REQUIRED,  // must be linked (surface inputs)
};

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

// Sockets of all kinds in one SoA table; a kind owns the range [m_InputBegin, +m_InputCount) and the outputs after it.
struct SocketTable
{
    std::vector<std::string> m_Name;
    std::vector<SocketType> m_Type;
    std::vector<DefaultType> m_DefaultType;
    std::vector<Vec4> m_Default;
    std::vector<Attribute> m_Attribute;
    std::vector<Op> m_Op;  // outputs: the op producing this output
    std::vector<u32> m_Immediate;  // outputs: EXTRACT component, ATTR, CALL builtin
    std::vector<std::string>
        m_MaterialXName;  // the MaterialX input / output name from `mtlx_inputs` / `mtlx_outputs`, "" = none
};

struct NodeCatalog
{
    std::vector<std::string> m_Name;
    std::vector<std::string> m_Category;
    std::vector<std::string> m_Description;
    std::vector<u32> m_InputBegin;
    std::vector<u32> m_InputCount;
    std::vector<u32> m_OutputBegin;
    std::vector<u32> m_OutputCount;
    std::vector<std::string> m_MaterialXCategory;  // `mtlx`: MaterialX node category, "" = no mapping
    std::vector<std::string> m_MaterialXType;  // `mtlx_type`: MaterialX type of the node's output
    std::vector<MaterialXForm> m_MaterialXForm;  // `mtlx_form`
    std::vector<Op> m_NodeOp;  // the node's op (PASS-like kinds use Op::STRING_COUNT, see NodeCatalog.cpp)
    SocketTable m_Sockets;

    u32 Count() const
    {
        return static_cast<u32>(m_Name.size());
    }
};

// Adds the generated @node records of nodes/*.meta to `registry`; false when this build has no metagen output
// (cross builds without a host metagen).
bool RegisterNodeRecords(reflect::Registry& registry);
bool BuildNodeCatalog(const reflect::Registry& registry, NodeCatalog& catalog, std::string* errors);
u32 FindNodeType(const NodeCatalog& catalogue, std::string_view name);
ValueType ValueTypeOf(SocketType type);
const char* SocketTypeName(SocketType type);

// Adds a node of catalogue row `kind` with its sockets in catalogue order (the shape Lower expects).
graph::Error AddMaterialNode(graph::Graph& graph, const NodeCatalog& catalogue, u32 kind, graph::NodeHandle* outNode);

// Socket type rules for material graphs: each type accepts itself; float feeds vec2, vec3 and color (broadcast);
// color and vec3 feed each other.
graph::TypeRules MakeTypeRules();
}  // namespace material
