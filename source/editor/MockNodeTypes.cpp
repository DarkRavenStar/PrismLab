// source/editor/MockNodeTypes.cpp
// The mock node catalogue (about thirty kinds across all categories and all socket types).
#include "editor/MockNodeTypes.h"

#include <cctype>
#include <cstring>

#include "ui/Canvas.h"
#include "ui/Theme.h"

namespace
{
using namespace editor;

using ui::ColorRgba;
using ui::NodeCategory;
using ui::SocketShape;
using ui::SocketType;

constexpr ColorRgba DEFAULT_SOCKET_COLOR = { 0.502f, 0.502f, 0.502f, 1.0f };

SocketDeclaration FloatSocket(const char* name, f32 value = 0.0f, bool varying = false)
{
    return { name, SocketType::FLOAT, value, DEFAULT_SOCKET_COLOR, varying ? SocketShape::DIAMOND : SocketShape::CIRCLE,
             true };
}

SocketDeclaration IntSocket(const char* name, f32 value = 0.0f)
{
    return { name, SocketType::INT, value, DEFAULT_SOCKET_COLOR, SocketShape::CIRCLE, true };
}

SocketDeclaration BoolSocket(const char* name, bool value = false)
{
    return { name, SocketType::BOOL, value ? 1.0f : 0.0f, DEFAULT_SOCKET_COLOR, SocketShape::CIRCLE, true };
}

SocketDeclaration VectorSocket(const char* name, f32 value = 0.0f, bool varying = true, bool hasValue = true)
{
    return {
        name,     SocketType::VECTOR, value, DEFAULT_SOCKET_COLOR, varying ? SocketShape::DIAMOND : SocketShape::CIRCLE,
        hasValue,
    };
}

SocketDeclaration ColorSocket(const char* name, ColorRgba color = DEFAULT_SOCKET_COLOR, bool varying = false)
{
    return { name, SocketType::COLOR, 0.0f, color, varying ? SocketShape::DIAMOND : SocketShape::CIRCLE, true };
}

SocketDeclaration ShaderSocket(const char* name)
{
    return { name, SocketType::SHADER, 0.0f, DEFAULT_SOCKET_COLOR, SocketShape::CIRCLE, false };
}
SocketDeclaration MaskSocket(const char* name, bool varying = true)
{
    return { name, SocketType::MASK, 0.0f, DEFAULT_SOCKET_COLOR, varying ? SocketShape::DIAMOND : SocketShape::CIRCLE,
             false };
}
SocketDeclaration TextureSocket(const char* name)
{
    return { name, SocketType::TEXTURE, 0.0f, DEFAULT_SOCKET_COLOR, SocketShape::SQUARE, false };
}
SocketDeclaration StringSocket(const char* name)
{
    return { name, SocketType::STRING, 0.0f, DEFAULT_SOCKET_COLOR, SocketShape::CIRCLE, false };
}

std::vector<NodeType> BuildMockNodeTypes()
{
    std::vector<NodeType> kinds;
    const u32 previewFlag = ui::NODE_SHOW_PREVIEW;
    // Input
    kinds.push_back({ "Texture Coordinate",
                      NodeCategory::INPUT,
                      "UV, object and camera coordinates",
                      { VectorSocket("UV", 0, true, false),
                        VectorSocket("Object", 0, true, false),
                        VectorSocket("Normal", 0, true, false) },
                      {},
                      0,
                      { 0.184f, 0.373f, 0.561f, 1.0f } });
    kinds.push_back({ "Time",
                      NodeCategory::INPUT,
                      "Seconds since start",
                      { FloatSocket("Seconds") },
                      {},
                      0,
                      { 0.184f, 0.373f, 0.561f, 1.0f } });
    kinds.push_back({ "Value",
                      NodeCategory::INPUT,
                      "A constant number",
                      { FloatSocket("Value") },
                      { FloatSocket("Value", 0.5f) },
                      0,
                      DEFAULT_SOCKET_COLOR });
    kinds.push_back({ "RGB",
                      NodeCategory::INPUT,
                      "A constant colour",
                      { ColorSocket("Color") },
                      { ColorSocket("Color", { 0.851f, 0.416f, 0.227f, 1.0f }) },
                      previewFlag,
                      { 0.851f, 0.416f, 0.227f, 1.0f } });
    // Texture
    kinds.push_back({ "Noise Texture",
                      NodeCategory::TEXTURE,
                      "Fractal noise",
                      { FloatSocket("Fac", 0, true), ColorSocket("Color", DEFAULT_SOCKET_COLOR, true) },
                      { VectorSocket("Vector", 0, true, false),
                        FloatSocket("Scale", 5.0f),
                        FloatSocket("Detail", 2.0f),
                        FloatSocket("Roughness", 0.5f) },
                      previewFlag,
                      { 0.561f, 0.478f, 0.353f, 1.0f },
                      "GPU" });
    kinds.push_back({ "Image Texture",
                      NodeCategory::TEXTURE,
                      "Sample an image",
                      { ColorSocket("Color", DEFAULT_SOCKET_COLOR, true), FloatSocket("Alpha", 0, true) },
                      { VectorSocket("Vector", 0, true, false), TextureSocket("Image") },
                      previewFlag,
                      { 0.31f, 0.498f, 0.624f, 1.0f },
                      "GPU" });
    kinds.push_back({ "Checker Texture",
                      NodeCategory::TEXTURE,
                      "Two-colour checker",
                      { ColorSocket("Color", DEFAULT_SOCKET_COLOR, true), FloatSocket("Fac", 0, true) },
                      { VectorSocket("Vector", 0, true, false),
                        ColorSocket("Color1", { 0.902f, 0.902f, 0.902f, 1.0f }),
                        ColorSocket("Color2", { 0.125f, 0.125f, 0.125f, 1.0f }),
                        FloatSocket("Scale", 5.0f) },
                      previewFlag,
                      { 0.69f, 0.69f, 0.69f, 1.0f } });
    kinds.push_back({ "Gradient Texture",
                      NodeCategory::TEXTURE,
                      "Linear gradient",
                      { ColorSocket("Color", DEFAULT_SOCKET_COLOR, true), FloatSocket("Fac", 0, true) },
                      { VectorSocket("Vector", 0, true, false) },
                      previewFlag,
                      { 0.416f, 0.416f, 0.627f, 1.0f } });
    kinds.push_back
    (
        { "Voronoi Texture",
          NodeCategory::TEXTURE,
          "Cellular noise",
          { FloatSocket("Distance", 0, true), ColorSocket("Color", DEFAULT_SOCKET_COLOR, true) },
          { VectorSocket("Vector", 0, true, false), FloatSocket("Scale", 5.0f), FloatSocket("Randomness", 1.0f) },
          previewFlag,
          { 0.353f, 0.604f, 0.541f, 1.0f },
          "GPU" }
    );
    // Colour
    kinds.push_back({ "Mix Color",
                      NodeCategory::COLOR,
                      "Blend two colours",
                      { ColorSocket("Result", DEFAULT_SOCKET_COLOR, true) },
                      { FloatSocket("Factor", 0.5f),
                        ColorSocket("A", { 0.188f, 0.188f, 0.188f, 1.0f }),
                        ColorSocket("B", { 0.784f, 0.784f, 0.784f, 1.0f }) },
                      previewFlag,
                      { 0.541f, 0.416f, 0.604f, 1.0f } });
    kinds.push_back({ "Color Ramp",
                      NodeCategory::COLOR,
                      "Map a value to a gradient",
                      { ColorSocket("Color", DEFAULT_SOCKET_COLOR, true), FloatSocket("Alpha", 0, true) },
                      { FloatSocket("Fac", 0.5f, true) },
                      previewFlag,
                      { 0.604f, 0.478f, 0.353f, 1.0f } });
    kinds.push_back({ "Hue Saturation",
                      NodeCategory::COLOR,
                      "Adjust hue, saturation, value",
                      { ColorSocket("Color", DEFAULT_SOCKET_COLOR, true) },
                      { FloatSocket("Hue", 0.5f),
                        FloatSocket("Saturation", 1.0f),
                        FloatSocket("Value", 1.0f),
                        ColorSocket("Color") },
                      0,
                      { 0.478f, 0.416f, 0.651f, 1.0f } });
    kinds.push_back({ "Invert",
                      NodeCategory::COLOR,
                      "Invert a colour",
                      { ColorSocket("Color", DEFAULT_SOCKET_COLOR, true) },
                      { FloatSocket("Fac", 1.0f), ColorSocket("Color") },
                      0,
                      { 0.478f, 0.416f, 0.651f, 1.0f } });
    // Vector
    kinds.push_back({ "Mapping",
                      NodeCategory::VECTOR,
                      "Translate, rotate and scale coordinates",
                      { VectorSocket("Vector") },
                      { VectorSocket("Vector", 0, true, false),
                        VectorSocket("Location", 0.0f, false),
                        VectorSocket("Rotation", 0.0f, false),
                        VectorSocket("Scale", 1.0f, false) },
                      0,
                      { 0.247f, 0.247f, 0.659f, 1.0f } });
    kinds.push_back({ "Normal Map",
                      NodeCategory::VECTOR,
                      "Convert a normal map to a normal",
                      { VectorSocket("Normal") },
                      { FloatSocket("Strength", 1.0f), ColorSocket("Color", { 0.502f, 0.502f, 1.0f, 1.0f }, true) },
                      0,
                      { 0.247f, 0.247f, 0.659f, 1.0f } });
    kinds.push_back({ "Vector Math",
                      NodeCategory::VECTOR,
                      "Operate on vectors",
                      { VectorSocket("Result"), FloatSocket("Value", 0, true) },
                      { VectorSocket("A", 0.0f, true), VectorSocket("B", 1.0f, true) },
                      0,
                      { 0.247f, 0.247f, 0.659f, 1.0f } });
    kinds.push_back
    (
        { "Bump",
          NodeCategory::VECTOR,
          "Perturb the normal from a height",
          { VectorSocket("Normal") },
          { FloatSocket("Strength", 1.0f), FloatSocket("Height", 0, true), VectorSocket("Normal", 0, true, false) },
          0,
          { 0.247f, 0.247f, 0.659f, 1.0f } }
    );
    // Shader
    kinds.push_back({ "Principled BSDF",
                      NodeCategory::SHADER,
                      "Physically based surface",
                      { ShaderSocket("BSDF") },
                      { ColorSocket("Base Color", { 0.8f, 0.478f, 0.227f, 1.0f }),
                        FloatSocket("Metallic", 0.0f),
                        FloatSocket("Roughness", 0.5f),
                        FloatSocket("IOR", 1.45f),
                        VectorSocket("Normal", 0, true, false),
                        ColorSocket("Emission", { 0.0f, 0.0f, 0.0f, 1.0f }) },
                      previewFlag,
                      { 0.8f, 0.478f, 0.227f, 1.0f },
                      "GPU" });
    kinds.push_back({ "Diffuse BSDF",
                      NodeCategory::SHADER,
                      "Lambert diffuse",
                      { ShaderSocket("BSDF") },
                      { ColorSocket("Color", { 0.8f, 0.8f, 0.8f, 1.0f }),
                        FloatSocket("Roughness", 0.0f),
                        VectorSocket("Normal", 0, true, false) },
                      previewFlag,
                      { 0.69f, 0.69f, 0.69f, 1.0f } });
    kinds.push_back({ "Emission",
                      NodeCategory::SHADER,
                      "Light-emitting surface",
                      { ShaderSocket("Emission") },
                      { ColorSocket("Color", { 1.0f, 0.851f, 0.541f, 1.0f }), FloatSocket("Strength", 1.0f) },
                      previewFlag,
                      { 1.0f, 0.851f, 0.541f, 1.0f } });
    kinds.push_back({ "Mix Shader",
                      NodeCategory::SHADER,
                      "Blend two shaders",
                      { ShaderSocket("Shader") },
                      { FloatSocket("Fac", 0.5f), ShaderSocket("Shader"), ShaderSocket("Shader") },
                      0,
                      { 0.18f, 0.541f, 0.243f, 1.0f } });
    // Utility
    kinds.push_back({ "Math",
                      NodeCategory::UTILITY,
                      "Operate on numbers",
                      { FloatSocket("Value") },
                      { FloatSocket("A", 0.5f), FloatSocket("B", 0.5f) },
                      0,
                      { 0.373f, 0.478f, 0.165f, 1.0f } });
    kinds.push_back({ "Map Range",
                      NodeCategory::UTILITY,
                      "Remap a value between ranges",
                      { FloatSocket("Result") },
                      { FloatSocket("Value", 1.0f),
                        FloatSocket("From Min", 0.0f),
                        FloatSocket("From Max", 1.0f),
                        FloatSocket("To Min", 0.0f) },
                      0,
                      { 0.373f, 0.478f, 0.165f, 1.0f } });
    kinds.push_back({ "Integer",
                      NodeCategory::UTILITY,
                      "A constant integer",
                      { IntSocket("Integer") },
                      { IntSocket("Integer", 3) },
                      0,
                      { 0.349f, 0.549f, 0.361f, 1.0f } });
    kinds.push_back({ "Boolean Math",
                      NodeCategory::UTILITY,
                      "Operate on booleans",
                      { BoolSocket("Boolean") },
                      { BoolSocket("A", true), BoolSocket("B", false) },
                      0,
                      { 0.373f, 0.478f, 0.165f, 1.0f } });
    kinds.push_back({ "Threshold",
                      NodeCategory::UTILITY,
                      "Turn a value into a mask",
                      { MaskSocket("Mask") },
                      { FloatSocket("Value", 0.5f, true), FloatSocket("Threshold", 0.5f) },
                      0,
                      { 0.373f, 0.478f, 0.165f, 1.0f } });
    kinds.push_back({ "Sampler",
                      NodeCategory::UTILITY,
                      "A texture sampler resource",
                      { TextureSocket("Sampler") },
                      { StringSocket("Name") },
                      0,
                      { 0.373f, 0.478f, 0.165f, 1.0f } });
    // Output
    kinds.push_back({ "Material Output",
                      NodeCategory::OUTPUT,
                      "The material result",
                      {},
                      { ShaderSocket("Surface"), ShaderSocket("Volume"), VectorSocket("Displacement", 0, true, false) },
                      0,
                      { 0.541f, 0.184f, 0.271f, 1.0f } });
    kinds.push_back({ "Preview",
                      NodeCategory::OUTPUT,
                      "Show a value in the preview",
                      {},
                      { ColorSocket("Color", { 0.502f, 0.502f, 0.502f, 1.0f }, true) },
                      previewFlag,
                      { 0.541f, 0.184f, 0.271f, 1.0f } });
    return kinds;
}

char ToLower(char c)
{
    return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
}
}  // namespace

