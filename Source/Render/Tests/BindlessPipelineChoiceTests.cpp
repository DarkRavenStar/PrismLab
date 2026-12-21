// Source/Render/Tests/BindlessPipelineChoiceTests.cpp
// Host-free tests of which bindless forward pipeline a frame binds (Renderer.h ChooseBindlessForwardPipeline) and of the two
// pipeline descriptions behind it. No device: the handles are made-up numbers that only have to differ and be non-null.

#include "doctest/doctest.h"

#include "Render/Renderer.h"

namespace
{
	constexpr render::GraphicsPipelineHandle FULL_PIPELINE = { .m_Index = 1, .m_Generation = 1 };
	constexpr render::GraphicsPipelineHandle NO_TANGENT_PIPELINE = { .m_Index = 2, .m_Generation = 1 };
	constexpr render::GraphicsPipelineHandle ENVIRONMENT_PIPELINE = { .m_Index = 3, .m_Generation = 1 };

	// a renderer that has all three pipelines and the given state of the material table
	void MakeRenderer(render::Renderer& renderer, bool hasNormalMaps, bool hasNoTangentPipeline)
	{
		renderer.m_BindlessPipeline = FULL_PIPELINE;
		renderer.m_BindlessNoTangentPipeline = hasNoTangentPipeline ? NO_TANGENT_PIPELINE : render::GraphicsPipelineHandle{};
		renderer.m_Environment.m_BindlessSurfacePipeline = ENVIRONMENT_PIPELINE;
		renderer.m_HasNormalMaps = hasNormalMaps;
	}
} // namespace

TEST_CASE("TangentlessPipelineIsChosenOnlyWithoutNormalMapsAndWithoutAnEnvironment")
{
	render::Renderer renderer;

	// no normal map: the tangent-less pipeline
	MakeRenderer(renderer, false, true);
	CHECK(render::ChooseBindlessForwardPipeline(renderer, false) == NO_TANGENT_PIPELINE);

	// one normal map anywhere in the table: the full pipeline for the whole frame
	MakeRenderer(renderer, true, true);
	CHECK(render::ChooseBindlessForwardPipeline(renderer, false) == FULL_PIPELINE);

	// no normal map but no tangent-less pipeline (blobs missing, creation failed): the full one draws
	MakeRenderer(renderer, false, false);
	CHECK(render::ChooseBindlessForwardPipeline(renderer, false) == FULL_PIPELINE);

	// an environment keeps its own surface pipeline, with or without normal maps
	MakeRenderer(renderer, false, true);
	CHECK(render::ChooseBindlessForwardPipeline(renderer, true) == ENVIRONMENT_PIPELINE);
	MakeRenderer(renderer, true, true);
	CHECK(render::ChooseBindlessForwardPipeline(renderer, true) == ENVIRONMENT_PIPELINE);
}

TEST_CASE("TangentlessRendererStartsWithTheFullPipeline")
{
	// before the first material upload nothing is known about the table: the tangent stays
	render::Renderer renderer;
	renderer.m_BindlessPipeline = FULL_PIPELINE;
	renderer.m_BindlessNoTangentPipeline = NO_TANGENT_PIPELINE;
	CHECK(renderer.m_HasNormalMaps);
	CHECK(render::ChooseBindlessForwardPipeline(renderer, false) == FULL_PIPELINE);
}

TEST_CASE("TangentlessPipelineHasNoTangentAttribute")
{
	// the descriptions need no shader: the vertex layout is the whole difference of the bindless pipelines
	const render::GraphicsPipelineDesc plain = render::MakeForwardPipelineDesc({}, {});
	const render::GraphicsPipelineDesc full = render::MakeBindlessForwardPipelineDesc({}, {});
	const render::GraphicsPipelineDesc tangentless = render::MakeBindlessNoTangentPipelineDesc({}, {});
	CHECK(full.m_AttributeCount == plain.m_AttributeCount + 1);
	CHECK(full.m_IsBindless);

	// the description CreateBindlessNoTangentPipeline builds: the bindless layout and no tangent attribute
	CHECK(tangentless.m_IsBindless);
	CHECK(tangentless.m_AttributeCount == plain.m_AttributeCount);

	for (u32 i = 0; i < tangentless.m_AttributeCount; ++i)
	{
		CHECK(tangentless.m_Attributes[i].m_Location != 4);
	}
}
