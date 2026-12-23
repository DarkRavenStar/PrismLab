// Source/CLI/FileFlagGuard.h
// The one look at the raw command line: a flag that takes a file name, given without one.

#pragma once

namespace cli
{
	struct CLIOptions;

	// The first file flag that the command line names without a file name (--import-mtlx "$UNSET" of a script), or null.
	// The reflected parser drops an empty value without a word.
	const char* FindFlagWithoutFileName(int argc, const char* const* argv, const CLIOptions& options);
} // namespace cli
