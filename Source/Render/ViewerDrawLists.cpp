// Source/Render/ViewerDrawLists.cpp
// The model viewer's draw lists of one frame; see ViewerDrawLists.h.
#include "ViewerDrawLists.h"

namespace render
{
	namespace
	{
		// How far outside the sphere a draw may reach, as a part of the model's radius, and still count as inside: the model's
		// sphere and a draw's sphere come from separate float calculations, so an unmoved draw can miss by a rounding error.
		constexpr f32 BOUNDS_RELATIVE_TOLERANCE = 1e-5f;
	}

	core::Sphere GrowViewerBoundingSphere(core::Sphere modelSphere, std::span<const ViewerDraw> draws)
	{
		const f32 tolerance = modelSphere.m_Radius * BOUNDS_RELATIVE_TOLERANCE;
		core::Sphere grownSphere = modelSphere;
		for (const ViewerDraw& draw : draws)
		{
			if (!draw.m_IsVisible)
			{
				continue;
			}

			const f32 drawRadius = draw.m_LocalRadius * draw.m_WorldScale;
			const core::Vec3 offset = draw.m_WorldCenter - grownSphere.m_Center;
			const f32 distance = std::sqrt(core::Dot(offset, offset));
			if (distance + drawRadius <= grownSphere.m_Radius + tolerance)
			{
				continue;
			}

			// The draw holds the whole sphere: its own sphere is the answer. The formula below would leave part of it out.
			if (distance + grownSphere.m_Radius <= drawRadius)
			{
				grownSphere = { .m_Center = draw.m_WorldCenter, .m_Radius = drawRadius };
				continue;
			}

			// Neither holds the other, so the centres are apart (distance > 0): the smallest sphere around both.
			const f32 newRadius = (grownSphere.m_Radius + distance + drawRadius) * 0.5f;
			grownSphere.m_Center = grownSphere.m_Center + offset * ((newRadius - grownSphere.m_Radius) / distance);
			grownSphere.m_Radius = newRadius;
		}
		return grownSphere;
	}

	void BuildViewerDrawListsSystem(
		ViewerDrawLists& lists,
		std::span<const ViewerDraw> draws,
		std::span<const ViewerMaterial> materials,
		bool usesGraphMaterial,
		core::Vec3 eye,
		const core::Frustum* frustum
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
			if (frustum != nullptr && !core::IsSphereInFrustum
				(
					*frustum,
					{ draw.m_WorldCenter, draw.m_LocalRadius * draw.m_WorldScale }
				))
			{
				continue;
			}

			const bool isBlended = !usesGraphMaterial && materials[draw.m_Material].m_AlphaMode == AlphaMode::BLEND;
			(isBlended ? lists.m_BlendDraws : lists.m_OpaqueDraws).push_back(i);
		}

		SortBackToFront(lists.m_BlendDraws, lists.m_DrawCenters, eye, lists.m_SortScratch);
		SortFrontToBack(lists.m_OpaqueDraws, lists.m_DrawCenters, eye, lists.m_SortScratch);
		// A graph material draws every surface with one pipeline.
		if (usesGraphMaterial)
		{
			return;
		}

		// Single-sided draws before double-sided ones, each group still front to back: the two kinds of material have their own
		// pipeline, so the opaque pass changes it once at most.
		lists.m_SortScratch.clear();
		for (const bool isDoubleSided : { false, true })
		{
			for (const u32 drawIndex : lists.m_OpaqueDraws)
			{
				if (materials[draws[drawIndex].m_Material].m_IsDoubleSided == isDoubleSided)
				{
					lists.m_SortScratch.push_back(drawIndex);
				}
			}
		}
		lists.m_OpaqueDraws.swap(lists.m_SortScratch);
	}
} // namespace render
