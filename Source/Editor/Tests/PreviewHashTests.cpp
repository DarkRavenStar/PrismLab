// Source/Editor/Tests/PreviewHashTests.cpp
// The thumbnail cache key: values that differ must hash differently.

#include <bit>

#include "doctest/doctest.h"

#include "Editor/MaterialDocument.h"

TEST_CASE("PreviewValueHashSeparatesValuesThatDifferInTwoComponents")
{
	const material::Vec4 first
	{
		.x = 0.5f,
		.y = 0.25f,
		.z = 0.5f,
		.w = 1.0f,
	};

	// One bit of z and one bit of x flipped: an XOR of shifted component bits maps both values to the same number.
	material::Vec4 second = first;
	second.z = std::bit_cast<f32>(std::bit_cast<u32>(first.z) ^ (1u << 23));
	second.x = std::bit_cast<f32>(std::bit_cast<u32>(first.x) ^ (1u << 8));
	REQUIRE(second.z != first.z);
	CHECK(editor::HashPreviewValue(first) != editor::HashPreviewValue(second));
	CHECK(editor::HashPreviewValue(first) == editor::HashPreviewValue(material::Vec4(first)));
}
