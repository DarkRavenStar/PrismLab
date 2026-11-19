// source/render/GraphMaterialPipelines.h
// The GPU objects a node-graph material draws with in the model viewer, and the rule for replacing them when the graph is
// edited: the new set is built beside the one in use and replaces it only when every object of it exists, so a failed
// rebuild leaves the last good material on screen. A failed shader blob is remembered by its hash, so the same failure is not
// rebuilt every frame.
//
// The swap decision is a pure function over handles (no device calls), so it is tested without a GPU; ModelViewer.cpp
// creates the candidate objects and destroys whatever the swap retires.
#pragma once

#include <core/BasicTypes.h>

#include "Device.h"

namespace render
{
struct GraphMaterialPipelines
{
    ShaderHandle m_FragmentShader;
    GraphicsPipelineHandle m_Pipeline;  // back faces culled
    GraphicsPipelineHandle m_PipelineBothSides;  // for double-sided materials
    u64 m_BlobHash = 0;  // the compiled shader blob these objects were built from
};

// Every object of the set exists.
bool IsComplete(const GraphMaterialPipelines& pipelines);

// Whether a compiled blob is worth building pipelines for: not when the complete set in use was built from it, and not when
// building from it failed before (`failedBlobHash`).
bool ShouldBuildGraphMaterialPipelines(const GraphMaterialPipelines& current, u64 failedBlobHash, u64 blobHash);

// Settles a freshly built `candidate`. Complete: it becomes `current`, the previous set goes to `retired`, and the failure
// record is cleared; returns true. Incomplete: `current` stays, the candidate's partial objects go to `retired`, and its blob
// hash goes to `failedBlobHash`; returns false. The caller destroys every valid handle in `retired`.
bool SwapGraphMaterialPipelines(
    GraphMaterialPipelines& current,
    const GraphMaterialPipelines& candidate,
    u64& failedBlobHash,
    GraphMaterialPipelines& retired
);
}  // namespace render
