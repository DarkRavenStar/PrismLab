// source/editor/catalogue.cpp
// The mock node catalogue (about thirty kinds across all categories and all socket types).
#include <cctype>
#include <cstring>

#include <editor/catalogue.h>
#include <ui/canvas.h>
#include <ui/theme.h>

namespace editor
{
namespace
{
using ui::Category;
using ui::SocketShape;
using ui::SocketType;

SocketDecl Float(const char* name, f32 value = 0.0f, bool varying = false)
{
    return { name, SocketType::FLOAT, value, 0x808080, varying ? SocketShape::DIAMOND : SocketShape::CIRCLE, true };
}

SocketDecl Int(const char* name, f32 value = 0.0f)
{
    return { name, SocketType::INT, value, 0, SocketShape::CIRCLE, true };
}

SocketDecl Bool(const char* name, bool value = false)
{
    return { name, SocketType::BOOL, value ? 1.0f : 0.0f, 0, SocketShape::CIRCLE, true };
}

SocketDecl Vector(const char* name, f32 value = 0.0f, bool varying = true, bool hasValue = true)
{
    return { name, SocketType::VECTOR, value, 0, varying ? SocketShape::DIAMOND : SocketShape::CIRCLE, hasValue };
}

SocketDecl Color(const char* name, u32 rgb = 0x808080, bool varying = false)
{
    return { name, SocketType::COLOR, 0.0f, rgb, varying ? SocketShape::DIAMOND : SocketShape::CIRCLE, true };
}

SocketDecl Shader(const char* name)
{
    return { name, SocketType::SHADER, 0.0f, 0, SocketShape::CIRCLE, false };
}
SocketDecl Mask(const char* name, bool varying = true)
{
    return { name, SocketType::MASK, 0.0f, 0, varying ? SocketShape::DIAMOND : SocketShape::CIRCLE, false };
}
SocketDecl Texture(const char* name)
{
    return { name, SocketType::TEXTURE, 0.0f, 0, SocketShape::SQUARE, false };
}
SocketDecl Text(const char* name)
{
    return { name, SocketType::STRING, 0.0f, 0, SocketShape::CIRCLE, false };
}

std::vector<NodeKind> Build()
{
    std::vector<NodeKind> k;
    const u32 preview = ui::NODE_PREVIEW;
    // Input
    k.push_back({ "Texture Coordinate",
                  Category::INPUT,
                  "UV, object and camera coordinates",
                  { Vector("UV", 0, true, false), Vector("Object", 0, true, false), Vector("Normal", 0, true, false) },
                  {},
                  0,
                  0x2f5f8f });
    k.push_back({ "Time", Category::INPUT, "Seconds since start", { Float("Seconds") }, {}, 0, 0x2f5f8f });
    k.push_back
    (
        { "Value", Category::INPUT, "A constant number", { Float("Value") }, { Float("Value", 0.5f) }, 0, 0x808080 }
    );
    k.push_back({ "RGB",
                  Category::INPUT,
                  "A constant colour",
                  { Color("Color") },
                  { Color("Color", 0xd96a3a) },
                  preview,
                  0xd96a3a });
    // Texture
    k.push_back
    (
        { "Noise Texture",
          Category::TEXTURE,
          "Fractal noise",
          { Float("Fac", 0, true), Color("Color", 0, true) },
          { Vector("Vector", 0, true, false), Float("Scale", 5.0f), Float("Detail", 2.0f), Float("Roughness", 0.5f) },
          preview,
          0x8f7a5a,
          "GPU" }
    );
    k.push_back({ "Image Texture",
                  Category::TEXTURE,
                  "Sample an image",
                  { Color("Color", 0, true), Float("Alpha", 0, true) },
                  { Vector("Vector", 0, true, false), Texture("Image") },
                  preview,
                  0x4f7f9f,
                  "GPU" });
    k.push_back({ "Checker Texture",
                  Category::TEXTURE,
                  "Two-colour checker",
                  { Color("Color", 0, true), Float("Fac", 0, true) },
                  { Vector("Vector", 0, true, false),
                    Color("Color1", 0xe6e6e6),
                    Color("Color2", 0x202020),
                    Float("Scale", 5.0f) },
                  preview,
                  0xb0b0b0 });
    k.push_back({ "Gradient Texture",
                  Category::TEXTURE,
                  "Linear gradient",
                  { Color("Color", 0, true), Float("Fac", 0, true) },
                  { Vector("Vector", 0, true, false) },
                  preview,
                  0x6a6aa0 });
    k.push_back({ "Voronoi Texture",
                  Category::TEXTURE,
                  "Cellular noise",
                  { Float("Distance", 0, true), Color("Color", 0, true) },
                  { Vector("Vector", 0, true, false), Float("Scale", 5.0f), Float("Randomness", 1.0f) },
                  preview,
                  0x5a9a8a,
                  "GPU" });
    // Colour
    k.push_back({ "Mix Color",
                  Category::COLOR,
                  "Blend two colours",
                  { Color("Result", 0, true) },
                  { Float("Factor", 0.5f), Color("A", 0x303030), Color("B", 0xc8c8c8) },
                  preview,
                  0x8a6a9a });
    k.push_back({ "Color Ramp",
                  Category::COLOR,
                  "Map a value to a gradient",
                  { Color("Color", 0, true), Float("Alpha", 0, true) },
                  { Float("Fac", 0.5f, true) },
                  preview,
                  0x9a7a5a });
    k.push_back({ "Hue Saturation",
                  Category::COLOR,
                  "Adjust hue, saturation, value",
                  { Color("Color", 0, true) },
                  { Float("Hue", 0.5f), Float("Saturation", 1.0f), Float("Value", 1.0f), Color("Color") },
                  0,
                  0x7a6aa6 });
    k.push_back({ "Invert",
                  Category::COLOR,
                  "Invert a colour",
                  { Color("Color", 0, true) },
                  { Float("Fac", 1.0f), Color("Color") },
                  0,
                  0x7a6aa6 });
    // Vector
    k.push_back({ "Mapping",
                  Category::VECTOR,
                  "Translate, rotate and scale coordinates",
                  { Vector("Vector") },
                  { Vector("Vector", 0, true, false),
                    Vector("Location", 0.0f, false),
                    Vector("Rotation", 0.0f, false),
                    Vector("Scale", 1.0f, false) },
                  0,
                  0x3f3fa8 });
    k.push_back({ "Normal Map",
                  Category::VECTOR,
                  "Convert a normal map to a normal",
                  { Vector("Normal") },
                  { Float("Strength", 1.0f), Color("Color", 0x8080ff, true) },
                  0,
                  0x3f3fa8 });
    k.push_back({ "Vector Math",
                  Category::VECTOR,
                  "Operate on vectors",
                  { Vector("Result"), Float("Value", 0, true) },
                  { Vector("A", 0.0f, true), Vector("B", 1.0f, true) },
                  0,
                  0x3f3fa8 });
    k.push_back({ "Bump",
                  Category::VECTOR,
                  "Perturb the normal from a height",
                  { Vector("Normal") },
                  { Float("Strength", 1.0f), Float("Height", 0, true), Vector("Normal", 0, true, false) },
                  0,
                  0x3f3fa8 });
    // Shader
    k.push_back({ "Principled BSDF",
                  Category::SHADER,
                  "Physically based surface",
                  { Shader("BSDF") },
                  { Color("Base Color", 0xcc7a3a),
                    Float("Metallic", 0.0f),
                    Float("Roughness", 0.5f),
                    Float("IOR", 1.45f),
                    Vector("Normal", 0, true, false),
                    Color("Emission", 0x000000) },
                  preview,
                  0xcc7a3a,
                  "GPU" });
    k.push_back({ "Diffuse BSDF",
                  Category::SHADER,
                  "Lambert diffuse",
                  { Shader("BSDF") },
                  { Color("Color", 0xcccccc), Float("Roughness", 0.0f), Vector("Normal", 0, true, false) },
                  preview,
                  0xb0b0b0 });
    k.push_back({ "Emission",
                  Category::SHADER,
                  "Light-emitting surface",
                  { Shader("Emission") },
                  { Color("Color", 0xffd98a), Float("Strength", 1.0f) },
                  preview,
                  0xffd98a });
    k.push_back({ "Mix Shader",
                  Category::SHADER,
                  "Blend two shaders",
                  { Shader("Shader") },
                  { Float("Fac", 0.5f), Shader("Shader"), Shader("Shader") },
                  0,
                  0x2e8a3e });
    // Utility
    k.push_back({ "Math",
                  Category::UTILITY,
                  "Operate on numbers",
                  { Float("Value") },
                  { Float("A", 0.5f), Float("B", 0.5f) },
                  0,
                  0x5f7a2a });
    k.push_back({ "Map Range",
                  Category::UTILITY,
                  "Remap a value between ranges",
                  { Float("Result") },
                  { Float("Value", 1.0f), Float("From Min", 0.0f), Float("From Max", 1.0f), Float("To Min", 0.0f) },
                  0,
                  0x5f7a2a });
    k.push_back
    (
        { "Integer", Category::UTILITY, "A constant integer", { Int("Integer") }, { Int("Integer", 3) }, 0, 0x598c5c }
    );
    k.push_back({ "Boolean Math",
                  Category::UTILITY,
                  "Operate on booleans",
                  { Bool("Boolean") },
                  { Bool("A", true), Bool("B", false) },
                  0,
                  0x5f7a2a });
    k.push_back({ "Threshold",
                  Category::UTILITY,
                  "Turn a value into a mask",
                  { Mask("Mask") },
                  { Float("Value", 0.5f, true), Float("Threshold", 0.5f) },
                  0,
                  0x5f7a2a });
    k.push_back({ "Sampler",
                  Category::UTILITY,
                  "A texture sampler resource",
                  { Texture("Sampler") },
                  { Text("Name") },
                  0,
                  0x5f7a2a });
    // Output
    k.push_back({ "Material Output",
                  Category::OUTPUT,
                  "The material result",
                  {},
                  { Shader("Surface"), Shader("Volume"), Vector("Displacement", 0, true, false) },
                  0,
                  0x8a2f45 });
    k.push_back({ "Preview",
                  Category::OUTPUT,
                  "Show a value in the preview",
                  {},
                  { Color("Color", 0x808080, true) },
                  preview,
                  0x8a2f45 });
    return k;
}

char Lower(char c)
{
    return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
}

}  // namespace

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
    return ui::NONE;
}

bool KindAcceptsLink(const NodeKind& kind, ui::SocketType type, bool fromOutput)
{
    const std::vector<SocketDecl>& side = fromOutput ? kind.m_Inputs : kind.m_Outputs;
    for (const SocketDecl& decl : side)
    {
        if (fromOutput ? ui::SocketsCompatible(type, decl.m_Type) : ui::SocketsCompatible(decl.m_Type, type))
        {
            return true;
        }
    }
    return false;
}

bool KindMatches(const NodeKind& kind, const char* query)
{
    return ContainsNoCase(kind.m_Name, query) || ContainsNoCase(ui::CategoryName(kind.m_Category), query) ||
           ContainsNoCase(kind.m_Description, query);
}
}  // namespace editor
