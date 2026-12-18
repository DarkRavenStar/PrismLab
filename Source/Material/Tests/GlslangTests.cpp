// Compile the golden material bodies with the renderer's real wrapper and inspect SPIR-V descriptors.

#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "doctest/doctest.h"

#include "Material/GlslangCompiler.h"
#include "Material/ShaderService.h"
#include "Test/TestSkip.h"

namespace
{
	std::string ReadText(const std::string& path)
	{
		std::ifstream stream(path, std::ios::binary);

		return { std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>() };
	}

	// OpDecorate, OpTypeSampledImage, OpTypePointer and OpVariable: enough to check descriptor type as well as numbers.
	struct Descriptor
	{
		unsigned m_Set = ~0u;
		unsigned m_Binding = ~0u;
		bool m_Combined = false;
	};

	std::vector<Descriptor> Descriptors(const std::vector<u8>& blob)
	{
		if (blob.size() < 20 || blob.size() % 4 != 0)
		{
			return {};
		}

		std::vector<unsigned> words(blob.size() / 4);
		std::memcpy(words.data(), blob.data(), blob.size());

		if (words[0] != 0x07230203)
		{
			return {};
		}

		std::map<unsigned, Descriptor> decorations;
		std::map<unsigned, unsigned> pointers, variables;
		std::set<unsigned> sampledImages;

		for (size_t i = 5; i < words.size();)
		{
			const unsigned count = words[i] >> 16, op = words[i] & 0xffff;

			if (!count || i + count > words.size())
			{
				return {};
			}

			if (op == 71 && count >= 4 && words[i + 2] == 34)
			{
				decorations[words[i + 1]].m_Set = words[i + 3];
			}

			if (op == 71 && count >= 4 && words[i + 2] == 33)
			{
				decorations[words[i + 1]].m_Binding = words[i + 3];
			}

			if (op == 27 && count >= 3)
			{
				sampledImages.insert(words[i + 1]);
			}

			if (op == 32 && count >= 4)
			{
				pointers[words[i + 1]] = words[i + 3];
			}

			if (op == 59 && count >= 4)
			{
				variables[words[i + 2]] = words[i + 1];
			}

			i += count;
		}

		std::vector<Descriptor> result;

		for (const auto& [id, decoration] : decorations)
		{
			if (decoration.m_Set == ~0u || decoration.m_Binding == ~0u)
			{
				continue;
			}

			Descriptor d = decoration;
			auto variable = variables.find(id);

			if (variable != variables.end())
			{
				auto pointer = pointers.find(variable->second);
				d.m_Combined = pointer != pointers.end() && sampledImages.count(pointer->second) != 0;
			}

			result.push_back(d);
		}

		return result;
	}

	bool HasColumnMajorMatrix(const std::vector<u8>& blob)
	{
		if (blob.size() < 20 || blob.size() % 4 != 0)
		{
			return false;
		}

		std::vector<unsigned> words(blob.size() / 4);
		std::memcpy(words.data(), blob.data(), blob.size());

		for (size_t i = 5; i < words.size();)
		{
			const unsigned count = words[i] >> 16, op = words[i] & 0xffff;

			if (!count || i + count > words.size())
			{
				return false;
			}

			if (op == 72 && count >= 4 && words[i + 3] == 5)
			{
				return true; // OpMemberDecorate ColMajor
			}

			i += count;
		}

		return false;
	}

	bool HasDescriptor(const std::vector<Descriptor>& ds, unsigned set, unsigned binding, bool combined = false)
	{
		for (const Descriptor& d : ds)
		{
			if (d.m_Set == set && d.m_Binding == binding && d.m_Combined == combined)
			{
				return true;
			}
		}

		return false;
	}
} // namespace

TEST_CASE("GlslangCompilesGoldenMaterialsAndPreservesVulkanBindings")
{
	if (!material::IsGlslangBuilt())
	{
		engine::test::MarkTestSkipped();

		return;
	}

	const std::string directory = PRISMLAB_MATERIAL_TEST_DIRECTORY;
	const std::string renderer = ReadText(directory + "/../../Render/MaterialProgram.cpp");
	const std::string start = "const char* const MATERIAL_WRAPPER_HLSL = R\"(";
	const size_t begin = renderer.find(start);
	REQUIRE(begin != std::string::npos);
	const size_t end = renderer.find(")\";", begin + start.size());
	REQUIRE(end != std::string::npos);
	const std::string wrapper = renderer.substr(begin + start.size(), end - begin - start.size());

	for (const char* name : { "full_parameters.hlsl", "texture_baked.hlsl" })
	{
		const std::string golden = ReadText(directory + "/Golden/" + name);
		REQUIRE(!golden.empty());

		for (const auto& stage : { std::pair{ "VSLit", "vs_6_0" },
								   std::pair{ "MaterialPS", "ps_6_0" },
								   std::pair{ "VSDump", "vs_6_0" },
								   std::pair{ "DumpPS", "ps_6_0" } })
		{
			material::ShaderRequest request;
			request.m_Hlsl = golden + wrapper;
			request.m_EntryPoint = stage.first;
			request.m_Profile = stage.second;
			const auto compiled = material::CompileGlslang(request);
			INFO(name, " ", stage.first, " ", compiled.m_Message);
			REQUIRE(compiled.m_IsOk);
			const auto descriptors = Descriptors(compiled.m_Blob);

			if (request.m_EntryPoint == "VSLit")
			{
				CHECK(HasDescriptor(descriptors, 0, 0));
				CHECK(HasDescriptor(descriptors, 1, 0));
				CHECK(HasColumnMajorMatrix(compiled.m_Blob));
			}
			else if (request.m_EntryPoint == "MaterialPS")
			{
				CHECK(HasDescriptor(descriptors, 3, 1));

				if (std::string(name) == "full_parameters.hlsl")
				{
					CHECK(HasDescriptor(descriptors, 3, 0));
				}
				else
				{
					for (unsigned binding = 0; binding != 4; ++binding)
					{
						CHECK(HasDescriptor(descriptors, 2, binding, true));
					}
				}
			}
		}
	}

	material::ShaderRequest invalid;
	invalid.m_Hlsl = "float4 Existing() : SV_Target0 { return 1; }";
	invalid.m_EntryPoint = "Missing";
	CHECK_FALSE(material::CompileGlslang(invalid).m_IsOk);
	invalid.m_Hlsl = "this is not HLSL";
	CHECK_FALSE(material::CompileGlslang(invalid).m_IsOk);
	invalid.m_Target = material::ShaderTarget::DXIL;
	CHECK_FALSE(material::CompileGlslang(invalid).m_IsOk);
	invalid.m_Target = material::ShaderTarget::SPIRV;
	invalid.m_Profile = "cs_6_0";
	CHECK_FALSE(material::CompileGlslang(invalid).m_IsOk);
}
