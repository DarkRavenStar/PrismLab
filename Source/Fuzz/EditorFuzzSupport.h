// Source/Fuzz/EditorFuzzSupport.h
// The registry the editor's files are read with.

#pragma once

#include <string>

#include "Fuzz/FuzzSupport.h"

#include "Editor/Workspace.h"

namespace fuzz
{
	inline const reflect::Registry& EditorRegistry()
	{
		static const reflect::Registry registry = []
		{
			reflect::Registry created = reflect::MakeRegistry();
			editor::RegisterEditorReflection(created);
			material::RegisterNodeRecords(created);
			std::string errors;
			FUZZ_REQUIRE(reflect::FinalizeRegistry(created, &errors), errors);

			return created;
		}();

		return registry;
	}
} // namespace fuzz
