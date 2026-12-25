// Source/Fuzz/FuzzSupport.h
// Shared by the libFuzzer targets of this folder: the reflection registry and node catalogue the editor builds, and
// FUZZ_REQUIRE, which ends the process (libFuzzer then keeps the input) when a property of a loader does not hold.

#pragma once

#include <cstdio>
#include <cstdlib>
#include <string>

#include "Core/BasicTypes.h"
#include "Material/NodeCatalog.h"
#include "Reflect/Registry.h"

// message is built only when the condition fails: a conditional expression, so passing inputs allocate nothing
#define FUZZ_REQUIRE(condition, message) \
	((condition) ? void() : fuzz::FailRequirement(#condition, __FILE__, __LINE__, (message)))

namespace fuzz
{
	[[noreturn]] inline void FailRequirement(const char* condition, const char* file, int line, const std::string& message)
	{
		std::fprintf(stderr, "FUZZ_REQUIRE(%s) failed at %s:%d: %s\n", condition, file, line, message.c_str());
		std::abort();
	}

	inline const material::NodeCatalog& Catalog()
	{
		static const material::NodeCatalog catalogue = []
		{
			reflect::Registry registry = reflect::MakeRegistry();
			material::RegisterNodeRecords(registry);
			material::NodeCatalog built;
			std::string errors;
			FUZZ_REQUIRE(material::BuildNodeCatalog(registry, built, &errors), errors);

			return built;
		}();

		return catalogue;
	}
} // namespace fuzz
