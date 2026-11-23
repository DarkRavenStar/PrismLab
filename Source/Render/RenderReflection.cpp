// Source/Render/RenderReflection.cpp
#include "RenderReflection.h"

#include "Reflect/Registry.h"

REFLECT_DECLARE_MODULE(prismlab_render_core);

namespace render
{
bool RegisterRenderReflection(reflect::Registry& registry)
{
    REFLECT_MODULE_FUNCTION(prismlab_render_core)(registry);
    return true;
}
}  // namespace render
