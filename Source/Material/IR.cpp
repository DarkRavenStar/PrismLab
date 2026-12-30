// Source/Material/IR.cpp
// IR helpers: append, names, the text dump used by golden tests.

#include "Material/IR.h"

#include <algorithm>
#include <cstdio>

#include "Core/Assert.h"

namespace
{
	// m_ArgumentCount is a byte per instruction.
	[[maybe_unused]] constexpr u32 MAXIMUM_ARGUMENT_COUNT = 0xffu; // read only by CORE_ASSERT, which release builds drop

	// Fills one place per slot (places.size() == ir.m_Parameters.size()) in the places' own memory: m_ComponentCount first
	// collects the widest read of the slot, then the slots are laid out in order.
	void FillParameterPlaces(const material::IR& ir, std::span<material::ParameterPlace> places)
	{
		for (material::ParameterPlace& place : places)
		{
			place.m_ComponentCount = 0;
		}

		const size_t placeCount = places.size();

		for (u32 i = 0; i < ir.Count(); ++i)
		{
			if (ir.m_Op[i] == material::Op::PARAMETER && ir.m_Immediate[i] < placeCount)
			{
				u32& componentCount = places[ir.m_Immediate[i]].m_ComponentCount;
				componentCount = std::max(componentCount, material::ComponentCount(ir.m_Type[i]));
			}
		}

		constexpr u32 ROW_FLOATS = material::PARAMETER_ROW_FLOATS;
		u32 nextFloat = 0;

		for (material::ParameterPlace& place : places)
		{
			const u32 componentCount = place.m_ComponentCount != 0 ? place.m_ComponentCount : ROW_FLOATS;

			if (nextFloat % ROW_FLOATS + componentCount > ROW_FLOATS)
			{
				nextFloat += ROW_FLOATS - nextFloat % ROW_FLOATS;
			}

			place =
			{
				.m_FirstFloat = nextFloat,
				.m_ComponentCount = componentCount,
			};

			nextFloat += componentCount;
		}
	}

	// `block` holds ParameterRowCount(places) rows of zeros; every value goes to its place.
	void FillParameterBlock
	(
		std::span<const material::ParameterPlace> places,
		std::span<const material::Vec4> values,
		std::span<f32> block
	)
	{
		for (size_t slot = 0; slot < places.size() && slot < values.size(); ++slot)
		{
			material::WriteParameter(block, places[slot], values[slot]);
		}
	}

	size_t ParameterBlockFloats(std::span<const material::ParameterPlace> places)
	{
		return static_cast<size_t>(material::ParameterRowCount(places)) * material::PARAMETER_ROW_FLOATS;
	}
} // namespace

namespace material
{
	bool PlaceParameters(const IR& ir, core::Array<ParameterPlace>& places)
	{
		if (!core::SetCount(places, ir.m_Parameters.size()))
		{
			return false;
		}

		FillParameterPlaces(ir, core::AsSpan(places));

		return true;
	}

	void PlaceParameters(const IR& ir, std::vector<ParameterPlace>& places)
	{
		places.resize(ir.m_Parameters.size());
		FillParameterPlaces(ir, places);
	}

	std::vector<ParameterPlace> PlaceParameters(const IR& ir)
	{
		std::vector<ParameterPlace> places;
		PlaceParameters(ir, places);

		return places;
	}

	u32 ParameterRowCount(std::span<const ParameterPlace> places)
	{
		if (places.empty())
		{
			return 1;
		}

		const ParameterPlace& last = places.back();

		return (last.m_FirstFloat + last.m_ComponentCount + PARAMETER_ROW_FLOATS - 1) / PARAMETER_ROW_FLOATS;
	}

	void WriteParameter(std::span<f32> block, ParameterPlace place, const Vec4& value)
	{
		if (place.m_FirstFloat + place.m_ComponentCount > block.size())
		{
			return;
		}

		const f32 components[PARAMETER_ROW_FLOATS] = { value.x, value.y, value.z, value.w };
		std::copy(components, components + place.m_ComponentCount, block.begin() + place.m_FirstFloat);
	}

	Vec4 ReadParameter(std::span<const f32> block, ParameterPlace place)
	{
		f32 components[PARAMETER_ROW_FLOATS] = {};

		if (place.m_FirstFloat + place.m_ComponentCount <= block.size())
		{
			std::copy_n(block.begin() + place.m_FirstFloat, place.m_ComponentCount, components);
		}

		return
		{
			.x = components[0],
			.y = components[1],
			.z = components[2],
			.w = components[3],
		};
	}

	bool PackParameterBlock(std::span<const ParameterPlace> places, std::span<const Vec4> values, core::Array<f32>& block)
	{
		const size_t floatCount = ParameterBlockFloats(places);

		if (!core::Reserve(block, floatCount))
		{
			return false;
		}

		core::Clear(block); // a reused block keeps its memory, not its values

		if (!core::SetCount(block, floatCount, 0.0f))
		{
			return false;
		}

		FillParameterBlock(places, values, core::AsSpan(block));

		return true;
	}

	std::vector<f32> PackParameterBlock(const std::vector<ParameterPlace>& places, const std::vector<Vec4>& values)
	{
		std::vector<f32> block(ParameterBlockFloats(places), 0.0f);
		FillParameterBlock(places, values, block);

		return block;
	}

	u32 Argument(const IR& ir, u32 value, u32 index)
	{
		return ir.m_Arguments[ir.m_ArgumentBegin[value] + index];
	}

