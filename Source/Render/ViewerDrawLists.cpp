// Source/Render/ViewerDrawLists.cpp
// The model viewer's draw lists of one frame; see ViewerDrawLists.h.

#include "ViewerDrawLists.h"

#include <algorithm>
#include <bit>
#include <limits>

#include "Core/RadixSort.h"
#include "Profile/Profile.h"

namespace
{

	// How far outside the sphere a draw may reach, as a part of the model's radius, and still count as inside: the model's
	// sphere and a draw's sphere come from separate float calculations, so an unmoved draw can miss by a rounding error.
	constexpr f32 BOUNDS_RELATIVE_TOLERANCE = 1e-5f;
	// ViewerBatchItem::m_KeyFlags of a shadow caster drawn with the alpha test
	constexpr u32 SHADOW_KEY_MASKED = 1;
	// ViewerBatchItem::m_KeyFlags of an opaque-pass draw: the ViewerPipelineVariant in the low two bits, then the bit of an
	// alpha-masked material (drawn with the pipelines of the pixel shader that has the alpha test)
	constexpr u32 CAMERA_KEY_VARIANT_MASK = 3;
	constexpr u32 CAMERA_KEY_MASKED = 4;

	bool HasSameKey(const render::ViewerBatchItem& a, const render::ViewerBatchItem& b)
	{
		return a.m_KeyFlags == b.m_KeyFlags &&
			a.m_Material == b.m_Material &&
			a.m_FirstIndex == b.m_FirstIndex &&
			a.m_IndexCount == b.m_IndexCount &&
			a.m_BaseVertex == b.m_BaseVertex;
	}

	// Below this many items std::sort is used: it needs no key buffers, and at 50 items it takes as long as the radix sort
	// (ViewerPrepareBench, 100 draws).
	constexpr size_t BATCH_RADIX_MINIMUM = 128;
	// the batch key: the five fields of IsItemBefore, most significant first
	constexpr u32 BATCH_KEY_FIELD_COUNT = 5;
	constexpr u32 BATCH_KEY_BYTES = 20; // the five 32-bit fields unpacked
	constexpr u32 BYTES_PER_KEY_FIELD = 4;
	constexpr u32 BITS_PER_BYTE = 8;
	constexpr u32 BITS_PER_WORD = 64; // of each half of ViewerBatchSortKey
	constexpr u32 BYTES_PER_WORD = 8;
	constexpr u32 PACKED_KEY_BITS = 128;
	constexpr u32 SIGN_BIT = 0x80000000u;

	// Key first, then the position in the list: a total order, so std::sort (which takes no memory) gives the same result as
	// a stable sort, and the instances of a batch keep their list order.
	bool IsItemBefore(const render::ViewerBatchItem& a, const render::ViewerBatchItem& b)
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

	render::ViewerPipelineVariant ChooseVariant(const render::ViewerDraw& draw, const render::ViewerMaterial& material)
	{
		// A double-sided draw culls nothing, so its winding does not matter. A graph material replaces the look of the surface;
		// whether it has two sides stays the model's answer.
		if (material.m_IsDoubleSided)
		{
			return render::ViewerPipelineVariant::DOUBLE_SIDED;
		}

		return core::LinearDeterminant(draw.m_WorldFromLocal) < 0.0f
			? render::ViewerPipelineVariant::MIRRORED
			: render::ViewerPipelineVariant::SINGLE_SIDED;
	}

	// Whether a draw of the opaque pass needs the alpha test: an alpha-masked material of the model (a graph material draws
	// with its own pipelines; blended and transmissive draws are not in the opaque list).
	bool IsMaskedOpaqueDraw(const render::ViewerMaterial& material, bool usesGraphMaterial, bool isOpaquePass)
	{
		return isOpaquePass &&
			!usesGraphMaterial &&
			!material.m_IsTransmissive &&
			material.m_AlphaMode == render::AlphaMode::MASK;
	}

