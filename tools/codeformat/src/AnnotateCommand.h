// AnnotateCommand.h - `codeformat annotate`: fully commented copies of source files from a sidecar notes file (file header).
#pragma once

#include <string>
#include <string_view>

namespace codeformat
{
// Inserts the notes into the source as //> comment lines. False with `error` set when a note cannot be placed.
bool ApplyNotes(std::string_view source, std::string_view notes, std::string& out, std::string& error);
// Removes every //> line: the inverse of ApplyNotes.
std::string StripNotes(std::string_view annotated);
// Entry point of the subcommand; argv excludes the program and subcommand names.
int RunAnnotate(int argc, char** argv);
}  // namespace codeformat
