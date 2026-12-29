// Source/Render/ViewerDrawLists.h
// The model viewer's draws and materials as plain data, and the lists that give one frame its draw order: opaque draws front to
// back, blended draws back to front. Host-free, so its tests need no GPU; ModelViewerPasses.cpp records the draws.

#pragma once

#include <span>
#include <vector>

#include "Device.h"
#include "ModelAsset.h"
#include "PBRConstants.h"

#include "Core/BasicTypes.h"
#include "Core/Math.h"

namespace render
{
	// Whether a material graph replaces the materials of the model, and how its surface covers what is behind it.
	enum class GraphMaterialUse : u8
	{
		NONE,
		OPAQUE_SURFACE,
		BLENDED, // listed as the model's blended materials: back to front, no shadow (its pipeline still writes depth)
	};

	struct ViewerDraw
	{
		u32 m_FirstIndex = 0;
		u32 m_IndexCount = 0;
		u32 m_FirstLod = 0; // into ModelViewer::m_LodRanges
		u32 m_LodCount = 0; // 0 = no simplified levels
		// largest axis scale of the instance: turns a level's local error into world units
		f32 m_WorldScale = 1.0f;
		// the primitive's first vertex in the vertex buffer; indices count from there
		i32 m_BaseVertex = 0;
		u32 m_Material = 0; // index into ModelViewer::m_Materials
		core::Vec3 m_LocalCenter; // centre of the primitive's bounding sphere in model space
		f32 m_LocalRadius = 0.0f; // radius of the primitive's bounding sphere in model space
		core::Vec3 m_WorldCenter; // the same in world space: the sort key of the transparent pass
		core::Affine m_WorldFromLocal;
		f32 m_NormalRows[12] = {}; // inverse transpose of the linear part, 3 rows of 4
		bool m_IsVisible = true; // false: skipped by every pass (a hidden scene node)
	};

	struct ViewerMaterial
	{
		PBRMaterialConstants m_Constants; // what the shader reads (PackPBRMaterial)
		// per slot; the defaults when the model has none
		TextureHandle m_Textures[PBR_TEXTURE_SLOT_COUNT];
		u32 m_Samplers[PBR_TEXTURE_SLOT_COUNT] = {}; // per slot: index into ModelViewer::m_Samplers
		AlphaMode m_AlphaMode = AlphaMode::OPAQUE_SURFACE;
		bool m_IsDoubleSided = false;
		// KHR_materials_transmission above 0 (and no graph material): drawn by the transmission pass, after the opaque pass, with the
		// opaque scene as a texture to refract. Wins over AlphaMode::BLEND. Casts no shadow.
		bool m_IsTransmissive = false;
	};

	// A part of the shared index buffer: the full mesh of a draw, or the simplified level the frame chose for it.
	struct ViewerIndexRange
	{
		u32 m_FirstIndex = 0;
		u32 m_IndexCount = 0;
	};

	// Which pipeline of a pass draws a batch: the plain one, the one with clockwise front faces (a transform with a negative
	// determinant) or the one without culling (a double-sided material, whose winding then does not matter).
	enum class ViewerPipelineVariant : u8
	{
		SINGLE_SIDED,
		MIRRORED,
		DOUBLE_SIDED,
	};

	// One instanced draw: m_InstanceCount draws of the same index range and vertices, with the same pipeline and material.
	// Instance i reads its transform from row ViewerDrawLists::m_InstanceIndices[m_FirstInstance + i] of the viewer's
	// instance buffer (the per-instance vertex stream of Shaders/PBR.hlsl), so m_FirstInstance is the firstInstance argument of
	// DrawIndexed.
	struct ViewerDrawBatch
	{
		u32 m_FirstIndex = 0;
		u32 m_IndexCount = 0;
		i32 m_BaseVertex = 0;
		// of the first instance; every instance has it unless the pass ignores the material
		u32 m_Material = 0;
		u32 m_FirstInstance = 0; // into ViewerDrawLists::m_InstanceIndices
		u32 m_InstanceCount = 0;
		// position of the batch's first instance in its pass's draw list: what the opaque batches are sorted by
		u32 m_Order = 0;
		// camera passes (the geometry of the pipeline, apart from the alpha test: m_IsMasked); SINGLE_SIDED in the shadow pass
		ViewerPipelineVariant m_Variant = ViewerPipelineVariant::SINGLE_SIDED;
		// shadow pass: drawn with the alpha-tested shadow pipeline; opaque pass: drawn with the pipelines of the pixel shader
		// that has the alpha test (an alpha-masked material); false in the other camera passes
		bool m_IsMasked = false;
	};

	// One draw of a pass while the batches are built: its batch key, then its position in the pass's draw list.
	struct ViewerBatchItem
	{
		u32 m_KeyFlags = 0; // pipeline variant, or the masked bit in the shadow pass
		u32 m_Material = 0; // 0 where the pass does not depend on the material
		u32 m_FirstIndex = 0;
		u32 m_IndexCount = 0;
		i32 m_BaseVertex = 0;
		u32 m_Position = 0;
		u32 m_Draw = 0;
	};

	// A ViewerBatchItem's batch key packed into 128 bits while the items are sorted (ViewerDrawLists::m_BatchKeyScratch).
	struct ViewerBatchSortKey
	{
		u64 m_Low = 0;
		u64 m_High = 0;
	};

