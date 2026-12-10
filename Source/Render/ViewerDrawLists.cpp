// Source/Render/ViewerDrawLists.cpp
// The model viewer's draw lists of one frame; see ViewerDrawLists.h.
#include "ViewerDrawLists.h"

#include <algorithm>

namespace render
{
	namespace
	{
		// How far outside the sphere a draw may reach, as a part of the model's radius, and still count as inside: the model's
		// sphere and a draw's sphere come from separate float calculations, so an unmoved draw can miss by a rounding error.
		constexpr f32 BOUNDS_RELATIVE_TOLERANCE = 1e-5f;
		// ViewerBatchItem::m_KeyFlags of a shadow caster drawn with the alpha test
		constexpr u32 SHADOW_KEY_MASKED = 1;

		bool HasSameKey(const ViewerBatchItem& a, const ViewerBatchItem& b)
		{
			return a.m_KeyFlags == b.m_KeyFlags && a.m_Material == b.m_Material &&
				a.m_FirstIndex == b.m_FirstIndex && a.m_IndexCount == b.m_IndexCount &&
				a.m_BaseVertex == b.m_BaseVertex;
		}

		// Key first, then the position in the list: a total order, so std::sort (which takes no memory) gives the same result as
		// a stable sort, and the instances of a batch keep their list order.
		bool IsItemBefore(const ViewerBatchItem& a, const ViewerBatchItem& b)
		{
			if (a.m_KeyFlags != b.m_KeyFlags)
			{
				return a.m_KeyFlags < b.m_KeyFlags;
			}

			if (a.m_Material != b.m_Material)
			{
				return a.m_Material < b.m_Material;
			}

			if (a.m_FirstIndex != b.m_FirstIndex)
			{
				return a.m_FirstIndex < b.m_FirstIndex;
			}

			if (a.m_IndexCount != b.m_IndexCount)
			{
				return a.m_IndexCount < b.m_IndexCount;
			}

			if (a.m_BaseVertex != b.m_BaseVertex)
			{
				return a.m_BaseVertex < b.m_BaseVertex;
			}

			return a.m_Position < b.m_Position;
		}

		ViewerPipelineVariant ChooseVariant(
			const ViewerDraw& draw,
			const ViewerMaterial& material,
			bool usesGraphMaterial
		)
		{
			// A graph material is single sided. A double-sided draw culls nothing, so its winding does not matter.
			if (!usesGraphMaterial && material.m_IsDoubleSided)
			{
				return ViewerPipelineVariant::DOUBLE_SIDED;
			}

			return core::LinearDeterminant(draw.m_WorldFromLocal) < 0.0f
				? ViewerPipelineVariant::MIRRORED
				: ViewerPipelineVariant::SINGLE_SIDED;
		}

		// The camera passes' item of a listed draw, at `position` in its list.
		ViewerBatchItem MakeCameraItem(
			const ViewerDrawLists& lists,
			std::span<const ViewerDraw> draws,
			std::span<const ViewerMaterial> materials,
			bool usesGraphMaterial,
			u32 drawIndex,
			u32 position
		)
		{
			const ViewerDraw& draw = draws[drawIndex];
			const ViewerMaterial& material = materials[draw.m_Material];
			const bool hasRanges = lists.m_DrawRanges.size() == draws.size();
			const ViewerIndexRange range = hasRanges
				? lists.m_DrawRanges[drawIndex]
				: ViewerIndexRange{ .m_FirstIndex = draw.m_FirstIndex,
									.m_IndexCount = draw.m_IndexCount };

			return
			{
				.m_KeyFlags = static_cast<u32>(ChooseVariant(draw, material, usesGraphMaterial)),
				.m_Material = usesGraphMaterial ? 0u : draw.m_Material,
				.m_FirstIndex = range.m_FirstIndex,
				.m_IndexCount = range.m_IndexCount,
				.m_BaseVertex = draw.m_BaseVertex,
				.m_Position = position,
				.m_Draw = drawIndex,
			};
		}

