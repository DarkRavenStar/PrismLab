// Source/Render/Tests/ShaderConstantsTests.cpp
// Host-free test of the numbers Cull.hlsl states a second time: they are copies of C++ constants (the Hi-Z sample limit, the
// level count, the offsets group size, the state words), and a change on one side only would silently break the culler.
// The test reads the shader text and compares each copy with the C++ constant it mirrors.

#include <cstdio>
#include <cstdlib>
#include <string>

#include "doctest/doctest.h"

#include "Core/BasicTypes.h"
#include "Render/GPUCuller.h"
#include "Render/Occlusion.h"
#include "Render/RenderTables.h"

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

	// The value of `static const <type> <name> = <number>;`, or -1 when the shader has no such line.
	long long ShaderConstant(const std::string& text, const std::string& name)
	{
		const std::string marker = " " + name + " = ";
		const size_t at = text.find(marker);

		if (at == std::string::npos)
		{
			return -1;
		}

		const char* const digits = text.c_str() + at + marker.size();
		char* digitsEnd = nullptr;
		const long long value = std::strtoll(digits, &digitsEnd, 10);

		// a line that holds no number (an expression, a comment) is no value: -1 as for a missing line
		return digitsEnd == digits ? -1 : value;
	}
} // namespace

TEST_CASE("CullShaderConstantsMatchTheCppConstants")
{
	const std::string text = ReadTextFile(std::string(PRISMLAB_SHADER_SOURCE_DIR) + "/Cull.hlsl");
	REQUIRE(!text.empty());

	CHECK(ShaderConstant(text, "HIZ_MAX_SAMPLES_PER_AXIS") == static_cast<long long>(render::HIZ_MAX_SAMPLES_PER_AXIS));
	CHECK(ShaderConstant(text, "LOD_COUNT") == static_cast<long long>(render::MAX_GPU_LOD_COUNT));
	CHECK(ShaderConstant(text, "OFFSETS_GROUP_SIZE") == static_cast<long long>(render::CULL_OFFSETS_THREADS));
	CHECK(ShaderConstant(text, "STATE_WORDS_PER_SLOT") == static_cast<long long>(render::CULL_STATE_WORDS_PER_SLOT));
	CHECK(ShaderConstant(text, "STATE_EXTRA_WORDS") == static_cast<long long>(render::CULL_STATE_EXTRA_WORDS));
	CHECK(ShaderConstant(text, "STATE_TOTAL") == static_cast<long long>(render::CULL_STATE_TOTAL));
	CHECK(ShaderConstant(text, "STATE_FRUSTUM_COUNT") == static_cast<long long>(render::CULL_STATE_FRUSTUM_COUNT));
	CHECK(ShaderConstant(text, "STATE_NOT_OCCLUDED_COUNT") == static_cast<long long>(render::CULL_STATE_NOT_OCCLUDED_COUNT));
	CHECK(ShaderConstant(text, "STATE_DRAW_COUNT") == static_cast<long long>(render::CULL_STATE_DRAW_COUNT));
}

// The reader of the constants must not take a line that holds no number for a constant of value 0.
TEST_CASE("AShaderConstantLineWithoutANumberIsNoValue")
{
	CHECK(ShaderConstant("static const uint LOD_COUNT = 4;", "LOD_COUNT") == 4);
	CHECK(ShaderConstant("static const uint LOD_COUNT = MAX_LODS;", "LOD_COUNT") == -1);
	CHECK(ShaderConstant("static const uint OTHER_COUNT = 4;", "LOD_COUNT") == -1);
}

