// Source/Material/InterpretPacket.cpp

#include "Material/InterpretPacket.h"

#include "Core/SIMD.h"

namespace
{
	namespace simd = core::simd;

	constexpr u32 COMPONENT_COUNT = 4; // x, y, z, w
	constexpr u32 VALUE_FLOATS = COMPONENT_COUNT * material::PACKET_WIDTH; // floats of one IR value in the scratch

	// One IR value of PACKET_WIDTH pixels: m_Component[c] holds component c of every lane.
	struct PacketValue
	{
		simd::Float4 m_Component[COMPONENT_COUNT];
	};

	f32* ValueFloats(material::PacketScratch& scratch, u32 value)
	{
		return scratch.m_Lanes.data() + static_cast<size_t>(value) * VALUE_FLOATS;
	}

	const f32* ValueFloats(const material::PacketScratch& scratch, u32 value)
	{
		return scratch.m_Lanes.data() + static_cast<size_t>(value) * VALUE_FLOATS;
	}

	PacketValue LoadValue(const f32* floats)
	{
		PacketValue value;

		for (u32 c = 0; c < COMPONENT_COUNT; ++c)
		{
			value.m_Component[c] = simd::Load(floats + c * material::PACKET_WIDTH);
		}

		return value;
	}

	void StoreValue(f32* floats, const PacketValue& value)
	{
		for (u32 c = 0; c < COMPONENT_COUNT; ++c)
		{
			simd::Store(floats + c * material::PACKET_WIDTH, value.m_Component[c]);
		}
	}

	PacketValue SplatValue(const material::Vec4& v)
	{
		PacketValue value;
		value.m_Component[0] = simd::Splat(v.x);
		value.m_Component[1] = simd::Splat(v.y);
		value.m_Component[2] = simd::Splat(v.z);
		value.m_Component[3] = simd::Splat(v.w);

		return value;
	}

	// Zeroes the components a type does not have, like MaskToType in Compiler.cpp.
	void MaskValue(PacketValue& value, material::ValueType type)
	{
		for (u32 c = material::ComponentCount(type); c < COMPONENT_COUNT; ++c)
		{
			value.m_Component[c] = simd::Zero();
		}
	}

	// Writes one lane of a value, zeroing the components beyond `componentCount`.
	void StoreLane(f32* floats, u32 lane, const material::Vec4& v, u32 componentCount)
	{
		const f32 components[COMPONENT_COUNT] = { v.x, v.y, v.z, v.w };

		for (u32 c = 0; c < COMPONENT_COUNT; ++c)
		{
			floats[c * material::PACKET_WIDTH + lane] = c < componentCount ? components[c] : 0.0f;
		}
	}

	template <typename F>
	PacketValue MapValue(const PacketValue& a, F f)
	{
		PacketValue result;

		for (u32 c = 0; c < COMPONENT_COUNT; ++c)
		{
			result.m_Component[c] = f(a.m_Component[c]);
		}

		return result;
	}

	template <typename F>
	PacketValue ZipValues(const PacketValue& a, const PacketValue& b, F f)
	{
		PacketValue result;

		for (u32 c = 0; c < COMPONENT_COUNT; ++c)
		{
			result.m_Component[c] = f(a.m_Component[c], b.m_Component[c]);
		}

		return result;
	}

	// x < 0 ? 0 : (x > 1 ? 1 : x), as the scalar Saturate (NaN and -0 pass through unchanged).
	simd::Float4 SaturateLanes(simd::Float4 x)
	{
		const simd::Float4 zero = simd::Zero();
		const simd::Float4 one = simd::Splat(1.0f);
		const simd::Float4 cappedAtOne = simd::Select(simd::Greater(x, one), one, x);

		return simd::Select(simd::Less(x, zero), zero, cappedAtOne);
	}

	// x > 0 ? sqrt(x) : 0, as the scalar SquareRootOrZero (NaN and -0 give +0).
	simd::Float4 SquareRootOrZeroLanes(simd::Float4 x)
	{
		const simd::Float4 isPositive = simd::Greater(x, simd::Zero());
		const simd::Float4 root = simd::Sqrt(x);

		return simd::Select(isPositive, root, simd::Zero());
	}

