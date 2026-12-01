// Source/Scene/SceneJson.cpp
// Scene JSON through Engine/Reflect. Paradigm: DOD (free functions).
#include "SceneJson.h"

#include <cstdio>
#include <utility>
#include <vector>

#include "Platform/FileRead.h"
#include "Platform/FileWrite.h"
#include "Reflect/Json.h"
#if defined(PRISMLAB_WITH_ENTITIES)
#include "Entities/ReflectedFieldTypes.h"
#endif

REFLECT_DECLARE_MODULE(prismlab_scene);

namespace scene
{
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

// False on a missing file and on a read error.
		bool ReadWholeFile(const char* path, std::string& text)
		{
			return platform::ReadWholeFile(path, text) == platform::PlatformStatus::OK;
		}
	}  // namespace

	void RegisterSceneReflection(reflect::Registry& registry)
	{
		REFLECT_MODULE_FUNCTION(prismlab_scene)(registry);
#if defined(PRISMLAB_WITH_ENTITIES)
		// The field types of the reflected entity store rows (core::Affine, entities::EntityHandle); without them Finalize fails.
		entities::AddReflectedFieldTypes(registry);
#endif
	}

	const reflect::TypeInfo* SceneTablesType(const reflect::Registry& registry)
	{
		return reflect::FindType(registry, "scene::SceneTables");
	}

	const reflect::TypeInfo* NodeRecordType(const reflect::Registry& registry)
	{
		return reflect::FindType(registry, "scene::NodeRecord");
	}

	std::string SceneToJson(SceneTables& scene, const reflect::Registry& registry, bool isPretty)
	{
		const reflect::TypeInfo* type = SceneTablesType(registry);
		if (type == nullptr)
		{
			return {};
		}
		FlushStructure(scene);
		scene.m_LocalsLayoutHash = LocalsLayoutHash(registry);
		std::string text;
		reflect::WriteJson(text, &scene, *type, { .m_UsePrettyPrint = isPretty });
		return text;
	}

	SceneCheck SceneFromJson(SceneTables& scene, std::string_view text, const reflect::Registry& registry)
	{
		const reflect::TypeInfo* type = SceneTablesType(registry);
		if (type == nullptr)
		{
			return { .m_IsValid = false, .m_Message = "scene::SceneTables is not registered" };
		}
		SceneTables incoming;  // parsed aside, so a bad file leaves the scene as it was
		const reflect::JsonResult parsed = reflect::ReadJson(text, &incoming, *type);
		if (!parsed.m_IsOk)
		{
			return
			{ .m_IsValid = false,
					 .m_Message = parsed.m_Message + " at offset " + std::to_string(parsed.m_Offset) };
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

		// Build the runtime of the incoming scene aside first: if that fails, `scene` has not been touched. Only then is the
		// old content cleared (which keeps its handle generations, so old handles go stale) and the new columns moved in.
		const SceneCheck prepared = RebuildRuntime(incoming);
		if (!prepared.m_IsValid)
		{
			return prepared;
		}
		// The layout guard: JSON fields are read by name, so a file written with another LocalTransformComponent layout is
		// migrated (renamed or new fields take their defaults, removed ones are ignored); a field whose value no longer fits
		// its type already failed in ReadJson above. The load says so instead of passing silently.
		const u64 currentLayout = LocalsLayoutHash(registry);
		const bool isLayoutChanged =
			incoming.m_LocalsLayoutHash != 0 && currentLayout != 0 && incoming.m_LocalsLayoutHash != currentLayout;
		ClearScene(scene); // frees the old handles and keeps their generations
		scene.m_FileVersion = incoming.m_FileVersion;
		scene.m_LocalsLayoutHash = currentLayout;
		scene.m_Names = std::move(incoming.m_Names);
		scene.m_Parents = std::move(incoming.m_Parents);
		scene.m_Locals = std::move(incoming.m_Locals);
		scene.m_IsVisible = std::move(incoming.m_IsVisible);
		scene.m_ModelInstances = std::move(incoming.m_ModelInstances);
		scene.m_SourceNodes = std::move(incoming.m_SourceNodes);
		SceneCheck result = RebuildRuntime(scene);
		if (result.m_IsValid && isLayoutChanged)
		{
			result.m_Message = std::string("migrated: the file was written with another layout of ") + LOCALS_TYPE +
				" (fields were matched by name)";
		}
		return result;
	}

	bool SaveSceneFile(SceneTables& scene, const reflect::Registry& registry, const char* path, std::string* error)
	{
		std::string text = SceneToJson(scene, registry, true);
		if (text.empty())
		{
			SetError(error, SCENE_TYPES_MISSING);
			return false;
		}
		text += '\n';
		const std::vector<u8> bytes(text.begin(), text.end());
		const platform::PlatformStatus status = platform::WriteFileAtomically(path, bytes);
		if (status != platform::PlatformStatus::OK)
		{
			SetError(error, std::string("cannot write ") + path + " (" + platform::GetPlatformStatusName(status) + ")");
			return false;
		}
		return true;
	}

	bool LoadSceneFile(SceneTables& scene, const reflect::Registry& registry, const char* path, std::string* error)
	{
		std::string text;
		if (!ReadWholeFile(path, text))
		{
			SetError(error, std::string("cannot read ") + path);
			return false;
		}
		const SceneCheck result = SceneFromJson(scene, text, registry);
		if (!result.m_IsValid)
		{
			SetError(error, result.m_Message);
		}
		return result.m_IsValid;
	}
} // namespace scene