// A pixel shader cannot run here: the guards of the shaders' divisions and normalizations are checked as text, so a later edit
// cannot drop one unnoticed (the shaders compile with DXC in the build, the GPU tests draw them).
TEST_CASE("PBRShaderGuardsItsDegenerateDirectionsAndTheExitPointBehindTheCamera")
{
	const std::string pbrText = ReadTextFile(std::string(PRISMLAB_SHADER_SOURCE_DIR) + "/PBR.hlsl");
	const std::string lightingText = ReadTextFile(std::string(PRISMLAB_SHADER_SOURCE_DIR) + "/PBRLighting.hlsli");
	const std::string forwardText = ReadTextFile(std::string(PRISMLAB_SHADER_SOURCE_DIR) + "/ForwardShading.hlsli");
	REQUIRE(!pbrText.empty());
	REQUIRE(!lightingText.empty());
	REQUIRE(!forwardText.empty());

	// the transmitted ray ends at the entry pixel when its exit point lies behind the camera (clip w <= 0)
	CHECK(pbrText.find("exitClip.w > 1e-4 ?") != std::string::npos);

	// no unguarded normalize of a sum of two directions or of the camera offset
	CHECK(pbrText.find("normalize(g_Frame.cameraPosition") == std::string::npos);
	CHECK(lightingText.find("normalize(view + toLight)") == std::string::npos);
	CHECK(forwardText.find("normalize(v + l)") == std::string::npos);
}

// The thickness of a transmissive model is turned into world units by the cube root of the absolute determinant of the instance
// matrix (the geometric mean of its three axis scales), not by the length of the x axis alone (an instance scaled differently
// along its axes gave a wrong refraction).
TEST_CASE("PBRThicknessScaleUsesAllThreeInstanceAxes")
{
	const std::string pbrText = ReadTextFile(std::string(PRISMLAB_SHADER_SOURCE_DIR) + "/PBR.hlsl");
	REQUIRE(!pbrText.empty());

	CHECK(pbrText.find("output.worldScale = pow(abs(worldDeterminant), 1.0 / 3.0);") != std::string::npos);
	CHECK(pbrText.find("length(float3(draw.worldRow0.x, draw.worldRow1.x, draw.worldRow2.x))") == std::string::npos);
}

// The wave-level append is written once (WaveAppend.hlsli) and both wave kernels call it: one counter in Particles.hlsl,
// one per bucket in Cull.hlsl. The shaders compile with DXC in the build and the GPU tests compare the wave kernels with
// the per-item ones; this text check keeps a later edit from pasting the wave-prefix arithmetic back into a kernel.
TEST_CASE("WaveKernelsReserveTheirSlotsThroughTheSharedWaveAppendHeader")
{
	const std::string shaderDirectory = PRISMLAB_SHADER_SOURCE_DIR;
	const std::string appendText = ReadTextFile(shaderDirectory + "/WaveAppend.hlsli");
	const std::string particlesText = ReadTextFile(shaderDirectory + "/Particles.hlsl");
	const std::string cullText = ReadTextFile(shaderDirectory + "/Cull.hlsl");
	REQUIRE(!appendText.empty());
	REQUIRE(!particlesText.empty());
	REQUIRE(!cullText.empty());

	CHECK(particlesText.find("#include \"WaveAppend.hlsli\"") != std::string::npos);
	CHECK(cullText.find("#include \"WaveAppend.hlsli\"") != std::string::npos);
	CHECK(particlesText.find("WaveReserveSlot(g_Counter, 0, isLive)") != std::string::npos);
	CHECK(cullText.find("WaveReserveBucketSlot(g_State, bucket, NOT_IN_BUCKET)") != std::string::npos);

	// the lane arithmetic of the append (prefix rank, first-lane broadcast, the pending-bucket loop) lives only in the header
	for (const std::string* kernelText : { &particlesText, &cullText })
	{
		CHECK(kernelText->find("WavePrefixCountBits") == std::string::npos);
		CHECK(kernelText->find("WaveReadLaneFirst") == std::string::npos);
		CHECK(kernelText->find("WaveActiveAnyTrue") == std::string::npos);
	}

	CHECK(appendText.find("WavePrefixCountBits") != std::string::npos);
	CHECK(appendText.find("WaveReadLaneFirst") != std::string::npos);
	CHECK(appendText.find("WaveActiveAnyTrue") != std::string::npos);
}
