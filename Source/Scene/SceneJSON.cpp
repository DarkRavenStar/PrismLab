// Source/Scene/SceneJSON.cpp
// Scene JSON through Source/Reflect. Free functions.

#include "SceneJSON.h"

#include <cstdio>
#include <utility>
#include <vector>

#include "Core/Assert.h"
#include "Platform/FileRead.h"
#include "Platform/FileWrite.h"
#include "Reflect/JSON.h"

REFLECT_DECLARE_MODULE(prismlab_scene);

namespace
{
	const char* const SCENE_TYPES_MISSING = "the scene types are not in the registry";
	const char* const LOCALS_TYPE = "scene::LocalTransformComponent";

	// The layout hash of the transform rows as this build has them; 0 when the type is not registered.
	u64 LocalsLayoutHash(const reflect::Registry& registry)
	{
		const reflect::TypeInfo* type = reflect::FindType(registry, LOCALS_TYPE);

		return type != nullptr ? reflect::LayoutHashOf(*type) : 0;
	}

	// `error` may be null: callers that only want the yes or no pass nothing.
	void SetError(std::string* error, const std::string& text)
	{
		if (error != nullptr)
		{
			*error = text;
		}
	}
} // namespace

namespace scene
{
	void RegisterSceneReflection(reflect::Registry& registry)
	{
		REFLECT_MODULE_FUNCTION(prismlab_scene)(registry);
	}

	const reflect::TypeInfo* SceneTablesType(const reflect::Registry& registry)
	{
		return reflect::FindType(registry, "scene::SceneTables");
	}

	const reflect::TypeInfo* NodeRecordType(const reflect::Registry& registry)
	{
		return reflect::FindType(registry, "scene::NodeRecord");
	}

	std::string SceneToJSON(SceneTables& scene, const reflect::Registry& registry, bool isPretty)
	{
		const reflect::TypeInfo* type = SceneTablesType(registry);

		if (type == nullptr)
		{
			return {};
		}

		FlushStructure(scene);
		scene.m_LocalsLayoutHash = LocalsLayoutHash(registry);
		std::string text;
		reflect::WriteJSON(text, &scene, *type, { .m_UsePrettyPrint = isPretty });

		return text;
	}

	SceneCheck SceneFromJSON(SceneTables& scene, std::string_view text, const reflect::Registry& registry)
	{
		const reflect::TypeInfo* type = SceneTablesType(registry);

		if (type == nullptr)
		{
			return { .m_IsValid = false, .m_Message = "scene::SceneTables is not registered" };
		}

		SceneTables incoming; // parsed aside, so a bad file leaves the scene as it was
		incoming.m_FileVersion = 0; // every scene file names its version: other JSON must not load as an empty scene
		const reflect::JSONResult parsed = reflect::ReadJSON(text, &incoming, *type);

		if (!parsed.m_IsOk)
		{
			return { .m_IsValid = false,
				.m_Message =
				parsed.m_Message + " at offset " + std::to_string(parsed.m_Offset) };
		}

		if (incoming.m_FileVersion == 0)
		{
			return { .m_IsValid = false, .m_Message = "not a scene file (it has no m_FileVersion)" };
		}

		const SceneCheck saved = CheckSavedColumns(incoming);

		if (!saved.m_IsValid)
		{
			return saved;
		}

		// A file written by hand or by another program may hold rotations off unit length.
		for (LocalTransformComponent& local : incoming.m_Locals)
		{
			RepairRotation(local.m_Rotation);
		}

		// Build the runtime of the incoming scene aside first: every content check (CheckSavedColumns, bad parent chains,
		// CheckInvariants) runs here on `incoming`, so a refused file leaves `scene` untouched; the second RebuildRuntime of
		// the same columns cannot refuse (CORE_ASSERT below). Only then is the old content cleared (which keeps its handle
		// generations, so old handles go stale) and the new columns moved in.
		const SceneCheck prepared = RebuildRuntime(incoming);

		if (!prepared.m_IsValid)
		{
			return prepared;
		}

		// The layout guard: JSON fields are read by name, so a file written with another LocalTransformComponent layout is
		// migrated (renamed or new fields take their defaults, removed ones are ignored); a field whose value no longer fits
		// its type already failed in ReadJSON above. The load says so instead of passing silently.
		const u64 currentLayout = LocalsLayoutHash(registry);
		const bool isLayoutChanged =
			incoming.m_LocalsLayoutHash != 0 && currentLayout != 0 && incoming.m_LocalsLayoutHash != currentLayout;
		ClearScene(scene); // frees the old handles and keeps their generations
		scene.m_FileVersion = incoming.m_FileVersion;
		scene.m_LocalsLayoutHash = currentLayout;
		scene.m_ModelName = std::move(incoming.m_ModelName);
		scene.m_ModelShapeHash = incoming.m_ModelShapeHash;
		scene.m_Names = std::move(incoming.m_Names);
		scene.m_Parents = std::move(incoming.m_Parents);
		scene.m_Locals = std::move(incoming.m_Locals);
		scene.m_IsVisible = std::move(incoming.m_IsVisible);
		scene.m_ModelInstances = std::move(incoming.m_ModelInstances);
		scene.m_SourceNodes = std::move(incoming.m_SourceNodes);
		SceneCheck result = RebuildRuntime(scene);
		CORE_ASSERT(result.m_IsValid);

		if (result.m_IsValid && isLayoutChanged)
		{
			result.m_Message = std::string("migrated: the file was written with another layout of ") + LOCALS_TYPE +
				" (fields were matched by name)";
		}

		return result;
	}

	bool SaveSceneFile(
		SceneTables& scene,
		const reflect::Registry& registry,
		const char* path,
		std::string* error,
		platform::FileStamp* stamp
	)
	{
		std::string text = SceneToJSON(scene, registry, true);

		if (text.empty())
		{
			SetError(error, SCENE_TYPES_MISSING);

			return false;
		}

		text += '\n';

		// The file could not be opened again, and it would replace one that can.
		if (text.size() > MAXIMUM_SCENE_FILE_BYTES)
		{
			SetError(error, std::string("cannot write ") + path + " (the scene is larger than a scene file may be)");

			return false;
		}

		const std::vector<u8> bytes(text.begin(), text.end());
		const platform::PlatformStatus status = platform::WriteFileAtomically(path, bytes);

		if (status != platform::PlatformStatus::OK)
		{
			SetError(error, std::string("cannot write ") + path + " (" + platform::GetPlatformStatusName(status) + ")");

			return false;
		}

		if (stamp != nullptr)
		{
			*stamp = platform::MakeFileStamp(text);
		}

		return true;
	}

	bool LoadSceneFile(
		SceneTables& scene,
		const reflect::Registry& registry,
		const char* path,
		std::string* error,
		platform::FileStamp* stamp
	)
	{
		std::string text;

		if (!platform::TryReadWholeFile(path, text, MAXIMUM_SCENE_FILE_BYTES))
		{
			SetError(error, std::string("cannot read ") + path);

			return false;
		}

		const SceneCheck result = SceneFromJSON(scene, text, registry);

		if (!result.m_Message.empty())
		{
			SetError(error, result.m_Message);
		}

		if (stamp != nullptr && result.m_IsValid)
		{
			*stamp = platform::MakeFileStamp(text);
		}

		return result.m_IsValid;
	}
} // namespace scene