namespace editor
{
bool ContainsIgnoreCase(const char* haystack, const char* needle)
{
    const std::size_t needleLength = std::strlen(needle);
    if (needleLength == 0)
    {
        return true;
    }
    for (const char* start = haystack; *start; ++start)
    {
        std::size_t i = 0;
        while (i < needleLength && start[i] && ToLower(start[i]) == ToLower(needle[i]))
        {
            ++i;
        }
        if (i == needleLength)
        {
            return true;
        }
    }
    return false;
}

const std::vector<NodeType>& MockNodeTypes()
{
    static const std::vector<NodeType> kinds = BuildMockNodeTypes();
    return kinds;
}

u32 FindNodeType(const char* name)
{
    const std::vector<NodeType>& kinds = MockNodeTypes();
    for (u32 i = 0; i < kinds.size(); ++i)
    {
        if (std::strcmp(kinds[i].m_Name, name) == 0)
        {
            return i;
        }
    }
    return ui::INVALID_INDEX;
}

bool TypeAcceptsLink(const NodeType& kind, u32 typeId, bool fromOutput, const ui::GraphView& view)
{
    const std::vector<SocketDeclaration>& candidateSockets = fromOutput ? kind.m_Inputs : kind.m_Outputs;
    for (const SocketDeclaration& declaration : candidateSockets)
    {
        const u32 declarationTypeId =
            declaration.m_TypeId != 0xff ? declaration.m_TypeId : static_cast<u32>(declaration.m_Type);
        if (fromOutput ? ui::AreTypeIdsCompatible(view, typeId, declarationTypeId)
                       : ui::AreTypeIdsCompatible(view, declarationTypeId, typeId))
        {
            return true;
        }
    }
    return false;
}

bool AreMockSocketTypesCompatible(ui::SocketType from, ui::SocketType to)
{
    using ui::SocketType;
    const auto isNumeric = [](SocketType type)
    {
        return type == SocketType::FLOAT || type == SocketType::INT || type == SocketType::BOOL || type == SocketType::MASK;
    };
    const auto isVectorLike = [](SocketType type)
    {
        return type == SocketType::VECTOR || type == SocketType::COLOR;
    };
    if (from == SocketType::UNKNOWN || to == SocketType::UNKNOWN)
    {
        return false;
    }
    if (from == to || (isNumeric(from) && isNumeric(to)) || (isVectorLike(from) && isVectorLike(to)))
    {
        return true;
    }
    // A scalar broadcasts to a vector or colour; a texture sampler yields a colour.
    return (isNumeric(from) && isVectorLike(to)) || (from == SocketType::TEXTURE && isVectorLike(to));
}

std::span<const u8> MockSocketCompatibilityTable()
{
    static const std::vector<u8> table = []
    {
        std::vector<u8> built(static_cast<size_t>(MOCK_SOCKET_TYPE_COUNT) * MOCK_SOCKET_TYPE_COUNT, 0);
        for (u32 from = 0; from < MOCK_SOCKET_TYPE_COUNT; ++from)
        {
            for (u32 to = 0; to < MOCK_SOCKET_TYPE_COUNT; ++to)
            {
                const bool isCompatible =
                    AreMockSocketTypesCompatible(static_cast<ui::SocketType>(from), static_cast<ui::SocketType>(to));
                built[static_cast<size_t>(from) * MOCK_SOCKET_TYPE_COUNT + to] = isCompatible ? 1 : 0;
            }
        }
        return built;
    }();
    return table;
}

bool TypeMatches(const NodeType& kind, const char* query)
{
    return ContainsIgnoreCase(kind.m_Name, query) || ContainsIgnoreCase(ui::NodeCategoryName(kind.m_Category), query) ||
           ContainsIgnoreCase(kind.m_Description, query);
}
}  // namespace editor
