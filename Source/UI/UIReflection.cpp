// Source/UI/UIReflection.cpp
#include "UI/UIReflection.h"

REFLECT_DECLARE_MODULE(engine_ui);
REFLECT_DECLARE_MODULE(engine_ui_text);

namespace ui
{
	bool RegisterUIReflection(reflect::Registry& registry)
	{
		REFLECT_MODULE_FUNCTION(engine_ui)(registry);
		REFLECT_MODULE_FUNCTION(engine_ui_text)(registry);

		return true;
	}
}  // namespace ui
