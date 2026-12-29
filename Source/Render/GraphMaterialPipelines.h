// Source/Render/GraphMaterialPipelines.h
// The GPU objects a node-graph material draws with in the model viewer, and how they are replaced when the graph is edited.
//
// Replacing them:
//   - The new set is built beside the one in use.
//   - It replaces that one only when every object of it exists.
//   - So a failed rebuild leaves the last good material on screen.
//   - Which compiled shader is worth building, also after a failed build, is the compile step's decision.
//     That step is in MaterialCompile.h.
//
// The swap decision:
//   - It is a pure function over handles (no device calls), so its test needs no GPU.
//   - ModelViewerGraphMaterial.cpp creates the candidate objects and destroys whatever the swap retires.

#pragma once

#include "Device.h"
#include "ModelMaterial.h" // AlphaMode

#include "Core/BasicTypes.h"

namespace render
{
	// ModelViewer keeps the pipelines for mirrored and for double-sided parts beside this set; they are built from its shader.
	struct GraphMaterialPipelines
	{
		ShaderHandle m_FragmentShader;
		GraphicsPipelineHandle m_Pipeline; // back faces culled
		u64 m_BlobHash = 0; // the compiled shader blob these objects were built from
		AlphaMode m_AlphaMode = AlphaMode::OPAQUE_SURFACE; // BLEND: blended, drawn back to front, depth written
	};

	// Every object of the set exists.
	bool IsComplete(const GraphMaterialPipelines& pipelines);

	// Settles a freshly built `candidate`. Complete: it becomes `current` and the previous set goes to `retired`;
	// returns true. Incomplete: `current` stays and the candidate's partial objects go to `retired`; returns false. The
	// caller destroys every valid handle in `retired`.
	bool SwapGraphMaterialPipelines
	(
		GraphMaterialPipelines& current,
		const GraphMaterialPipelines& candidate,
		GraphMaterialPipelines& retired
	);
} // namespace render
