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

TEST_CASE("ThumbnailCacheKeepsKeysThatShareOneHashApart")
{
	editor::MaterialDocument::ThumbnailCache cache;
	// The same primary hash (so the same table slot) and different check hashes: two expressions whose first hash collided.
	const editor::MaterialDocument::ThumbnailKey first = { .m_Primary = 7, .m_Check = 100 };
	const editor::MaterialDocument::ThumbnailKey second = { .m_Primary = 7, .m_Check = 200 };

	const u32 firstIndex = cache.Insert(first);
	CHECK(cache.Find(second) == ui::INVALID_INDEX);
	const u32 secondIndex = cache.Insert(second);

	CHECK(firstIndex != secondIndex);
	CHECK(cache.Find(first) == firstIndex);
	CHECK(cache.Find(second) == secondIndex);
	// the same key again is the same entry
	CHECK(cache.Insert(second) == secondIndex);
	CHECK(cache.m_Keys.size() == 2);

	// a thumbnail written under one key is not seen under the other
	cache.m_Pixels[firstIndex][0] = 0xff00ff00u;
	CHECK(cache.m_Pixels[secondIndex][0] != cache.m_Pixels[firstIndex][0]);

	cache.Clear();
	CHECK(cache.Find(first) == ui::INVALID_INDEX);
	CHECK(cache.m_Keys.empty());
}

namespace
{
	// constant -> (constant + parameter) * constant: a constant, a parameter and operand edges
	constexpr u32 SMALL_EXPRESSION_INSTRUCTION_COUNT = 5;

	material::IR MakeSmallExpression(f32 constantValue, f32 parameterValue)
	{
		material::IR ir;
		ir.m_Constants.push_back
		(
			{
				.x = constantValue,
				.y = 0.5f,
				.z = 0.25f,
				.w = 1.0f,
			}
		);

		ir.m_Parameters.push_back
		(
			{
				.x = parameterValue,
				.y = 0.0f,
				.z = 0.0f,
				.w = 0.0f,
			}
		);

		const u32 constant = material::AppendInstruction(ir, material::Op::CONSTANT, material::ValueType::F1, {}, 0, {});
		const u32 parameter = material::AppendInstruction(ir, material::Op::PARAMETER, material::ValueType::F1, {}, 0, {});
		const u32 sum =
			material::AppendInstruction(ir, material::Op::ADD, material::ValueType::F1, { constant, parameter }, 0, {});

		material::AppendInstruction(ir, material::Op::MULTIPLY, material::ValueType::F1, { sum, constant }, 0, {});

		// a fifth instruction that reads only the parameter, so the parameter value reaches a second consumer
		material::AppendInstruction(ir, material::Op::SATURATE, material::ValueType::F1, { parameter }, 0, {});

		return ir;
	}
} // namespace

TEST_CASE("InstructionKeysHaveDifferentHalvesAndFollowConstantsAndParameters")
{
	const material::IR base = MakeSmallExpression(0.75f, 2.0f);
	REQUIRE(base.Count() == SMALL_EXPRESSION_INSTRUCTION_COUNT);

	std::vector<editor::MaterialDocument::ThumbnailKey> baseKeys;
	editor::ComputeInstructionKeys(base, baseKeys);
	REQUIRE(baseKeys.size() == SMALL_EXPRESSION_INSTRUCTION_COUNT);

	// the two halves are made by different mixing steps from different seeds, so they never agree
	for (const editor::MaterialDocument::ThumbnailKey& key : baseKeys)
	{
		CHECK(key.m_Check != key.m_Primary);
	}

	// the same expression twice gives the same keys
	std::vector<editor::MaterialDocument::ThumbnailKey> again;
	editor::ComputeInstructionKeys(MakeSmallExpression(0.75f, 2.0f), again);
	CHECK(again == baseKeys);

	// one constant changed: that instruction and everything that reads it differ in BOTH halves; the parameter and the
	// instruction that reads only the parameter keep their keys
	std::vector<editor::MaterialDocument::ThumbnailKey> otherConstant;
	editor::ComputeInstructionKeys(MakeSmallExpression(0.5f, 2.0f), otherConstant);
	REQUIRE(otherConstant.size() == baseKeys.size());
	const u32 constantInstruction = 0;
	const u32 parameterInstruction = 1;
	const u32 sumInstruction = 2;
	const u32 productInstruction = 3;
	const u32 parameterReaderInstruction = 4;

	for (const u32 changed : { constantInstruction, sumInstruction, productInstruction })
	{
		CHECK(otherConstant[changed].m_Primary != baseKeys[changed].m_Primary);
		CHECK(otherConstant[changed].m_Check != baseKeys[changed].m_Check);
	}

	CHECK(otherConstant[parameterInstruction] == baseKeys[parameterInstruction]);
	CHECK(otherConstant[parameterReaderInstruction] == baseKeys[parameterReaderInstruction]);

	// one parameter value changed: the parameter, the sum, the product and the reader differ in both halves
	std::vector<editor::MaterialDocument::ThumbnailKey> otherParameter;
	editor::ComputeInstructionKeys(MakeSmallExpression(0.75f, 3.0f), otherParameter);
	REQUIRE(otherParameter.size() == baseKeys.size());
	CHECK(otherParameter[constantInstruction] == baseKeys[constantInstruction]);

	for (const u32 changed : { parameterInstruction, sumInstruction, productInstruction, parameterReaderInstruction })
	{
		CHECK(otherParameter[changed].m_Primary != baseKeys[changed].m_Primary);
		CHECK(otherParameter[changed].m_Check != baseKeys[changed].m_Check);
	}
}

TEST_CASE("ThumbnailCacheGrowsWithManyKeysOnOneSlot")
{
	editor::MaterialDocument::ThumbnailCache cache;
	constexpr u32 KEY_COUNT = 200; // past the first table size (64), so the table is rebuilt with colliding keys in it

	for (u32 i = 0; i < KEY_COUNT; ++i)
	{
		CHECK(cache.Insert({ .m_Primary = 3, .m_Check = i }) == i);
	}

	for (u32 i = 0; i < KEY_COUNT; ++i)
	{
		CHECK(cache.Find({ .m_Primary = 3, .m_Check = i }) == i);
	}

	CHECK(cache.Find({ .m_Primary = 3, .m_Check = KEY_COUNT }) == ui::INVALID_INDEX);
}
