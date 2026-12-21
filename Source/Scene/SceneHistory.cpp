// Source/Scene/SceneHistory.cpp
// Scene edit history on the undo tree: record, undo, redo. Free functions over the public SceneHistory; the
// changes are rows of Source/Undo, applied by one function per domain.

#include "SceneHistory.h"

#include <cstring>
#include <span>
#include <string>

namespace
{

	const char* const SCENE_OP_NAMES[] = { "RENAME", "REPARENT", "SET_LOCAL", "SET_VISIBLE" };

	// Labels of the steps the edits make (the History panel shows them).
	constexpr const char* LABEL_RENAME = "Rename";
	constexpr const char* LABEL_REPARENT = "Reparent";
	constexpr const char* LABEL_SET_LOCAL = "Edit transform";
	constexpr const char* LABEL_SET_VISIBLE = "Toggle visibility";
	constexpr const char* LABEL_GROUP = "Edit scene";

	// Coalesce key of a drag or of typing: the op in the top 4 bits, the node's generation below it, its slot in the low 32 bits.
	// Equal keys on consecutive edits merge into one step; a collision only merges the steps (each change keeps its own target).
	constexpr u32 COALESCE_OP_SHIFT = 60;
	constexpr u32 COALESCE_GENERATION_SHIFT = 32;
	constexpr u32 COALESCE_GENERATION_MASK = 0x0fffffffu;

	u64 CoalesceKey(scene::SceneChangeOp op, scene::NodeHandle node)
	{
		return ((static_cast<u64>(op) + 1) << COALESCE_OP_SHIFT) |
			(static_cast<u64>(node.m_Generation & COALESCE_GENERATION_MASK) << COALESCE_GENERATION_SHIFT) |
			node.m_Index;
	}

	bool SameLocal(const scene::LocalTransformComponent& a, const scene::LocalTransformComponent& b)
	{
		return std::memcmp(&a, &b, sizeof(scene::LocalTransformComponent)) == 0;
	}

	std::span<const u8> BytesOf(const void* value, std::size_t size)
	{
		return { static_cast<const u8*>(value), size };
	}

	undo::ChangeDesc DescribeChange(scene::SceneChangeOp op, scene::NodeHandle node, const char* path)
	{
		undo::ChangeDesc desc;
		desc.m_Domain = &scene::SCENE_CHANGES;
		desc.m_Op = static_cast<u16>(op);
		desc.m_TargetIndex = node.m_Index;
		desc.m_TargetGeneration = node.m_Generation;
		desc.m_Path = path;

		return desc;
	}

	undo::DomainBinding Binding(scene::SceneTables& scene)
	{
		return { .m_Domain = &scene::SCENE_CHANGES, .m_Context = &scene };
	}

	// One edit = one step holding one change. With a nonzero key the step merges with the previous one of the same key.
	void RecordEdit(
		scene::SceneTables& scene,
		scene::SceneHistory& history,
		const char* label,
		u64 coalesceKey,
		const undo::ChangeDesc& desc,
		std::span<const u8> oldBytes,
		std::span<const u8> newBytes
	)
	{
		undo::BeginStep(history.m_Undo, label, coalesceKey);
		undo::RecordChange(history.m_Undo, desc, oldBytes, newBytes);
		undo::EndStep(history.m_Undo);
		const undo::DomainBinding bindings[] = { Binding(scene) };
		// a no-op inside a group (the step is still open)
		undo::PruneHistory(history.m_Undo, bindings);
	}

	// The first edit of a drag must not merge into an older step of the same key: that step stops coalescing before the new one.
	u64 PrepareCoalescing(scene::SceneHistory& history, scene::SceneChangeOp op, scene::NodeHandle node, bool isContinuation)
	{
		if (!isContinuation)
		{
			undo::EndCoalescing(history.m_Undo);
		}

		return CoalesceKey(op, node);
	}