	void ClearIR(IR& ir)
	{
		ir.m_Op.clear();
		ir.m_Type.clear();
		ir.m_ArgumentBegin.clear();
		ir.m_ArgumentCount.clear();
		ir.m_Immediate.clear();
		ir.m_Source.clear();
		ir.m_Arguments.clear();
		ir.m_Constants.clear();
		ir.m_Parameters.clear();
		ir.m_ParameterSource.clear();
	}

	void SwapIR(IR& first, IR& second)
	{
		first.m_Op.swap(second.m_Op);
		first.m_Type.swap(second.m_Type);
		first.m_ArgumentBegin.swap(second.m_ArgumentBegin);
		first.m_ArgumentCount.swap(second.m_ArgumentCount);
		first.m_Immediate.swap(second.m_Immediate);
		first.m_Source.swap(second.m_Source);
		first.m_Arguments.swap(second.m_Arguments);
		first.m_Constants.swap(second.m_Constants);
		first.m_Parameters.swap(second.m_Parameters);
		first.m_ParameterSource.swap(second.m_ParameterSource);
	}

	u32 ComponentCount(ValueType type)
	{
		switch (type)
		{
			case ValueType::F1: return 1;
			case ValueType::F2: return 2;
			case ValueType::F3: return 3;
			case ValueType::F4: return 4;
			default: return 0;
		}
	}

	const char* OpKeyword(Op op)
	{
		static const char* const NAMES[] =
		{
			"const",
			"param",
			"attr",
			"splat",
			"add",
			"sub",
			"mul",
			"div",
			"pow",
			"saturate",
			"abs",
			"sqrt",
			"min",
			"max",
			"sin",
			"cos",
			"floor",
			"fract",
			"smoothstep",
			"remap",
			"mix",
			"dot",
			"length",
			"normalize",
			"combine3",
			"extract",
			"call",
			"surface",
			"output",
			"texture",
			"pass",
		};

		static_assert(sizeof(NAMES) / sizeof(NAMES[0]) == static_cast<size_t>(Op::COUNT));

		return op < Op::COUNT ? NAMES[static_cast<u32>(op)] : "?";
	}

	const char* ValueTypeName(ValueType type)
	{
		static const char* const NAMES[] = { "f1", "f2", "f3", "f4", "surface", "none" };

		return NAMES[static_cast<u32>(type)];
	}

	u32 EmitArgs(IR& ir, Op op, ValueType type, const u32* args, u32 argCount, u32 immediate, SourceRef source)
	{
		CORE_ASSERT(argCount <= MAXIMUM_ARGUMENT_COUNT);
		const u32 id = ir.Count();
		ir.m_Op.push_back(op);
		ir.m_Type.push_back(type);
		ir.m_ArgumentBegin.push_back(static_cast<u32>(ir.m_Arguments.size()));
		ir.m_ArgumentCount.push_back(static_cast<u8>(argCount));
		ir.m_Immediate.push_back(immediate);
		ir.m_Source.push_back(source);
		ir.m_Arguments.insert(ir.m_Arguments.end(), args, args + argCount);

		return id;
	}

	u32 AppendInstruction(IR& ir, Op op, ValueType type, std::initializer_list<u32> args, u32 immediate, SourceRef source)
	{
		return EmitArgs(ir, op, type, args.begin(), static_cast<u32>(args.size()), immediate, source);
	}

	std::string DumpIR(const IR& ir)
	{
		std::string out;
		char line[160];

		for (u32 i = 0; i < ir.Count(); ++i)
		{
			std::snprintf(line, sizeof(line), "%%%u = %s %s", i, OpKeyword(ir.m_Op[i]), ValueTypeName(ir.m_Type[i]));

			out += line;

			for (u32 a = 0; a < ir.m_ArgumentCount[i]; ++a)
			{
				std::snprintf(line, sizeof(line), " %%%u", Argument(ir, i, a));
				out += line;
			}

			const Op op = ir.m_Op[i];

			if (op == Op::CONSTANT)
			{
				const Vec4& constant = ir.m_Constants[ir.m_Immediate[i]];
				std::snprintf(line, sizeof(line), " (%g, %g, %g, %g)", constant.x, constant.y, constant.z, constant.w);

				out += line;
			}
			else if (op == Op::PARAMETER || op == Op::ATTRIBUTE || op == Op::EXTRACT || op == Op::CALL || op == Op::TEXTURE)
			{
				std::snprintf(line, sizeof(line), " #%u", ir.m_Immediate[i]);
				out += line;
			}

			const SourceRef& source = ir.m_Source[i];
			std::snprintf
			(
				line,
				sizeof(line),
				"  ; node %u %s %u\n",
				source.m_Node.m_Index,
				source.m_IsOutput ? "out" : "in",
				source.m_Slot
			);

			out += line;
		}

		for (u32 p = 0; p < ir.m_Parameters.size(); ++p)
		{
			const Vec4& v = ir.m_Parameters[p];
			std::snprintf
			(
				line,
				sizeof(line),
				"param #%u = (%g, %g, %g, %g)  ; node %u in %u\n",
				p,
				v.x,
				v.y,
				v.z,
				v.w,
				ir.m_ParameterSource[p].m_Node.m_Index,
				ir.m_ParameterSource[p].m_Slot
			);

			out += line;
		}

		return out;
	}
} // namespace material
