// Source/Fuzz/SceneFuzz.cpp
// Outliner > load scene: any bytes. A scene that loads must hold its invariants and survive save and load unchanged.

#include <string>
#include <string_view>

#include "Fuzz/FuzzSupport.h"

#include "Scene/Scene.h"
#include "Scene/SceneJSON.h"

namespace
{
	const reflect::Registry& SceneRegistry()
	{
		static const reflect::Registry registry = []
		{
			reflect::Registry created = reflect::MakeRegistry();
			scene::RegisterSceneReflection(created);
			std::string errors;
			FUZZ_REQUIRE(reflect::FinalizeRegistry(created, &errors), errors);

			return created;
		}();

		return registry;
	}
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const u8* data, std::size_t size)
{
	const std::string_view text(reinterpret_cast<const char*>(data), size);
	scene::SceneTables loaded;

	if (!scene::SceneFromJSON(loaded, text, SceneRegistry()).m_IsValid)
	{
		return 0;
	}

	const scene::SceneCheck check = scene::CheckInvariants(loaded);
	FUZZ_REQUIRE(check.m_IsValid, check.m_Message);
	scene::UpdateTransformsSerial(loaded);
	const u64 checksum = scene::SceneChecksum(loaded);
	const std::string written = scene::SceneToJSON(loaded, SceneRegistry());
	scene::SceneTables again;
	const scene::SceneCheck result = scene::SceneFromJSON(again, written, SceneRegistry());
	FUZZ_REQUIRE(result.m_IsValid, result.m_Message + "\n" + written);
	scene::UpdateTransformsSerial(again);
	FUZZ_REQUIRE(scene::SceneChecksum(again) == checksum, "scene save and load changes the scene:\n" + written);

	return 0;
}
