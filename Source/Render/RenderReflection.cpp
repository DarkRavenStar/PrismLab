// Source/Render/RenderReflection.cpp

#include "RenderReflection.h"

#include "Reflect/Registry.h"

REFLECT_DECLARE_MODULE(prismlab_render_core);

namespace render
{
	void RegisterRenderReflection(reflect::Registry& registry)
	{
		REFLECT_MODULE_FUNCTION(prismlab_render_core)(registry);
	}
}  // namespace render
