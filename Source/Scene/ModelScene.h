// Source/Scene/ModelScene.h
// The links between the scene and the renderer (host-free): fill the scene from a ModelAsset (glTF nodes become scene nodes, mesh
// instances become links), and export world matrices for the model viewer's draw list.
//
// Usage:
//   scene::FillSceneFromModel(scene, model);                       // glTF nodes -> scene nodes
//   scene::UpdateTransforms(scene, jobs);
//   scene::ExportInstanceWorlds(scene, model.m_Instances.size(), worlds, shown);   // for ViewerSetInstanceTransforms

#pragma once

#include <span>
#include <vector>

#include "Scene.h"

#include "Render/ModelAsset.h"

namespace scene
{
	// Appends the model to the scene.
	//
	// Nodes:
	//   - One node per ModelAsset node (parents first), named after the glTF node, with source node set.
	//   - Its local transform comes from the glTF node's translation / rotation / scale.
	//   - A node with several mesh instances keeps the first and gets one child per extra instance.
	//   - A model without nodes (built-in models) becomes a "Model" root with one node per instance.
	//
	// Result:
	//   - Returns the number of nodes created.
	//   - `handles` (optional) receives the handle of each ModelAsset node.
	//   - A node past the scene's depth limit (MAX_HIERARCHY_DEPTH) is left out with its descendants.
	//     Its handle is null, and one warning is logged.
	u32 FillSceneFromModel(SceneTables& scene, const render::ModelAsset& model, std::vector<NodeHandle>* handles = nullptr);

	// worlds[i] / shown[i] for ModelAsset::m_Instances[i]: the scene's world matrix of the node that links instance i and whether it
	// is visible (own flag and all ancestors). Instances no node links keep the identity matrix and shown = 0. Sizes are set here.
	void ExportInstanceWorlds(SceneTables& scene, u32 instanceCount, std::vector<core::Affine>& worlds, std::vector<u8>& shown);
} // namespace scene