	// Writes one side of a change into the scene. A node that died since is skipped (the history is cleared where nodes die, so
	// this is a guard, not a path).
	undo::UndoError ApplySceneChange(
		void* context,
		const undo::UndoHistory& history,
		const undo::UndoChange& change,
		undo::ApplyDirection direction
	)
	{
		scene::SceneTables& scene = *static_cast<scene::SceneTables*>(context);
		const scene::NodeHandle node = { .m_Index = change.m_TargetIndex,
			.m_Generation = change.m_TargetGeneration };

		if (!scene::IsAlive(scene, node))
		{
			return undo::UndoError::NONE;
		}

		const std::span<const u8> bytes = undo::BytesToWrite(history, change, direction);

		switch (static_cast<scene::SceneChangeOp>(change.m_Op))
		{
			case scene::SceneChangeOp::RENAME:
				scene::SetName(scene, node, std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size()));

				return undo::UndoError::NONE;
			case scene::SceneChangeOp::REPARENT:
			{
				if (bytes.size() != sizeof(scene::NodeHandle))
				{
					return undo::UndoError::APPLY_FAILED;
				}

				scene::NodeHandle parent;
				std::memcpy(&parent, bytes.data(), sizeof(parent));

				return scene::SetParent(scene, node, parent) == scene::SceneResult::OK
					? undo::UndoError::NONE
																					   : undo::UndoError::APPLY_FAILED;
			}
			case scene::SceneChangeOp::SET_LOCAL:
			{
				if (bytes.size() != sizeof(scene::LocalTransformComponent))
				{
					return undo::UndoError::APPLY_FAILED;
				}

				scene::LocalTransformComponent local;
				std::memcpy(&local, bytes.data(), sizeof(local));

				return scene::SetLocal(scene, node, local) ? undo::UndoError::NONE : undo::UndoError::APPLY_FAILED;
			}
			case scene::SceneChangeOp::SET_VISIBLE:
				if (bytes.size() != 1)
				{
					return undo::UndoError::APPLY_FAILED;
				}

				scene::SetVisible(scene, node, bytes[0] != 0);
				return undo::UndoError::NONE;
			case scene::SceneChangeOp::COUNT: break;
		}

		return undo::UndoError::APPLY_FAILED;
	}

	// True when both sides of the change have the size ApplySceneChange needs for its op (a loaded file may hold anything).
	bool IsScenePayloadValid(const undo::UndoHistory& history, const undo::UndoChange& change)
	{
		std::size_t expectedSize = 0;

		switch (static_cast<scene::SceneChangeOp>(change.m_Op))
		{
			case scene::SceneChangeOp::RENAME: return true; // any bytes are a name
			case scene::SceneChangeOp::REPARENT: expectedSize = sizeof(scene::NodeHandle); break;
			case scene::SceneChangeOp::SET_LOCAL: expectedSize = sizeof(scene::LocalTransformComponent); break;
			case scene::SceneChangeOp::SET_VISIBLE: expectedSize = 1; break;
			case scene::SceneChangeOp::COUNT: return false;
		}

		const bool isOldSizeValid = undo::OldBytes(history, change).size() == expectedSize;
		const bool isNewSizeValid = undo::NewBytes(history, change).size() == expectedSize;

		return isOldSizeValid && isNewSizeValid;
	}
} // namespace

namespace scene
{
	const undo::ChangeDomain SCENE_CHANGES =
	{
		.m_Name = "scene",
		.m_OpNames = SCENE_OP_NAMES,
		.m_OpCount = static_cast<u32>(scene::SceneChangeOp::COUNT),
		.m_Apply = &ApplySceneChange,
		.m_Validate = &IsScenePayloadValid,
	};

	void BeginHistoryGroup(scene::SceneHistory& history)
	{
		undo::BeginStep(history.m_Undo, LABEL_GROUP);
	}

	void EndHistoryGroup(scene::SceneTables& scene, scene::SceneHistory& history)
	{
		undo::EndStep(history.m_Undo);
		const undo::DomainBinding bindings[] = { Binding(scene) };
		undo::PruneHistory(history.m_Undo, bindings);
	}

	void ClearHistory(scene::SceneTables& scene, scene::SceneHistory& history)
	{
		const undo::DomainBinding bindings[] = { Binding(scene) };
		undo::ClearHistory(history.m_Undo, bindings);
	}

