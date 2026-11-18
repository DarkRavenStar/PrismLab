// source/material/MaterialXExport.cpp
// MaterialX writer: MaterialDescription -> .mtlx text (see MaterialX.h and the README for the node mapping).
#include <algorithm>
#include <cmath>

#include <material/MaterialXMapping.h>
#include <material/Xml.h>

namespace material
{
namespace
{
using namespace mtlx;

constexpr u32 NO_LINK = 0xffffffffu;
constexpr u32 IMAGE_UV_INPUT = 0;
constexpr u32 IMAGE_SCALE_INPUT = 1;
constexpr u32 IMAGE_SLOT_INPUT = 2;
constexpr u32 CHECKER_UV_INPUT = 0;
constexpr u32 CHECKER_SCALE_INPUT = 1;
constexpr u32 TEXTURE_SLOT_COUNT_LIMIT = 4;  // texture slots 0..3 (source/render/MaterialProgram.h)
constexpr const char* INDENT = "  ";

struct Writer
{
    const MaterialDescription& m_Description;
    const NodeCatalog& m_Catalogue;
    Report& m_Report;
    std::string m_Out;
    std::vector<std::string> m_Names;  // by node
    std::vector<KindMapping> m_Mapping;  // by node, form NONE = not written
    std::vector<u32> m_InputBase;  // by node: first entry in m_IncomingLink
    std::vector<u32> m_IncomingLink;  // by input base + position: link index or NO_LINK
};

const KindMapping& MappingOf(const Writer& writer, u32 node)
{
    return writer.m_Mapping[node];
}

u32 KindOf(const Writer& writer, u32 node)
{
    return writer.m_Description.m_Nodes[node].m_Type;
}

SocketType InputType(const Writer& writer, u32 node, u32 input)
{
    return writer.m_Catalogue.m_Sockets.m_Type[writer.m_Catalogue.m_InputBegin[KindOf(writer, node)] + input];
}

SocketType OutputType(const Writer& writer, u32 node, u32 output)
{
    return writer.m_Catalogue.m_Sockets.m_Type[writer.m_Catalogue.m_OutputBegin[KindOf(writer, node)] + output];
}

DefaultType InputDefaultKind(const Writer& writer, u32 node, u32 input)
{
    return writer.m_Catalogue.m_Sockets.m_DefaultType[writer.m_Catalogue.m_InputBegin[KindOf(writer, node)] + input];
}

u32 IncomingLink(const Writer& writer, u32 node, u32 input)
{
    return writer.m_IncomingLink[writer.m_InputBase[node] + input];
}

// The type the MaterialX node declares for this input (the socket type, except the checkerboard's vector2 tiling).
SocketType DeclaredType(const Writer& writer, u32 node, u32 input)
{
    if (MappingOf(writer, node).m_Form == Form::CHECKER && input == CHECKER_SCALE_INPUT)
    {
        return SocketType::VEC2;
    }
    return InputType(writer, node, input);
}

void Line(Writer& writer, u32 depth, const std::string& text)
{
    for (u32 i = 0; i < depth; ++i)
    {
        writer.m_Out += INDENT;
    }
    writer.m_Out += text;
    writer.m_Out += '\n';
}

std::string Quoted(std::string_view text)
{
    return "\"" + xml::EscapeAttribute(text) + "\"";
}

std::string PositionAttributes(const Writer& writer, u32 node)
{
    const Vec2 position = writer.m_Description.m_Nodes[node].m_Position;
    return " xpos=" + Quoted(FormatFloat(position.x / POSITION_UNIT)) +
           " ypos=" + Quoted(FormatFloat(position.y / POSITION_UNIT));
}

// <input name type value/> for a typed constant.
std::string ValueInput(std::string_view name, SocketType type, const Vec4& value)
{
    return "<input name=" + Quoted(name) + " type=" + Quoted(TypeName(type)) +
           " value=" + Quoted(FormatValue(value, ComponentCount(type))) + " />";
}

std::string FloatInput(std::string_view name, f32 value)
{
    return ValueInput(name, SocketType::FLOAT, { value, 0.0f, 0.0f, 0.0f });
}

// The element name of a link's source and the output attribute it needs ("" for single-output nodes).
std::string SourceAttributes(const Writer& writer, const DescriptionLink& link, std::string_view nodeName)
{
    std::string text = " nodename=" + Quoted(nodeName);
    if (MappingOf(writer, link.m_FromNode).m_Form == Form::SEPARATE)
    {
        text += " output=" + Quoted(MappingOf(writer, link.m_FromNode).OutputName(link.m_FromOutput));
    }
    return text;
}

std::string ConvertName(const Writer& writer, u32 node, u32 input)
{
    return writer.m_Names[node] + HELPER_MARK + "convert_" + std::to_string(input);
}

// Writes `<convert>` helper nodes for every link whose source type differs from the declared input type: MaterialX
// connections need identical types where PrismLab's graph broadcasts floats and treats colour and vec3 alike.
void EmitConversions(Writer& writer, u32 node)
{
    const u32 kind = KindOf(writer, node);
    for (u32 input = 0; input < writer.m_Catalogue.m_InputCount[kind]; ++input)
    {
        const u32 linkIndex = IncomingLink(writer, node, input);
        if (linkIndex == NO_LINK)
        {
            continue;
        }
        const DescriptionLink& link = writer.m_Description.m_Links[linkIndex];
        const SocketType from = OutputType(writer, link.m_FromNode, link.m_FromOutput);
        const SocketType to = DeclaredType(writer, node, input);
        if (IsSameType(from, to) || to == SocketType::SURFACE)
        {
            continue;
        }
        Line
        (
            writer,
            1,
            "<convert name=" + Quoted(ConvertName(writer, node, input)) + " type=" + Quoted(TypeName(to)) + ">"
        );
        Line
        (
            writer,
            2,
            "<input name=\"in\" type=" + Quoted(TypeName(from)) +
                SourceAttributes(writer, link, writer.m_Names[link.m_FromNode]) + " />"
        );
        Line(writer, 1, "</convert>");
    }
}

void EmitAttributeHelper(Writer& writer, std::string_view name, Attribute attribute)
{
    switch (attribute)
    {
        case Attribute::UV:
            Line(writer, 1, "<texcoord name=" + Quoted(name) + " type=\"vector2\" />");
            break;
        case Attribute::NORMAL:
        case Attribute::POSITION:
        case Attribute::VIEW_DIRECTION:
        case Attribute::STRING_COUNT:
        default:
        {
            const char* category = attribute == Attribute::NORMAL     ? "normal"
                                   : attribute == Attribute::POSITION ? "position"
                                                                      : "viewdirection";
            Line(writer, 1, std::string("<") + category + " name=" + Quoted(name) + " type=\"vector3\">");
            Line(writer, 2, "<input name=\"space\" type=\"string\" value=\"world\" />");
            Line(writer, 1, std::string("</") + category + ">");
            break;
        }
    }
}

// The <input> element for input `input` of `node`, written as MaterialX input `name`:
// a link (through the convert helper when the types differ), else the stored or default value.
// Unlinked inputs whose default is a shader attribute write `attributeNode` when given, else nothing.
void WriteInput(Writer& writer, u32 node, u32 input, std::string_view name, std::string_view attributeNode = {})
{
    const SocketType declared = DeclaredType(writer, node, input);
    const u32 linkIndex = IncomingLink(writer, node, input);
    if (linkIndex != NO_LINK)
    {
        const DescriptionLink& link = writer.m_Description.m_Links[linkIndex];
        const SocketType from = OutputType(writer, link.m_FromNode, link.m_FromOutput);
        const bool isConverted = !IsSameType(from, declared) && declared != SocketType::SURFACE;
        const std::string source = isConverted ? ConvertName(writer, node, input) : writer.m_Names[link.m_FromNode];
        const std::string outputAttribute = isConverted ? std::string() : SourceAttributes(writer, link, source);
        Line
        (
            writer,
            2,
            "<input name=" + Quoted(name) + " type=" + Quoted(TypeName(declared)) +
                (isConverted ? " nodename=" + Quoted(source) : outputAttribute) + " />"
        );
        return;
    }
    if (InputDefaultKind(writer, node, input) == DefaultType::ATTRIBUTE)
    {
        if (!attributeNode.empty())
        {
            Line
            (
                writer,
                2,
                "<input name=" + Quoted(name) + " type=" + Quoted(TypeName(declared)) +
                    " nodename=" + Quoted(attributeNode) + " />"
            );
        }
        return;
    }
    if (declared == SocketType::SURFACE)
    {
        return;
    }
    Vec4 value = EffectiveValue(writer.m_Description, writer.m_Catalogue, node, input);
    if (InputType(writer, node, input) == SocketType::FLOAT && declared != SocketType::FLOAT)
    {
        value = { value.m_X, value.m_X, value.m_X, value.m_X };  // PrismLab broadcasts a float into vectors and colours
    }
    Line(writer, 2, ValueInput(name, declared, value));
}

void OpenNode(Writer& writer, u32 node, const char* category, const char* type)
{
    Line
    (
        writer,
        1,
        std::string("<") + category + " name=" + Quoted(writer.m_Names[node]) + " type=" + Quoted(type) +
            PositionAttributes(writer, node) + ">"
    );
}

void CloseNode(Writer& writer, const char* category)
{
    Line(writer, 1, std::string("</") + category + ">");
}

void WriteImage(Writer& writer, u32 node)
{
    const f32 slotValue = EffectiveValue(writer.m_Description, writer.m_Catalogue, node, IMAGE_SLOT_INPUT).m_X;
    if (IncomingLink(writer, node, IMAGE_SLOT_INPUT) != NO_LINK)
    {
        writer.m_Report.Add
        (
            Severity::WARNING,
            writer.m_Names[node] + ": the texture slot is read at compile time, a link into it is not exported (slot " +
                FormatFloat(slotValue) + " written)"
        );
    }
    const u32 slot =
        static_cast<u32>(std::clamp(std::lround(slotValue), 0l, static_cast<long>(TEXTURE_SLOT_COUNT_LIMIT - 1)));
    const bool isScaleLinked = IncomingLink(writer, node, IMAGE_SCALE_INPUT) != NO_LINK;
    const f32 scale = EffectiveValue(writer.m_Description, writer.m_Catalogue, node, IMAGE_SCALE_INPUT).m_X;
    const bool isScaled = isScaleLinked || scale != 1.0f;
    const bool isUvLinked = IncomingLink(writer, node, IMAGE_UV_INPUT) != NO_LINK;
    const std::string scaleName = writer.m_Names[node] + HELPER_MARK + "uvscale";
    const std::string uvName = writer.m_Names[node] + HELPER_MARK + "attr_uv";
    EmitConversions(writer, node);
    if (isScaled)
    {
        if (!isUvLinked)
        {
            EmitAttributeHelper(writer, uvName, Attribute::UV);
        }
        Line(writer, 1, "<multiply name=" + Quoted(scaleName) + " type=\"vector2\">");
        WriteInput(writer, node, IMAGE_UV_INPUT, "in1", uvName);
        WriteInput(writer, node, IMAGE_SCALE_INPUT, "in2");
        Line(writer, 1, "</multiply>");
    }
    OpenNode(writer, node, MappingOf(writer, node).m_Category, MappingOf(writer, node).m_Type);
    Line
    (
        writer,
        2,
        "<input name=\"file\" type=\"filename\" value=" +
            Quoted(TEXTURE_FILE_PREFIX + std::to_string(slot) + TEXTURE_FILE_SUFFIX) + " />"
    );
    if (isScaled)
    {
        Line(writer, 2, "<input name=\"texcoord\" type=\"vector2\" nodename=" + Quoted(scaleName) + " />");
    }
    else if (isUvLinked)
    {
        WriteInput(writer, node, IMAGE_UV_INPUT, MappingOf(writer, node).InputName(IMAGE_UV_INPUT));
    }
    Line(writer, 2, "<input name=\"uaddressmode\" type=\"string\" value=\"periodic\" />");
    Line(writer, 2, "<input name=\"vaddressmode\" type=\"string\" value=\"periodic\" />");
    Line(writer, 2, "<input name=\"filtertype\" type=\"string\" value=\"linear\" />");
    CloseNode(writer, MappingOf(writer, node).m_Category);
}

void WriteNode(Writer& writer, u32 node)
{
    const KindMapping& mapping = MappingOf(writer, node);
    const u32 kind = KindOf(writer, node);
    switch (mapping.m_Form)
    {
        case Form::CONSTANT:
            EmitConversions(writer, node);
            OpenNode(writer, node, mapping.m_Category, mapping.m_Type);
            WriteInput(writer, node, 0, mapping.InputName(0));
            CloseNode(writer, mapping.m_Category);
            break;
        case Form::TEXCOORD:
            OpenNode(writer, node, mapping.m_Category, mapping.m_Type);
            Line(writer, 2, "<input name=\"index\" type=\"integer\" value=\"0\" />");
            CloseNode(writer, mapping.m_Category);
            break;
        case Form::GEOMETRY:
            OpenNode(writer, node, mapping.m_Category, mapping.m_Type);
            Line(writer, 2, "<input name=\"space\" type=\"string\" value=\"world\" />");
            CloseNode(writer, mapping.m_Category);
            break;
        case Form::DIRECT:
        case Form::SEPARATE:
            EmitConversions(writer, node);
            OpenNode(writer, node, mapping.m_Category, mapping.m_Type);
            for (u32 input = 0; input < writer.m_Catalogue.m_InputCount[kind]; ++input)
            {
                WriteInput(writer, node, input, mapping.InputName(input));
            }
            CloseNode(writer, mapping.m_Category);
            break;
        case Form::CLAMP:
            EmitConversions(writer, node);
            OpenNode(writer, node, mapping.m_Category, mapping.m_Type);
            WriteInput(writer, node, 0, mapping.InputName(0));
            Line(writer, 2, FloatInput("low", 0.0f));
            Line(writer, 2, FloatInput("high", 1.0f));
            CloseNode(writer, mapping.m_Category);
            break;
        case Form::IMAGE:
            WriteImage(writer, node);
            break;
        case Form::CHECKER:
            // color1 is the tile at the origin (even floor(u) + floor(v)): the dark one, as in Compiler.cpp.
            EmitConversions(writer, node);
            OpenNode(writer, node, mapping.m_Category, mapping.m_Type);
            Line
            (
                writer,
                2,
                ValueInput("color1", SocketType::COLOR, { CHECKER_DARK, CHECKER_DARK, CHECKER_DARK, 0.0f })
            );
            Line
            (
                writer,
                2,
                ValueInput("color2", SocketType::COLOR, { CHECKER_LIGHT, CHECKER_LIGHT, CHECKER_LIGHT, 0.0f })
            );
            WriteInput(writer, node, CHECKER_UV_INPUT, mapping.InputName(CHECKER_UV_INPUT));
            WriteInput(writer, node, CHECKER_SCALE_INPUT, mapping.InputName(CHECKER_SCALE_INPUT));
            Line(writer, 2, ValueInput("uvoffset", SocketType::VEC2, {}));
            CloseNode(writer, mapping.m_Category);
            break;
        case Form::FRESNEL:
        {
            const u32 firstOutput = writer.m_Catalogue.m_InputBegin[kind];
            const std::string normalName = writer.m_Names[node] + HELPER_MARK + "attr_normal";
            const std::string viewName = writer.m_Names[node] + HELPER_MARK + "attr_view";
            EmitConversions(writer, node);
            if (IncomingLink(writer, node, 1) == NO_LINK)
            {
                EmitAttributeHelper(writer, normalName, writer.m_Catalogue.m_Sockets.m_Attribute[firstOutput + 1]);
            }
            if (IncomingLink(writer, node, 2) == NO_LINK)
            {
                EmitAttributeHelper(writer, viewName, writer.m_Catalogue.m_Sockets.m_Attribute[firstOutput + 2]);
            }
            OpenNode(writer, node, mapping.m_Category, mapping.m_Type);
            WriteInput(writer, node, 0, mapping.InputName(0));
            WriteInput(writer, node, 1, mapping.InputName(1), normalName);
            WriteInput(writer, node, 2, mapping.InputName(2), viewName);
            CloseNode(writer, mapping.m_Category);
            break;
        }
        case Form::SURFACE:
            // OpenPBR: emission = emission_luminance * emission_color, and the nodedef default for the luminance is 0,
            // so it is always written as 1 (PrismLab's emission_color is the radiance itself).
            EmitConversions(writer, node);
            OpenNode(writer, node, mapping.m_Category, mapping.m_Type);
            WriteInput(writer, node, 0, mapping.InputName(0));
            WriteInput(writer, node, 1, mapping.InputName(1));
            WriteInput(writer, node, 2, mapping.InputName(2));
            WriteInput(writer, node, 3, mapping.InputName(3));
            Line(writer, 2, FloatInput("emission_luminance", 1.0f));
            WriteInput(writer, node, 4, mapping.InputName(4));
            WriteInput(writer, node, 6, mapping.InputName(6));
            WriteInput(writer, node, 5, mapping.InputName(5));
            CloseNode(writer, mapping.m_Category);
            break;
        case Form::OUTPUT:
            OpenNode(writer, node, mapping.m_Category, mapping.m_Type);
            WriteInput(writer, node, 0, mapping.InputName(0));
            CloseNode(writer, mapping.m_Category);
            break;
        case Form::NONE:
        default:
            break;
    }
}

// nodedef + nodegraph that implement prism_fresnel with standard nodes (the Schlick term of Compiler.cpp):
//   f0 = ((ior - 1) / (ior + 1))^2;  result = f0 + (1 - f0) * (1 - clamp(dot(normal, view), 0, 1))^5
void WriteFresnelDefinition(Writer& writer)
{
    auto L = [&](u32 depth, const std::string& text)
    {
        Line(writer, depth, text);
    };
    L(1,
      "<nodedef name=\"" + std::string(FRESNEL_NODEDEF) + "\" node=\"" +
          MappingFor(writer.m_Catalogue, FindKindByForm(writer.m_Catalogue, Form::FRESNEL)).m_Category + "\">");
    L(2, ValueInput("ior", SocketType::FLOAT, { 1.5f, 0, 0, 0 }));
    L(2, "<input name=\"normal\" type=\"vector3\" defaultgeomprop=\"Nworld\" />");
    L(2, "<input name=\"view\" type=\"vector3\" value=\"0, 0, 1\" />");
    L(2, "<output name=\"out\" type=\"float\" default=\"0\" />");
    L(1, "</nodedef>");
    L(1, "<nodegraph name=\"" + std::string(FRESNEL_NODEGRAPH) + "\" nodedef=\"" + FRESNEL_NODEDEF + "\">");
    auto binary = [&](const char* category, const char* name, const std::string& first, const std::string& second)
    {
        L(2, std::string("<") + category + " name=\"" + name + "\" type=\"float\">");
        L(3, first);
        L(3, second);
        L(2, std::string("</") + category + ">");
    };
    auto node = [](const char* name)
    {
        return std::string(" nodename=\"") + name + "\"";
    };
    auto linked = [&](const char* input, const char* from)
    {
        return std::string("<input name=\"") + input + "\" type=\"float\"" + node(from) + " />";
    };
    auto constant = [&](const char* input, f32 value)
    {
        return FloatInput(input, value);
    };
    binary
    (
        "subtract",
        "ior_minus_one",
        "<input name=\"in1\" type=\"float\" interfacename=\"ior\" />",
        constant("in2", 1.0f)
    );
    binary("add", "ior_plus_one", "<input name=\"in1\" type=\"float\" interfacename=\"ior\" />", constant("in2", 1.0f));
    binary("divide", "ratio", linked("in1", "ior_minus_one"), linked("in2", "ior_plus_one"));
    binary("multiply", "f0", linked("in1", "ratio"), linked("in2", "ratio"));
    binary
    (
        "dotproduct",
        "cosine_raw",
        "<input name=\"in1\" type=\"vector3\" interfacename=\"normal\" />",
        "<input name=\"in2\" type=\"vector3\" interfacename=\"view\" />"
    );
    L(2, "<clamp name=\"cosine\" type=\"float\">");
    L(3, linked("in", "cosine_raw"));
    L(3, constant("low", 0.0f));
    L(3, constant("high", 1.0f));
    L(2, "</clamp>");
    binary("subtract", "one_minus_cosine", constant("in1", 1.0f), linked("in2", "cosine"));
    binary("power", "fifth_power", linked("in1", "one_minus_cosine"), constant("in2", 5.0f));
    binary("subtract", "one_minus_f0", constant("in1", 1.0f), linked("in2", "f0"));
    binary("multiply", "scaled", linked("in1", "one_minus_f0"), linked("in2", "fifth_power"));
    binary("add", "result", linked("in1", "f0"), linked("in2", "scaled"));
    L(2, "<output name=\"out\" type=\"float\"" + node("result") + " />");
    L(1, "</nodegraph>");
}
}  // namespace

bool ExportMaterialX(
    const MaterialDescription& description,
    const NodeCatalog& catalogue,
    std::string& text,
    Report& report
)
{
    text.clear();
    if (catalogue.Count() == 0)
    {
        report.Add(Severity::ERROR, "MaterialX export: the node catalogue is empty");
        return false;
    }
    Writer writer{ description, catalogue, report, {}, {}, {}, {}, {} };
    const u32 nodeCount = static_cast<u32>(description.m_Nodes.size());
    writer.m_Names.resize(nodeCount);
    writer.m_Mapping.resize(nodeCount);
    writer.m_InputBase.resize(nodeCount);
    u32 inputTotal = 0;
    for (u32 node = 0; node < nodeCount; ++node)
    {
        const u32 kind = description.m_Nodes[node].m_Type;
        if (kind >= catalogue.Count())
        {
            report.Add(Severity::ERROR, "MaterialX export: node " + std::to_string(node) + " has an invalid kind");
            return false;
        }
        writer.m_Names[node] = catalogue.m_Name[kind] + "_" + std::to_string(node);
        writer.m_Mapping[node] = MappingFor(catalogue, kind);
        writer.m_InputBase[node] = inputTotal;
        inputTotal += catalogue.m_InputCount[kind];
        if (writer.m_Mapping[node].m_Form == Form::NONE)
        {
            report.Add
            (
                Severity::WARNING,
                "node " + writer.m_Names[node] + " (" + catalogue.m_Name[kind] +
                    ") has no MaterialX equivalent: not exported, links through it are cut"
            );
        }
    }
    writer.m_IncomingLink.assign(inputTotal, NO_LINK);
    for (u32 i = 0; i < description.m_Links.size(); ++i)
    {
        const DescriptionLink& link = description.m_Links[i];
        if (link.m_FromNode >= nodeCount || link.m_ToNode >= nodeCount ||
            link.m_FromOutput >= catalogue.m_OutputCount[description.m_Nodes[link.m_FromNode].m_Type] ||
            link.m_ToInput >= catalogue.m_InputCount[description.m_Nodes[link.m_ToNode].m_Type])
        {
            report.Add
            (
                Severity::ERROR,
                "MaterialX export: link " + std::to_string(i) + " refers to a node or socket that does not exist"
            );
            return false;
        }
        if (writer.m_Mapping[link.m_FromNode].m_Form == Form::NONE ||
            writer.m_Mapping[link.m_ToNode].m_Form == Form::NONE)
        {
            continue;  // already reported with the node
        }
        writer.m_IncomingLink[writer.m_InputBase[link.m_ToNode] + link.m_ToInput] = i;
    }

    writer.m_Out += "<?xml version=\"1.0\"?>\n";
    writer.m_Out += "<materialx version=\"1.39\" colorspace=\"lin_rec709\">\n";
    const bool hasFresnel = std::any_of
    (
        writer.m_Mapping.begin(),
        writer.m_Mapping.end(),
        [](const KindMapping& mapping)
        {
            return mapping.m_Form == Form::FRESNEL;
        }
    );
    if (hasFresnel)
    {
        Line
        (
            writer,
            1,
            "<!-- PrismLab Fresnel (Schlick from the index of refraction) as a nodedef with a standard-node nodegraph "
            "-->"
        );
        WriteFresnelDefinition(writer);
    }
    for (u32 node = 0; node < nodeCount; ++node)
    {
        if (writer.m_Mapping[node].m_Form != Form::NONE)
        {
            WriteNode(writer, node);
        }
    }
    writer.m_Out += "</materialx>\n";
    text = std::move(writer.m_Out);
    return true;
}
}  // namespace material
