// source/editor/NodeSettings.h
// Per-node settings shown by the reflection-driven inspector. Tagged for tools/metagen (engine/reflect): the inspector
// walks the generated field table, so a new field here appears in the inspector without touching the panel code.
// Attributes read by NodeSettingsInspector.cpp: min, max, step (drag speed), tooltip; `ui.drag` marks a number as a drag field.
#pragma once

#include "core/BasicTypes.h"
#include "reflect/MetaTags.h"

namespace editor
{
META_STRUCT(inspect)
struct NodeSettings
{
    META_PROPERTY(tooltip = "Show a thumbnail of the result inside the card")
    bool m_ShowThumbnail = false;

    META_PROPERTY(tooltip = "Pass the first input through without evaluating this node")
    bool m_IsBypassed = false;

    META_PROPERTY(tooltip = "Show only the header of the card")
    bool m_IsCollapsed = false;

    META_PROPERTY(tooltip = "The viewport and the preview show the result of this node")
    bool m_IsActive = false;

    META_PROPERTY(ui.drag, min = 160.0f, max = 480.0f, step = 1.0f, tooltip = "Card width in canvas units")
    f32 m_Width = 240.0f;
};
}  // namespace editor
