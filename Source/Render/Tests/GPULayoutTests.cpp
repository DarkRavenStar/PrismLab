// Source/Render/Tests/GPULayoutTests.cpp
// The GPU record structs (RenderTables.h, Device.h) are tagged for metagen.
//
// What metagen and the build make of a tag:
//   - The generated file static_asserts every member offset and the size against the HLSL layout.
//   - The type table carries the HLSL text (attribute HlslSource).
//   - The build writes every such text to GpuStructs.generated.hlsli, which the shaders include.
//
// This test checks the tags exist and that no shader declares a hand copy (host-free: no GPU, only the shader source files).

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <string>
#include <vector>

#include "doctest/doctest.h"

#include "Reflect/Registry.h"
#include "Render/RenderReflection.h"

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

			if (after >= text.size() ||
				(text[after] != '_' && !std::isalnum(static_cast<u8>(text[after]))))
			{
				return true;
			}
		}

		return false;
	}

	// True when a table load of the bindless shader names a number as its offset: `, 16)` or `+ 48)`.
	bool HasLiteralOffset(const std::string& text)
	{
		const char* const loads[] =
		{
			"LoadHeap(",
			"LoadHeapUint(",
			"LoadAddress(",
			"LoadAddressUint(",
		};

		for (const char* load : loads)
		{
			for (size_t at = text.find(load); at != std::string::npos; at = text.find(load, at + 1))
			{
				const size_t lineEnd = std::min(text.find('\n', at), text.size());
				const size_t comma = text.find(", ", at);

				if (comma >= lineEnd)
				{
					continue;
				}

				const std::string offset = text.substr(comma + 2, lineEnd - comma - 2);
				const bool startsWithNumber = !offset.empty() && std::isdigit(static_cast<u8>(offset[0]));

				const size_t plus = offset.find("+ ");
				const bool addsNumber = plus != std::string::npos &&
					plus + 2 < offset.size() &&
					std::isdigit(static_cast<u8>(offset[plus + 2])) &&
					offset.find(" * BINDLESS_", plus) == std::string::npos;

				if (startsWithNumber || addsNumber)
				{
					return true;
				}
			}
		}

		return false;
	}

	struct GPUStructCase
	{
		const char* m_CppName; // reflected name
		const char* m_HlslName;
		const char* m_ShaderFile;
		size_t m_ExpectedSize; // bytes, from the C++ struct
	};

	// The include the build writes next to the generated reflection (metagen --hlsl-header, Source/Render/CMakeLists.txt).
	constexpr const char* GENERATED_STRUCTS_INCLUDE = "GpuStructs.generated.hlsli";
} // namespace

// The bindless shaders read raw bytes: their offsets come from the include Renderer.cpp checks against the C++ structs, so
// no shader may state an offset or a row size of its own. BindlessCommon.hlsli reads the material rows and holds the include.
TEST_CASE("BindlessShaderReadsTheTablesAtTheSharedOffsets")
{
	const char* const files[] = { "ForwardBindless.hlsl", "ForwardEnvironmentBindless.hlsl", "BindlessCommon.hlsli" };

	for (const char* file : files)
	{
		const std::string shaderText = ReadTextFile(std::string(PRISMLAB_SHADER_SOURCE_DIR) + "/" + file);
		INFO(file);
		REQUIRE(!shaderText.empty());
		CHECK(!HasLiteralOffset(shaderText));
	}

	const std::string commonText = ReadTextFile(std::string(PRISMLAB_SHADER_SOURCE_DIR) + "/BindlessCommon.hlsli");
	CHECK(commonText.find("#include \"BindlessTableLayout.hlsli\"") != std::string::npos);
	CHECK(commonText.find("min(material, g_Push.materialCount - 1)") != std::string::npos);

	// the two pixel shader files take the table readers and the material from the shared include
	for (const char* file : { "ForwardBindless.hlsl", "ForwardEnvironmentBindless.hlsl" })
	{
		const std::string shaderText = ReadTextFile(std::string(PRISMLAB_SHADER_SOURCE_DIR) + "/" + file);
		INFO(file);
		CHECK(shaderText.find("#include \"BindlessCommon.hlsli\"") != std::string::npos);
		CHECK(shaderText.find("EvaluateBindlessSurface") != std::string::npos);
	}
}

// The bindless vertex shaders take the view-projection from the push constants (once per draw, in registers on Arm GPUs) and
// never load it from the frame table per vertex. Renderer.cpp static_asserts the C++ side of the layout.
TEST_CASE("BindlessVertexShadersReadTheViewProjectionFromPushConstants")
{
	const std::string forwardText = ReadTextFile(std::string(PRISMLAB_SHADER_SOURCE_DIR) + "/ForwardBindless.hlsl");
	const std::string commonText = ReadTextFile(std::string(PRISMLAB_SHADER_SOURCE_DIR) + "/BindlessCommon.hlsli");
	REQUIRE(!forwardText.empty());
	REQUIRE(!commonText.empty());
	CHECK(commonText.find("float4 viewProjectionRows[4];") != std::string::npos);
	CHECK(forwardText.find("g_Push.viewProjectionRows") != std::string::npos);
	CHECK(forwardText.find("BINDLESS_FRAME_VIEW_PROJECTION_OFFSET") == std::string::npos);
}

