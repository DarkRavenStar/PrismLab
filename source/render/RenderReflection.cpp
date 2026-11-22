// source/render/RenderReflection.cpp
#include "RenderReflection.h"

#include "reflect/Registry.h"

REFLECT_DECLARE_MODULE(prismlab_render_core);

namespace render
{
bool RegisterRenderReflection(reflect::Registry& registry)
{
    REFLECT_MODULE_FUNCTION(prismlab_render_core)(registry);
    return true;
}
}  // namespace render
