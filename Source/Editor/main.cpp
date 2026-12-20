// Source/Editor/main.cpp
// Platform entry point for the editor host.

#if defined(__OHOS__) && !defined(PRISMLAB_OHOS_APP)
#define SDL_MAIN_HANDLED
#endif
#include "SDL3/SDL_main.h"

#include "Editor/EditorHost.h"

int main(int argc, char** argv)
{
	return RunEditor(argc, argv);
}
