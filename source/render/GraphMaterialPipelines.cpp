// source/render/GraphMaterialPipelines.cpp
#include "GraphMaterialPipelines.h"

namespace render
{
bool IsComplete(const GraphMaterialPipelines& pipelines)
{
    return !core::IsNullHandle(pipelines.m_FragmentShader) && !core::IsNullHandle(pipelines.m_Pipeline) &&
           !core::IsNullHandle(pipelines.m_PipelineBothSides);
}

bool ShouldBuildGraphMaterialPipelines(const GraphMaterialPipelines& current, u64 failedBlobHash, u64 blobHash)
{
    if (IsComplete(current) && current.m_BlobHash == blobHash)
    {
        return false;  // already drawing with it
    }
    return blobHash != failedBlobHash;
}

bool SwapGraphMaterialPipelines(
    GraphMaterialPipelines& current,
    const GraphMaterialPipelines& candidate,
    u64& failedBlobHash,
    GraphMaterialPipelines& retired
)
{
    if (!IsComplete(candidate))
    {
        retired = candidate;
        failedBlobHash = candidate.m_BlobHash;
        return false;
    }
    retired = current;
    current = candidate;
    failedBlobHash = 0;
    return true;
}
}  // namespace render