	// The draw order of one frame, as indices into the draws. The owner keeps it from frame to frame: the vectors are refilled in
	// place, so only a frame with more draws than any before it takes memory from the heap.
	struct ViewerDrawLists
	{
		// opaque and alpha-masked: single-sided then double-sided, each front to back
		std::vector<u32> m_OpaqueDraws;
		std::vector<u32> m_BlendDraws; // alpha-blended, back to front
		// transmissive (KHR_materials_transmission), back to front
		std::vector<u32> m_TransmissionDraws;
		// world centre of every draw: what the three lists are sorted by
		std::vector<core::Vec3> m_DrawCenters;
		// working storage of the sorts; its contents mean nothing between frames
		std::vector<u32> m_SortScratch;
		// packed distance keys and the radix sort's second buffer
		std::vector<u64> m_DistanceSortScratch;

		// Per draw, the index range the camera passes draw (the level of detail the frame chose); filled by the owner before
		// BuildViewerDrawBatchesSystem. Unused when it does not hold one range per draw: every draw then draws its full mesh.
		std::vector<ViewerIndexRange> m_DrawRanges;
		// The instanced draws of the frame (BuildViewerDrawBatchesSystem), and the draw index of every instance of every batch:
		// the shadow batches' instances first, then the opaque ones', the transmissive ones' and the blended ones'. The owner uploads
		// m_InstanceIndices as the per-instance vertex stream.
		std::vector<ViewerDrawBatch> m_ShadowBatches;
		std::vector<ViewerDrawBatch> m_OpaqueBatches;
		std::vector<ViewerDrawBatch> m_BlendBatches;
		// those of m_BlendBatches that glass may show behind itself (ListBlendBatchesBehindGlass)
		std::vector<ViewerDrawBatch> m_BlendBatchesBehindGlass;
		std::vector<ViewerDrawBatch> m_TransmissionBatches;
		std::vector<u32> m_InstanceIndices;
		// working storage of the grouping; its contents mean nothing between frames
		std::vector<ViewerBatchItem> m_BatchScratch;
		// the sorted items before they replace m_BatchScratch
		std::vector<ViewerBatchItem> m_BatchSortScratch;
		// the packed keys and the radix sort's second buffer
		std::vector<ViewerBatchSortKey> m_BatchKeyScratch;
	};

	// Refills `lists` from the visible draws that have indices.
	//
	// Sorting:
	//   - By the distance from `eye` to the centre of each instance's bounding sphere, equal distances in model order.
	//   - Opaque and alpha-masked draws go front to back (the depth test then rejects hidden pixels early).
	//     Among them, all single-sided ones go before the double-sided ones.
	//   - Alpha-blended draws go back to front (nearest last, so it blends over the farther ones).
	//   - Transmissive draws go back to front too, in m_TransmissionDraws instead of the blended or opaque list.
	//
	// Graph material:
	//   - It replaces every model material.
	//   - So with one, all draws are in the opaque list, or in the blended list when it is BLENDED.
	//   - What is double-sided in the model stays double-sided.
	//
	// Culling:
	//   - With a `frustum`, draws whose spheres are outside the camera view are left out.
	//   - Shadow casters must be collected separately.
	void BuildViewerDrawListsSystem
	(
		ViewerDrawLists& lists,
		std::span<const ViewerDraw> draws,
		std::span<const ViewerMaterial> materials,
		GraphMaterialUse graphMaterialUse,
		core::Vec3 eye,
		const core::Frustum* frustum = nullptr
	);

	// Groups the draws of the frame into instanced batches.
	// Call after BuildViewerDrawListsSystem with the same draws, materials and graph material switch.
	// Draws whose batch keys match share one batch, their instances in list order.
	//
	// Shadow (when `includesShadow`):
	//   - Every visible, non-blended draw with indices is in it, whether in the camera view or not.
	//   - The key is (masked, material when masked, full index range, base vertex).
	//     An opaque caster's material does not matter to a depth-only draw, so one mesh casts in one batch whatever its materials.
	//   - Unmasked batches come first, then the masked ones grouped by material.
	//     The pass has no colour, so the order does not change the map.
	//   - With an opaque graph material every caster is opaque, as in the camera pass.
	//     With a blended one there are no shadow batches.
	//
	// Opaque:
	//   - m_OpaqueDraws keyed by (pipeline variant, material, the index range of lists.m_DrawRanges, base vertex).
	//   - The material is left out of the key when a graph material replaces them all.
	//   - Batches go in the order of their nearest instance.
	//     So the pass stays front to back and single-sided before double-sided, as the list is.
	//
	// Blended and transmissive:
	//   - Blended: m_BlendDraws in their back-to-front order.
	//     Only neighbours with the same key share a batch, so no draw is moved in front of another one.
	//   - Transmissive: m_TransmissionDraws, grouped the same way as the blended ones.
	//
	// Memory: allocates only when the frame has more draws than any before it.
	void BuildViewerDrawBatchesSystem
	(
		ViewerDrawLists& lists,
		std::span<const ViewerDraw> draws,
		std::span<const ViewerMaterial> materials,
		GraphMaterialUse graphMaterialUse,
		bool includesShadow
	);

	// Fills m_BlendBatchesBehindGlass: every blended batch with an instance that is not wholly in front of all glass, in the
	// order of m_BlendBatches. By bounding spheres, so it may list a surface in front of the glass; the pass that draws them
	// decides per pixel. Empty without a transmissive draw. Call after BuildViewerDrawBatchesSystem.
	void ListBlendBatchesBehindGlass(ViewerDrawLists& lists, std::span<const ViewerDraw> draws, core::Vec3 eye);

	// Encloses visible draw spheres while preserving the original sphere exactly when it already contains them.
	core::Sphere GrowViewerBoundingSphere(core::Sphere modelSphere, std::span<const ViewerDraw> draws);
} // namespace render
