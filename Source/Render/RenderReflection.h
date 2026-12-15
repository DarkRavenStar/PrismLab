// Source/Render/RenderReflection.h
// Adds the renderer's reflected types (light and shadow settings, FrameStats, FrameGraphStats, StressDesc) to the
// application's registry. The application calls it once at start-up, before FinalizeRegistry.

#pragma once

namespace reflect
{
	struct Registry;
} // namespace reflect

namespace render
{
	// The generated registration code is part of every build, so this cannot fail.
	void RegisterRenderReflection(reflect::Registry& registry);
} // namespace render
