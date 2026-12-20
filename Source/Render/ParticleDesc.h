// Source/Render/ParticleDesc.h
// The settings of the GPU particle system (ParticleSystem.h), kept apart from the Device types so the host-free render core can
// reflect them: the inspector, JSON and the command line see the struct, the showcase fills it. Vectors are f32[3] (not
// core::Vec3) for metagen.

#pragma once

#include "Core/BasicTypes.h"
#include "Reflect/MetaTags.h"

namespace render
{
	META_STRUCT(inspect)

	struct ParticleDesc
	{
		// max = MAX_PARTICLES of ParticleSystem.cpp (static_assert there), the same 65535 groups as MAX_CULL_ROWS
		META_PROPERTY(min = 1, max = 4194240, tooltip = "Particles in the pool")
		u32 m_Capacity = 65536;

		META_PROPERTY(ui.drag, step = 0.05f, tooltip = "World position the particles spawn around")
		f32 m_EmitterPosition[3] = { 0.0f, 0.0f, 0.0f };

		META_PROPERTY(ui.drag, min = 0.0f, step = 0.05f, tooltip = "Radius of the spawn volume, world units")
		f32 m_SpawnRadius = 2.0f;

		META_PROPERTY(ui.drag, step = 0.05f, tooltip = "Acceleration, world units per second squared")
		f32 m_Gravity[3] = { 0.0f, -4.0f, 0.0f };

		META_PROPERTY(ui.drag, min = 0.0f, step = 0.05f, tooltip = "Mean lifetime in seconds")
		f32 m_Lifetime = 3.0f;

		META_PROPERTY(ui.drag, min = 0.0f, step = 0.05f, tooltip = "Mean launch speed")
		f32 m_Speed = 6.0f;

		META_PROPERTY
		(
			ui.drag,
			min = 0.0f,
			max = 1.0f,
			step = 0.01f,
			tooltip = "Per step, for a dead particle: sets the steady-state share of live ones"
		)
		f32 m_RespawnProbability = 0.15f;

		META_PROPERTY(ui.drag, step = 0.5f, tooltip = "Particles that fall below this height die")
		f32 m_FloorHeight = -1e9f;

		META_PROPERTY(ui.drag, min = 0.0f, step = 0.005f, tooltip = "Half edge of a quad, world units")
		f32 m_HalfSize = 0.05f;
	};
} // namespace render
