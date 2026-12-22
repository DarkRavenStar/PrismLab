// Source/CLI/ImportFlagGuard.cpp

#include "CLI/ImportFlagGuard.h"

#include <string_view>

namespace cli
{
	bool HasImportFlag(int argc, const char* const* argv)
	{
		for (int i = 1; i < argc; ++i)
		{
			const std::string_view argument = argv[i];
			const std::string_view name = argument.substr(0, argument.find('='));

			if (name == "--import-mtlx" || name == "--cli.import-mtlx")
			{
				return true;
			}
		}

		return false;
	}
} // namespace cli
