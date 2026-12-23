// Source/Render/Tests/ModelViewerNullDeviceTests.cpp
// Host-free tests of ModelViewer entry points on a viewer without a render device (default-constructed or destroyed).

#include <cstring>
#include <vector>

#include "doctest/doctest.h"

#include "Render/ModelViewer.h"

namespace
{
	// Minimal grid dimensions so MakeMaterialGridModel produces a non-empty instance list.
	constexpr u32 MINIMAL_GRID_COLUMNS = 1;
	constexpr u32 MINIMAL_GRID_ROWS = 1;

	// The shader directory inside an app package, which only SDL's file functions can read.
	constexpr const char* PACKAGED_SHADER_DIRECTORY = "assets://shaders";

	// Stands for the reader of the compiled shaders: it has PBRLighting.hlsli of the packaged directory and nothing else.
	bool ReadFromPackage(const char* directory, const char* fileName, std::vector<u8>& out)
	{
		const bool isPackagedDirectory = std::strcmp(directory, PACKAGED_SHADER_DIRECTORY) == 0;
		const bool isLightingFile = std::strcmp(fileName, "PBRLighting.hlsli") == 0;

		if (!isPackagedDirectory)
		{
			return false;
		}

		if (!isLightingFile)
		{
			return false;
		}

		out = { 'l', 'i', 't' };

		return true;
	}
} // namespace

TEST_CASE("ModelViewerReadsPBRLightingWithTheShaderFileReader")
{
	render::ModelViewer viewer;
	viewer.m_ShaderDirectory = PACKAGED_SHADER_DIRECTORY;

	CHECK(render::LoadViewerLightingText(viewer, ReadFromPackage));
	CHECK(viewer.m_PBRLightingText == "lit");
}

TEST_CASE("NullDeviceModelViewerRejectsDeviceEntryPoints")
{
	render::ModelViewer viewer;
	const u64 revisionBefore = viewer.m_ContentRevision;
	const render::ModelAsset model = render::MakeMaterialGridModel(MINIMAL_GRID_COLUMNS, MINIMAL_GRID_ROWS);
	const render::BakedIBL environment;

	// Upload entry points must refuse a viewer with no device instead of dereferencing m_Device.
	CHECK(!render::ViewerSetModel(viewer, model));
	CHECK(viewer.m_ContentRevision == revisionBefore);

	CHECK(!render::ViewerSetEnvironment(viewer, environment));
	CHECK(viewer.m_ContentRevision == revisionBefore);

	// Shadow resize, graph poll and render follow the same null-device contract.
	render::ShadowSettings resizedShadow = viewer.m_Shadow;
	resizedShadow.m_Resolution = render::MIN_VIEWER_SHADOW_RESOLUTION;
	CHECK(!render::ViewerSetShadowSettings(viewer, resizedShadow));
	CHECK(render::ViewerPollGraphMaterial(viewer) == render::MaterialProgramState::EMPTY);
	CHECK(!render::ViewerRender(viewer, render::ViewerCamera{}, nullptr));
}
