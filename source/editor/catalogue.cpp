// source/editor/catalogue.cpp
// The mock node catalogue (about thirty kinds across all categories and all socket types).
#include <cctype>
#include <cstring>

#include <editor/catalogue.h>
#include <ui/Canvas.h>
#include <ui/Theme.h>

namespace
{
using namespace editor;

using ui::NodeCategory;
using ui::ColorRgba;
using ui::SocketShape;
using ui::SocketType;

constexpr ColorRgba DEFAULT_SOCKET_COLOR = { 0.502f, 0.502f, 0.502f, 1.0f };

SocketDecl Float(const char* name, f32 value = 0.0f, bool varying = false)
{
    return { name, SocketType::FLOAT, value, DEFAULT_SOCKET_COLOR, varying ? SocketShape::DIAMOND : SocketShape::CIRCLE,
             true };
}

SocketDecl Int(const char* name, f32 value = 0.0f)
{
    return { name, SocketType::INT, value, DEFAULT_SOCKET_COLOR, SocketShape::CIRCLE, true };
}

SocketDecl Bool(const char* name, bool value = false)
{
    return { name, SocketType::BOOL, value ? 1.0f : 0.0f, DEFAULT_SOCKET_COLOR, SocketShape::CIRCLE, true };
}

SocketDecl Vector(const char* name, f32 value = 0.0f, bool varying = true, bool hasValue = true)
{
    return {
        name,     SocketType::VECTOR, value, DEFAULT_SOCKET_COLOR, varying ? SocketShape::DIAMOND : SocketShape::CIRCLE,
        hasValue,
    };
}

SocketDecl Color(const char* name, ColorRgba color = DEFAULT_SOCKET_COLOR, bool varying = false)
{
    return { name, SocketType::COLOR, 0.0f, color, varying ? SocketShape::DIAMOND : SocketShape::CIRCLE, true };
}

SocketDecl Shader(const char* name)
{
    return { name, SocketType::SHADER, 0.0f, DEFAULT_SOCKET_COLOR, SocketShape::CIRCLE, false };
}
SocketDecl Mask(const char* name, bool varying = true)
{
    return { name, SocketType::MASK, 0.0f, DEFAULT_SOCKET_COLOR, varying ? SocketShape::DIAMOND : SocketShape::CIRCLE,
             false };
}
SocketDecl Texture(const char* name)
{
    return { name, SocketType::TEXTURE, 0.0f, DEFAULT_SOCKET_COLOR, SocketShape::SQUARE, false };
}
SocketDecl Text(const char* name)
{
    return { name, SocketType::STRING, 0.0f, DEFAULT_SOCKET_COLOR, SocketShape::CIRCLE, false };
}

std::vector<NodeKind> Build()
{
    std::vector<NodeKind> k;
    const u32 preview = ui::NODE_SHOW_PREVIEW;
    // Input
    k.push_back({ "Texture Coordinate",
                  NodeCategory::INPUT,
                  "UV, object and camera coordinates",
                  { Vector("UV", 0, true, false), Vector("Object", 0, true, false), Vector("Normal", 0, true, false) },
                  {},
                  0,
                  { 0.184f, 0.373f, 0.561f, 1.0f } });
    k.push_back({ "Time",
                  NodeCategory::INPUT,
                  "Seconds since start",
                  { Float("Seconds") },
                  {},
                  0,
                  { 0.184f, 0.373f, 0.561f, 1.0f } });
    k.push_back({ "Value",
                  NodeCategory::INPUT,
                  "A constant number",
                  { Float("Value") },
                  { Float("Value", 0.5f) },
                  0,
                  DEFAULT_SOCKET_COLOR });
    k.push_back({ "RGB",
                  NodeCategory::INPUT,
                  "A constant colour",
                  { Color("Color") },
                  { Color("Color", { 0.851f, 0.416f, 0.227f, 1.0f }) },
                  preview,
                  { 0.851f, 0.416f, 0.227f, 1.0f } });
    // Texture
    k.push_back
    (
        { "Noise Texture",
          NodeCategory::TEXTURE,
          "Fractal noise",
          { Float("Fac", 0, true), Color("Color", DEFAULT_SOCKET_COLOR, true) },
          { Vector("Vector", 0, true, false), Float("Scale", 5.0f), Float("Detail", 2.0f), Float("Roughness", 0.5f) },
          preview,
          { 0.561f, 0.478f, 0.353f, 1.0f },
          "GPU" }
    );
    k.push_back({ "Image Texture",
                  NodeCategory::TEXTURE,
                  "Sample an image",
                  { Color("Color", DEFAULT_SOCKET_COLOR, true), Float("Alpha", 0, true) },
                  { Vector("Vector", 0, true, false), Texture("Image") },
                  preview,
                  { 0.31f, 0.498f, 0.624f, 1.0f },
                  "GPU" });
    k.push_back({ "Checker Texture",
                  NodeCategory::TEXTURE,
                  "Two-colour checker",
                  { Color("Color", DEFAULT_SOCKET_COLOR, true), Float("Fac", 0, true) },
                  { Vector("Vector", 0, true, false),
                    Color("Color1", { 0.902f, 0.902f, 0.902f, 1.0f }),
                    Color("Color2", { 0.125f, 0.125f, 0.125f, 1.0f }),
                    Float("Scale", 5.0f) },
                  preview,
                  { 0.69f, 0.69f, 0.69f, 1.0f } });
    k.push_back({ "Gradient Texture",
                  NodeCategory::TEXTURE,
                  "Linear gradient",
                  { Color("Color", DEFAULT_SOCKET_COLOR, true), Float("Fac", 0, true) },
                  { Vector("Vector", 0, true, false) },
                  preview,
                  { 0.416f, 0.416f, 0.627f, 1.0f } });
    k.push_back({ "Voronoi Texture",
                  NodeCategory::TEXTURE,
                  "Cellular noise",
                  { Float("Distance", 0, true), Color("Color", DEFAULT_SOCKET_COLOR, true) },
                  { Vector("Vector", 0, true, false), Float("Scale", 5.0f), Float("Randomness", 1.0f) },
                  preview,
                  { 0.353f, 0.604f, 0.541f, 1.0f },
                  "GPU" });
    // Colour
    k.push_back({ "Mix Color",
                  NodeCategory::COLOR,
                  "Blend two colours",
                  { Color("Result", DEFAULT_SOCKET_COLOR, true) },
                  { Float("Factor", 0.5f),
                    Color("A", { 0.188f, 0.188f, 0.188f, 1.0f }),
                    Color("B", { 0.784f, 0.784f, 0.784f, 1.0f }) },
                  preview,
                  { 0.541f, 0.416f, 0.604f, 1.0f } });
    k.push_back({ "Color Ramp",
                  NodeCategory::COLOR,
                  "Map a value to a gradient",
                  { Color("Color", DEFAULT_SOCKET_COLOR, true), Float("Alpha", 0, true) },
                  { Float("Fac", 0.5f, true) },
                  preview,
                  { 0.604f, 0.478f, 0.353f, 1.0f } });
    k.push_back({ "Hue Saturation",
                  NodeCategory::COLOR,
                  "Adjust hue, saturation, value",
                  { Color("Color", DEFAULT_SOCKET_COLOR, true) },
                  { Float("Hue", 0.5f), Float("Saturation", 1.0f), Float("Value", 1.0f), Color("Color") },
                  0,
                  { 0.478f, 0.416f, 0.651f, 1.0f } });
    k.push_back({ "Invert",
                  NodeCategory::COLOR,
                  "Invert a colour",
                  { Color("Color", DEFAULT_SOCKET_COLOR, true) },
                  { Float("Fac", 1.0f), Color("Color") },
                  0,
                  { 0.478f, 0.416f, 0.651f, 1.0f } });
    // Vector
    k.push_back({ "Mapping",
                  NodeCategory::VECTOR,
                  "Translate, rotate and scale coordinates",
                  { Vector("Vector") },
                  { Vector("Vector", 0, true, false),
                    Vector("Location", 0.0f, false),
                    Vector("Rotation", 0.0f, false),
                    Vector("Scale", 1.0f, false) },
                  0,
                  { 0.247f, 0.247f, 0.659f, 1.0f } });
    k.push_back({ "Normal Map",
                  NodeCategory::VECTOR,
                  "Convert a normal map to a normal",
                  { Vector("Normal") },
                  { Float("Strength", 1.0f), Color("Color", { 0.502f, 0.502f, 1.0f, 1.0f }, true) },
                  0,
                  { 0.247f, 0.247f, 0.659f, 1.0f } });
    k.push_back({ "Vector Math",
                  NodeCategory::VECTOR,
                  "Operate on vectors",
                  { Vector("Result"), Float("Value", 0, true) },
                  { Vector("A", 0.0f, true), Vector("B", 1.0f, true) },
                  0,
                  { 0.247f, 0.247f, 0.659f, 1.0f } });
    k.push_back({ "Bump",
                  NodeCategory::VECTOR,
                  "Perturb the normal from a height",
                  { Vector("Normal") },
                  { Float("Strength", 1.0f), Float("Height", 0, true), Vector("Normal", 0, true, false) },
                  0,
                  { 0.247f, 0.247f, 0.659f, 1.0f } });
    // Shader
    k.push_back({ "Principled BSDF",
                  NodeCategory::SHADER,
                  "Physically based surface",
                  { Shader("BSDF") },
                  { Color("Base Color", { 0.8f, 0.478f, 0.227f, 1.0f }),
                    Float("Metallic", 0.0f),
                    Float("Roughness", 0.5f),
                    Float("IOR", 1.45f),
                    Vector("Normal", 0, true, false),
                    Color("Emission", { 0.0f, 0.0f, 0.0f, 1.0f }) },
                  preview,
                  { 0.8f, 0.478f, 0.227f, 1.0f },
                  "GPU" });
    k.push_back
    (
        { "Diffuse BSDF",
          NodeCategory::SHADER,
          "Lambert diffuse",
          { Shader("BSDF") },
          { Color("Color", { 0.8f, 0.8f, 0.8f, 1.0f }), Float("Roughness", 0.0f), Vector("Normal", 0, true, false) },
          preview,
          { 0.69f, 0.69f, 0.69f, 1.0f } }
    );
    k.push_back({ "Emission",
                  NodeCategory::SHADER,
                  "Light-emitting surface",
                  { Shader("Emission") },
                  { Color("Color", { 1.0f, 0.851f, 0.541f, 1.0f }), Float("Strength", 1.0f) },
                  preview,
                  { 1.0f, 0.851f, 0.541f, 1.0f } });
    k.push_back({ "Mix Shader",
                  NodeCategory::SHADER,
                  "Blend two shaders",
                  { Shader("Shader") },
                  { Float("Fac", 0.5f), Shader("Shader"), Shader("Shader") },
                  0,
                  { 0.18f, 0.541f, 0.243f, 1.0f } });
    // Utility
    k.push_back({ "Math",
                  NodeCategory::UTILITY,
                  "Operate on numbers",
                  { Float("Value") },
                  { Float("A", 0.5f), Float("B", 0.5f) },
                  0,
                  { 0.373f, 0.478f, 0.165f, 1.0f } });
    k.push_back({ "Map Range",
                  NodeCategory::UTILITY,
                  "Remap a value between ranges",
                  { Float("Result") },
                  { Float("Value", 1.0f), Float("From Min", 0.0f), Float("From Max", 1.0f), Float("To Min", 0.0f) },
                  0,
                  { 0.373f, 0.478f, 0.165f, 1.0f } });
    k.push_back({ "Integer",
                  NodeCategory::UTILITY,
                  "A constant integer",
                  { Int("Integer") },
                  { Int("Integer", 3) },
                  0,
                  { 0.349f, 0.549f, 0.361f, 1.0f } });
    k.push_back({ "Boolean Math",
                  NodeCategory::UTILITY,
                  "Operate on booleans",
                  { Bool("Boolean") },
                  { Bool("A", true), Bool("B", false) },
                  0,
                  { 0.373f, 0.478f, 0.165f, 1.0f } });
    k.push_back({ "Threshold",
                  NodeCategory::UTILITY,
                  "Turn a value into a mask",
                  { Mask("Mask") },
                  { Float("Value", 0.5f, true), Float("Threshold", 0.5f) },
                  0,
                  { 0.373f, 0.478f, 0.165f, 1.0f } });
    k.push_back({ "Sampler",
                  NodeCategory::UTILITY,
                  "A texture sampler resource",
                  { Texture("Sampler") },
                  { Text("Name") },
                  0,
                  { 0.373f, 0.478f, 0.165f, 1.0f } });
    // Output
    k.push_back({ "Material Output",
                  NodeCategory::OUTPUT,
                  "The material result",
                  {},
                  { Shader("Surface"), Shader("Volume"), Vector("Displacement", 0, true, false) },
                  0,
                  { 0.541f, 0.184f, 0.271f, 1.0f } });
    k.push_back({ "Preview",
                  NodeCategory::OUTPUT,
                  "Show a value in the preview",
                  {},
                  { Color("Color", { 0.502f, 0.502f, 0.502f, 1.0f }, true) },
                  preview,
                  { 0.541f, 0.184f, 0.271f, 1.0f } });
    return k;
}

char Lower(char c)
{
    return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
}
}  // namespace

