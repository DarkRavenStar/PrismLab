// Source/CLI/FileFlagGuard.cpp

#include "CLI/FileFlagGuard.h"

#include <string>
#include <string_view>

#include "CLI/CLIOptions.h"

namespace
{
	// A flag that takes a file name, in the usage text's spelling and the reflected one, and the name it got.
	struct FileFlag
	{
		std::string_view m_Flag;
		std::string_view m_ReflectedFlag;
		const std::string& m_Value;
	};

	// Whether the command line names `fileFlag`, with or without "=value".
	bool IsNamed(int argc, const char* const* argv, const FileFlag& fileFlag)
	{
		for (int i = 1; i < argc; ++i)
		{
			const std::string_view argument = argv[i];
			const std::string_view name = argument.substr(0, argument.find('='));

			if (name == fileFlag.m_Flag || name == fileFlag.m_ReflectedFlag)
			{
				return true;
			}
		}

		return false;
	}
} // namespace

namespace cli
{
	const char* FindFlagWithoutFileName(int argc, const char* const* argv, const CLIOptions& options)
	{
		const FileFlag fileFlags[] =
		{
			{
				.m_Flag = "--import-mtlx",
				.m_ReflectedFlag = "--cli.import-mtlx",
				.m_Value = options.m_ImportMtlx,
			},
			{
				.m_Flag = "--export-mtlx",
				.m_ReflectedFlag = "--cli.export-mtlx",
				.m_Value = options.m_ExportMtlx,
			},
			{
				.m_Flag = "--hlsl",
				.m_ReflectedFlag = "--cli.hlsl",
				.m_Value = options.m_Hlsl,
			},
		};

		for (const FileFlag& fileFlag : fileFlags)
		{
			const bool isNameLost = fileFlag.m_Value.empty() && IsNamed(argc, argv, fileFlag);

			if (isNameLost)
			{
				return fileFlag.m_Flag.data();
			}
		}

		return nullptr;
	}
} // namespace cli
