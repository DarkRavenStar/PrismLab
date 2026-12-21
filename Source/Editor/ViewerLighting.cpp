// Source/Editor/ViewerLighting.cpp

#include "Editor/ViewerLighting.h"

namespace editor
{
	void BakeViewerLighting(const render::EnvironmentCube& cube, jobs::JobSystem* jobs, render::BakedIBL& lighting)
	{
		render::BuildIBL(cube, render::IBLDesc{}, lighting, jobs);
	}
} // namespace editor
