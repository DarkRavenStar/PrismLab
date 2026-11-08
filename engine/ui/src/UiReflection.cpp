// engine/ui/src/UiReflection.cpp
#include <ui/UiReflection.h>

REFLECT_DECLARE_MODULE(engine_ui);
REFLECT_DECLARE_MODULE(engine_ui_text);

namespace ui
{
bool RegisterUiReflection(reflect::Registry& registry)
{
    REFLECT_MODULE_FUNCTION(engine_ui)(registry);
    REFLECT_MODULE_FUNCTION(engine_ui_text)(registry);
    return true;
}
}  // namespace ui
