// Source/Editor/ViewerLighting.h
// The image based lighting of the Model Viewer panel, baked on the CPU from an environment cube.

#pragma once

#include "Jobs/JobSystem.h"
#include "Render/IBL.h"

namespace editor
{
	// Bakes the viewer's lighting (the defaults of render::IBLDesc) from `cube`. With `jobs` the bake runs on the job system,
	// which is several times faster than one thread (Docs/Modules/Render.md, "PBR model viewer"); nullptr bakes on the
	// calling thread. Both give the same bytes.
	void BakeViewerLighting(const render::EnvironmentCube& cube, jobs::JobSystem* jobs, render::BakedIBL& lighting);
} // namespace editor
