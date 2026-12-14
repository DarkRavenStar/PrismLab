// Source/Cli/CLIOptions.cpp
#include "CLIOptions.h"

#include "Reflect/Registry.h"

REFLECT_DECLARE_MODULE(prismlab_cli_options);

namespace
{
	constexpr reflect::CommandLineAlias FLAG_ALIASES[] =
	{
		{ .m_Flag = "version", .m_Target = "cli.shows-version" },
		{ .m_Flag = "import-mtlx", .m_Target = "cli.import-mtlx" },
		{ .m_Flag = "export-mtlx", .m_Target = "cli.export-mtlx" },
		{ .m_Flag = "hlsl", .m_Target = "cli.hlsl" },
		{ .m_Flag = "material", .m_Target = "cli.material" },
		{ .m_Flag = "sample", .m_Target = "cli.sample" },
		{ .m_Flag = "cache-lines", .m_Target = "cli.cache-lines" },
		{ .m_Flag = "cache-line-bytes", .m_Target = "cli.cache-line-bytes" },
	};
} // namespace

namespace cli
{
	std::span<const reflect::CommandLineAlias> CLIFlagAliases()
	{
		return FLAG_ALIASES;
	}

	bool RegisterCLIReflection(reflect::Registry& registry)
	{
		REFLECT_MODULE_FUNCTION(prismlab_cli_options)(registry);

		return true;
	}
}  // namespace cli
