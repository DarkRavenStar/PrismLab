// engine/ui/include/ui/UiReflection.h
// Adds the reflected types of engine::ui (CanvasStats) and engine::ui_text (FontSettings, TextStyle) to the application's registry.
// Call once at start-up, before FinalizeRegistry, like the other modules' Register functions.
// Only built with the metagen build (the target defines nothing otherwise and this function is not declared in a cross build).
//
// USAGE:   reflect::Registry registry = reflect::MakeRegistry();  ui::RegisterUiReflection(registry);  reflect::FinalizeRegistry(registry, &errors);
#pragma once

#include <reflect/Registry.h>

namespace ui
{
// True when the types were added; false in a build without host metagen output.
bool RegisterUiReflection(reflect::Registry& registry);
}  // namespace ui
