// Source/CLI/FileFlagGuard.h
// Finds a flag that takes a file name but was given none, by looking at the raw command line.

#pragma once

namespace cli
{
	struct CLIOptions;

	// The first file flag that the command line names without a file name (--import-mtlx "$UNSET" of a script), or null.
	// The reflected parser drops an empty value and reports nothing.
	const char* FindFlagWithoutFileName(int argc, const char* const* argv, const CLIOptions& options);
} // namespace cli
