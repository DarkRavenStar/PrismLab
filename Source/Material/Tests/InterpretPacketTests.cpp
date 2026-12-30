// Source/Material/Tests/InterpretPacketTests.cpp
// The SIMD packet evaluator against the scalar Interpret: every IR value of every lane for every operation and builtin,
// then InterpretImage over odd image sizes, empty inputs, parameter overrides and several worker counts.

#include <cmath>
#include <cstring>
#include <limits>
#include <vector>

#include "doctest/doctest.h"

#include "Core/SIMD.h"
#include "Jobs/JobSystem.h"
#include "Material/CompileSystem.h"
#include "Material/Compiler.h"
#include "Material/InterpretPacket.h"

namespace mat = material;

namespace
{
	constexpr f32 FLOAT_INFINITY = std::numeric_limits<f32>::infinity();
	constexpr f32 FLOAT_NAN = std::numeric_limits<f32>::quiet_NaN();
	constexpr f32 NON_EXACT_TOLERANCE = 1e-5f; // relative; only where the scalar reference may fuse multiply-adds
	constexpr u32 NO_ARGUMENT_IMMEDIATE = 0;
	constexpr u32 IMAGE_SIZES[] = { 0, 1, 3, 4, 5, 7, 8, 9, 17 };
	constexpr u32 WORKER_COUNTS[] = { 0, 1, 3 };

	bool IsBitwiseBuild()
	{
		return core::simd::IS_BITWISE_EXACT;
	}

	// NaNs compare by classification, everything else by bits where the build is bitwise exact (signed zeros differ).
	bool SameFloat(f32 a, f32 b)
	{
		if (std::isnan(a) || std::isnan(b))
		{
			return std::isnan(a) && std::isnan(b);
		}

		if (IsBitwiseBuild() || !std::isfinite(a) || !std::isfinite(b))
		{
			return std::memcmp(&a, &b, sizeof(f32)) == 0;
		}

		return std::fabs(a - b) <= NON_EXACT_TOLERANCE * (1.0f + std::fabs(a));
	}

	bool SameVec4(const mat::Vec4& a, const mat::Vec4& b)
	{
		return SameFloat(a.x, b.x) && SameFloat(a.y, b.y) && SameFloat(a.z, b.z) && SameFloat(a.w, b.w);
	}

	u32 AddConstant(mat::IR& ir, mat::ValueType type, mat::Vec4 value)
	{
		ir.m_Constants.push_back(value);

		return mat::AppendInstruction(ir, mat::Op::CONSTANT, type, {}, static_cast<u32>(ir.m_Constants.size() - 1), {});
	}

