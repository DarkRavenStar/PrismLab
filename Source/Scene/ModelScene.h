// Source/Scene/ModelScene.h
// The links between the scene and the renderer (host-free): fill the scene from a ModelAsset (glTF nodes become scene nodes, mesh
// instances become links), push the scene's world matrices into the renderer's InstanceTable, and export them for the model
// viewer's draw list.
//
// Usage:
//   scene::FillSceneFromModel(scene, model);                       // glTF nodes -> scene nodes
//   scene::UpdateTransforms(scene, jobs);
//   scene::ExtractToInstances(scene, binding, instances, meshes);  // adds / moves / removes InstanceTable rows
//   scene::ExportInstanceWorlds(scene, model.m_Instances.size(), worlds, shown);   // for ViewerSetInstanceTransforms

#pragma once

#include <span>
#include <vector>

#include "Scene.h"

#include "Render/ModelAsset.h"
#include "Render/RenderTables.h"

namespace scene
{
	// How the scene's model-instance links map to renderer handles (the caller registered the model's primitives and materials).
	struct ModelBinding
	{
		const render::ModelAsset* m_Model = nullptr;
		// one per ModelAsset::m_Primitives
		std::span<const render::MeshHandle> m_PrimitiveMeshes = {};
		std::span<const render::MaterialHandle> m_Materials = {}; // one per ModelAsset::m_Materials
		// used when an instance has no (valid) material
		render::MaterialHandle m_DefaultMaterial = {};
	};

	struct ExtractStats
	{
		u32 m_Added = 0;
		u32 m_Updated = 0;
		u32 m_Removed = 0;
	};

	// Appends the model to the scene: one node per ModelAsset node (parents first), named after the glTF node, local transform from
	// its translation / rotation / scale, source node set. A node with several mesh instances keeps the first and gets one child per
	// extra instance. A model without nodes (built-in models) becomes a "Model" root with one node per instance. Returns the number
	// of nodes created. `handles` (optional) receives the handle of each ModelAsset node. A node past the scene's depth limit
	// (MAX_HIERARCHY_DEPTH) is left out with its descendants, its handle is null, and one warning is logged.
	u32 FillSceneFromModel(SceneTables& scene, const render::ModelAsset& model, std::vector<NodeHandle>* handles = nullptr);

	// After UpdateTransforms: a shown node with an instance link and no render row gets one (AddInstance); a node whose world matrix
	// changed gets SetTransform; a node that became hidden or was destroyed gives its row back (RemoveInstance).
	// This is the tested reference path of the scene-to-InstanceTable link (docs and tests use it); the editor draws through
	// ExportInstanceWorlds instead. It reads m_WorldChanged, which every UpdateTransforms pass rewrites, so call it after each
	// pass: a pass whose moves were not extracted before the next pass is lost until the node is edited again.
	ExtractStats ExtractToInstances
	(
		SceneTables& scene,
		const ModelBinding& binding,
		render::InstanceTable& instances,
		const render::MeshTable& meshes
	);

	// worlds[i] / shown[i] for ModelAsset::m_Instances[i]: the scene's world matrix of the node that links instance i and whether it
	// is visible (own flag and all ancestors). Instances no node links keep the identity matrix and shown = 0. Sizes are set here.
	void ExportInstanceWorlds(SceneTables& scene, u32 instanceCount, std::vector<core::Affine>& worlds, std::vector<u8>& shown);
} // namespace scene
