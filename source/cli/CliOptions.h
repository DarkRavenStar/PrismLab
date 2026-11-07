// source/cli/CliOptions.h
// The command line of prismlab_cli as one reflected struct: engine/reflect turns the fields into flags
// (--cli.import-mtlx=in.mtlx, --help). The spellings in the usage text (--import-mtlx in.mtlx, --version) are aliases listed
// in main.cpp. Attributes read by reflect::ParseCommandLine: tooltip.
#pragma once

#include <string>

#include <reflect/MetaTags.h>

namespace cli
{
META_STRUCT(options)
struct CliOptions
{
    META_PROPERTY(tooltip = "Print the version and exit")
    bool m_ShowsVersion = false;

    META_PROPERTY(tooltip = "MaterialX file to read, compile and report on")
    std::string m_ImportMtlx;

    META_PROPERTY(tooltip = "Write the material as MaterialX (a conversion to open_pbr_surface) to this file")
    std::string m_ExportMtlx;

    META_PROPERTY(tooltip = "Write the compiled HLSL text to this file")
    std::string m_Hlsl;

    META_PROPERTY(tooltip = "Name of the material to read when the file holds several")
    std::string m_Material;

    META_PROPERTY(tooltip = "Built-in sample material to export when no file is imported")
    std::string m_Sample = "copper";
};
}  // namespace cli

namespace reflect
{
struct Registry;
}  // namespace reflect

namespace cli
{
// Adds CliOptions to `registry` (before FinalizeRegistry). False when the build has no reflection.
bool RegisterCliReflection(reflect::Registry& registry);
}  // namespace cli
