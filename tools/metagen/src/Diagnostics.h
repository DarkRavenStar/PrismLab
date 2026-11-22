// tools/metagen/src/Diagnostics.h
// Compiler-format diagnostics of the cross-file checks: `path(line): error PL0001: text` and `path(line): warning PL0101: text`.
// This is the MSVC format, which IDEs, CI log parsers and CMake's output all turn into clickable lines; the older per-file
// parser errors (`path:line:col: error: text`) keep the GCC format. Every code has one fixed meaning (the table below); a code is
// never reused for another message. A run with an error exits non-zero (Driver.cpp).
//   PL0001  write-write: two systems of one stage write the same component or singleton with no order between them
//   PL0002  Write plus Without on one component in one system (it can never match)
//   PL0003  unknown component: the name is not a component of the target
//   PL0004  warning: one singleton is written by systems of two different stages (legal, stages run in order)
//   PL0005  warning: one system writes what another system of the same stage reads, with no order between them
//   PL0006  warning: two systems conflict with no order between them and their stages cannot be compared (constant against string, or default stage)
//   PL0101  warning: a system lists Read and Write of one component (Write already reads)
// USAGE: Diag diag{ .m_Severity = Severity::ERR, .m_Code = "PL0001", .m_Path = "a.cpp", .m_Line = 12, .m_Message = "text" };
//        FormatDiag(diag) gives the line to print.
// CALLED BY: AccessCheck.cpp (creates), Driver.cpp (prints), tests/TestMain.cpp.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace metagen
{
enum class Severity : uint8_t
{
    WARNING,
    ERR,  // not ERROR: a Windows header defines that macro
};

struct Diag
{
    Severity m_Severity = Severity::ERR;
    std::string m_Code;  // "PL0001"
    std::string m_Path;
    uint32_t m_Line = 0;
    std::string m_Message;
};

// "path(line): error PL0001: message" (no newline).
std::string FormatDiag(const Diag& diag);

// True when any diagnostic is an error.
bool HasError(const std::vector<Diag>& diags);
}  // namespace metagen