// The tangent-less entries (used while no material has a normal map) carry no tangent: their input and output structs have no
// tangent member, the vertex shaders never read one, and every entry of the family exists for the compile script.
TEST_CASE("TangentlessBindlessEntriesCarryNoTangent")
{
	const std::string forwardText = ReadTextFile(std::string(PRISMLAB_SHADER_SOURCE_DIR) + "/ForwardBindless.hlsl");
	const std::string commonText = ReadTextFile(std::string(PRISMLAB_SHADER_SOURCE_DIR) + "/BindlessCommon.hlsli");
	REQUIRE(!forwardText.empty());
	REQUIRE(!commonText.empty());

	const char* const entries[] =
	{
		"VSBindlessHeapNoTangent vs",
		"PSBindlessHeapNoTangent ps",
		"VSBindlessAddressNoTangent vs",
		"PSBindlessAddressNoTangent ps",
	};

	for (const char* entry : entries)
	{
		INFO(entry);
		CHECK(forwardText.find(std::string("// shader: ") + entry + " vulkan1.3") != std::string::npos);
	}

	// the text of one struct between its braces (the name is not part of it: it says "NoTangent")
	const auto structBody = [&](const char* name)
	{
		const size_t declaration = commonText.find(std::string("struct ") + name + "\n");
		const size_t begin = commonText.find('{', declaration);
		const size_t end = commonText.find("};", begin);

		return declaration == std::string::npos || begin == std::string::npos || end == std::string::npos
			? std::string()
			: commonText.substr(begin, end - begin);
	};

	const std::string input = structBody("VertexInputNoTangent");
	const std::string output = structBody("VertexOutputNoTangent");
	REQUIRE(!input.empty());
	REQUIRE(!output.empty());
	CHECK(input.find("angent") == std::string::npos);
	CHECK(output.find("angent") == std::string::npos);
	CHECK(structBody("VertexInput").find("float4 tangent : TEXCOORD4;") != std::string::npos);
	CHECK(structBody("VertexOutput").find("float4 worldTangent : TEXCOORD4;") != std::string::npos);

	const size_t noTangentBegin = forwardText.find("VertexOutputNoTangent TransformVertexNoTangent");
	const size_t noTangentEnd = forwardText.find("float4x4 PushedViewProjection()");
	REQUIRE(noTangentBegin != std::string::npos);
	REQUIRE(noTangentEnd > noTangentBegin);
	const std::string noTangentVertex = forwardText.substr(noTangentBegin, noTangentEnd - noTangentBegin);
	CHECK(noTangentVertex.find("input.tangent") == std::string::npos);
	CHECK(noTangentVertex.find("worldTangent") == std::string::npos);
}

TEST_CASE("GpuRecordStructsComeFromTheGeneratedInclude")
{
	reflect::Registry registry = reflect::MakeRegistry();
	render::RegisterRenderReflection(registry);
	std::string errors;
	REQUIRE(reflect::FinalizeRegistry(registry, &errors));
	const GPUStructCase cases[] =
	{
		{
			.m_CppName = "render::InstanceGPU",
			.m_HlslName = "InstanceGPU",
			.m_ShaderFile = "Forward.hlsl",
			.m_ExpectedSize = 64,
		},
		{
			.m_CppName = "render::MaterialGPU",
			.m_HlslName = "MaterialGPU",
			.m_ShaderFile = "Forward.hlsl",
			.m_ExpectedSize = 80,
		},
		{
			.m_CppName = "render::CullRecordGPU",
			.m_HlslName = "CullRecord",
			.m_ShaderFile = "Cull.hlsl",
			.m_ExpectedSize = 32,
		},
		{
			.m_CppName = "render::MeshRecordGPU",
			.m_HlslName = "MeshRecord",
			.m_ShaderFile = "Cull.hlsl",
			.m_ExpectedSize = 64,
		},
		{
			.m_CppName = "render::DrawIndexedArguments",
			.m_HlslName = "DrawIndexedArguments",
			.m_ShaderFile = "Cull.hlsl",
			.m_ExpectedSize = 20,
		},
		{
			.m_CppName = "render::DrawIndexedArguments",
			.m_HlslName = "DrawIndexedArguments",
			.m_ShaderFile = "Particles.hlsl",
			.m_ExpectedSize = 20,
		},
	};

	for (const GPUStructCase& entry : cases)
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
