// source/render/RenderReflection.cpp
#include "RenderReflection.h"

#if defined(PRISMLAB_HAS_REFLECT)
#include <reflect/Registry.h>

REFLECT_DECLARE_MODULE(prismlab_render_core);
#endif

namespace render
{
#if defined(PRISMLAB_HAS_REFLECT)
bool RegisterRenderReflection(reflect::Registry& registry)
{
    REFLECT_MODULE_FUNCTION(prismlab_render_core)(registry);
    return true;
}
#else
bool RegisterRenderReflection(reflect::Registry&)
{
    return false;
}
#endif
}  // namespace render
