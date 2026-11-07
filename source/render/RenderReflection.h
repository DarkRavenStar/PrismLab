// source/render/RenderReflection.h
// Adds the renderer's reflected types (light and shadow settings, FrameStats, FrameGraphStats, StressDesc) to the
// application's registry. The application calls it once at start-up, before FinalizeRegistry.
#pragma once

namespace reflect
{
struct Registry;
}  // namespace reflect

namespace render
{
// False when the build has no reflection (no host metagen, the Android cross build).
bool RegisterRenderReflection(reflect::Registry& registry);
}  // namespace render
