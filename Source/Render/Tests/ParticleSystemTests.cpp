// Source/Render/Tests/ParticleSystemTests.cpp
// Host-free tests of the particle system's own state: no device, no kernel runs.
//   - the first step counts only when its frame reached the GPU: after a failed submit the next step clears again.

#include <limits>

#include "doctest/doctest.h"

#include "Render/EnvironmentLighting.h"
#include "Render/ParticleSystem.h"
#include "Render/UI/MSDFTextRenderer.h"

namespace
{
	// The state a RecordParticles that recorded the first step leaves behind.
	render::ParticleSystem MakeSystemAfterFirstStep()
	{
		render::ParticleSystem system;
		system.m_Tick = 1;
		system.m_IsInitialized = true;

		return system;
	}
} // namespace

TEST_CASE("EnvironmentInverseFallsBackForNonFiniteMatrices")
{
	core::Mat4 invalid;
	invalid.m_Values[0] = std::numeric_limits<f32>::quiet_NaN();
	const core::Mat4 inverse = render::InvertMatrix(invalid);
	const core::Mat4 identity;

	for (u32 index = 0; index < 16; ++index)
	{
		CHECK(inverse.m_Values[index] == identity.m_Values[index]);
	}
}

TEST_CASE("RecordingAnUninitializedParticleSystemFails")
{
	render::ParticleSystem system;
	CHECK_FALSE(render::RecordParticles(system, 0.0f, false));
}

TEST_CASE("DrawingWithAnUninitializedTextRendererFails")
{
	render::MSDFTextRenderer renderer;
	const f32 clearColor[4] = {};
	CHECK_FALSE(render::DrawMSDFText(renderer, {}, clearColor, {}, {}, 1, 1));
}

TEST_CASE("ParticleCameraAxesStayValidAtThePoles")
{
	for (const f32 direction : { -1.0f, 1.0f })
	{
		core::Vec3 right;
		core::Vec3 up;
		render::ComputeCameraAxes
		(
			{},
			{
				.x = 0.0f,
				.y = direction,
				.z = 0.0f,
			},
			right,
			up
		);

		CHECK(core::Length(right) == doctest::Approx(1.0f));
		CHECK(core::Length(up) == doctest::Approx(1.0f));
		CHECK(core::Dot(right, up) == doctest::Approx(0.0f));
	}
}

TEST_CASE("AFirstParticleStepThatWasNotSubmittedIsRecordedAgain")
{
	render::ParticleSystem system = MakeSystemAfterFirstStep();
	render::NoteParticleFrameEnd(system, false);
	CHECK(system.m_Tick == 0);
	CHECK(!system.m_IsInitialized);
}

TEST_CASE("AFailedSubmitAfterTheFirstStepReachedTheGpuKeepsTheParticles")
{
	render::ParticleSystem system = MakeSystemAfterFirstStep();
	render::NoteParticleFrameEnd(system, true);
	system.m_Tick = 2;
	render::NoteParticleFrameEnd(system, false);
	CHECK(system.m_Tick == 2);
	CHECK(system.m_IsInitialized);
}

TEST_CASE("AFrameWithoutAParticleStepDoesNotCountAsTheFirstStep")
{
	render::ParticleSystem system;
	render::NoteParticleFrameEnd(system, true);
	system = MakeSystemAfterFirstStep();
	render::NoteParticleFrameEnd(system, false);
	CHECK(system.m_Tick == 0);
}
