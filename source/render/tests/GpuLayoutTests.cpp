// source/render/tests/GpuLayoutTests.cpp
// The GPU record structs of SceneTables.h are tagged for metagen: the generated file static_asserts every member offset and
// the size against the HLSL constant buffer layout, and the type table carries the HLSL text (attribute HlslSource). These
// tests read that text back and compare its member types with the struct the shader declares by hand, so a field added on one
// side only fails here (host-free: no GPU, only the shader source file).
#include <cstdio>
#include <string>
#include <vector>

#include <reflect/Registry.h>
#include <render/RenderReflection.h>
#include <test/TestFramework.h>

#if defined(PRISMLAB_HAS_REFLECT)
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

// The member types of `struct <name> { ... };` in HLSL or in the generated text, in order ("float4", "uint", ...).
std::vector<std::string> MemberTypes(const std::string& source, const std::string& name)
{
    std::vector<std::string> types;
    const size_t start = source.find("struct " + name);
    if (start == std::string::npos)
    {
        return types;
    }
    const size_t open = source.find('{', start);
    const size_t close = source.find('}', open);
    if (open == std::string::npos || close == std::string::npos)
    {
        return types;
    }
    std::string body = source.substr(open + 1, close - open - 1);
    size_t position = 0;
    while (position < body.size())
    {
        size_t end = body.find(';', position);
        if (end == std::string::npos)
        {
            break;
        }
        std::string member = body.substr(position, end - position);
        position = end + 1;
        // Drop the line comments that precede the member on its lines.
        for (size_t comment = member.find("//"); comment != std::string::npos; comment = member.find("//"))
        {
            const size_t lineEnd = member.find('\n', comment);
            member.erase(comment, lineEnd == std::string::npos ? std::string::npos : lineEnd - comment);
        }
        const size_t first = member.find_first_not_of(" \t\r\n");
        if (first == std::string::npos)
        {
            continue;
        }
        const size_t last = member.find_first_of(" \t", first);
        types.push_back(member.substr(first, last - first));
    }
    return types;
}

struct GpuStructCase
{
    const char* m_CppName;  // reflected name
    const char* m_HlslName;
    const char* m_ShaderFile;
    size_t m_ExpectedSize;  // bytes, from the C++ struct
};
}  // namespace

TEST_CASE(GpuRecordStructsMatchTheShaderDeclarations)
{
    reflect::Registry registry = reflect::MakeRegistry();
    TEST_REQUIRE(render::RegisterRenderReflection(registry));
    std::string errors;
    TEST_REQUIRE(reflect::FinalizeRegistry(registry, &errors));
    const GpuStructCase cases[] = {
        { "render::InstanceGpu", "InstanceGpu", "Forward.hlsl", 64 },
        { "render::MaterialGpu", "MaterialGpu", "Forward.hlsl", 32 },
        { "render::CullRecordGpu", "CullRecord", "Cull.hlsl", 32 },
        { "render::MeshRecordGpu", "MeshRecord", "Cull.hlsl", 16 },
    };
    for (const GpuStructCase& entry : cases)
    {
        const reflect::TypeInfo* type = reflect::FindType(registry, entry.m_CppName);
        TEST_REQUIRE(type != nullptr);
        const reflect::Attribute* source = reflect::FindAttribute(type->m_Attributes, type->m_AttributeCount, "HlslSource");
        TEST_REQUIRE(source != nullptr);
        TEST_CHECK(type->m_Size == entry.m_ExpectedSize);
        const std::string shaderText = ReadTextFile(std::string(PRISMLAB_SHADER_SOURCE_DIR) + "/" + entry.m_ShaderFile);
        TEST_REQUIRE(!shaderText.empty());
        const std::vector<std::string> generated = MemberTypes(source->m_Value, entry.m_HlslName);
        const std::vector<std::string> handWritten = MemberTypes(shaderText, entry.m_HlslName);
        TEST_CHECK(!generated.empty());
        TEST_CHECK(generated == handWritten);
    }
}
#endif
