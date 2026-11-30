// Source/Material/Ir.cpp
// IR helpers: append, names, the text dump used by golden tests.
#include "Material/Ir.h"

#include <algorithm>
#include <cstdio>

namespace material
{
	std::vector<ParameterPlace> PlaceParameters(const Ir& ir)
	{
		std::vector<u32> componentCounts(ir.m_Parameters.size(), 0);
		for (u32 i = 0; i < ir.Count(); ++i)
		{
			if (ir.m_Op[i] == Op::PARAMETER && ir.m_Immediate[i] < componentCounts.size())
			{
				u32& componentCount = componentCounts[ir.m_Immediate[i]];
				componentCount = std::max(componentCount, ComponentCount(ir.m_Type[i]));
			}
		}
		std::vector<ParameterPlace> places(componentCounts.size());
		u32 nextFloat = 0;
		for (size_t slot = 0; slot < places.size(); ++slot)
		{
			const u32 componentCount = componentCounts[slot] != 0 ? componentCounts[slot] : PARAMETER_ROW_FLOATS;
			if (nextFloat % PARAMETER_ROW_FLOATS + componentCount > PARAMETER_ROW_FLOATS)
			{
				nextFloat += PARAMETER_ROW_FLOATS - nextFloat % PARAMETER_ROW_FLOATS;
			}
			places[slot] =
			{
				.m_FirstFloat = nextFloat,
				.m_ComponentCount = componentCount,
			};
			nextFloat += componentCount;
		}
		return places;
	}

	u32 ParameterRowCount(const std::vector<ParameterPlace>& places)
	{
		if (places.empty())
		{
			return 1;
		}
		const ParameterPlace& last = places.back();
		return (last.m_FirstFloat + last.m_ComponentCount + PARAMETER_ROW_FLOATS - 1) / PARAMETER_ROW_FLOATS;
	}

	void WriteParameter(std::vector<f32>& block, ParameterPlace place, const Vec4& value)
	{
		if (place.m_FirstFloat + place.m_ComponentCount > block.size())
		{
			return;
		}
		const f32 components[PARAMETER_ROW_FLOATS] = { value.x, value.y, value.z, value.w };
		std::copy(components, components + place.m_ComponentCount, block.begin() + place.m_FirstFloat);
	}

	Vec4 ReadParameter(const std::vector<f32>& block, ParameterPlace place)
	{
		f32 components[PARAMETER_ROW_FLOATS] = {};
		if (place.m_FirstFloat + place.m_ComponentCount <= block.size())
		{
			std::copy_n(block.begin() + place.m_FirstFloat, place.m_ComponentCount, components);
		}
		return { components[0], components[1], components[2], components[3] };
	}

	std::vector<f32> PackParameterBlock(
		const std::vector<ParameterPlace>& places,
		const std::vector<Vec4>& values
	)
	{
		std::vector<f32> block(static_cast<size_t>(ParameterRowCount(places)) * PARAMETER_ROW_FLOATS, 0.0f);
		for (size_t slot = 0; slot < places.size() && slot < values.size(); ++slot)
		{
			WriteParameter(block, places[slot], values[slot]);
		}
		return block;
	}

	u32 Argument(const Ir& ir, u32 value, u32 index)
	{
		return ir.m_Arguments[ir.m_ArgumentBegin[value] + index];
	}

	u32 ComponentCount(ValueType type)
	{
		switch (type)
		{
		case ValueType::F1:
			return 1;
		case ValueType::F2:
			return 2;
		case ValueType::F3:
			return 3;
		case ValueType::F4:
			return 4;
		default:
			return 0;
		}
	}

	const char* OpKeyword(Op op)
	{
		static const char* const NAMES[] =
		{ "const", "param",   "attr",      "splat",    "add",
											 "sub",   "mul",     "div",       "pow",      "saturate",
											 "mix",   "dot",     "normalize", "combine3", "extract",
											 "call",  "surface", "output",    "texture",  "pass" };
		static_assert(sizeof(NAMES) / sizeof(NAMES[0]) == static_cast<size_t>(Op::COUNT));
		return op < Op::COUNT ? NAMES[static_cast<u32>(op)] : "?";
	}

	const char* ValueTypeName(ValueType type)
	{
		static const char* const NAMES[] = { "f1", "f2", "f3", "f4", "surface", "none" };
		return NAMES[static_cast<u32>(type)];
	}

	u32 EmitArgs(Ir& ir, Op op, ValueType type, const u32* args, u32 argCount, u32 immediate, SourceRef source)
	{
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

	u32 AppendInstruction(
		Ir& ir,
		Op op,
		ValueType type,
		std::initializer_list<u32> args,
		u32 immediate,
		SourceRef source
	)
	{
		return EmitArgs(ir, op, type, args.begin(), static_cast<u32>(args.size()), immediate, source);
	}

	std::string DumpIr(const Ir& ir)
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
			else if (op == Op::PARAMETER || op == Op::ATTRIBUTE || op == Op::EXTRACT || op == Op::CALL ||
					 op == Op::TEXTURE)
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