	// An IR with every executable operation on lane-varying (uv), special (NaN, infinity, signed zero, zero divisor) and
	// missing-parameter inputs, with results of every width so the type mask is exercised.
	mat::IR BuildEveryOpProgram()
	{
		mat::IR ir;
		ir.m_Parameters =
		{
			{
				.x = 0.75f,
				.y = -0.5f,
				.z = 2.0f,
				.w = 4.0f,
			},
		};

		const u32 uv =
			mat::AppendInstruction(ir, mat::Op::ATTRIBUTE, mat::ValueType::F2, {}, static_cast<u32>(mat::Attribute::UV), {});

		const u32 position = mat::AppendInstruction
		(
			ir,
			mat::Op::ATTRIBUTE,
			mat::ValueType::F3,
			{},
			static_cast<u32>(mat::Attribute::POSITION),
			{}
		);

		const u32 normal = mat::AppendInstruction
		(
			ir,
			mat::Op::ATTRIBUTE,
			mat::ValueType::F3,
			{},
			static_cast<u32>(mat::Attribute::NORMAL),
			{}
		);

		const u32 view = mat::AppendInstruction
		(
			ir,
			mat::Op::ATTRIBUTE,
			mat::ValueType::F3,
			{},
			static_cast<u32>(mat::Attribute::VIEW_DIRECTION),
			{}
		);

		const u32 u = mat::AppendInstruction(ir, mat::Op::EXTRACT, mat::ValueType::F1, { uv }, 0, {});
		const u32 v = mat::AppendInstruction(ir, mat::Op::EXTRACT, mat::ValueType::F1, { uv }, 1, {});
		const u32 wLane = mat::AppendInstruction(ir, mat::Op::EXTRACT, mat::ValueType::F1, { uv }, 7, {});
		const u32 varying = mat::AppendInstruction(ir, mat::Op::SPLAT, mat::ValueType::F4, { u }, NO_ARGUMENT_IMMEDIATE, {});
		const u32 mixed =
			mat::AppendInstruction(ir, mat::Op::COMBINE_XYZ, mat::ValueType::F3, { u, v, wLane }, NO_ARGUMENT_IMMEDIATE, {});

		const u32 plain = AddConstant
		(
			ir,
			mat::ValueType::F4,
			{
				.x = 0.25f,
				.y = -1.5f,
				.z = 3.0f,
				.w = -0.0f,
			}
		);

		const u32 special = AddConstant
		(
			ir,
			mat::ValueType::F4,
			{
				.x = FLOAT_NAN,
				.y = FLOAT_INFINITY,
				.z = -FLOAT_INFINITY,
				.w = 0.0f,
			}
		);

		const u32 zeros = AddConstant
		(
			ir,
			mat::ValueType::F4,
			{
				.x = 0.0f,
				.y = -0.0f,
				.z = 0.0f,
				.w = 0.0f,
			}
		);

		const u32 edgeLow = AddConstant
		(
			ir,
			mat::ValueType::F4,
			{
				.x = 0.25f,
				.y = 0.5f,
				.z = 0.75f,
				.w = 0.5f,
			}
		);

		const u32 edgeHigh = AddConstant
		(
			ir,
			mat::ValueType::F4,
			{
				.x = 0.75f,
				.y = 0.5f,
				.z = 0.25f,
				.w = 2.0f,
			}
		);

		const u32 scale = AddConstant(ir, mat::ValueType::F1, { .x = 3.0f });
		const u32 ior = AddConstant(ir, mat::ValueType::F1, { .x = 1.5f });
		const u32 parameter = mat::AppendInstruction(ir, mat::Op::PARAMETER, mat::ValueType::F4, {}, 0, {});
		const u32 missingParameter = mat::AppendInstruction(ir, mat::Op::PARAMETER, mat::ValueType::F4, {}, 5, {});
		const u32 inputs[] = { varying, plain, special, zeros, parameter, missingParameter, edgeLow };
		const mat::Op binaryOps[] =
		{
			mat::Op::ADD,
			mat::Op::SUBTRACT,
			mat::Op::MULTIPLY,
			mat::Op::DIVIDE,
			mat::Op::POWER,
			mat::Op::MINIMUM,
			mat::Op::MAXIMUM,
		};

		const mat::Op unaryOps[] =
		{
			mat::Op::SATURATE,
			mat::Op::ABSOLUTE,
			mat::Op::SQUARE_ROOT,
			mat::Op::SINE,
			mat::Op::COSINE,
			mat::Op::FLOOR,
			mat::Op::FRACTION,
			mat::Op::LENGTH,
			mat::Op::NORMALIZE,
		};

		const mat::ValueType types[] = { mat::ValueType::F4, mat::ValueType::F3, mat::ValueType::F2, mat::ValueType::F1 };

		for (const mat::ValueType type : types)
		{
			for (const u32 a : inputs)
			{
				for (const mat::Op op : unaryOps)
				{
					mat::AppendInstruction(ir, op, type, { a }, NO_ARGUMENT_IMMEDIATE, {});
				}

				for (const mat::Op op : binaryOps)
				{
					mat::AppendInstruction(ir, op, type, { a, varying }, NO_ARGUMENT_IMMEDIATE, {});
					mat::AppendInstruction(ir, op, type, { special, a }, NO_ARGUMENT_IMMEDIATE, {});
				}

				mat::AppendInstruction(ir, mat::Op::DOT, type, { a, plain }, NO_ARGUMENT_IMMEDIATE, {});
				mat::AppendInstruction(ir, mat::Op::SMOOTH_STEP, type, { a, edgeLow, edgeHigh }, NO_ARGUMENT_IMMEDIATE, {});
				mat::AppendInstruction
				(
					ir,
					mat::Op::SMOOTH_STEP,
					type,
					{ varying, edgeLow, edgeLow },
					NO_ARGUMENT_IMMEDIATE,
					{}
				);

				mat::AppendInstruction
				(
					ir,
					mat::Op::REMAP,
					type,
					{ a, edgeLow, edgeHigh, plain, varying },
					NO_ARGUMENT_IMMEDIATE,
					{}
				);

				mat::AppendInstruction(ir, mat::Op::MIX, type, { u, a, plain }, NO_ARGUMENT_IMMEDIATE, {});
				mat::AppendInstruction(ir, mat::Op::MIX, type, { ior, a, varying }, NO_ARGUMENT_IMMEDIATE, {});
				mat::AppendInstruction(ir, mat::Op::SPLAT, type, { u }, NO_ARGUMENT_IMMEDIATE, {});
			}
		}

		for (u32 component = 0; component < 6; ++component)
		{
			mat::AppendInstruction(ir, mat::Op::EXTRACT, mat::ValueType::F1, { special }, component, {});
			mat::AppendInstruction(ir, mat::Op::EXTRACT, mat::ValueType::F1, { varying }, component, {});
		}

		mat::AppendInstruction(ir, mat::Op::COMBINE_XYZ, mat::ValueType::F3, { u, ior, scale }, NO_ARGUMENT_IMMEDIATE, {});
		const u32 checker = mat::AppendInstruction
		(
			ir,
			mat::Op::CALL,
			mat::ValueType::F3,
			{ uv, scale },
			static_cast<u32>(mat::Builtin::CHECKER),
			{}
		);

		mat::AppendInstruction
		(
			ir,
			mat::Op::CALL,
			mat::ValueType::F1,
			{ ior, normal, view },
			static_cast<u32>(mat::Builtin::FRESNEL_SCHLICK),
			{}
		);

		mat::AppendInstruction
		(
			ir,
			mat::Op::CALL,
			mat::ValueType::F1,
			{ u, position, mixed },
			static_cast<u32>(mat::Builtin::FRESNEL_SCHLICK),
			{}
		);

		const u32 texture = mat::AppendInstruction(ir, mat::Op::TEXTURE, mat::ValueType::F4, { uv }, 1, {});
		mat::AppendInstruction(ir, mat::Op::TEXTURE, mat::ValueType::F3, { uv }, 0, {});
		const u32 opaque = AddConstant(ir, mat::ValueType::F1, { .x = 1.0f });
		const u32 surface = mat::AppendInstruction
		(
			ir,
			mat::Op::SURFACE,
			mat::ValueType::SURFACE,
			{ checker, opaque, opaque, ior, texture, normal, opaque },
			NO_ARGUMENT_IMMEDIATE,
			{}
		);

		mat::AppendInstruction(ir, mat::Op::OUTPUT, mat::ValueType::NONE, { surface }, NO_ARGUMENT_IMMEDIATE, {});

		return ir;
	}

