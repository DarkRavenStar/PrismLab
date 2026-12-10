// Source/Editor/NodeSettings.h
// Per-node settings shown by the reflection-driven inspector. Tagged for Tools/Metagen (Source/Reflect): the inspector
// walks the generated field table, so a new field here appears in the inspector without touching the panel code.
// Attributes read by NodeSettingsInspector.cpp: min, max, step (drag speed), tooltip; `ui.drag` marks a number as a drag field.

#pragma once

#include "Core/BasicTypes.h"
#include "Reflect/MetaTags.h"

namespace editor
{
	META_STRUCT(inspect)
	struct NodeSettings
	{
		META_PROPERTY(tooltip = "Show a thumbnail of the result inside the card")
		bool m_ShowThumbnail = false;

		META_PROPERTY
		(
			tooltip =
				"Bypass the node: the card is dimmed and the compiled material passes its matching input through (M)"
		)
		bool m_IsBypassed = false;

		META_PROPERTY(tooltip = "Show only the header of the card")
		bool m_IsCollapsed = false;

		META_PROPERTY
		(
			tooltip =
				"Make this the preview node, one at a time (Ctrl+Shift+click). Only the plain Viewport placeholder follows it"
		)
		bool m_IsActive = false;

		META_PROPERTY
		(
			ui.drag,
			min = 160.0f,
			max = 480.0f,
			step = 1.0f,
			tooltip = "Card width in canvas units"
		)
		f32 m_Width = 240.0f;
	};
} // namespace editor
