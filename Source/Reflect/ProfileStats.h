// Source/Reflect/ProfileStats.h
// Profile plots from reflected statistics: every numeric struct field tagged `plot` becomes one PROFILE_PLOT series.
//
// How it works:
//   - The tag is META_PROPERTY(plot).
//   - The series is named "<Type>.<field>".
//   - So a new tagged field shows up in the trace and in Tracy with no other change.
//
// Data:
//   - Plain series and name tables owned by the caller plus one free function.
//   - The fields of a type are searched at its first call only, so the type must come from a finalized registry.
//
// USAGE (once per frame, after the statistics are filled):
//   static reflect::PlotNames names;                      // keeps the series names alive: Tracy reads them by pointer
//   reflect::PlotStats(names, *reflect::TypeOf<render::FrameStats>(registry), &stats);
// Who calls it: Source/Editor/EditorHostPerformance.cpp, once per frame for each statistics struct.

#pragma once

#include <deque>
#include <string>
#include <vector>

#include "Reflect/Registry.h"

namespace reflect
{
	// One numeric field that is sent to the profiler.
	struct PlotSeries
	{
		u32 m_Offset = 0; // bytes from the start of the statistics object
		TypeCode m_ValueType = TypeCode::NONE;
	};

	// The series of one reflected type: m_SeriesCount rows of PlotNames::m_Series from m_FirstSeries on.
	struct PlotTypeSeries
	{
		const TypeInfo* m_Type = nullptr;
		const FieldInfo* m_Fields = nullptr; // the field table the rows were built from
		u32 m_FieldCount = 0;
		u32 m_FirstSeries = 0;
		u32 m_SeriesCount = 0;
	};

	// The profiler stores the series name pointer, not a copy: the names live here (a deque never moves its strings).
	struct PlotNames
	{
		std::deque<std::string> m_Names;
		std::vector<PlotSeries> m_Series; // m_Series[i] is plotted under m_Names[i]
		std::vector<PlotTypeSeries> m_Types;
	};

	// Sends every numeric (bool, integer, float) field of `object` that has the `plot` attribute. Returns how many were sent.
	u32 PlotStats(PlotNames& names, const TypeInfo& type, const void* object);
} // namespace reflect
