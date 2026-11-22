// source/render/tests/GpuLayoutTests.cpp
// The GPU record structs (SceneTables.h, Device.h) are tagged for metagen: the generated file static_asserts every member offset
// and the size against the HLSL layout, the type table carries the HLSL text (attribute HlslSource), and the build writes every
// such text to GpuStructs.hlsli, which the shaders include. This test checks the tags exist and that no shader declares a hand
// copy any more (host-free: no GPU, only the shader source files).
#include <cctype>
#include <cstdio>
#include <string>
#include <vector>

#include "doctest/doctest.h"

#include "reflect/Registry.h"
#include "render/RenderReflection.h"

namespace
{
std::string ReadTextFile(const std::string& path)
{
    std::string text;
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (file == nullptr)
    {
        return text;
    }
    char buffer[4096];
    size_t count = 0;
    while ((count = std::fread(buffer, 1, sizeof buffer, file)) > 0)
    {
        text.append(buffer, count);
    }
    std::fclose(file);
    return text;
}

// True when `text` declares `struct <name>` itself (a hand copy), not merely uses the name.
bool DeclaresStruct(const std::string& text, const std::string& name)
{
    const std::string declaration = "struct " + name;
    for (size_t at = text.find(declaration); at != std::string::npos; at = text.find(declaration, at + 1))
    {
        const size_t after = at + declaration.size();
        if (after >= text.size() || (text[after] != '_' && !std::isalnum(static_cast<unsigned char>(text[after]))))
        {
            return true;
        }
    }
    return false;
}

struct GpuStructCase
{
    const char* m_CppName;  // reflected name
    const char* m_HlslName;
    const char* m_ShaderFile;
    size_t m_ExpectedSize;  // bytes, from the C++ struct
};

// The include the build writes next to the generated reflection (metagen --hlsl-header, source/render/CMakeLists.txt).
constexpr const char* GENERATED_STRUCTS_INCLUDE = "GpuStructs.hlsli";
}  // namespace

TEST_CASE("GpuRecordStructsComeFromTheGeneratedInclude")
{
    reflect::Registry registry = reflect::MakeRegistry();
    REQUIRE(render::RegisterRenderReflection(registry));
    std::string errors;
    REQUIRE(reflect::FinalizeRegistry(registry, &errors));
    const GpuStructCase cases[] = {
        { "render::InstanceGpu", "InstanceGpu", "Forward.hlsl", 64 },
        { "render::MaterialGpu", "MaterialGpu", "Forward.hlsl", 32 },
        { "render::CullRecordGpu", "CullRecord", "Cull.hlsl", 32 },
        { "render::MeshRecordGpu", "MeshRecord", "Cull.hlsl", 16 },
        { "render::DrawIndexedArguments", "DrawIndexedArguments", "Cull.hlsl", 20 },
        { "render::DrawIndexedArguments", "DrawIndexedArguments", "Particles.hlsl", 20 },
    };
    for (const GpuStructCase& entry : cases)
    {
        const reflect::TypeInfo* type = reflect::FindType(registry, entry.m_CppName);
        REQUIRE(type != nullptr);
        const reflect::Attribute* source = reflect::FindAttribute(type->m_Attributes, type->m_AttributeCount, "HlslSource");
        REQUIRE(source != nullptr);
        CHECK(type->m_Size == entry.m_ExpectedSize);
        // The generated text declares the struct under its HLSL name ...
        CHECK(DeclaresStruct(source->m_Value, entry.m_HlslName));
        // ... and the shader includes it instead of declaring its own copy.
        const std::string shaderText = ReadTextFile(std::string(PRISMLAB_SHADER_SOURCE_DIR) + "/" + entry.m_ShaderFile);
        REQUIRE(!shaderText.empty());
        CHECK(shaderText.find(std::string("#include \"") + GENERATED_STRUCTS_INCLUDE + "\"") != std::string::npos);
        CHECK(!DeclaresStruct(shaderText, entry.m_HlslName));
    }
}