	// Every value of one packet at (x .. x + PACKET_WIDTH - 1, y) against a scalar Interpret per pixel; returns the mismatches.
	u32 CountPacketMismatches(const mat::IR& ir, const std::vector<mat::Vec4>& parameters, u32 x, u32 y, u32 width, u32 height)
	{
		mat::PacketScratch scratch;
		mat::ReservePacketScratch(scratch, ir);
		mat::MaterialInputs inputs[mat::PACKET_WIDTH];

		for (u32 lane = 0; lane < mat::PACKET_WIDTH; ++lane)
		{
			inputs[lane] = mat::ImagePixelInputs(x + lane, y, width, height);
		}

		mat::InterpretPacket(ir, inputs, parameters, scratch);
		u32 mismatches = 0;

		for (u32 lane = 0; lane < mat::PACKET_WIDTH; ++lane)
		{
			std::vector<mat::Vec4> values;
			mat::MaterialSurface surface;
			mat::Interpret(ir, inputs[lane], parameters, values, &surface);

			for (u32 value = 0; value < ir.Count(); ++value)
			{
				mismatches += SameVec4(mat::PacketValueAt(scratch, value, lane), values[value]) ? 0u : 1u;
			}
		}

		return mismatches;
	}

	std::vector<mat::Vec4> ReferenceImage
	(
		const mat::IR& ir,
		const std::vector<mat::Vec4>& parameters,
		u32 width,
		u32 height,
		const std::vector<u32>& valueIds
	)
	{
		std::vector<mat::Vec4> reference;

		for (u32 y = 0; y < height; ++y)
		{
			for (u32 x = 0; x < width; ++x)
			{
				std::vector<mat::Vec4> values;
				mat::MaterialSurface surface;
				mat::Interpret(ir, mat::ImagePixelInputs(x, y, width, height), parameters, values, &surface);

				for (const u32 id : valueIds)
				{
					reference.push_back(values[id]);
				}
			}
		}

		return reference;
	}

