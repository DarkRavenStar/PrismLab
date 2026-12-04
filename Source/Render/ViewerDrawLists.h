// Source/Render/ViewerDrawLists.h
// The model viewer's draws and materials as plain data, and the lists that give one frame its draw order: opaque draws front to
// back, blended draws back to front. Host-free, so the list building is tested without a GPU; ModelViewer.cpp records the draws.
#pragma once

#include <span>
#include <vector>

#include "Device.h"
#include "ModelAsset.h"
#include "PbrConstants.h"

#include "Core/BasicTypes.h"
#include "Core/Math.h"

namespace render
{
	struct ViewerDraw
	{
		u32 m_FirstIndex = 0;
		u32 m_IndexCount = 0;
		u32 m_FirstLod = 0; // into ModelViewer::m_LodRanges
		u32 m_LodCount = 0; // 0 = no simplified levels
		f32 m_WorldScale = 1.0f; // largest axis scale of the instance: turns a level's local error into world units
		i32 m_BaseVertex = 0; // the primitive's first vertex in the vertex buffer; indices count from there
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
		PbrMaterialConstants m_Constants; // what the shader reads (PackPbrMaterial)
		TextureHandle m_Textures[PBR_TEXTURE_SLOT_COUNT]; // per slot; the defaults when the model has none
		u32 m_Samplers[PBR_TEXTURE_SLOT_COUNT] = {}; // per slot: index into ModelViewer::m_Samplers
		AlphaMode m_AlphaMode = AlphaMode::OPAQUE_SURFACE;
		bool m_IsDoubleSided = false;
	};

	// The draw order of one frame, as indices into the draws. The owner keeps it from frame to frame: the vectors are refilled in
	// place, so only a frame with more draws than any before it takes memory from the heap.
	struct ViewerDrawLists
	{
		std::vector<u32> m_OpaqueDraws; // opaque and alpha-masked: single-sided then double-sided, each front to back
		std::vector<u32> m_BlendDraws; // alpha-blended, back to front
		std::vector<core::Vec3> m_DrawCenters; // world centre of every draw: what both lists are sorted by
		std::vector<u32> m_SortScratch; // working storage of the sorts; its contents mean nothing between frames
	};

	// Refills `lists` from the visible draws that have indices, sorted by the distance from `eye` to the centre of each
	// instance's bounding sphere, equal distances in model order. Opaque and alpha-masked draws go front to back (the depth test
	// then rejects hidden pixels early), all single-sided ones before the double-sided ones. Alpha-blended draws go back to front
	// (nearest last, so it blends over the farther ones). A graph material replaces every model material and is opaque, so with
	// one all draws are in the opaque list, front to back whatever the replaced materials say. When supplied, the frustum
	// excludes spheres outside the camera view; shadow casters must be collected separately.
	void BuildViewerDrawListsSystem
	(
		ViewerDrawLists& lists,
		std::span<const ViewerDraw> draws,
		std::span<const ViewerMaterial> materials,
		bool usesGraphMaterial,
		core::Vec3 eye,
		const core::Frustum* frustum = nullptr
	);

	// Encloses visible draw spheres while preserving the original sphere exactly when it already contains them.
	core::Sphere GrowViewerBoundingSphere(core::Sphere modelSphere, std::span<const ViewerDraw> draws);
} // namespace render
