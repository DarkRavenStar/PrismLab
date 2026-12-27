// Source/Scene/SceneJSON.h
// Scene save / load through Source/Reflect: the saved columns of SceneTables (and the reflected NodeRecord / LocalTransformComponent) are
// written and read by the generic JSON code, no scene-specific serialiser. The registry must hold the scene types
// (RegisterSceneReflection); otherwise every function reports "the scene types are not in the registry".
//
// Usage:
//   reflect::Registry registry = reflect::MakeRegistry();   // the application owns one (App/EngineContext.h)
//   scene::RegisterSceneReflection(registry);  /* register the other modules */  reflect::FinalizeRegistry(registry, &errors);
//   std::string text = scene::SceneToJSON(scene, registry);
//   scene::SceneCheck result = scene::SceneFromJSON(scene, text, registry);   // validates, sorts, rebuilds handles; scene unchanged on failure

#pragma once

#include <string>
#include <string_view>

#include "Scene.h"

#include "Platform/FileStamp.h"
#include "Reflect/Registry.h"

namespace scene
{
	// A larger file is refused before it is read into memory, and a scene whose text would be larger is not written.
	inline constexpr u64 MAXIMUM_SCENE_FILE_BYTES = 1ull << 30;

	// Adds the scene's reflected types to `registry` (call FinalizeRegistry after registering every module).
	void RegisterSceneReflection(reflect::Registry& registry);

	// Qualified type names in the registry: "scene::SceneTables", "scene::NodeRecord", "scene::LocalTransformComponent".
	const reflect::TypeInfo* SceneTablesType(const reflect::Registry& registry);

	const reflect::TypeInfo* NodeRecordType(const reflect::Registry& registry);

	// The saved columns as JSON (flushes the scene first). Empty string when reflection is not available.
	std::string SceneToJSON(SceneTables& scene, const reflect::Registry& registry, bool isPretty = false);

	// Replaces the scene's contents; selection and history are the caller's to reset. Handles from before the load are stale.
	SceneCheck SceneFromJSON(SceneTables& scene, std::string_view text, const reflect::Registry& registry);

	// Writes filesystem paths atomically (`content://` paths directly); false on failure, with the reason in `error` when non-null.
	// `stamp` (optional) receives the stamp of what was written.
	bool SaveSceneFile
	(
		SceneTables& scene,
		const reflect::Registry& registry,
		const char* path,
		std::string* error,
		platform::FileStamp* stamp = nullptr
	);

	// On failure returns false and writes a diagnostic to `error` when it is non-null. A load that succeeds writes there only
	// what the user should know (a migrated layout). `stamp` (optional) receives the stamp of what a successful load read.
	bool LoadSceneFile
	(
		SceneTables& scene,
		const reflect::Registry& registry,
		const char* path,
		std::string* error,
		platform::FileStamp* stamp = nullptr
	);
} // namespace scene
