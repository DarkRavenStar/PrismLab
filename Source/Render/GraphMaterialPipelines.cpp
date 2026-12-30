// Source/Render/GraphMaterialPipelines.cpp

#include "GraphMaterialPipelines.h"

namespace render
{
	bool IsComplete(const GraphMaterialPipelines& pipelines)
	{
		const bool isShaderNull = core::IsNullHandle(pipelines.m_FragmentShader);
		const bool isPipelineNull = core::IsNullHandle(pipelines.m_Pipeline);

		return !isShaderNull && !isPipelineNull;
	}

	bool SwapGraphMaterialPipelines
	(
		GraphMaterialPipelines& current,
		const GraphMaterialPipelines& candidate,
		GraphMaterialPipelines& retired
	)
	{
		if (!IsComplete(candidate))
		{
			retired = candidate;

			return false;
		}

		retired = current;
		current = candidate;

		return true;
	}
}  // namespace render
