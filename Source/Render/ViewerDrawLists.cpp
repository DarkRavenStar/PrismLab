// Source/Render/ViewerDrawLists.cpp
// The model viewer's draw lists of one frame; see ViewerDrawLists.h.
#include "ViewerDrawLists.h"

namespace render
{
	void BuildViewerDrawListsSystem(
		ViewerDrawLists& lists,
		std::span<const ViewerDraw> draws,
		std::span<const ViewerMaterial> materials,
		bool usesGraphMaterial,
		core::Vec3 eye
	)
	{
		lists.m_OpaqueDraws.clear();
		lists.m_BlendDraws.clear();
		// Room for every draw in each list, so a later frame that lists more of them (a node shown again, the graph material
		// switched off) does not have to grow one.
		lists.m_OpaqueDraws.reserve(draws.size());
		lists.m_BlendDraws.reserve(draws.size());
		lists.m_SortScratch.reserve(draws.size());
		lists.m_DrawCenters.resize(draws.size());
		for (u32 i = 0; i < draws.size(); ++i)
		{
			const ViewerDraw& draw = draws[i];
			lists.m_DrawCenters[i] = draw.m_WorldCenter;
			if (!draw.m_IsVisible || draw.m_IndexCount == 0)
			{
				continue;
			}

			const bool isBlended = !usesGraphMaterial && materials[draw.m_Material].m_AlphaMode == AlphaMode::BLEND;
			(isBlended ? lists.m_BlendDraws : lists.m_OpaqueDraws).push_back(i);
		}

		SortBackToFront(lists.m_BlendDraws, lists.m_DrawCenters, eye, lists.m_SortScratch);
	}
} // namespace render
