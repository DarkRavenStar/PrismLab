// Source/CLI/ImportFlagGuard.h
// The one look at the raw command line: the import flag given without a file name.

#pragma once

namespace cli
{
	// Whether the command line names the import flag, in the usage text's spelling or the reflected one, with or without
	// "=value". The reflected parser drops an empty value without a word.
	bool HasImportFlag(int argc, const char* const* argv);
} // namespace cli