	// a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w, added left to right like the scalar Dot4.
	simd::Float4 DotLanes(const PacketValue& a, const PacketValue& b)
	{
		const simd::Float4 xy =
			simd::Add(simd::Mul(a.m_Component[0], b.m_Component[0]), simd::Mul(a.m_Component[1], b.m_Component[1]));

		const simd::Float4 xyz = simd::Add(xy, simd::Mul(a.m_Component[2], b.m_Component[2]));

		return simd::Add(xyz, simd::Mul(a.m_Component[3], b.m_Component[3]));
	}

	// A value whose x is `first` and whose other components are 0 (DOT, LENGTH, EXTRACT).
	PacketValue ScalarValue(simd::Float4 first)
	{
		PacketValue value;
		value.m_Component[0] = first;

		for (u32 c = 1; c < COMPONENT_COUNT; ++c)
		{
			value.m_Component[c] = simd::Zero();
		}

		return value;
	}

	// The ops that are one exactly rounded Float4 step per component. False = not handled here.
	bool EvaluateArithmetic(material::Op op, const PacketValue* args, PacketValue& result)
	{
		switch (op)
		{
			case material::Op::ADD: result = ZipValues(args[0], args[1], simd::Add); return true;
			case material::Op::SUBTRACT: result = ZipValues(args[0], args[1], simd::Sub); return true;
			case material::Op::MULTIPLY: result = ZipValues(args[0], args[1], simd::Mul); return true;
			case material::Op::ABSOLUTE: result = MapValue(args[0], simd::Abs); return true;
			case material::Op::SATURATE: result = MapValue(args[0], SaturateLanes); return true;
			case material::Op::SQUARE_ROOT: result = MapValue(args[0], SquareRootOrZeroLanes); return true;
			case material::Op::SPLAT:
			{
				const simd::Float4 x = args[0].m_Component[0];
				result = MapValue
				(
					args[0],
					[x](simd::Float4)
					{
						return x;
					}
				);

				return true;
			}
			case material::Op::MIX:
			{
				const simd::Float4 factor = args[0].m_Component[0];
				result = ZipValues
				(
					args[1],
					args[2],
					[factor](simd::Float4 a, simd::Float4 b)
					{
						return simd::Add(a, simd::Mul(simd::Sub(b, a), factor));
					}
				);

				return true;
			}
			default: return false;
		}
	}

	// The reductions and rearrangements. False = not handled here.
	bool EvaluateVector(material::Op op, u32 immediate, const PacketValue* args, PacketValue& result)
	{
		switch (op)
		{
			case material::Op::DOT: result = ScalarValue(DotLanes(args[0], args[1])); return true;
			case material::Op::LENGTH: result = ScalarValue(simd::Sqrt(DotLanes(args[0], args[0]))); return true;
			case material::Op::COMBINE_XYZ:
				result = ScalarValue(args[0].m_Component[0]);
				result.m_Component[1] = args[1].m_Component[0];
				result.m_Component[2] = args[2].m_Component[0];
				return true;
			case material::Op::EXTRACT:
			{
				// the scalar Component() maps every index above 2 to w
				const u32 component = immediate < COMPONENT_COUNT ? immediate : COMPONENT_COUNT - 1;
				result = ScalarValue(args[0].m_Component[component]);

				return true;
			}
			default: return false;
		}
	}

	const material::Vec4& AttributeOf(const material::MaterialInputs& inputs, material::Attribute attribute)
	{
		switch (attribute)
		{
			case material::Attribute::UV: return inputs.m_Uv;
			case material::Attribute::NORMAL: return inputs.m_Normal;
			case material::Attribute::POSITION: return inputs.m_Position;
			default: return inputs.m_ViewDirection;
		}
	}

	PacketValue GatherAttribute(const material::MaterialInputs* inputs, material::Attribute attribute)
	{
		f32 staging[VALUE_FLOATS];

		for (u32 lane = 0; lane < material::PACKET_WIDTH; ++lane)
		{
			StoreLane(staging, lane, AttributeOf(inputs[lane], attribute), COMPONENT_COUNT);
		}

		return LoadValue(staging);
	}

	// CONSTANT, PARAMETER and ATTRIBUTE: no arguments. False = not a source op.
	bool EvaluateSource
	(
		const material::IR& ir,
		u32 i,
		const material::MaterialInputs* inputs,
		const std::vector<material::Vec4>& parameterValues,
		PacketValue& result
	)
	{
		const u32 immediate = ir.m_Immediate[i];

		switch (ir.m_Op[i])
		{
			case material::Op::CONSTANT: result = SplatValue(ir.m_Constants[immediate]); return true;
			case material::Op::PARAMETER:
				result = SplatValue(immediate < parameterValues.size() ? parameterValues[immediate] : material::Vec4{});
				return true;
			case material::Op::ATTRIBUTE:
				result = GatherAttribute(inputs, static_cast<material::Attribute>(immediate));
				return true;
			default: return false;
		}
	}