	u32 CountImageMismatches(const std::vector<mat::Vec4>& colors, const std::vector<mat::Vec4>& reference)
	{
		if (colors.size() != reference.size())
		{
			return static_cast<u32>(reference.size() + 1);
		}

		u32 mismatches = 0;

		for (size_t i = 0; i < colors.size(); ++i)
		{
			mismatches += SameVec4(colors[i], reference[i]) ? 0u : 1u;
		}

		return mismatches;
	}
} // namespace

TEST_CASE("InterpretPacketMatchesScalarInterpretForEveryValue")
{
	const mat::IR ir = BuildEveryOpProgram();
	const std::vector<mat::Vec4> overrides =
	{
		{
			.x = -2.5f,
			.y = FLOAT_NAN,
			.z = 0.0f,
			.w = -0.0f,
		},
	};

	constexpr u32 SAMPLE_WIDTH = 16;
	constexpr u32 SAMPLE_HEIGHT = 3;

	REQUIRE(ir.Count() > 500);

	for (u32 y = 0; y < SAMPLE_HEIGHT; ++y)
	{
		for (u32 x = 0; x + mat::PACKET_WIDTH <= SAMPLE_WIDTH; x += mat::PACKET_WIDTH)
		{
			CHECK(CountPacketMismatches(ir, {}, x, y, SAMPLE_WIDTH, SAMPLE_HEIGHT) == 0);
			CHECK(CountPacketMismatches(ir, overrides, x, y, SAMPLE_WIDTH, SAMPLE_HEIGHT) == 0);
		}
	}
}

TEST_CASE("InterpretImageMatchesScalarInterpretForOddSizesAndWorkerCounts")
{
	const mat::IR ir = BuildEveryOpProgram();
	const std::vector<mat::Vec4> overrides =
	{
		{
			.x = 9.0f,
			.y = 0.5f,
			.z = -1.0f,
			.w = 3.0f,
		},
	};

	const std::vector<u32> valueIdSets[] =
	{
		{},
		{ 0 },
		{ ir.Count() - 1, 5, 5, ir.Count() / 2 },
	};

	for (const u32 width : IMAGE_SIZES)
	{
		for (const u32 height : { 0u, 1u, 5u })
		{
			for (const std::vector<u32>& valueIds : valueIdSets)
			{
				for (const u32 workers : WORKER_COUNTS)
				{
					jobs::JobSystem jobSystem(workers);
					std::vector<mat::Vec4> colors;
					std::vector<mat::Vec4> overridden;
					mat::InterpretImage({ .m_Jobs = &jobSystem }, ir, {}, width, height, valueIds, colors);
					mat::InterpretImage({ .m_Jobs = &jobSystem }, ir, overrides, width, height, valueIds, overridden);
					CHECK(CountImageMismatches(colors, ReferenceImage(ir, {}, width, height, valueIds)) == 0);
					CHECK(CountImageMismatches(overridden, ReferenceImage(ir, overrides, width, height, valueIds)) == 0);
				}
			}
		}
	}
}

