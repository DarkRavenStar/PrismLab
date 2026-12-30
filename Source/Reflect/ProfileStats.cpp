// Source/Reflect/ProfileStats.cpp

#include "Reflect/ProfileStats.h"

#include <cstring>

#include "Profile/Profile.h"

namespace
{

	template <typename T>
	f64 ReadAs(const void* address)
	{
		T value;
		std::memcpy(&value, address, sizeof value);

		return static_cast<f64>(value);
	}

// False for kinds that are not numbers.
	bool ReadNumber(const void* address, reflect::TypeCode type, f64* out)
	{
		switch (type)
		{
			case reflect::TypeCode::BOOL: *out = ReadAs<u8>(address) != 0 ? 1.0 : 0.0; return true;
			case reflect::TypeCode::I8: *out = ReadAs<i8>(address); return true;
			case reflect::TypeCode::I16: *out = ReadAs<i16>(address); return true;
			case reflect::TypeCode::I32: *out = ReadAs<i32>(address); return true;
			case reflect::TypeCode::I64: *out = ReadAs<i64>(address); return true;
			case reflect::TypeCode::U8: *out = ReadAs<u8>(address); return true;
			case reflect::TypeCode::U16: *out = ReadAs<u16>(address); return true;
			case reflect::TypeCode::U32: *out = ReadAs<u32>(address); return true;
			case reflect::TypeCode::U64: *out = ReadAs<u64>(address); return true;
			case reflect::TypeCode::F32: *out = ReadAs<f32>(address); return true;
			case reflect::TypeCode::F64: *out = ReadAs<f64>(address); return true;
			default: return false;
		}
	}

	bool IsNumber(reflect::TypeCode valueType)
	{
		const u64 zero = 0; // as wide as the widest number
		f64 ignored = 0.0;

		return ReadNumber(&zero, valueType, &ignored);
	}

	// Appends one series per numeric field of `type` that has the `plot` attribute. Old series stay: the profiler may
	// still hold their names.
	void AppendSeries(reflect::PlotNames& names, const reflect::TypeInfo& type, reflect::PlotTypeSeries& list)
	{
		list.m_Fields = type.m_Fields;
		list.m_FieldCount = type.m_FieldCount;
		list.m_FirstSeries = static_cast<u32>(names.m_Series.size());

		for (const reflect::FieldInfo& field : reflect::Fields(type))
		{
			if (field.m_Container != reflect::ContainerType::NONE || field.m_Type == nullptr)
			{
				continue;
			}

			const bool hasPlotAttribute = reflect::FindAttribute(field.m_Attributes, field.m_AttributeCount, "plot") != nullptr;

			if (!hasPlotAttribute)
			{
				continue;
			}

			const bool isNumeric = IsNumber(field.m_Type->m_Type);

			if (!isNumeric)
			{
				continue;
			}

			names.m_Series.push_back
			(
				{
					.m_Offset = field.m_Offset,
					.m_ValueType = field.m_Type->m_Type,
				}
			);

			names.m_Names.push_back(std::string(type.m_Name) + "." + field.m_Name);
		}

		list.m_SeriesCount = static_cast<u32>(names.m_Series.size()) - list.m_FirstSeries;
	}

	// The list of `type`, built at its first use and again when the type has another field table.
	const reflect::PlotTypeSeries& SeriesOf(reflect::PlotNames& names, const reflect::TypeInfo& type)
	{
		for (reflect::PlotTypeSeries& list : names.m_Types)
		{
			if (list.m_Type != &type)
			{
				continue;
			}

			if (list.m_Fields != type.m_Fields || list.m_FieldCount != type.m_FieldCount)
			{
				AppendSeries(names, type, list);
			}

			return list;
		}

		names.m_Types.push_back({ .m_Type = &type });
		AppendSeries(names, type, names.m_Types.back());

		return names.m_Types.back();
	}
} // namespace

namespace reflect
{
	u32 PlotStats(reflect::PlotNames& names, const reflect::TypeInfo& type, const void* object)
	{
		const reflect::PlotTypeSeries& list = SeriesOf(names, type);

		for (u32 i = list.m_FirstSeries; i < list.m_FirstSeries + list.m_SeriesCount; ++i)
		{
			const PlotSeries& series = names.m_Series[i];
			f64 value = 0.0;
			ReadNumber(static_cast<const u8*>(object) + series.m_Offset, series.m_ValueType, &value);

			const char* name = names.m_Names[i].c_str();
			PROFILE_PLOT(name, value);
			MARK_UNUSED(name);
			MARK_UNUSED(value);
		}

		return list.m_SeriesCount;
	}
} // namespace reflect
