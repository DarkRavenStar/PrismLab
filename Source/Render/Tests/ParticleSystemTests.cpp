// Source/Render/Tests/ParticleSystemTests.cpp
// Host-free tests of the particle system's own state: no device, no kernel runs.
//   - the first step counts only when its frame reached the GPU: after a failed submit the next step clears again.

#include "doctest/doctest.h"

#include "Render/ParticleSystem.h"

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