	bool EditRename(
		scene::SceneTables& scene,
		scene::SceneHistory& history,
		scene::NodeHandle node,
		const std::string& name,
		bool isContinuation
	)
	{
		NodeRecord before;

		const bool hasRecord = FindNodeRecord(scene, node, before);

		if (!hasRecord || before.m_Name == name)
		{
			return false;
		}

		const u64 key = PrepareCoalescing(history, scene::SceneChangeOp::RENAME, node, isContinuation);
		RecordEdit
		(
			scene,
			history,
			LABEL_RENAME,
			key,
			DescribeChange(scene::SceneChangeOp::RENAME, node, "name"),
			BytesOf(before.m_Name.data(), before.m_Name.size()),
			BytesOf(name.data(), name.size())
		);

		return scene::SetName(scene, node, name);
	}

	scene::SceneResult EditReparent(
		scene::SceneTables& scene,
		scene::SceneHistory& history,
		scene::NodeHandle node,
		scene::NodeHandle parent
	)
	{
		const scene::NodeHandle before = ParentOf(scene, node);
		const scene::SceneResult result = scene::SetParent(scene, node, parent);

		if (result == scene::SceneResult::OK && !(before == parent))
		{
			RecordEdit
			(
				scene,
				history,
				LABEL_REPARENT,
				undo::NO_COALESCE_KEY,
				DescribeChange(scene::SceneChangeOp::REPARENT, node, "parent"),
				BytesOf(&before, sizeof(before)),
				BytesOf(&parent, sizeof(parent))
			);
		}

		return result;
	}

	bool EditSetLocal(
		scene::SceneTables& scene,
		scene::SceneHistory& history,
		scene::NodeHandle node,
		const scene::LocalTransformComponent& local,
		bool isContinuation
	)
	{
		NodeRecord before;

		const bool hasRecord = FindNodeRecord(scene, node, before);
		const bool isFinite = scene::IsFiniteLocal(local);

		if (!hasRecord || !isFinite)
		{
			return false;
		}

		const bool isSameLocal = SameLocal(before.m_Local, local);

		if (isSameLocal)
		{
			return false;
		}

		const u64 key = PrepareCoalescing(history, scene::SceneChangeOp::SET_LOCAL, node, isContinuation);
		RecordEdit
		(
			scene,
			history,
			LABEL_SET_LOCAL,
			key,
			DescribeChange(scene::SceneChangeOp::SET_LOCAL, node, "local"),
			BytesOf(&before.m_Local, sizeof(before.m_Local)),
			BytesOf(&local, sizeof(local))
		);

		return scene::SetLocal(scene, node, local);
	}

	bool EditSetVisible(scene::SceneTables& scene, scene::SceneHistory& history, scene::NodeHandle node, bool isVisible)
	{
		NodeRecord before;

		const bool hasRecord = FindNodeRecord(scene, node, before);

		if (!hasRecord || before.m_IsVisible == isVisible)
		{
			return false;
		}

		const u8 oldByte = before.m_IsVisible ? 1 : 0;
		const u8 newByte = isVisible ? 1 : 0;
		RecordEdit
		(
			scene,
			history,
			LABEL_SET_VISIBLE,
			undo::NO_COALESCE_KEY,
			DescribeChange(scene::SceneChangeOp::SET_VISIBLE, node, "visible"),
			BytesOf(&oldByte, 1),
			BytesOf(&newByte, 1)
		);

		return scene::SetVisible(scene, node, isVisible);
	}

	bool CanUndo(const scene::SceneHistory& history)
	{
		return undo::CanUndo(history.m_Undo);
	}

	bool CanRedo(const scene::SceneHistory& history)
	{
		return undo::CanRedo(history.m_Undo);
	}

	bool UndoEdit(scene::SceneTables& scene, scene::SceneHistory& history)
	{
		if (!undo::CanUndo(history.m_Undo))
		{
			return false;
		}

		const undo::DomainBinding bindings[] = { Binding(scene) };

		return undo::Undo(history.m_Undo, bindings) == undo::UndoError::NONE;
	}

	bool RedoEdit(scene::SceneTables& scene, scene::SceneHistory& history)
	{
		if (!undo::CanRedo(history.m_Undo))
		{
			return false;
		}

		const undo::DomainBinding bindings[] = { Binding(scene) };

		return undo::Redo(history.m_Undo, bindings) == undo::UndoError::NONE;
	}

	bool JumpToHistoryStep(scene::SceneTables& scene, scene::SceneHistory& history, u32 step)
	{
		const undo::DomainBinding bindings[] = { Binding(scene) };

		return undo::JumpToStep(history.m_Undo, bindings, step) == undo::UndoError::NONE;
	}
} // namespace scene
