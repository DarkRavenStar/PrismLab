// Source/Scene/ModelScene.cpp
// Scene <-> model and renderer links. Free functions over the public tables.

#include "ModelScene.h"

#include <string>

#include "Core/Log.h"

namespace
{

	scene::LocalTransformComponent LocalFromNode(const render::ModelNode& node)
	{
		scene::LocalTransformComponent local;

		for (u32 i = 0; i < 3; ++i)
		{
			local.m_Position[i] = node.m_Translation[i];
			local.m_Scale[i] = node.m_Scale[i];
		}

		for (u32 i = 0; i < 4; ++i)
		{
			local.m_Rotation[i] = node.m_Rotation[i];
		}

		scene::RepairRotation(local.m_Rotation);

		return local;
	}

	scene::LocalTransformComponent LocalFromAffine(const core::Affine& matrix)
	{
		scene::LocalTransformComponent local;
		render::DecomposeAffine(matrix, local.m_Position, local.m_Rotation, local.m_Scale);

		return local;
	}

	render::MaterialHandle MaterialOf(const scene::ModelBinding& binding, const render::ModelInstance& instance)
	{
		const render::ModelAsset& model = *binding.m_Model;
		const u32 index = instance.m_Material != render::NO_MODEL_INDEX
			? instance.m_Material
																		: model.m_Primitives[instance.m_Primitive].m_Material;

		const bool isMaterialKnown = index != render::NO_MODEL_INDEX && index < binding.m_Materials.size();

		return isMaterialKnown
			? binding.m_Materials[index]
			: binding.m_DefaultMaterial;
	}

	// Left-out nodes (past the depth limit, or under one) have a null handle; the import would otherwise look complete.
	// The extra primitive nodes of a node have no entry in `nodeHandles`, so the caller counts them: the ones whose
	// creation failed, and the ones never attempted because their node was left out.
	void WarnAboutLeftOutNodes(
		const render::ModelAsset& model,
		const std::vector<scene::NodeHandle>& nodeHandles,
		u32 extraNodeCount,
		u32 leftOutExtraNodeCount
	)
	{
		u32 leftOutCount = leftOutExtraNodeCount;

		for (const scene::NodeHandle& nodeHandle : nodeHandles)
		{
			leftOutCount += nodeHandle.m_Generation == 0 ? 1u : 0u;
		}

		if (leftOutCount != 0)
		{
			CORE_LOG_WARNING
			(
				"model '%s': %u of %u nodes are deeper than the scene's hierarchy limit of %u and were left out",
				model.m_Name.c_str(),
				leftOutCount,
				static_cast<u32>(nodeHandles.size()) + extraNodeCount,
				scene::MAX_HIERARCHY_DEPTH
			);
		}
	}

	// A model without a node tree (a built-in one): a root with one child per instance.
	void FillSceneFromInstancesOnly(scene::SceneTables& scene, const render::ModelAsset& model)
	{
		const scene::NodeHandle root = scene::CreateNode
		(
			scene,
			{
				.m_Parent = {},
				.m_Name = model.m_Name.empty() ? "Model" : model.m_Name,
				.m_Local = {},
			}
		);

		for (u32 i = 0; i < model.m_Instances.size(); ++i)
		{
			scene::CreateNode
			(
				scene,
				{
					.m_Parent = root,
					.m_Name = "Instance " + std::to_string(i),
					.m_Local = LocalFromAffine(model.m_Instances[i].m_WorldFromLocal),
					.m_ModelInstance = i,
				}
			);
		}
	}
}  // namespace

namespace scene
{
	u32 FillSceneFromModel(SceneTables& scene, const render::ModelAsset& model, std::vector<NodeHandle>* handles)
	{
		const u32 firstRow = static_cast<u32>(scene.m_Parents.size());
		std::vector<NodeHandle> nodeHandles(model.m_Nodes.size());
		// Extra primitive nodes (a node carrying several instances): all of them, and the ones the depth limit dropped.
		u32 extraNodeCount = 0;
		u32 leftOutExtraNodeCount = 0;

		if (model.m_Nodes.empty())
		{
			FillSceneFromInstancesOnly(scene, model);
		}
		else
		{
        // Instances per node, in file order.
			std::vector<std::vector<u32>> instancesOfNode(model.m_Nodes.size());

			for (u32 i = 0; i < model.m_Instances.size(); ++i)
			{
				const u32 node = model.m_Instances[i].m_Node;

				if (node < instancesOfNode.size())
				{
					instancesOfNode[node].push_back(i);
				}
			}

			for (u32 n = 0; n < model.m_Nodes.size(); ++n)
			{
				const render::ModelNode& source = model.m_Nodes[n];
				const std::vector<u32>& carried = instancesOfNode[n];
				const bool hasParent = source.m_Parent != render::NO_MODEL_INDEX;
				const u32 extraOfNode = carried.empty() ? 0u : static_cast<u32>(carried.size()) - 1u;
				extraNodeCount += extraOfNode;

				// A node under a left out one is left out too: with a null parent it would become a root.
				if (hasParent && nodeHandles[source.m_Parent].m_Generation == 0)
				{
					leftOutExtraNodeCount += extraOfNode;
					continue;
				}

				NodeDesc desc;
				desc.m_Parent = hasParent ? nodeHandles[source.m_Parent] : NodeHandle{};
				desc.m_Name = source.m_Name.empty() ? "Node " + std::to_string(n) : source.m_Name;
				desc.m_Local = LocalFromNode(source);
				desc.m_SourceNode = n;
				desc.m_ModelInstance = carried.empty() ? NO_LINK : carried[0];
				nodeHandles[n] = CreateNode(scene, desc);

				if (nodeHandles[n].m_Generation == 0) // past the depth limit
				{
					leftOutExtraNodeCount += extraOfNode;
					continue;
				}

				for (size_t k = 1; k < carried.size(); ++k)
				{
					// The node may sit on the last allowed level, so its child can be refused: count that.
					const NodeHandle extra = CreateNode
					(
						scene,
						{
							.m_Parent = nodeHandles[n],
							.m_Name = desc.m_Name + " primitive " + std::to_string(k),
							.m_Local = {},
							.m_ModelInstance = carried[k],
							.m_SourceNode = n,
						}
					);

					leftOutExtraNodeCount += extra.m_Generation == 0 ? 1u : 0u;
				}
			}
		}

		WarnAboutLeftOutNodes(model, nodeHandles, extraNodeCount, leftOutExtraNodeCount);

		if (handles != nullptr)
		{
			*handles = nodeHandles;
		}

		return static_cast<u32>(scene.m_Parents.size()) - firstRow;
	}