	// The camera passes' item of a listed draw, at `position` in its list.
	render::ViewerBatchItem MakeCameraItem
	(
		const render::ViewerDrawLists& lists,
		std::span<const render::ViewerDraw> draws,
		std::span<const render::ViewerMaterial> materials,
		bool usesGraphMaterial,
		bool isOpaquePass,
		u32 drawIndex,
		u32 position
	)
	{
		const render::ViewerDraw& draw = draws[drawIndex];
		const render::ViewerMaterial& material = materials[draw.m_Material];
		const bool hasRanges = lists.m_DrawRanges.size() == draws.size();
		const render::ViewerIndexRange range = hasRanges
			? lists.m_DrawRanges[drawIndex]
			: render::ViewerIndexRange
			{
				.m_FirstIndex = draw.m_FirstIndex,
				.m_IndexCount = draw.m_IndexCount,
			};

		return
		{
			.m_KeyFlags = static_cast<u32>(ChooseVariant(draw, material)) |
				(IsMaskedOpaqueDraw(material, usesGraphMaterial, isOpaquePass) ? CAMERA_KEY_MASKED : 0u),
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
	render::ViewerDrawBatch StartBatch
	(
		const render::ViewerBatchItem& item,
		std::span<const render::ViewerDraw> draws,
		u32 firstItem,
		bool isShadow
	)
	{
		const render::ViewerPipelineVariant variant = isShadow
			? render::ViewerPipelineVariant::SINGLE_SIDED
			: static_cast<render::ViewerPipelineVariant>(item.m_KeyFlags & CAMERA_KEY_VARIANT_MASK);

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
			.m_IsMasked = (item.m_KeyFlags & (isShadow ? SHADOW_KEY_MASKED : CAMERA_KEY_MASKED)) != 0,
		};
	}

	// The fields of the item's batch key as unsigned values, the most significant first: the fields of IsItemBefore. The base
	// vertex gets its sign bit flipped so that negative values order below positive ones.
	void GetBatchKeyFields(const render::ViewerBatchItem& item, u32 (&fields)[BATCH_KEY_FIELD_COUNT])
	{
		fields[0] = item.m_KeyFlags;
		fields[1] = item.m_Material;
		fields[2] = item.m_FirstIndex;
		fields[3] = item.m_IndexCount;
		fields[4] = static_cast<u32>(item.m_BaseVertex) ^ SIGN_BIT;
	}

	// Shifts `bits` (at most 32) new low bits holding `value` into the 128-bit key.
	void ShiftIntoKey(render::ViewerBatchSortKey& key, u32 bits, u32 value)
	{
		if (bits == 0)
		{
			return;
		}

		key.m_High = (key.m_High << bits) | (key.m_Low >> (BITS_PER_WORD - bits));
		key.m_Low = (key.m_Low << bits) | value;
	}

	// The fallback for keys that do not pack into 128 bits: a radix sort straight over the five fields, 20 bytes.
	void SortBatchItemsUnpacked(std::vector<render::ViewerBatchItem>& items, std::vector<render::ViewerBatchItem>& itemScratch)
	{
		itemScratch.resize(items.size());
		const render::ViewerBatchItem* sorted = core::RadixSortLsb
		(
			items.data(),
			itemScratch.data(),
			static_cast<u32>(items.size()),
			0,
			BATCH_KEY_BYTES,
			[](const render::ViewerBatchItem& item, u32 byte)
			{
				u32 fields[BATCH_KEY_FIELD_COUNT];
				GetBatchKeyFields(item, fields);

				return static_cast<u8>
				(
					fields[BATCH_KEY_FIELD_COUNT - 1 - byte / BYTES_PER_KEY_FIELD] >>
					((byte % BYTES_PER_KEY_FIELD) * BITS_PER_BYTE)
				);
			}
		);

		if (sorted != items.data())
		{
			items.swap(itemScratch);
		}
	}

	// The keys of a list whose fields fit in one 64-bit word: the fields from the top bit down, the item's index at the bottom.
	void PackSingleWordKeys
	(
		const std::vector<render::ViewerBatchItem>& items,
		const u32 minimums[BATCH_KEY_FIELD_COUNT],
		const u32 fieldBits[BATCH_KEY_FIELD_COUNT],
		u32 totalBits,
		render::ViewerBatchSortKey* keys
	)
	{
		const u32 count = static_cast<u32>(items.size());
		u32 fieldShifts[BATCH_KEY_FIELD_COUNT];
		u32 shift = totalBits;

		for (u32 field = 0; field < BATCH_KEY_FIELD_COUNT; ++field)
		{
			shift -= fieldBits[field];
			fieldShifts[field] = fieldBits[field] == 0 ? 0 : shift;
		}

		for (u32 i = 0; i < count; ++i)
		{
			u32 fields[BATCH_KEY_FIELD_COUNT];
			GetBatchKeyFields(items[i], fields);
			u64 low = i;

			for (u32 field = 0; field < BATCH_KEY_FIELD_COUNT; ++field)
			{
				low |= static_cast<u64>(fields[field] - minimums[field]) << fieldShifts[field];
			}

			keys[i] = { .m_Low = low, .m_High = 0 };
		}
	}

	// Sorts the items into IsItemBefore order. The callers fill `items` in m_Position order, so a stable sort by the key
	// alone gives that order. Each field is stored less its smallest value in as few bits as its range needs, the item's
	// index below them, in one 128-bit key; a stable LSD radix sort then runs only over the bytes that hold key bits (a
	// byte every key shares is skipped), and the items are gathered in key order. std::sort for short lists.
	void PackBatchKeys
	(
		const std::vector<render::ViewerBatchItem>& items,
		const u32 minimums[BATCH_KEY_FIELD_COUNT],
		const u32 fieldBits[BATCH_KEY_FIELD_COUNT],
		u32 indexBits,
		u32 totalBits,
		render::ViewerBatchSortKey* keys
	)
	{
		const u32 count = static_cast<u32>(items.size());

		if (totalBits <= BITS_PER_WORD)
		{
			PackSingleWordKeys(items, minimums, fieldBits, totalBits, keys);

			return;
		}

		for (u32 i = 0; i < count; ++i)
		{
			u32 fields[BATCH_KEY_FIELD_COUNT];
			GetBatchKeyFields(items[i], fields);
			render::ViewerBatchSortKey key;

			for (u32 field = 0; field < BATCH_KEY_FIELD_COUNT; ++field)
			{
				ShiftIntoKey(key, fieldBits[field], fields[field] - minimums[field]);
			}

			ShiftIntoKey(key, indexBits, i);
			keys[i] = key;
		}
	}

	void SortBatchItems
	(
		std::vector<render::ViewerBatchItem>& items,
		std::vector<render::ViewerBatchItem>& itemScratch,
		std::vector<render::ViewerBatchSortKey>& keyScratch
	)
	{
		const u32 count = static_cast<u32>(items.size());

		if (count < BATCH_RADIX_MINIMUM)
		{
			std::sort(items.begin(), items.end(), IsItemBefore);

			return;
		}

		u32 minimums[BATCH_KEY_FIELD_COUNT];
		u32 maximums[BATCH_KEY_FIELD_COUNT];
		GetBatchKeyFields(items[0], minimums);
		GetBatchKeyFields(items[0], maximums);

		for (const render::ViewerBatchItem& item : items)
		{
			u32 fields[BATCH_KEY_FIELD_COUNT];
			GetBatchKeyFields(item, fields);

			for (u32 field = 0; field < BATCH_KEY_FIELD_COUNT; ++field)
			{
				minimums[field] = std::min(minimums[field], fields[field]);
				maximums[field] = std::max(maximums[field], fields[field]);
			}
		}

		u32 fieldBits[BATCH_KEY_FIELD_COUNT];
		const u32 indexBits = static_cast<u32>(std::bit_width(count - 1));
		u32 totalBits = indexBits;

		for (u32 field = 0; field < BATCH_KEY_FIELD_COUNT; ++field)
		{
			fieldBits[field] = static_cast<u32>(std::bit_width(maximums[field] - minimums[field]));

			totalBits += fieldBits[field];
		}

		if (totalBits > PACKED_KEY_BITS)
		{
			SortBatchItemsUnpacked(items, itemScratch);

			return;
		}

		keyScratch.resize(static_cast<size_t>(count) * 2);
		render::ViewerBatchSortKey* keys = keyScratch.data();
		PackBatchKeys(items, minimums, fieldBits, indexBits, totalBits, keys);

		// The bytes below indexBits / 8 hold only index bits, which are already in order.
		const u32 firstByte = indexBits / BITS_PER_BYTE;
		const u32 endByte = (totalBits + BITS_PER_BYTE - 1) / BITS_PER_BYTE;
		const render::ViewerBatchSortKey* sorted = core::RadixSortLsb
		(
			keys,
			keys + count,
			count,
			firstByte,
			endByte - firstByte,
			[](const render::ViewerBatchSortKey& key, u32 byte)
			{
				return byte < BYTES_PER_WORD
					? static_cast<u8>(key.m_Low >> (byte * BITS_PER_BYTE))
					: static_cast<u8>(key.m_High >> ((byte - BYTES_PER_WORD) * BITS_PER_BYTE));
			}
		);

		const u64 indexMask = (u64{ 1 } << indexBits) - 1;
		itemScratch.resize(count);

		for (u32 i = 0; i < count; ++i)
		{
			itemScratch[i] = items[static_cast<size_t>(sorted[i].m_Low & indexMask)];
		}

		items.swap(itemScratch);
	}

	// Sorts the items by key and makes one batch of every run of equal keys, in key order.
	void BatchSortedItems
	(
		std::vector<render::ViewerBatchItem>& items,
		std::vector<render::ViewerBatchItem>& itemScratch,
		std::vector<render::ViewerBatchSortKey>& keyScratch,
		std::span<const render::ViewerDraw> draws,
		bool isShadow,
		std::vector<render::ViewerDrawBatch>& batches
	)
	{
		SortBatchItems(items, itemScratch, keyScratch);

		for (u32 i = 0; i < items.size(); ++i)
		{
			bool isSameKey = false;

			if (i > 0)
			{
				isSameKey = HasSameKey(items[i - 1], items[i]);
			}

			if (isSameKey)
			{
				++batches.back().m_InstanceCount;
				continue;
			}

			batches.push_back(StartBatch(items[i], draws, i, isShadow));
		}
	}

	// Appends the draw indices of every batch's items to the instance list, in batch order, and points each batch at them.
	void WriteBatchInstances(render::ViewerDrawLists& lists, std::vector<render::ViewerDrawBatch>& batches)
	{
		for (render::ViewerDrawBatch& batch : batches)
		{
			const u32 firstItem = batch.m_FirstInstance;
			batch.m_FirstInstance = static_cast<u32>(lists.m_InstanceIndices.size());

			for (u32 i = 0; i < batch.m_InstanceCount; ++i)
			{
				lists.m_InstanceIndices.push_back(lists.m_BatchScratch[firstItem + i].m_Draw);
			}
		}
	}
} // namespace

namespace
{
	// The batches of a list that keeps its order (back to front): a draw joins the batch before it only with the same key.
	void BatchBackToFront
	(
		render::ViewerDrawLists& lists,
		std::span<const render::ViewerDraw> draws,
		std::span<const render::ViewerMaterial> materials,
		bool usesGraphMaterial,
		const std::vector<u32>& order,
		std::vector<render::ViewerDrawBatch>& batches
	)
	{
		lists.m_BatchScratch.clear();

		for (u32 position = 0; position < order.size(); ++position)
		{
			const render::ViewerBatchItem item =
				MakeCameraItem(lists, draws, materials, usesGraphMaterial, false, order[position], position);

			lists.m_BatchScratch.push_back(item);

			bool isSameKey = false;

			if (position > 0)
			{
				isSameKey = HasSameKey(lists.m_BatchScratch[position - 1], item);
			}

			if (isSameKey)
			{
				++batches.back().m_InstanceCount;
				continue;
			}

			batches.push_back(StartBatch(item, draws, position, false));
		}

		WriteBatchInstances(lists, batches);
	}
} // namespace

namespace render
{
	core::Sphere GrowViewerBoundingSphere(core::Sphere modelSphere, std::span<const render::ViewerDraw> draws)
	{
		const f32 tolerance = modelSphere.m_Radius * BOUNDS_RELATIVE_TOLERANCE;
		core::Sphere grownSphere = modelSphere;

		for (const render::ViewerDraw& draw : draws)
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

	void BuildViewerDrawListsSystem
	(
		render::ViewerDrawLists& lists,
		std::span<const render::ViewerDraw> draws,
		std::span<const render::ViewerMaterial> materials,
		render::GraphMaterialUse graphMaterialUse,
		core::Vec3 eye,
		const core::Frustum* frustum
	)
	{
		const bool usesGraphMaterial = graphMaterialUse != render::GraphMaterialUse::NONE;
		const bool isGraphBlended = graphMaterialUse == render::GraphMaterialUse::BLENDED;
		lists.m_OpaqueDraws.clear();
		lists.m_BlendDraws.clear();
		lists.m_TransmissionDraws.clear();
		lists.m_SortScratch.clear(); // the double-sided opaque draws until they join m_OpaqueDraws
		// Room for every draw in each list, so a later frame that lists more of them (a node shown again, the graph material
		// switched off) does not have to grow one.
		lists.m_OpaqueDraws.reserve(draws.size());
		lists.m_BlendDraws.reserve(draws.size());
		lists.m_TransmissionDraws.reserve(draws.size());
		lists.m_SortScratch.reserve(draws.size());
		lists.m_DistanceSortScratch.reserve(draws.size() * 2);
		lists.m_DrawCenters.resize(draws.size());

		for (u32 i = 0; i < draws.size(); ++i)
		{
			const render::ViewerDraw& draw = draws[i];
			lists.m_DrawCenters[i] = draw.m_WorldCenter;

			if (!draw.m_IsVisible || draw.m_IndexCount == 0)
			{
				continue;
			}

			bool isInFrustum = true;

			if (frustum != nullptr)
			{
				const f32 worldRadius = draw.m_LocalRadius * draw.m_WorldScale;
				const core::Sphere drawSphere = { .m_Center = draw.m_WorldCenter, .m_Radius = worldRadius };
				isInFrustum = core::IsSphereInFrustum(*frustum, drawSphere);
			}

			if (!isInFrustum)
			{
				continue;
			}

			const render::ViewerMaterial& material = materials[draw.m_Material];
			const bool isTransmissive = !usesGraphMaterial && material.m_IsTransmissive;
			const bool isBlended =
				isGraphBlended ||
				(!usesGraphMaterial && !isTransmissive && material.m_AlphaMode == AlphaMode::BLEND);

			// Single-sided opaque draws before double-sided ones, each group front to back.
			//
			// Why:
			//   - The two kinds of material have their own pipeline, so the opaque pass changes it once at most.
			//
			// How it works:
			//   - The groups are split here, while the material is at hand, and sorted apart.
			//   - The order is the same as sorting all of them and then splitting (both steps are stable).
			//   - This way the draws are not read again in sorted (scattered) order.
			//
			// `!isBlended`:
			//   - It changes no result, since a blended draw goes to its own list.
			//   - With it MSVC compiles a faster loop (10,000 draws: 71 us instead of 95 us, PrismLabViewerPrepareBench).
			const bool isDoubleSidedOpaque = !isBlended && material.m_IsDoubleSided;
			std::vector<u32>& opaqueTarget = isDoubleSidedOpaque ? lists.m_SortScratch : lists.m_OpaqueDraws;
			std::vector<u32>& target = isBlended ? lists.m_BlendDraws : opaqueTarget;
			(isTransmissive ? lists.m_TransmissionDraws : target).push_back(i);
		}

		SortBackToFront(lists.m_BlendDraws, lists.m_DrawCenters, eye, lists.m_DistanceSortScratch);
		SortBackToFront(lists.m_TransmissionDraws, lists.m_DrawCenters, eye, lists.m_DistanceSortScratch);

		SortFrontToBack(lists.m_OpaqueDraws, lists.m_DrawCenters, eye, lists.m_DistanceSortScratch);
		SortFrontToBack(lists.m_SortScratch, lists.m_DrawCenters, eye, lists.m_DistanceSortScratch);
		lists.m_OpaqueDraws.insert(lists.m_OpaqueDraws.end(), lists.m_SortScratch.begin(), lists.m_SortScratch.end());
	}

	static void BuildShadowBatches
	(
		render::ViewerDrawLists& lists,
		std::span<const render::ViewerDraw> draws,
		std::span<const render::ViewerMaterial> materials,
		bool usesGraphMaterial
	)
	{
		lists.m_BatchScratch.clear();

		{
			PROFILE_ZONE("render::ViewerBatchItems");

			for (u32 i = 0; i < draws.size(); ++i)
			{
				const render::ViewerDraw& draw = draws[i];

				if (!draw.m_IsVisible || draw.m_IndexCount == 0)
				{
					continue;
				}

				// A graph material replaces them all; it is opaque here, because a blended one builds no shadow batches.
				const AlphaMode alphaMode =
					usesGraphMaterial ? AlphaMode::OPAQUE_SURFACE : materials[draw.m_Material].m_AlphaMode;
				const bool isTransmissive = !usesGraphMaterial && materials[draw.m_Material].m_IsTransmissive;

				if (alphaMode == AlphaMode::BLEND || isTransmissive)
				{
					continue;
				}

				const bool isMasked = alphaMode == AlphaMode::MASK;
				lists.m_BatchScratch.push_back
				(
					{
						.m_KeyFlags = isMasked ? SHADOW_KEY_MASKED : 0u,
						.m_Material = isMasked ? draw.m_Material : 0u,
						.m_FirstIndex = draw.m_FirstIndex,
						.m_IndexCount = draw.m_IndexCount,
						.m_BaseVertex = draw.m_BaseVertex,
						.m_Position = i,
						.m_Draw = i,
					}
				);
			}
		}

		{
			PROFILE_ZONE("render::ViewerBatches");

			BatchSortedItems
			(
				lists.m_BatchScratch,
				lists.m_BatchSortScratch,
				lists.m_BatchKeyScratch,
				draws,
				true,
				lists.m_ShadowBatches
			);

			WriteBatchInstances(lists, lists.m_ShadowBatches);
		}
	}

	void BuildViewerDrawBatchesSystem
	(
		render::ViewerDrawLists& lists,
		std::span<const render::ViewerDraw> draws,
		std::span<const render::ViewerMaterial> materials,
		render::GraphMaterialUse graphMaterialUse,
		bool includesShadow
	)
	{
		const bool usesGraphMaterial = graphMaterialUse != render::GraphMaterialUse::NONE;
		lists.m_ShadowBatches.clear();
		lists.m_OpaqueBatches.clear();
		lists.m_BlendBatches.clear();
		lists.m_TransmissionBatches.clear();
		lists.m_InstanceIndices.clear();
		lists.m_ShadowBatches.reserve(draws.size());
		lists.m_OpaqueBatches.reserve(draws.size());
		lists.m_BlendBatches.reserve(draws.size());
		lists.m_BlendBatchesBehindGlass.reserve(draws.size());
		lists.m_TransmissionBatches.reserve(draws.size());
		lists.m_InstanceIndices.reserve(draws.size() * 2);
		lists.m_BatchScratch.reserve(draws.size());
		lists.m_BatchSortScratch.reserve(draws.size());
		lists.m_BatchKeyScratch.reserve(draws.size() * 2);

		// Two profile zones split the work: render::ViewerBatchItems is the building of the shadow and opaque items,
		// render::ViewerBatches the sort, the grouping, the instance writing and the back-to-front lists, which build their
		// items and batches in one loop.
		// a blended graph material casts no shadow, as a blended material of a model
		if (includesShadow && graphMaterialUse != render::GraphMaterialUse::BLENDED)
		{
			BuildShadowBatches(lists, draws, materials, usesGraphMaterial);
		}

		// Opaque: grouped, then the batches put back in the order of their nearest instance (the list is front to back, single
		// sided before double sided).
		lists.m_BatchScratch.clear();

		{
			PROFILE_ZONE("render::ViewerBatchItems");

			for (u32 position = 0; position < lists.m_OpaqueDraws.size(); ++position)
			{
				lists.m_BatchScratch.push_back
				(
					MakeCameraItem(lists, draws, materials, usesGraphMaterial, true, lists.m_OpaqueDraws[position], position)
				);
			}
		}

		{
			PROFILE_ZONE("render::ViewerBatches");

			BatchSortedItems
			(
				lists.m_BatchScratch,
				lists.m_BatchSortScratch,
				lists.m_BatchKeyScratch,
				draws,
				false,
				lists.m_OpaqueBatches
			);

			std::sort
			(
				lists.m_OpaqueBatches.begin(),
				lists.m_OpaqueBatches.end(),
				[](const render::ViewerDrawBatch& a, const render::ViewerDrawBatch& b)
				{
					return a.m_Order < b.m_Order; // distinct: every position belongs to one batch
				}
			);

			WriteBatchInstances(lists, lists.m_OpaqueBatches);
		}

		// Transmissive, then blended: back to front as listed; a draw joins the batch before it only when it has the same key.
		// Each list builds its items and batches in one loop, so it counts as batches.
		{
			PROFILE_ZONE("render::ViewerBatches");

			BatchBackToFront
			(
				lists,
				draws,
				materials,
				usesGraphMaterial,
				lists.m_TransmissionDraws,
				lists.m_TransmissionBatches
			);

			BatchBackToFront(lists, draws, materials, usesGraphMaterial, lists.m_BlendDraws, lists.m_BlendBatches);
		}
	}

	void ListBlendBatchesBehindGlass(render::ViewerDrawLists& lists, std::span<const render::ViewerDraw> draws, core::Vec3 eye)
	{
		lists.m_BlendBatchesBehindGlass.clear();

		if (lists.m_TransmissionDraws.empty())
		{
			return;
		}

		f32 nearestGlass = std::numeric_limits<f32>::max(); // distance to the near side of the nearest glass draw

		for (const u32 drawIndex : lists.m_TransmissionDraws)
		{
			const render::ViewerDraw& draw = draws[drawIndex];
			const f32 distance = core::Length(draw.m_WorldCenter - eye);
			nearestGlass = std::min(nearestGlass, distance - draw.m_LocalRadius * draw.m_WorldScale);
		}

		for (const render::ViewerDrawBatch& batch : lists.m_BlendBatches)
		{
			f32 farthest = 0.0f; // distance to the far side of the farthest instance

			for (u32 i = 0; i < batch.m_InstanceCount; ++i)
			{
				const render::ViewerDraw& draw = draws[lists.m_InstanceIndices[batch.m_FirstInstance + i]];
				const f32 distance = core::Length(draw.m_WorldCenter - eye);
				farthest = std::max(farthest, distance + draw.m_LocalRadius * draw.m_WorldScale);
			}

			if (farthest > nearestGlass)
			{
				lists.m_BlendBatchesBehindGlass.push_back(batch);
			}
		}
	}
} // namespace render