namespace editor
{
bool ContainsNoCase(const char* haystack, const char* needle)
{
    const std::size_t n = std::strlen(needle);
    if (n == 0)
    {
        return true;
    }
    for (const char* h = haystack; *h; ++h)
    {
        std::size_t i = 0;
        while (i < n && h[i] && Lower(h[i]) == Lower(needle[i]))
        {
            ++i;
        }
        if (i == n)
        {
            return true;
        }
    }
    return false;
}

const std::vector<NodeKind>& Catalogue()
{
    static const std::vector<NodeKind> kinds = Build();
    return kinds;
}

u32 FindKind(const char* name)
{
    const std::vector<NodeKind>& kinds = Catalogue();
    for (u32 i = 0; i < kinds.size(); ++i)
    {
        if (std::strcmp(kinds[i].m_Name, name) == 0)
        {
            return i;
        }
    }
    return ui::INVALID_INDEX;
}

bool KindAcceptsLink(const NodeKind& kind, ui::SocketType type, bool fromOutput)
{
    const std::vector<SocketDecl>& side = fromOutput ? kind.m_Inputs : kind.m_Outputs;
    for (const SocketDecl& decl : side)
    {
        if (fromOutput ? ui::AreSocketsCompatible(type, decl.m_Type) : ui::AreSocketsCompatible(decl.m_Type, type))
        {
            return true;
        }
    }
    return false;
}

bool KindMatches(const NodeKind& kind, const char* query)
{
    return ContainsNoCase(kind.m_Name, query) || ContainsNoCase(ui::NodeCategoryName(kind.m_Category), query) ||
           ContainsNoCase(kind.m_Description, query);
}
}  // namespace editor
