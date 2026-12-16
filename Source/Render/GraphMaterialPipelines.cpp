// Source/Render/GraphMaterialPipelines.cpp

#include "GraphMaterialPipelines.h"

namespace render
{
	bool IsComplete(const GraphMaterialPipelines& pipelines)
	{
		return !core::IsNullHandle(pipelines.m_FragmentShader) &&
			!core::IsNullHandle(pipelines.m_Pipeline) &&
			!core::IsNullHandle(pipelines.m_PipelineBothSides);
	}

	bool SwapGraphMaterialPipelines(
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
