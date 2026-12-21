// Source/Editor/Tests/ViewerLightingTests.cpp

#include <cstring>

#include "doctest/doctest.h"

#include "Editor/ViewerLighting.h"

namespace
{
	constexpr u32 TEST_CUBE_SIZE = 32;
	constexpr u32 TEST_WORKER_COUNT = 2;

	render::EnvironmentCube MakeSkyCube()
	{
		render::EnvironmentCube cube;
		render::RenderSkyToCube(render::SkyDesc{}, TEST_CUBE_SIZE, cube);

		return cube;
	}

	bool IsSameLighting(const render::BakedIBL& left, const render::BakedIBL& right)
	{
		return std::memcmp(left.m_ShIrradiance, right.m_ShIrradiance, sizeof(left.m_ShIrradiance)) == 0 &&
			left.m_SpecularSize == right.m_SpecularSize &&
			left.m_SpecularMipCount == right.m_SpecularMipCount &&
			left.m_PrefilteredSpecular == right.m_PrefilteredSpecular &&
			left.m_LutSize == right.m_LutSize &&
			left.m_BrdfLut == right.m_BrdfLut;
	}
} // namespace

TEST_CASE("the viewer lighting bake runs on the job system it is given")
{
	const render::EnvironmentCube cube = MakeSkyCube();
	jobs::JobSystem system(TEST_WORKER_COUNT);
	const jobs::JobStats before = jobs::GetJobStats(system);
	render::BakedIBL lighting;
	editor::BakeViewerLighting(cube, &system, lighting);
	const jobs::JobStats after = jobs::GetJobStats(system);

	// BuildIBL loops with ParallelFor over the faces, the cube lines and the table rows: a bake that ignored the job
	// system (a reverted argument) would leave both counters where they were.
	CHECK(after.m_ParallelForCallCount > before.m_ParallelForCallCount);
	CHECK(after.m_ExecutedCount > before.m_ExecutedCount);
	CHECK(lighting.m_SpecularMipCount > 0);
}

TEST_CASE("the viewer lighting is the same bytes on one thread and on the job system")
{
	const render::EnvironmentCube cube = MakeSkyCube();
	jobs::JobSystem system(TEST_WORKER_COUNT);
	render::BakedIBL serial;
	render::BakedIBL parallel;
	editor::BakeViewerLighting(cube, nullptr, serial);
	editor::BakeViewerLighting(cube, &system, parallel);

	CHECK(IsSameLighting(serial, parallel));
	CHECK(!serial.m_PrefilteredSpecular.empty());
}

TEST_CASE("the viewer lighting bake without a job system leaves a job system untouched")
{
	const render::EnvironmentCube cube = MakeSkyCube();
	jobs::JobSystem system(TEST_WORKER_COUNT);
	const jobs::JobStats before = jobs::GetJobStats(system);
	render::BakedIBL lighting;
	editor::BakeViewerLighting(cube, nullptr, lighting);
	const jobs::JobStats after = jobs::GetJobStats(system);

	CHECK(after.m_ParallelForCallCount == before.m_ParallelForCallCount);
}