		// A new batch for the run of `items` that starts at `firstItem`. m_FirstInstance holds the item index until
		// WriteBatchInstances turns it into the instance index.
		ViewerDrawBatch StartBatch(
			const ViewerBatchItem& item,
			std::span<const ViewerDraw> draws,
			u32 firstItem,
			bool isShadow
		)
		{
			const ViewerPipelineVariant variant = isShadow
				? ViewerPipelineVariant::SINGLE_SIDED
				: static_cast<ViewerPipelineVariant>(item.m_KeyFlags);

			return
			{
				.m_FirstIndex = item.m_FirstIndex,
				.m_IndexCount = item.m_IndexCount,
				.m_BaseVertex = item.m_BaseVertex,
				.m_Material = draws[item.m_Draw].m_Material,
				.m_FirstInstance = firstItem,
				.m_InstanceCount = 1,
				.m_Order = item.m_Position,
				.m_Variant = variant,
				.m_IsMasked = isShadow && (item.m_KeyFlags & SHADOW_KEY_MASKED) != 0,
			};
		}

		// Sorts the items by key and makes one batch of every run of equal keys, in key order.
		void BatchSortedItems(
			std::vector<ViewerBatchItem>& items,
			std::span<const ViewerDraw> draws,
			bool isShadow,
			std::vector<ViewerDrawBatch>& batches
		)
		{
			std::sort(items.begin(), items.end(), IsItemBefore);
			for (u32 i = 0; i < items.size(); ++i)
			{
				if (i > 0 && HasSameKey(items[i - 1], items[i]))
				{
					++batches.back().m_InstanceCount;
					continue;
				}

				batches.push_back(StartBatch(items[i], draws, i, isShadow));
			}
		}

		// Appends the draw indices of every batch's items to the instance list, in batch order, and points each batch at them.
		void WriteBatchInstances(ViewerDrawLists& lists, std::vector<ViewerDrawBatch>& batches)
		{
			for (ViewerDrawBatch& batch : batches)
			{
				const u32 firstItem = batch.m_FirstInstance;
				batch.m_FirstInstance = static_cast<u32>(lists.m_InstanceIndices.size());
				for (u32 i = 0; i < batch.m_InstanceCount; ++i)
				{
					lists.m_InstanceIndices.push_back(lists.m_BatchScratch[firstItem + i].m_Draw);
				}
			}
		}
	}

	namespace
	{
		// The batches of a list that keeps its order (back to front): a draw joins the batch before it only with the same key.
		void BatchBackToFront(
			ViewerDrawLists& lists,
			std::span<const ViewerDraw> draws,
			std::span<const ViewerMaterial> materials,
			bool usesGraphMaterial,
			const std::vector<u32>& order,
			std::vector<ViewerDrawBatch>& batches
		)
		{
			lists.m_BatchScratch.clear();
			for (u32 position = 0; position < order.size(); ++position)
			{
				const ViewerBatchItem item = MakeCameraItem
				(
					lists,
					draws,
					materials,
					usesGraphMaterial,
					order[position],
					position
				);

				lists.m_BatchScratch.push_back(item);
				if (position > 0 && HasSameKey(lists.m_BatchScratch[position - 1], item))
				{
					++batches.back().m_InstanceCount;
					continue;
				}

				batches.push_back(StartBatch(item, draws, position, false));
			}

			WriteBatchInstances(lists, batches);
		}
	} // namespace

	core::Sphere GrowViewerBoundingSphere(
		core::Sphere modelSphere,
		std::span<const ViewerDraw> draws
	)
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
			grownSphere.m_Center =
				grownSphere.m_Center + offset * ((newRadius - grownSphere.m_Radius) / distance);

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
		lists.m_TransmissionDraws.clear();
		// Room for every draw in each list, so a later frame that lists more of them (a node shown again, the graph material
		// switched off) does not have to grow one.
		lists.m_OpaqueDraws.reserve(draws.size());
		lists.m_BlendDraws.reserve(draws.size());
		lists.m_TransmissionDraws.reserve(draws.size());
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

			if (frustum != nullptr &&
				!core::IsSphereInFrustum
				(
					*frustum,
					{ .m_Center = draw.m_WorldCenter,
					  .m_Radius = draw.m_LocalRadius * draw.m_WorldScale }
				))
			{
				continue;
			}

