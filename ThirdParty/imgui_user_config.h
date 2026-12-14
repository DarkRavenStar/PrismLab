// ThirdParty/imgui_user_config.h
// Our Dear ImGui configuration, read instead of imgui/imconfig.h (the imgui target in Cmake/Deps.cmake defines IMGUI_USER_CONFIG).
// It must reach every file that includes imgui.h, so the define is PUBLIC on the target.
//
// 32-bit draw indices: Dear ImGui's default index is 16 bits, so one draw command holds at most 65,536 vertices and the draw list
// opens a new command (a vertex offset) beyond that. The canvas draws its MSDF text for a whole layer as one command (about 190,000
// vertices on the stress scene), which only fits with 32-bit indices. SDL's renderer takes any index size (SDL_RenderGeometryRaw
// size_indices 1, 2 or 4; the backend passes sizeof(ImDrawIdx)), and SDL's GPU renderer expands indices into vertices anyway, so
// no shader and no backend code depends on the width.

#pragma once

#define ImDrawIdx unsigned int
