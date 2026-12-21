// Source/Render/Tests/ModelViewerNullDeviceTests.cpp
// Host-free tests of ModelViewer entry points on a viewer without a render device (default-constructed or destroyed).

#include "doctest/doctest.h"

#include "Render/ModelViewer.h"

namespace
{
	// Minimal grid dimensions so MakeMaterialGridModel produces a non-empty instance list.
	constexpr u32 MINIMAL_GRID_COLUMNS = 1;
	constexpr u32 MINIMAL_GRID_ROWS = 1;
} // namespace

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
