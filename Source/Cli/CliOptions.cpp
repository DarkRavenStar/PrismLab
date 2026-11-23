// Source/Cli/CliOptions.cpp
#include "CliOptions.h"

#include "Reflect/Registry.h"

REFLECT_DECLARE_MODULE(prismlab_cli_options);

namespace cli
{
bool RegisterCliReflection(reflect::Registry& registry)
{
    REFLECT_MODULE_FUNCTION(prismlab_cli_options)(registry);
    return true;
}
}  // namespace cli
