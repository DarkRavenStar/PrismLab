// Source/Material/Tests/MaterialTestSupport.h
// What the tests that compare two ways of evaluating one material share: the node catalogue, when two numbers count as the
// same.

#pragma once

#include <algorithm>
#include <cmath>
#include <string>

#include "doctest/doctest.h"

#include "Core/SIMD.h"
#include "Material/Compiler.h"
#include "Material/NodeCatalog.h"
#include "Material/Tests/SurfaceNumbers.h"
#include "Reflect/Registry.h"

namespace material::test
{
	// The packet evaluator equals the scalar one bit for bit, except where the compiler may fuse the scalar multiply-adds.
	inline constexpr f32 PACKET_TOLERANCE = core::simd::IS_BITWISE_EXACT ? 0.0f : 1e-5f;

	// Equal, or both not a number, or both finite and within the tolerance (relative above 1, absolute below).
	inline bool IsSameNumber(f32 first, f32 second, f32 tolerance)
	{
		if (first == second || (std::isnan(first) && std::isnan(second)))
		{
			return true;
		}

		const bool isFinite = std::isfinite(first) && std::isfinite(second);

		return isFinite && std::fabs(first - second) <= tolerance * std::max(1.0f, std::fabs(first));
	}

	inline const NodeCatalog& TestCatalog()
	{
		static const NodeCatalog catalogue = []
		{
			reflect::Registry registry = reflect::MakeRegistry();
			RegisterNodeRecords(registry);
			NodeCatalog created;
			std::string errors;
			REQUIRE_MESSAGE(BuildNodeCatalog(registry, created, &errors), errors);

			return created;
		}();

		return catalogue;
	}
} // namespace material::test
