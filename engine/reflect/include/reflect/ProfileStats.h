// engine/reflect/include/reflect/ProfileStats.h
// Profile plots from reflected statistics: every numeric field tagged `plot` (META_PROPERTY(plot)) of a struct becomes
// one PROFILE_PLOT series named "<Type>.<field>", so a new tagged field shows up in the trace and in Tracy with no other change.
// Paradigm: DOD. A plain name table owned by the caller plus one free function.
//
// USAGE (once per frame, after the statistics are filled):
//   static reflect::PlotNames names;                      // keeps the series names alive until profile::EndCapture
//   reflect::PlotStats(names, *reflect::TypeOf<render::FrameStats>(registry), &stats);
// Who calls it: source/editor/main.cpp, once per frame for each statistics struct.
#pragma once

#include <deque>
#include <string>
#include <vector>

#include <reflect/Registry.h>

namespace reflect
{
// The profiler stores the series name pointer, not a copy: the names live here (a deque never moves its strings).
struct PlotNames
{
    std::deque<std::string> m_Names;
    std::vector<const FieldInfo*> m_Fields;  // m_Fields[i] is plotted under m_Names[i]
};

// Sends every numeric (bool, integer, float) field of `object` that has the `plot` attribute. Returns how many were sent.
u32 PlotStats(PlotNames& names, const TypeInfo& type, const void* object);
}  // namespace reflect
