// source/material/MaterialXImport.cpp
// MaterialX reader: .mtlx text -> MaterialDescription (see MaterialX.h and the README for the node mapping).
// Steps: the MaterialX library reads the file into the element table (MaterialXDocument.h); index every node element (top
// level and inside plain nodegraphs); classify each by category and type; choose the nodes to import; create one
// description node per mapped element; then read inputs, links and values per node. A node, input, output or value that
// cannot be mapped is reported (WARNING) and left at its default; inputs no step reads are listed by ReportUnreadInputs.
#include <algorithm>
#include <cmath>
#include <unordered_map>

#include <material/MaterialXMapping.h>
#include <material/MaterialXDocument.h>

namespace material
{
namespace
{
using namespace mtlx;

constexpr u32 NONE = 0xffffffffu;
constexpr u32 TEXTURE_SLOT_LIMIT = 4;
constexpr f32 LAYOUT_COLUMN_WIDTH = 320.0f;
constexpr f32 LAYOUT_ROW_HEIGHT = 170.0f;
constexpr f32 VALUE_TOLERANCE = 1e-4f;

enum class Role : u8
{
    MAPPED,  // becomes a description node of the kind in m_Type
    CONVERT,  // convert: transparent (PrismLab converts float, colour and vector sockets itself)
    ATTRIBUTE_HELPER,  // texcoord / normal / viewdirection written beside a node: stands for the unlinked attribute default
    UV_SCALE,  // multiply (vector2, float): folded into ImageTexture's scale
    SURFACE,  // open_pbr_surface, standard_surface, gltf_pbr -> OpenPbrSurface
    MATERIAL,  // surfacematerial -> MaterialOutput
    UNSUPPORTED,
};

enum class SurfaceVariant : u8
{
    OPEN_PBR,
    STANDARD,
    GLTF,
};

struct Node
{
    u32 m_Element = 0;
    std::string m_Name;
    std::string m_Category;
    std::string m_Prefix;  // "" at the top level, "<nodegraph>/" inside a nodegraph
    Role m_Role = Role::UNSUPPORTED;
    u32 m_Type = INVALID_TYPE;  // catalogue row for MAPPED
    SurfaceVariant m_Variant = SurfaceVariant::OPEN_PBR;
    bool m_IsIncluded = false;
    u32 m_Description = NONE;  // description node index
    bool m_IsReported = false;  // an UNSUPPORTED node is reported once
};

// A value or connection read from an input.
struct Source
{
    enum class Kind : u8
    {
        NONE,
        LINK,
        VALUE,
    };
    Kind m_Type = Kind::NONE;
    u32 m_Node = NONE;  // LINK: description node
    u32 m_Output = 0;
    Vec4 m_Value{};  // VALUE
    u32 m_Count = 0;  // VALUE: components read
};

struct Importer
{
    const NodeCatalog& m_Catalogue;
    MaterialDescription& m_Description;
    Report& m_Report;
    Document m_File;  // the .mtlx file as the plain element table (MaterialXDocument.h)
    std::vector<u8> m_IsInputRead;  // by element: an <input> some import step looked up; the rest is reported
    std::vector<Node> m_Nodes;
    std::unordered_map<std::string, u32> m_NodeByKey;  // prefix + name -> index in m_Nodes
    std::vector<u8> m_HasPosition;  // by description node
    std::unordered_map<std::string, u32> m_TextureSlots;  // foreign file names -> slot
    u32 m_MultiplyColorKind = INVALID_TYPE;
    u32 m_SeparateKind = INVALID_TYPE;
};

const Element& ElementOf(const Importer& importer, u32 element)
{
    return importer.m_File.m_Elements[element];
}

std::string Label(const Importer&, const Node& node)
{
    return node.m_Category + " '" + node.m_Name + "'";
}

void Warn(Importer& importer, std::string text)
{
    importer.m_Report.Add(Severity::WARNING, std::move(text));
}

// The <input> child named `name`, or NONE. The input counts as read: the step that asked for it uses it or reports it,
// and ReportUnreadInputs lists every input no step asked for.
u32 FindInputElement(Importer& importer, u32 element, std::string_view name)
{
    for (const u32 child : ElementOf(importer, element).m_Children)
    {
        const Element& candidate = ElementOf(importer, child);
        if (candidate.m_Category == "input" && candidate.m_Name == name)
        {
            importer.m_IsInputRead[child] = 1;
            return child;
        }
    }
    return NONE;
}

u32 ComponentsOfTypeName(std::string_view type)
{
    if (type == "float" || type == "integer" || type == "boolean")
    {
        return 1;
    }
    if (type == "vector2")
    {
        return 2;
    }
    if (type == "vector3" || type == "color3")
    {
        return 3;
    }
    return 0;
}

bool IsNodeElement(const Element& element)
{
    static const char* const NON_NODES[] = { "nodedef",     "nodegraph",    "output",         "implementation",
                                             "typedef",     "look",         "materialassign", "variantassign",
                                             "variantset",  "collection",   "geominfo",       "unitdef",
                                             "unittypedef", "attributedef", "targetdef",      "visibility",
                                             "property",    "propertyset",  "input",          "token" };
    if (!FindAttribute(element, "type"))
    {
        return false;
    }
    for (const char* name : NON_NODES)
    {
        if (element.m_Category == name)
        {
            return false;
        }
    }
    return true;
}

// Decides how a node element is imported (role, kind, surface variant).
void Classify(Importer& importer, Node& node)
{
    const Element& element = ElementOf(importer, node.m_Element);
    const std::string_view type = AttributeOr(element, "type");
    const std::string& category = node.m_Category;
    const bool isHelperName = node.m_Name.find(HELPER_MARK) != std::string::npos;
    if (category == "convert")
    {
        node.m_Role = Role::CONVERT;
        return;
    }
    if (isHelperName && node.m_Name.find("attr_") != std::string::npos &&
        (category == "texcoord" || category == "normal" || category == "viewdirection" || category == "position"))
    {
        node.m_Role = Role::ATTRIBUTE_HELPER;
        return;
    }
    if (category == "multiply" && type == "vector2")
    {
        const u32 second = FindInputElement(importer, node.m_Element, "in2");
        if (second != NONE && AttributeOr(ElementOf(importer, second), "type") == "float")
        {
            node.m_Role = Role::UV_SCALE;
            return;
        }
    }
    const u32 surfaceKind = FindKindByForm(importer.m_Catalogue, Form::SURFACE);
    const u32 outputKind = FindKindByForm(importer.m_Catalogue, Form::OUTPUT);
    // The catalogue's own surface and output categories, plus the other shaders that map onto the surface kind.
    const bool isOwnSurface =
        surfaceKind != INVALID_TYPE && category == importer.m_Catalogue.m_MaterialXCategory[surfaceKind];
    if (surfaceKind != INVALID_TYPE && (isOwnSurface || category == "standard_surface" || category == "gltf_pbr"))
    {
        node.m_Role = Role::SURFACE;
        node.m_Variant = isOwnSurface                     ? SurfaceVariant::OPEN_PBR
                         : category == "standard_surface" ? SurfaceVariant::STANDARD
                                                          : SurfaceVariant::GLTF;
        node.m_Type = surfaceKind;
        return;
    }
    if (outputKind != INVALID_TYPE && category == importer.m_Catalogue.m_MaterialXCategory[outputKind])
    {
        node.m_Role = Role::MATERIAL;
        node.m_Type = outputKind;
        return;
    }
    for (u32 kind = 0; kind < importer.m_Catalogue.Count(); ++kind)
    {
        const KindMapping mapping = MappingFor(importer.m_Catalogue, kind);
        if (mapping.m_Form == Form::NONE || mapping.m_Form == Form::SURFACE || mapping.m_Form == Form::OUTPUT ||
            category != mapping.m_Category)
        {
            continue;
        }
        if (type == mapping.m_Type)
        {
            node.m_Role = Role::MAPPED;
            node.m_Type = kind;
            return;
        }
    }
    node.m_Role = Role::UNSUPPORTED;
}

KindMapping MappingOfNode(const Importer& importer, const Node& node)
{
    return MappingFor(importer.m_Catalogue, node.m_Type);
}

void IndexNodes(Importer& importer)
{
    const Element& root = ElementOf(importer, importer.m_File.m_Root);
    auto addNode = [&](u32 element, const std::string& prefix)
    {
        const Element& source = ElementOf(importer, element);
        Node node;
        node.m_Element = element;
        node.m_Name = source.m_Name;
        node.m_Category = source.m_Category;
        node.m_Prefix = prefix;
        Classify(importer, node);
        importer.m_NodeByKey[prefix + node.m_Name] = static_cast<u32>(importer.m_Nodes.size());
        importer.m_Nodes.push_back(std::move(node));
    };
    for (const u32 child : root.m_Children)
    {
        const Element& element = ElementOf(importer, child);
        if (element.m_Category == "nodegraph" && !FindAttribute(element, "nodedef"))
        {
            const std::string prefix = element.m_Name + "/";
            for (const u32 inner : element.m_Children)
            {
                if (IsNodeElement(ElementOf(importer, inner)))
                {
                    addNode(inner, prefix);
                }
            }
        }
        else if (IsNodeElement(element))  // (xi:include never reaches the table: ReadDocument reports it)
        {
            addNode(child, "");
        }
    }
}

// ---- reading inputs ---------------------------------------------------------------------------------------------

// The node a connection of input element `inputElement` (a child of `consumer`'s element) points to, or NONE.
// `outputName` receives the "output" attribute (separate3). Handles `nodename` and `nodegraph` + `output`.
u32 ResolveConnection(const Importer& importer, const Node& consumer, u32 inputElement, std::string& outputName)
{
    const Element& input = ElementOf(importer, inputElement);
    outputName = std::string(AttributeOr(input, "output"));
    if (const std::string* nodeName = FindAttribute(input, "nodename"))
    {
        const auto found = importer.m_NodeByKey.find(consumer.m_Prefix + *nodeName);
        return found == importer.m_NodeByKey.end() ? NONE : found->second;
    }
    if (const std::string* graphName = FindAttribute(input, "nodegraph"))
    {
        const Element& root = ElementOf(importer, importer.m_File.m_Root);
        for (const u32 child : root.m_Children)
        {
            const Element& graphElement = ElementOf(importer, child);
            if (graphElement.m_Category != "nodegraph" || graphElement.m_Name != *graphName)
            {
                continue;
            }
            for (const u32 outputChild : graphElement.m_Children)
            {
                const Element& output = ElementOf(importer, outputChild);
                if (output.m_Category == "output" && (outputName.empty() || output.m_Name == outputName))
                {
                    const std::string_view target = AttributeOr(output, "nodename");
                    const auto found = importer.m_NodeByKey.find(*graphName + "/" + std::string(target));
                    outputName = std::string(AttributeOr(output, "output"));
                    return found == importer.m_NodeByKey.end() ? NONE : found->second;
                }
            }
        }
    }
    return NONE;
}

// Output position of a multioutput node by its MaterialX output name: 0 when the name is absent (the first output),
// NONE when the node has no output of that name.
u32 OutputIndexByName(const KindMapping& mapping, std::string_view name)
{
    if (name.empty())
    {
        return 0;
    }
    for (u32 index = 0; index < mapping.m_Catalogue->m_OutputCount[mapping.m_NodeType]; ++index)
    {
        if (name == mapping.OutputName(index))
        {
            return index;
        }
    }
    return NONE;
}

Source ReadValue(Importer& importer, const Node& consumer, std::string_view inputName, const Element& input)
{
    Source source;
    const std::string_view type = AttributeOr(input, "type");
    const u32 count = ComponentsOfTypeName(type);
    Vec4 value;
    const std::string_view valueText = AttributeOr(input, "value");
    const bool isRead = type == "boolean" ? ParseBoolean(valueText, value.m_X) : ParseValue(valueText, count, value);
    if (count == 0 || !isRead)
    {
        Warn
        (
            importer,
            Label(importer, consumer) + ": input '" + std::string(inputName) + "' has a value of type '" +
                std::string(type) + "' that cannot be read (" + std::string(AttributeOr(input, "value")) + ")"
        );
        return source;
    }
    source.m_Type = Source::Kind::VALUE;
    source.m_Value = value;
    source.m_Count = count;
    return source;
}

Source ReadInputFromElement
(
    Importer& importer,
    const Node& consumer,
    u32 inputElement,
    std::string_view inputName,
    u32 depth
);

// Follows a resolved connection to what feeds the input: a link to a description node, a value (through a convert), or none.
Source SourceOfNode(
    Importer& importer,
    const Node& consumer,
    std::string_view inputName,
    u32 sourceIndex,
    const std::string& outputName,
    u32 depth
)
{
    Source source;
    Node& target = importer.m_Nodes[sourceIndex];
    switch (target.m_Role)
    {
        case Role::MAPPED:
        case Role::SURFACE:
        case Role::MATERIAL:
            source.m_Type = Source::Kind::LINK;
            source.m_Node = target.m_Description;
            source.m_Output = MappingOfNode(importer, target).m_Form == Form::SEPARATE
                                  ? OutputIndexByName(MappingOfNode(importer, target), outputName)
                                  : 0;
            if (source.m_Output == NONE)
            {
                Warn
                (
                    importer,
                    Label(importer, consumer) + ": input '" + std::string(inputName) + "' reads output '" + outputName +
                        "' of " + Label(importer, target) + ", which has no such output (left at its default)"
                );
                return Source{};
            }
            if (target.m_Description == NONE)
            {
                source = Source{};
                Warn
                (
                    importer,
                    Label(importer, consumer) + ": input '" + std::string(inputName) + "' is connected to " +
                        Label(importer, target) + ", which is not part of the imported material"
                );
            }
            return source;
        case Role::CONVERT:
        {
            const u32 inner = FindInputElement(importer, target.m_Element, "in");
            if (inner == NONE || depth > 64)
            {
                return source;
            }
            return ReadInputFromElement(importer, target, inner, "in", depth + 1);
        }
        case Role::ATTRIBUTE_HELPER:
            return source;  // the unlinked default of the consumer's input already is this attribute
        case Role::UV_SCALE:
        case Role::UNSUPPORTED:
        default:
            if (!target.m_IsReported || target.m_Role == Role::UV_SCALE)
            {
                Warn
                (
                    importer,
                    "unsupported node " + Label(importer, target) + " (type " +
                        std::string(AttributeOr(ElementOf(importer, target.m_Element), "type")) + "): " +
                        Label(importer, consumer) + " input '" + std::string(inputName) + "' is left at its default"
                );
                target.m_IsReported = true;
            }
            return source;
    }
}

Source ReadInputFromElement(
    Importer& importer,
    const Node& consumer,
    u32 inputElement,
    std::string_view inputName,
    u32 depth
)
{
    const Element& input = ElementOf(importer, inputElement);
    if (FindAttribute(input, "interfacename"))
    {
        Warn
        (
            importer,
            Label(importer, consumer) + ": input '" + std::string(inputName) + "' uses interfacename '" +
                std::string(AttributeOr(input, "interfacename")) +
                "', which is not supported (left at its default)"
        );
        return Source{};
    }
    if (FindAttribute(input, "nodename") || FindAttribute(input, "nodegraph"))
    {
        std::string outputName;
        const u32 sourceIndex = ResolveConnection(importer, consumer, inputElement, outputName);
        if (sourceIndex == NONE)
        {
            Warn
            (
                importer,
                Label(importer, consumer) + ": input '" + std::string(inputName) +
                    "' refers to a node that does not exist (left at its default)"
            );
            return Source{};
        }
        return SourceOfNode(importer, consumer, inputName, sourceIndex, outputName, depth);
    }
    if (FindAttribute(input, "value"))
    {
        return ReadValue(importer, consumer, inputName, input);
    }
    return Source{};
}

Source ReadInput(Importer& importer, const Node& consumer, std::string_view inputName)
{
    const u32 inputElement = FindInputElement(importer, consumer.m_Element, inputName);
    return inputElement == NONE ? Source{} : ReadInputFromElement(importer, consumer, inputElement, inputName, 0);
}

Source ValueSource(f32 x, f32 y = 0.0f, f32 z = 0.0f, u32 count = 1)
{
    Source source;
    source.m_Type = Source::Kind::VALUE;
    source.m_Value = { x, y, z, 0.0f };
    source.m_Count = count;
    return source;
}

// A value as it applies to a socket of `type`: a float is broadcast; a different component count is a mismatch.
bool FitValue(const Source& source, SocketType type, Vec4& out)
{
    const u32 wanted = ComponentCount(type);
    if (source.m_Count == wanted)
    {
        out = source.m_Value;
        return true;
    }
    if (source.m_Count == 1 && wanted > 1)
    {
        out = { source.m_Value.m_X, source.m_Value.m_X, source.m_Value.m_X, source.m_Value.m_X };
        return true;
    }
    return false;
}

SocketType OutputTypeOf(const Importer& importer, u32 descriptionNode, u32 output)
{
    const u32 kind = importer.m_Description.m_Nodes[descriptionNode].m_Type;
    return importer.m_Catalogue.m_Sockets.m_Type[importer.m_Catalogue.m_OutputBegin[kind] + output];
}

u32 AddDescriptionNode(Importer& importer, u32 kind, Vec2 position, bool hasPosition)
{
    importer.m_Description.m_Nodes.push_back({ kind, position });
    importer.m_HasPosition.push_back(hasPosition ? 1 : 0);
    return static_cast<u32>(importer.m_Description.m_Nodes.size() - 1);
}

void AddLinkDescription(Importer& importer, u32 fromNode, u32 fromOutput, u32 toNode, u32 toInput)
{
    importer.m_Description.m_Links.push_back({ fromNode, fromOutput, toNode, toInput });
}

// Connects or sets input `input` of description node `toNode` from `source`. `consumerLabel` names the place in messages.
void Apply(Importer& importer, u32 toNode, u32 input, const Source& source, const std::string& consumerLabel)
{
    const NodeCatalog& catalogue = importer.m_Catalogue;
    const u32 kind = importer.m_Description.m_Nodes[toNode].m_Type;
    const u32 socket = catalogue.m_InputBegin[kind] + input;
    const SocketType type = catalogue.m_Sockets.m_Type[socket];
    if (source.m_Type == Source::Kind::VALUE)
    {
        Vec4 value;
        if (!FitValue(source, type, value))
        {
            Warn
            (
                importer,
                consumerLabel + ": a value with " + std::to_string(source.m_Count) +
                    " components does not fit input '" + catalogue.m_Sockets.m_Name[socket] + "' (left at its default)"
            );
            return;
        }
        importer.m_Description.m_Values.push_back({ toNode, input, value });
        return;
    }
    if (source.m_Type != Source::Kind::LINK)
    {
        return;
    }
    const SocketType from = OutputTypeOf(importer, source.m_Node, source.m_Output);
    const bool isBroadcast = from == SocketType::FLOAT &&
                             (type == SocketType::VEC2 || type == SocketType::VEC3 || type == SocketType::COLOR);
    const bool isVectorColor = (from == SocketType::COLOR && type == SocketType::VEC3) ||
                               (from == SocketType::VEC3 && type == SocketType::COLOR);
    if (from == type || isBroadcast || isVectorColor)
    {
        AddLinkDescription(importer, source.m_Node, source.m_Output, toNode, input);
    }
    else if ((from == SocketType::COLOR || from == SocketType::VEC3) && type == SocketType::FLOAT &&
             importer.m_SeparateKind != INVALID_TYPE)
    {
        // PrismLab has no implicit colour -> float conversion: take the first channel through SeparateXyz.
        const u32 separate = AddDescriptionNode(importer, importer.m_SeparateKind, {}, false);
        AddLinkDescription(importer, source.m_Node, source.m_Output, separate, 0);
        AddLinkDescription(importer, separate, 0, toNode, input);
        Warn
        (
            importer,
            consumerLabel + ": input '" + catalogue.m_Sockets.m_Name[socket] +
                "' is a float but is fed by a colour or vector: its first channel is used"
        );
    }
    else
    {
        Warn
        (
            importer,
            consumerLabel + ": a " + TypeName(from) + " cannot feed input '" + catalogue.m_Sockets.m_Name[socket] +
                "' (" + TypeName(type) + "), left at its default"
        );
    }
}

// ---- per-form import ---------------------------------------------------------------------------------------------

void ImportDirect(Importer& importer, const Node& node)
{
    const KindMapping mapping = MappingOfNode(importer, node);
    const NodeCatalog& catalogue = importer.m_Catalogue;
    const u32 inputCount = catalogue.m_InputCount[node.m_Type];
    std::string missing;
    for (u32 input = 0; input < inputCount; ++input)
    {
        const std::string_view name = mapping.InputName(input);
        const u32 element = FindInputElement(importer, node.m_Element, name);
        if (element == NONE)
        {
            missing += (missing.empty() ? "" : ", ") + std::string(name);
            continue;
        }
        Apply
        (
            importer,
            node.m_Description,
            input,
            ReadInputFromElement(importer, node, element, name, 0),
            Label(importer, node)
        );
    }
    if (!missing.empty())
    {
        importer.m_Report.Add
        (
            Severity::INFO,
            Label(importer, node) + ": no value for " + missing + " in the file, PrismLab's default is used"
        );
    }
}

// True when `value` is the grey `grey` in all three components.
bool IsGrey(const Vec4& value, f32 grey)
{
    return std::fabs(value.m_X - grey) < VALUE_TOLERANCE && std::fabs(value.m_Y - grey) < VALUE_TOLERANCE &&
           std::fabs(value.m_Z - grey) < VALUE_TOLERANCE;
}

void ImportChecker(Importer& importer, const Node& node)
{
    const KindMapping mapping = MappingOfNode(importer, node);
    const std::string label = Label(importer, node);
    Apply(importer, node.m_Description, 0, ReadInput(importer, node, mapping.InputName(0)), label);
    const Source tiling = ReadInput(importer, node, mapping.InputName(1));
    if (tiling.m_Type == Source::Kind::VALUE && tiling.m_Count == 2)
    {
        if (std::fabs(tiling.m_Value.m_X - tiling.m_Value.m_Y) > VALUE_TOLERANCE)
        {
            Warn
            (
                importer,
                label + ": uvtiling has different u and v tiling, PrismLab's checker has one scale (u used)"
            );
        }
        Apply(importer, node.m_Description, 1, ValueSource(tiling.m_Value.m_X), label);
    }
    else
    {
        Apply(importer, node.m_Description, 1, tiling, label);
    }
    const Source first = ReadInput(importer, node, "color1");
    const Source second = ReadInput(importer, node, "color2");
    const bool isDefaultColors = first.m_Type == Source::Kind::VALUE && second.m_Type == Source::Kind::VALUE &&
                                 IsGrey(first.m_Value, CHECKER_DARK) && IsGrey(second.m_Value, CHECKER_LIGHT);
    if (!isDefaultColors && (first.m_Type != Source::Kind::NONE || second.m_Type != Source::Kind::NONE))
    {
        Warn
        (
            importer,
            label + ": color1 and color2 are not PrismLab's fixed 0.2 / 0.8 grey: the checker colours are ignored"
        );
    }
    const Source offset = ReadInput(importer, node, "uvoffset");
    if (offset.m_Type != Source::Kind::NONE &&
        !(offset.m_Type == Source::Kind::VALUE &&
          std::fabs(offset.m_Value.m_X) + std::fabs(offset.m_Value.m_Y) < VALUE_TOLERANCE))
    {
        Warn(importer, label + ": uvoffset is not supported and is ignored");
    }
}

u32 TextureSlotOf(Importer& importer, const Node& node, std::string_view file)
{
    const std::string_view prefix = TEXTURE_FILE_PREFIX;
    if (file.substr(0, prefix.size()) == prefix && file.size() > prefix.size() && file[prefix.size()] >= '0' &&
        file[prefix.size()] <= '9')
    {
        // "prismlab-slot-<n>.png": every digit of n counts, and a slot past the last one is said, not clamped quietly.
        u32 slot = 0;
        for (size_t at = prefix.size(); at < file.size() && file[at] >= '0' && file[at] <= '9' && slot < TEXTURE_SLOT_LIMIT; ++at)
        {
            slot = slot * 10 + static_cast<u32>(file[at] - '0');
        }
        if (slot >= TEXTURE_SLOT_LIMIT)
        {
            Warn
            (
                importer,
                Label(importer, node) + ": file '" + std::string(file) + "' names a texture slot past the last one (" +
                    std::to_string(TEXTURE_SLOT_LIMIT - 1) + "): slot " + std::to_string(TEXTURE_SLOT_LIMIT - 1) + " is used"
            );
        }
        return std::min(slot, TEXTURE_SLOT_LIMIT - 1);
    }
    const std::string key(file);
    const auto found = importer.m_TextureSlots.find(key);
    if (found != importer.m_TextureSlots.end())
    {
        return found->second;
    }
    const u32 next = static_cast<u32>(importer.m_TextureSlots.size());
    const u32 slot = std::min(next, TEXTURE_SLOT_LIMIT - 1);
    importer.m_TextureSlots[key] = slot;
    if (next >= TEXTURE_SLOT_LIMIT)
    {
        Warn
        (
            importer,
            Label(importer, node) + ": file '" + key + "' is the " + std::to_string(next + 1) +
                ". distinct image, PrismLab has " + std::to_string(TEXTURE_SLOT_LIMIT) +
                " texture slots: it shares slot " + std::to_string(slot)
        );
    }
    else
    {
        importer.m_Report.Add
        (
            Severity::INFO,
            Label(importer, node) + ": file '" + key + "' uses texture slot " + std::to_string(slot) +
                "; bind the image to that slot in the renderer"
        );
    }
    return slot;
}

void ImportImage(Importer& importer, const Node& node)
{
    const std::string label = Label(importer, node);
    const u32 fileElement = FindInputElement(importer, node.m_Element, "file");
    const std::string_view file =
        fileElement == NONE ? std::string_view() : AttributeOr(ElementOf(importer, fileElement), "value");
    Apply(importer, node.m_Description, 2, ValueSource(static_cast<f32>(TextureSlotOf(importer, node, file))), label);
    const u32 texcoord = FindInputElement(importer, node.m_Element, MappingOfNode(importer, node).InputName(0));
    if (texcoord != NONE)
    {
        std::string outputName;
        const u32 sourceIndex = ResolveConnection(importer, node, texcoord, outputName);
        if (sourceIndex != NONE && importer.m_Nodes[sourceIndex].m_Role == Role::UV_SCALE)
        {
            const Node& scale = importer.m_Nodes[sourceIndex];
            Apply(importer, node.m_Description, 0, ReadInput(importer, scale, "in1"), label);
            Apply(importer, node.m_Description, 1, ReadInput(importer, scale, "in2"), label);
        }
        else
        {
            Apply
            (
                importer,
                node.m_Description,
                0,
                ReadInputFromElement(importer, node, texcoord, MappingOfNode(importer, node).InputName(0), 0),
                label
            );
        }
    }
    for (const char* mode : { "uaddressmode", "vaddressmode" })
    {
        const u32 element = FindInputElement(importer, node.m_Element, mode);
        const std::string_view value =
            element == NONE ? std::string_view() : AttributeOr(ElementOf(importer, element), "value");
        if (!value.empty() && value != "periodic")
        {
            Warn
            (
                importer,
                label + ": " + mode + " '" + std::string(value) + "' is not supported, PrismLab's textures repeat"
            );
        }
    }
    const u32 filter = FindInputElement(importer, node.m_Element, "filtertype");
    const std::string_view filterValue =
        filter == NONE ? std::string_view() : AttributeOr(ElementOf(importer, filter), "value");
    if (!filterValue.empty() && filterValue != "linear")
    {
        Warn
        (
            importer,
            label + ": filtertype '" + std::string(filterValue) + "' is not supported, PrismLab's textures are bilinear"
        );
    }
}

// color * weight as a Source: folded when both are values or the weight is 0 or 1, else a MultiplyColor node.
Source Weighted(Importer& importer, const Source& color, const Source& weight, const std::string& label)
{
    if (weight.m_Type == Source::Kind::VALUE && std::fabs(weight.m_Value.m_X - 1.0f) < VALUE_TOLERANCE)
    {
        return color;
    }
    if (weight.m_Type == Source::Kind::VALUE && std::fabs(weight.m_Value.m_X) < VALUE_TOLERANCE)
    {
        return ValueSource(0.0f, 0.0f, 0.0f, 3);
    }
    if (color.m_Type == Source::Kind::VALUE && weight.m_Type == Source::Kind::VALUE)
    {
        Vec4 base;
        FitValue(color, SocketType::COLOR, base);
        const f32 factor = weight.m_Value.m_X;
        return ValueSource(base.m_X * factor, base.m_Y * factor, base.m_Z * factor, 3);
    }
    if (importer.m_MultiplyColorKind == INVALID_TYPE)
    {
        Warn(importer, label + ": weight input ignored (the catalogue has no MultiplyColor node)");
        return color;
    }
    const u32 multiply = AddDescriptionNode(importer, importer.m_MultiplyColorKind, {}, false);
    Apply(importer, multiply, 0, color, label);
    Apply(importer, multiply, 1, weight, label);
    Source result;
    result.m_Type = Source::Kind::LINK;
    result.m_Node = multiply;
    return result;
}

// An opacity read as a colour (standard_surface): equal channels become the float, unequal ones their mean with a warning.
Source OpacityFromColor(Importer& importer, const Source& colorSource, const std::string& label)
{
    if (colorSource.m_Type != Source::Kind::VALUE || colorSource.m_Count != 3)
    {
        return colorSource;
    }
    const Vec4& v = colorSource.m_Value;
    if (std::fabs(v.m_X - v.m_Y) > VALUE_TOLERANCE || std::fabs(v.m_X - v.m_Z) > VALUE_TOLERANCE)
    {
        Warn(importer, label + ": coloured opacity has different channels, their mean is used");
    }
    return ValueSource((v.m_X + v.m_Y + v.m_Z) / 3.0f);
}

Source OrDefault(const Source& source, const Source& fallback)
{
    return source.m_Type == Source::Kind::NONE ? fallback : source;
}

void ImportSurface(Importer& importer, const Node& node)
{
    const std::string label = Label(importer, node);
    const u32 target = node.m_Description;
    // Our inputs: base_color, base_metalness, specular_roughness, specular_ior, emission_color, geometry_normal, geometry_opacity.
    struct Plan
    {
        const char* m_Color;
        Vec4 m_ColorDefault;
        const char* m_ColorWeight;  // multiplies the colour (nullptr = none)
        f32 m_ColorWeightDefault;
        const char* m_Metalness;
        f32 m_MetalnessDefault;
        const char* m_Roughness;
        f32 m_RoughnessDefault;
        const char* m_Ior;
        f32 m_IorDefault;
        const char* m_Emission;
        Vec4 m_EmissionDefault;
        const char* m_EmissionWeight;
        f32 m_EmissionWeightDefault;
        const char* m_Normal;
        const char* m_Opacity;
        bool m_IsOpacityColor;
    };
    static const Plan PLANS[] = {
        { "base_color",
          { 0.8f, 0.8f, 0.8f, 0 },
          "base_weight",
          1.0f,
          "base_metalness",
          0.0f,
          "specular_roughness",
          0.3f,
          "specular_ior",
          1.5f,
          "emission_color",
          { 1, 1, 1, 0 },
          "emission_luminance",
          0.0f,
          "geometry_normal",
          "geometry_opacity",
          false },
        { "base_color",
          { 0.8f, 0.8f, 0.8f, 0 },
          "base",
          1.0f,
          "metalness",
          0.0f,
          "specular_roughness",
          0.2f,
          "specular_IOR",
          1.5f,
          "emission_color",
          { 1, 1, 1, 0 },
          "emission",
          0.0f,
          "normal",
          "opacity",
          true },
        { "base_color",
          { 1, 1, 1, 0 },
          nullptr,
          1.0f,
          "metallic",
          1.0f,
          "roughness",
          1.0f,
          "ior",
          1.5f,
          "emissive",
          { 0, 0, 0, 0 },
          "emissive_strength",
          1.0f,
          "normal",
          "alpha",
          false },
    };
    Plan plan = PLANS[static_cast<u32>(node.m_Variant)];
    if (node.m_Variant == SurfaceVariant::OPEN_PBR)
    {
        // The surface kind's own input names come from the catalogue (`mtlx_inputs`), not from this table.
        const KindMapping mapping = MappingOfNode(importer, node);
        plan.m_Color = mapping.InputName(0);
        plan.m_Metalness = mapping.InputName(1);
        plan.m_Roughness = mapping.InputName(2);
        plan.m_Ior = mapping.InputName(3);
        plan.m_Emission = mapping.InputName(4);
        plan.m_Normal = mapping.InputName(5);
        plan.m_Opacity = mapping.InputName(6);
    }
    std::vector<std::string> used;
    auto read = [&](const char* name, const Source& fallback)
    {
        used.push_back(name);
        return OrDefault(ReadInput(importer, node, name), fallback);
    };
    auto colorDefault = [](const Vec4& value)
    {
        return ValueSource(value.m_X, value.m_Y, value.m_Z, 3);
    };

    Source baseColor = read(plan.m_Color, colorDefault(plan.m_ColorDefault));
    if (plan.m_ColorWeight)
    {
        baseColor =
            Weighted(importer, baseColor, read(plan.m_ColorWeight, ValueSource(plan.m_ColorWeightDefault)), label);
    }
    Apply(importer, target, 0, baseColor, label);
    Apply(importer, target, 1, read(plan.m_Metalness, ValueSource(plan.m_MetalnessDefault)), label);
    Apply(importer, target, 2, read(plan.m_Roughness, ValueSource(plan.m_RoughnessDefault)), label);
    Apply(importer, target, 3, read(plan.m_Ior, ValueSource(plan.m_IorDefault)), label);
    const Source emission = read(plan.m_Emission, colorDefault(plan.m_EmissionDefault));
    Apply
    (
        importer,
        target,
        4,
        Weighted(importer, emission, read(plan.m_EmissionWeight, ValueSource(plan.m_EmissionWeightDefault)), label),
        label
    );
    Apply(importer, target, 5, read(plan.m_Normal, Source{}), label);
    Source opacity = read(plan.m_Opacity, plan.m_IsOpacityColor ? colorDefault({ 1, 1, 1, 0 }) : ValueSource(1.0f));
    Apply(importer, target, 6, plan.m_IsOpacityColor ? OpacityFromColor(importer, opacity, label) : opacity, label);

    // Inputs of the shader that PrismLab's subset does not have: reported unless they are switched off.
    for (const u32 child : ElementOf(importer, node.m_Element).m_Children)
    {
        const Element& input = ElementOf(importer, child);
        const std::string& name = input.m_Name;
        if (input.m_Category != "input" || std::find(used.begin(), used.end(), name) != used.end())
        {
            continue;
        }
        const std::string_view value = AttributeOr(input, "value");
        const bool isConnected = FindAttribute(input, "nodename") || FindAttribute(input, "nodegraph");
        const bool isOff = !isConnected && name.size() > 7 && name.compare(name.size() - 7, 7, "_weight") == 0 &&
                           (value == "0" || value == "0.0");
        if (!isOff && (isConnected || !value.empty()))
        {
            Warn(importer, label + ": input '" + name + "' is not part of PrismLab's OpenPBR subset and is ignored");
        }
    }
}

void ImportNodeLinks(Importer& importer, const Node& node)
{
    const KindMapping mapping = MappingOfNode(importer, node);
    const std::string label = Label(importer, node);
    if (node.m_Role == Role::SURFACE)
    {
        ImportSurface(importer, node);
        return;
    }
    if (node.m_Role == Role::MATERIAL)
    {
        Apply(importer, node.m_Description, 0, ReadInput(importer, node, mapping.InputName(0)), label);
        return;
    }
    const Form form = mapping.m_Form;
    switch (form)
    {
        case Form::CONSTANT:
            Apply(importer, node.m_Description, 0, ReadInput(importer, node, mapping.InputName(0)), label);
            break;
        case Form::TEXCOORD:
        {
            const u32 index = FindInputElement(importer, node.m_Element, "index");
            if (index != NONE && AttributeOr(ElementOf(importer, index), "value") != "0")
            {
                Warn
                (
                    importer,
                    label + ": only UV set 0 is available, index " +
                        std::string(AttributeOr(ElementOf(importer, index), "value")) + " reads set 0"
                );
            }
            break;
        }
        case Form::GEOMETRY:
        {
            const u32 space = FindInputElement(importer, node.m_Element, "space");
            const std::string_view value =
                space == NONE ? std::string_view() : AttributeOr(ElementOf(importer, space), "value");
            if (!value.empty() && value != "world")
            {
                Warn
                (
                    importer,
                    label + ": space '" + std::string(value) + "' is not supported, the world space vector is used"
                );
            }
            break;
        }
        case Form::DIRECT:
        case Form::SEPARATE:
            ImportDirect(importer, node);
            break;
        case Form::CLAMP:
        {
            Apply(importer, node.m_Description, 0, ReadInput(importer, node, mapping.InputName(0)), label);
            const Source low = ReadInput(importer, node, "low");
            const Source high = ReadInput(importer, node, "high");
            const bool isUnit = low.m_Type == Source::Kind::VALUE && high.m_Type == Source::Kind::VALUE &&
                                std::fabs(low.m_Value.m_X) < VALUE_TOLERANCE &&
                                std::fabs(high.m_Value.m_X - 1.0f) < VALUE_TOLERANCE;
            if (!isUnit && (low.m_Type != Source::Kind::NONE || high.m_Type != Source::Kind::NONE))
            {
                Warn(importer, label + ": PrismLab's Clamp only clamps to [0, 1], the low and high inputs are ignored");
            }
            break;
        }
        case Form::IMAGE:
            ImportImage(importer, node);
            break;
        case Form::CHECKER:
            ImportChecker(importer, node);
            break;
        case Form::FRESNEL:
            Apply(importer, node.m_Description, 0, ReadInput(importer, node, mapping.InputName(0)), label);
            Apply(importer, node.m_Description, 1, ReadInput(importer, node, mapping.InputName(1)), label);
            Apply(importer, node.m_Description, 2, ReadInput(importer, node, mapping.InputName(2)), label);
            break;
        case Form::SURFACE:
        case Form::OUTPUT:
        case Form::NONE:
        default:
            break;
    }
}

// ---- selection and layout ----------------------------------------------------------------------------------------

// Marks the nodes reachable from `start` (through any connection) as included.
void IncludeReachable(Importer& importer, u32 start)
{
    std::vector<u32> stack{ start };
    while (!stack.empty())
    {
        const u32 index = stack.back();
        stack.pop_back();
        if (importer.m_Nodes[index].m_IsIncluded)
        {
            continue;
        }
        importer.m_Nodes[index].m_IsIncluded = true;
        const Node& node = importer.m_Nodes[index];
        for (const u32 child : ElementOf(importer, node.m_Element).m_Children)
        {
            if (ElementOf(importer, child).m_Category != "input")
            {
                continue;
            }
            std::string outputName;
            const u32 source = ResolveConnection(importer, node, child, outputName);
            if (source != NONE)
            {
                stack.push_back(source);
            }
        }
    }
}

// Positions for nodes the file gave none: columns by depth (longest path from a source), rows in order.
void LayoutUnpositioned(Importer& importer)
{
    MaterialDescription& description = importer.m_Description;
    const u32 count = static_cast<u32>(description.m_Nodes.size());
    std::vector<u32> depth(count, 0);
    for (u32 pass = 0; pass < count; ++pass)
    {
        bool isChanged = false;
        for (const DescriptionLink& link : description.m_Links)
        {
            if (depth[link.m_ToNode] < depth[link.m_FromNode] + 1 && depth[link.m_FromNode] + 1 <= count)
            {
                depth[link.m_ToNode] = depth[link.m_FromNode] + 1;
                isChanged = true;
            }
        }
        if (!isChanged)
        {
            break;
        }
    }
    std::vector<u32> rowOfColumn(count + 1, 0);
    for (u32 node = 0; node < count; ++node)
    {
        if (!importer.m_HasPosition[node])
        {
            description.m_Nodes[node].m_Position = { static_cast<f32>(depth[node]) * LAYOUT_COLUMN_WIDTH,
                                                     static_cast<f32>(rowOfColumn[depth[node]]++) * LAYOUT_ROW_HEIGHT };
        }
    }
}

// Every <input> of an imported node that no import step asked for: an input PrismLab has no equivalent for (an image's
// `default` or `layer`, an extra input on a math node, a surfacematerial's `displacementshader`). Surface shaders report
// their own leftovers (ImportSurface), so they are skipped here. An input with neither a value nor a connection says
// nothing and is not reported.
void ReportUnreadInputs(Importer& importer)
{
    for (const Node& node : importer.m_Nodes)
    {
        if (node.m_Description == NONE || node.m_Role == Role::SURFACE)
        {
            continue;
        }
        for (const u32 child : ElementOf(importer, node.m_Element).m_Children)
        {
            const Element& input = ElementOf(importer, child);
            const bool isSet = FindAttribute(input, "value") || FindAttribute(input, "nodename") ||
                               FindAttribute(input, "nodegraph") || FindAttribute(input, "interfacename");
            if (input.m_Category != "input" || importer.m_IsInputRead[child] || !isSet)
            {
                continue;
            }
            Warn
            (
                importer,
                Label(importer, node) + ": input '" + input.m_Name + "' has no equivalent in PrismLab and is ignored"
            );
        }
    }
}

bool ParseFloat(std::string_view text, f32& out)
{
    Vec4 value;
    if (!ParseValue(text, 1, value))
    {
        return false;
    }
    out = value.m_X;
    return true;
}
}  // namespace

bool ImportMaterialX(
    std::string_view text,
    const NodeCatalog& catalogue,
    const ImportOptions& options,
    MaterialDescription& description,
    Report& report
)
{
    description = MaterialDescription{};
    Importer importer{ catalogue, description, report, {}, {}, {}, {}, {}, {}, INVALID_TYPE, INVALID_TYPE };
    // The MaterialX library parses, upgrades older versions to 1.39 and validates; it reports a non-XML file, a root
    // other than <materialx> and what it skips (MaterialXDocument.h).
    if (!ReadDocument(text, importer.m_File, report))
    {
        return false;
    }
    importer.m_IsInputRead.assign(importer.m_File.m_Elements.size(), 0);
    const Element& root = ElementOf(importer, importer.m_File.m_Root);
    const std::string_view version = AttributeOr(root, "version");
    if (version.empty())
    {
        Warn(importer, "the <materialx> element has no version attribute");
    }
    else if (version.substr(0, 2) != "1.")
    {
        Warn(importer, "MaterialX version " + std::string(version) + " is not 1.x: the file may not read correctly");
    }
    importer.m_MultiplyColorKind =
        FindNodeType(catalogue, "MultiplyColor");  // the one kind the weights and conversions insert
    importer.m_SeparateKind = FindKindByForm(catalogue, Form::SEPARATE);
    IndexNodes(importer);

    // Which nodes to import: everything, or what the chosen material uses when the file has several.
    std::vector<u32> materials;
    std::vector<u32> shaders;
    for (u32 i = 0; i < importer.m_Nodes.size(); ++i)
    {
        if (importer.m_Nodes[i].m_Role == Role::MATERIAL)
        {
            materials.push_back(i);
        }
        else if (importer.m_Nodes[i].m_Role == Role::SURFACE)
        {
            shaders.push_back(i);
        }
    }
    if (materials.empty() && shaders.empty())
    {
        report.Add
        (
            Severity::ERROR,
            "MaterialX import: the file has no surface shader (open_pbr_surface, standard_surface or gltf_pbr) and no "
            "surfacematerial"
        );
        return false;
    }
    if (materials.size() > 1 || (materials.empty() && shaders.size() > 1))
    {
        u32 chosen = NONE;
        const std::vector<u32>& candidates = materials.empty() ? shaders : materials;
        for (const u32 candidate : candidates)
        {
            if (!options.m_MaterialName.empty() && importer.m_Nodes[candidate].m_Name == options.m_MaterialName)
            {
                chosen = candidate;
            }
        }
        if (chosen == NONE && !options.m_MaterialName.empty())
        {
            report.Add(Severity::ERROR, "MaterialX import: no material named '" + options.m_MaterialName + "'");
            return false;
        }
        chosen = chosen == NONE ? candidates[0] : chosen;
        IncludeReachable(importer, chosen);
        std::string others;
        for (const u32 candidate : candidates)
        {
            others += candidate == chosen ? "" : (others.empty() ? "" : ", ") + importer.m_Nodes[candidate].m_Name;
        }
        importer.m_Report.Add
        (
            Severity::INFO,
            "the file has " + std::to_string(candidates.size()) + " materials: '" + importer.m_Nodes[chosen].m_Name +
                "' imported, not imported: " + others
        );
    }
    else
    {
        for (u32 i = 0; i < importer.m_Nodes.size(); ++i)
        {
            importer.m_Nodes[i].m_IsIncluded = true;
        }
    }

    // One description node per mapped, shader and material node, in document order.
    for (Node& node : importer.m_Nodes)
    {
        const bool isImported =
            node.m_Role == Role::MAPPED || node.m_Role == Role::SURFACE || node.m_Role == Role::MATERIAL;
        if (!node.m_IsIncluded || !isImported)
        {
            continue;
        }
        const Element& element = ElementOf(importer, node.m_Element);
        f32 x = 0.0f;
        f32 y = 0.0f;
        const bool hasPosition =
            ParseFloat(AttributeOr(element, "xpos"), x) && ParseFloat(AttributeOr(element, "ypos"), y);
        node.m_Description =
            AddDescriptionNode(importer, node.m_Type, { x * POSITION_UNIT, y * POSITION_UNIT }, hasPosition);
    }
    for (const Node& node : importer.m_Nodes)
    {
        if (node.m_Description != NONE)
        {
            ImportNodeLinks(importer, node);
        }
    }
    // A shader without a material gets an output node.
    if (materials.empty())
    {
        const u32 outputKind = FindKindByForm(catalogue, Form::OUTPUT);
        const Node& shader = importer.m_Nodes[shaders[0]];
        if (outputKind != INVALID_TYPE && shader.m_Description != NONE)
        {
            const u32 output = AddDescriptionNode(importer, outputKind, {}, false);
            AddLinkDescription(importer, shader.m_Description, 0, output, 0);
            importer.m_Report.Add
            (
                Severity::INFO,
                "the file has no surfacematerial: a MaterialOutput was added for " + Label(importer, shader)
            );
        }
    }
    // Unsupported nodes that nothing reached are still listed, so the report covers the whole file.
    for (Node& node : importer.m_Nodes)
    {
        if (node.m_IsIncluded && node.m_Role == Role::UNSUPPORTED && !node.m_IsReported)
        {
            Warn
            (
                importer,
                "unsupported node " + Label(importer, node) + " (type " +
                    std::string(AttributeOr(ElementOf(importer, node.m_Element), "type")) + ") is not imported"
            );
            node.m_IsReported = true;
        }
    }
    ReportUnreadInputs(importer);
    LayoutUnpositioned(importer);
    return true;
}
}  // namespace material
