// Source/UI/UIReflection.h
// Adds the reflected types of engine::ui (CanvasStats) and engine::ui_text (FontSettings, TextStyle) to the application's registry.
// Call once at start-up, before FinalizeRegistry, like the other modules' Register functions.
//
// USAGE:   reflect::Registry registry = reflect::MakeRegistry();  ui::RegisterUIReflection(registry);  reflect::FinalizeRegistry(registry, &errors);

#pragma once

#include "Reflect/Registry.h"

namespace ui
{
	// Always true: the generated registration code is part of every build.
	bool RegisterUIReflection(reflect::Registry& registry);
} // namespace ui
