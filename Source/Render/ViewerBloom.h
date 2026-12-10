// Source/Render/ViewerBloom.h
// Settings of the model viewer's HDR bloom (ModelViewer.h, Shaders/Post.hlsl). Host-free, so the inspector can reflect them.

#pragma once

#include "Core/BasicTypes.h"
#include "Reflect/MetaTags.h"

namespace render
{
	// the half size level and up to five more halvings
	inline constexpr u32 VIEWER_MAX_BLOOM_LEVELS = 6;

	// HDR bloom, added to the scene before exposure and tone mapping: bright light (above the threshold, in exposed linear units
	// where 1 is what the tone curve starts to compress) is blurred over a chain of halved levels and added back.
	META_STRUCT(inspect)
	struct ViewerBloomSettings
	{
		bool m_IsEnabled = true;

		META_PROPERTY
		(
			ui.drag,
			min = 0.0f,
			max = 64.0f,
			step = 0.05f,
			tooltip = "Exposed light below this (less the knee) does not bloom"
		)
		f32 m_Threshold = 1.0f;

		META_PROPERTY
		(
			ui.drag,
			min = 0.01f,
			max = 16.0f,
			step = 0.05f,
			tooltip = "Width of the soft ramp that starts at threshold - knee"
		)
		f32 m_Knee = 0.5f;

		META_PROPERTY
		(
			ui.drag,
			min = 0.0f,
			max = 4.0f,
			step = 0.005f,
			tooltip = "Share of the blurred light added to the picture"
		)
		f32 m_Intensity = 0.08f;

		META_PROPERTY
		(
			ui.drag,
			min = 0.0f,
			max = 1.0f,
			step = 0.01f,
			tooltip = "How much of each coarser level reaches the finer one: wider glow when higher"
		)
		f32 m_Scatter = 0.75f;

		META_PROPERTY
		(
			min = 1,
			max = 6,
			tooltip = "Halved levels of the blur; fewer when the picture is too small"
		)
		u32 m_LevelCount = 5;
	};
} // namespace render