			const ViewerMaterial& material = materials[draw.m_Material];
			const bool isTransmissive = !usesGraphMaterial && material.m_IsTransmissive;
			const bool isBlended =
				!usesGraphMaterial && !isTransmissive && material.m_AlphaMode == AlphaMode::BLEND;
			std::vector<u32>& target = isBlended ? lists.m_BlendDraws : lists.m_OpaqueDraws;
			(isTransmissive ? lists.m_TransmissionDraws : target).push_back(i);
		}

		SortBackToFront(lists.m_BlendDraws, lists.m_DrawCenters, eye, lists.m_SortScratch);
		SortBackToFront(lists.m_TransmissionDraws, lists.m_DrawCenters, eye, lists.m_SortScratch);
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

	void BuildViewerDrawBatchesSystem(
		ViewerDrawLists& lists,
		std::span<const ViewerDraw> draws,
		std::span<const ViewerMaterial> materials,
		bool usesGraphMaterial,
		bool includesShadow
	)
	{
		lists.m_ShadowBatches.clear();
		lists.m_OpaqueBatches.clear();
		lists.m_BlendBatches.clear();
		lists.m_TransmissionBatches.clear();
		lists.m_InstanceIndices.clear();
		// Room for every draw in each pass's batches, and for every draw twice in the instances (once as a shadow caster, once
		// in a camera pass), so a later frame that batches less well does not have to grow a vector.
		lists.m_ShadowBatches.reserve(draws.size());
		lists.m_OpaqueBatches.reserve(draws.size());
		lists.m_BlendBatches.reserve(draws.size());
		lists.m_TransmissionBatches.reserve(draws.size());
		lists.m_InstanceIndices.reserve(draws.size() * 2);
		lists.m_BatchScratch.reserve(draws.size());

		// Shadow: the casters in model order, then grouped. Blended surfaces cast no shadow (the map only knows opaque and
		// alpha-tested geometry); the camera's frustum does not apply.
		if (includesShadow)
		{
			lists.m_BatchScratch.clear();
			for (u32 i = 0; i < draws.size(); ++i)
			{
				const ViewerDraw& draw = draws[i];
				if (!draw.m_IsVisible || draw.m_IndexCount == 0)
				{
					continue;
				}

				const AlphaMode alphaMode = materials[draw.m_Material].m_AlphaMode;
				if (alphaMode == AlphaMode::BLEND || materials[draw.m_Material].m_IsTransmissive)
				{
					continue;
				}

				const bool isMasked = alphaMode == AlphaMode::MASK;
				lists.m_BatchScratch.push_back({
					.m_KeyFlags = isMasked ? SHADOW_KEY_MASKED : 0u,
					.m_Material = isMasked ? draw.m_Material : 0u,
					.m_FirstIndex = draw.m_FirstIndex,
					.m_IndexCount = draw.m_IndexCount,
					.m_BaseVertex = draw.m_BaseVertex,
					.m_Position = i,
					.m_Draw = i,
				});
			}

			BatchSortedItems(lists.m_BatchScratch, draws, true, lists.m_ShadowBatches);
			WriteBatchInstances(lists, lists.m_ShadowBatches);
		}

		// Opaque: grouped, then the batches put back in the order of their nearest instance (the list is front to back, single
		// sided before double sided).
		lists.m_BatchScratch.clear();
		for (u32 position = 0; position < lists.m_OpaqueDraws.size(); ++position)
		{
			lists.m_BatchScratch.push_back(MakeCameraItem
			(
				lists,
				draws,
				materials,
				usesGraphMaterial,
				lists.m_OpaqueDraws[position],
				position
			));
		}

		BatchSortedItems(lists.m_BatchScratch, draws, false, lists.m_OpaqueBatches);
		std::sort
		(
			lists.m_OpaqueBatches.begin(),
			lists.m_OpaqueBatches.end(),
			[](const ViewerDrawBatch& a, const ViewerDrawBatch& b)
			{
				return a.m_Order < b.m_Order; // distinct: every position belongs to one batch
			}
		);

		WriteBatchInstances(lists, lists.m_OpaqueBatches);

		// Transmissive, then blended: back to front as listed; a draw joins the batch before it only when it has the same key.
		BatchBackToFront
		(
			lists,
			draws,
			materials,
			usesGraphMaterial,
			lists.m_TransmissionDraws,
			lists.m_TransmissionBatches
		);

		BatchBackToFront
		(
			lists,
			draws,
			materials,
			usesGraphMaterial,
			lists.m_BlendDraws,
			lists.m_BlendBatches
		);
	}
} // namespace render
