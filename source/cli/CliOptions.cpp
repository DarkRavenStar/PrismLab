// source/cli/CliOptions.cpp
#include "CliOptions.h"

#include <reflect/Registry.h>

#if defined(PRISMLAB_HAS_REFLECT)
REFLECT_DECLARE_MODULE(prismlab_cli_options);
#endif

namespace cli
{
#if defined(PRISMLAB_HAS_REFLECT)
bool RegisterCliReflection(reflect::Registry& registry)
{
    REFLECT_MODULE_FUNCTION(prismlab_cli_options)(registry);
    return true;
}
#else
bool RegisterCliReflection(reflect::Registry&)
{
    return false;
}
#endif
}  // namespace cli