	ExtractStats ExtractToInstances(
		SceneTables& scene,
		const scene::ModelBinding& binding,
		render::InstanceTable& instances,
		const render::MeshTable& meshes
	)
	{
		FlushStructure(scene);
		SceneRuntime& runtime = scene.m_Runtime;
		ExtractStats stats;

		for (u32 renderRow : runtime.m_RemovedRenderRows)
		{
			render::RemoveInstance(instances, renderRow);
			++stats.m_Removed;
		}

		runtime.m_RemovedRenderRows.clear();
		const render::ModelAsset& model = *binding.m_Model;

		for (u32 row = 0; row < scene.m_Parents.size(); ++row)
		{
			const u32 link = scene.m_ModelInstances[row];
			u32& renderRow = runtime.m_RenderRows[row];

			if (link == NO_LINK || link >= model.m_Instances.size())
			{
				if (renderRow != NO_LINK)
				{
					render::RemoveInstance(instances, renderRow);
					renderRow = NO_LINK;
					runtime.m_RenderLinks[row] = NO_LINK;
					++stats.m_Removed;
				}

				continue;
			}

			if (renderRow != NO_LINK && runtime.m_RenderLinks[row] != link)
			{
				render::RemoveInstance(instances, renderRow);
				renderRow = NO_LINK;
				runtime.m_RenderLinks[row] = NO_LINK;
				++stats.m_Removed;
			}

			const bool isShown = runtime.m_IsShown[row] != 0;

			if (renderRow == NO_LINK)
			{
				if (!isShown)
				{
					continue;
				}

				const render::ModelInstance& instance = model.m_Instances[link];
				renderRow = render::AddInstance
				(
					instances,
					meshes,
					{
						.m_Mesh = binding.m_PrimitiveMeshes[instance.m_Primitive],
						.m_Material = MaterialOf(binding, instance),
						.m_WorldFromLocal = runtime.m_Worlds[row],
					}
				);

				++stats.m_Added;
				runtime.m_RenderLinks[row] = link;
			}
			else if (!isShown)
			{
				render::RemoveInstance(instances, renderRow);
				renderRow = NO_LINK;
				runtime.m_RenderLinks[row] = NO_LINK;
				++stats.m_Removed;
			}
			else if (runtime.m_WorldChanged[row])
			{
				runtime.m_MovedRenderRows.push_back(renderRow);
				runtime.m_MovedWorlds.push_back(runtime.m_Worlds[row]);
			}
		}

		// Applied after the walk: each moved row belongs to one node, so no add or remove above touches it.
		stats.m_Updated = static_cast<u32>(runtime.m_MovedRenderRows.size());
		render::SetTransforms
		(
			instances,
			meshes,
			runtime.m_MovedRenderRows.data(),
			runtime.m_MovedWorlds.data(),
			stats.m_Updated
		);

		runtime.m_MovedRenderRows.clear();
		runtime.m_MovedWorlds.clear();

		return stats;
	}

	void ExportInstanceWorlds(SceneTables& scene, u32 instanceCount, std::vector<core::Affine>& worlds, std::vector<u8>& shown)
	{
		FlushStructure(scene);
		worlds.assign(instanceCount, core::Affine{});
		shown.assign(instanceCount, 0);

		for (u32 row = 0; row < scene.m_Parents.size(); ++row)
		{
			const u32 link = scene.m_ModelInstances[row];

			if (link < instanceCount)
			{
				worlds[link] = scene.m_Runtime.m_Worlds[row];
				shown[link] = scene.m_Runtime.m_IsShown[row];
			}
		}
	}
} // namespace scene