	// The scalar path of one instruction for every lane: the same EvaluateOp / SampleTexture calls as Interpret.
	void EvaluateLanesScalar
	(
		const material::IR& ir,
		u32 i,
		const material::MaterialInputs* inputs,
		material::PacketScratch& scratch
	)
	{
		const material::Op op = ir.m_Op[i];
		const material::ValueType type = ir.m_Type[i];
		const u32 argumentCount = ir.m_ArgumentCount[i];
		const u32 componentCount = material::ComponentCount(type);
		f32* out = ValueFloats(scratch, i);
		material::Vec4 args[material::SURFACE_FIELD_COUNT];

		for (u32 lane = 0; lane < material::PACKET_WIDTH; ++lane)
		{
			for (u32 a = 0; a < argumentCount; ++a)
			{
				args[a] = material::PacketValueAt(scratch, material::Argument(ir, i, a), lane);
			}

			material::Vec4 result;

			if (op == material::Op::TEXTURE)
			{
				const material::RGBA8Image white{};
				const material::MaterialInputs& laneInputs = inputs[lane];
				const material::RGBA8Image& texture = laneInputs.m_Textures ? laneInputs.m_Textures[ir.m_Immediate[i]] : white;
				result = material::SampleTexture(texture, args[0].x, args[0].y);
			}
			else
			{
				result = material::EvaluateOp(op, type, ir.m_Immediate[i], args, argumentCount);
			}

			StoreLane(out, lane, result, componentCount);
		}
	}

	void EvaluateInstruction
	(
		const material::IR& ir,
		u32 i,
		const material::MaterialInputs* inputs,
		const std::vector<material::Vec4>& parameterValues,
		material::PacketScratch& scratch
	)
	{
		const material::Op op = ir.m_Op[i];
		PacketValue result = ScalarValue(simd::Zero());
		bool isHandled = true;

		if (op == material::Op::SURFACE || op == material::Op::OUTPUT)
		{
			// records, not values: zero like the zero-filled values of Interpret
		}
		else if (!EvaluateSource(ir, i, inputs, parameterValues, result))
		{
			PacketValue args[material::SURFACE_FIELD_COUNT];

			for (u32 a = 0; a < ir.m_ArgumentCount[i]; ++a)
			{
				args[a] = LoadValue(ValueFloats(scratch, material::Argument(ir, i, a)));
			}

			isHandled = EvaluateArithmetic(op, args, result) || EvaluateVector(op, ir.m_Immediate[i], args, result);
		}

		if (!isHandled)
		{
			EvaluateLanesScalar(ir, i, inputs, scratch);

			return;
		}

		if (op != material::Op::CONSTANT) // Interpret copies constants unmasked
		{
			MaskValue(result, ir.m_Type[i]);
		}

		StoreValue(ValueFloats(scratch, i), result);
	}
} // namespace

namespace material
{
	void ReservePacketScratch(PacketScratch& scratch, const IR& ir)
	{
		scratch.m_Lanes.assign(static_cast<size_t>(ir.Count()) * VALUE_FLOATS, 0.0f);
		scratch.m_ScalarValues.assign(ir.Count(), Vec4{});
	}

	void InterpretPacket
	(
		const IR& ir,
		const MaterialInputs* inputs,
		const std::vector<Vec4>& parameters,
		PacketScratch& scratch
	)
	{
		const std::vector<Vec4>& parameterValues = parameters.empty() ? ir.m_Parameters : parameters;

		for (u32 i = 0; i < ir.Count(); ++i)
		{
			EvaluateInstruction(ir, i, inputs, parameterValues, scratch);
		}
	}

	Vec4 PacketValueAt(const PacketScratch& scratch, u32 valueId, u32 lane)
	{
		const f32* floats = ValueFloats(scratch, valueId);

		return
		{
			.x = floats[0 * PACKET_WIDTH + lane],
			.y = floats[1 * PACKET_WIDTH + lane],
			.z = floats[2 * PACKET_WIDTH + lane],
			.w = floats[3 * PACKET_WIDTH + lane],
		};
	}
} // namespace material