TEST_CASE("InterpretImageUsesTheSlotCountAsItsItemCount")
{
	const mat::IR ir = BuildEveryOpProgram();
	const std::vector<u32> valueIds = { ir.Count() - 1 };

	for (const u32 workers : WORKER_COUNTS)
	{
		jobs::JobSystem jobSystem(workers);
		const mat::MaterialContext context{ .m_Jobs = &jobSystem };
		const u32 slotCount = mat::ImageSlotCount(context, 64);
		std::vector<mat::Vec4> colors;
		const jobs::JobStats before = jobs::GetJobStats(jobSystem);
		mat::InterpretImage(context, ir, {}, 9, 64, valueIds, colors);
		const jobs::JobStats after = jobs::GetJobStats(jobSystem);
		CHECK(slotCount >= 1);
		CHECK(slotCount <= 64);
		CHECK(after.m_ParallelForItemCount - before.m_ParallelForItemCount == slotCount);
		CHECK(mat::ImageSlotCount(context, 2) == (slotCount < 2 ? slotCount : 2));
		CHECK(mat::ImageSlotCount(context, 0) == 0);
	}

	CHECK(mat::ImageSlotCount({}, 64) >= 1); // no job system: still at least one slot
}

TEST_CASE("InterpretImageKeepsItsSlotsBetweenCallsOfDifferentPrograms")
{
	// one `slots` across a large program, a two-instruction one and the large one again: the colours equal a fresh run
	// each time, and the slot buffers are not reallocated (the smaller program fits in what the larger one made)
	const mat::IR large = BuildEveryOpProgram();
	mat::IR small;
	constexpr u32 UV_ATTRIBUTE = static_cast<u32>(mat::Attribute::UV);
	constexpr u32 POSITION_ATTRIBUTE = static_cast<u32>(mat::Attribute::POSITION);
	const u32 uv = mat::AppendInstruction(small, mat::Op::ATTRIBUTE, mat::ValueType::F2, {}, UV_ATTRIBUTE, {});
	const u32 position = mat::AppendInstruction(small, mat::Op::ATTRIBUTE, mat::ValueType::F3, {}, POSITION_ATTRIBUTE, {});

	const std::vector<u32> largeIds = { large.Count() - 1, 5 };
	const std::vector<u32> smallIds = { position, uv };
	constexpr u32 WIDTH = 9;
	constexpr u32 HEIGHT = 5;

	for (const u32 workers : WORKER_COUNTS)
	{
		jobs::JobSystem jobSystem(workers);
		const mat::MaterialContext context{ .m_Jobs = &jobSystem };
		std::vector<mat::PacketScratch> slots;
		const mat::IR* const programs[] = { &large, &small, &large };
		const std::vector<u32>* const idSets[] = { &largeIds, &smallIds, &largeIds };
		const f32* firstBuffer = nullptr;

		for (u32 call = 0; call < 3; ++call)
		{
			CAPTURE(workers);
			CAPTURE(call);
			std::vector<mat::Vec4> reused;
			std::vector<mat::Vec4> fresh;
			mat::InterpretImage(context, *programs[call], {}, WIDTH, HEIGHT, *idSets[call], reused, slots);
			mat::InterpretImage(context, *programs[call], {}, WIDTH, HEIGHT, *idSets[call], fresh);
			CHECK(CountImageMismatches(reused, fresh) == 0);
			CHECK(CountImageMismatches(reused, ReferenceImage(*programs[call], {}, WIDTH, HEIGHT, *idSets[call])) == 0);
			REQUIRE(slots.size() == mat::ImageSlotCount(context, HEIGHT));
			firstBuffer = call == 0 ? slots[0].m_Lanes.data() : firstBuffer;
			CHECK(slots[0].m_Lanes.data() == firstBuffer);
		}
	}
}
