# Cmake/Deps.cmake
# Locates dependency sources: PRISMLAB_DEP_<NAME>_DIR (junction mode, from CMakeUserPresets.json), else ThirdParty/<name>.

# prismlab_dep_dir(<name> <out-var>)  e.g. prismlab_dep_dir(sdl SDL_DIR)
function(prismlab_dep_dir name outVar)
    string(TOUPPER "${name}" upper)
    if(DEFINED PRISMLAB_DEP_${upper}_DIR AND NOT "${PRISMLAB_DEP_${upper}_DIR}" STREQUAL "")
        set(dir "${PRISMLAB_DEP_${upper}_DIR}")
    else()
        set(dir "${CMAKE_SOURCE_DIR}/ThirdParty/${name}")
    endif()
    if(NOT EXISTS "${dir}/CMakeLists.txt" AND NOT EXISTS "${dir}/imgui.h")
        message(FATAL_ERROR "Dependency '${name}' not found at ${dir}. Run: python -I Tools/Deps.py init")
    endif()
    set(${outVar} "${dir}" PARENT_SCOPE)
endfunction()

# SDL3, no tests, no install rules. Static, except in app packages (Android, OpenHarmony/HarmonyOS) whose host loads libSDL3.so.
# PRISMLAB_SDL_TARGET names the target to link.
macro(prismlab_add_sdl)
    prismlab_dep_dir(sdl SDL_DIR)
    if(ANDROID OR PRISMLAB_OHOS_APP)
        set(SDL_SHARED ON CACHE BOOL "" FORCE)
        set(SDL_STATIC OFF CACHE BOOL "" FORCE)
        set(PRISMLAB_SDL_TARGET SDL3::SDL3)
    else()
        set(SDL_SHARED OFF CACHE BOOL "" FORCE)
        set(SDL_STATIC ON CACHE BOOL "" FORCE)
        set(PRISMLAB_SDL_TARGET SDL3::SDL3-static)
    endif()
    set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
    set(SDL_TESTS OFF CACHE BOOL "" FORCE)
    set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
    if(UNIX AND NOT APPLE)
        # Optional X11 extension; the WSL image has no libxtst-dev and the editor does not need synthetic input.
        set(SDL_X11_XTEST OFF CACHE BOOL "")
    endif()
    set(SDL_DISABLE_INSTALL ON CACHE BOOL "" FORCE)
    add_subdirectory("${SDL_DIR}" ThirdParty/sdl EXCLUDE_FROM_ALL)
endmacro()

# Dear ImGui (docking) core + SDL3 platform backend + SDL_Renderer and Vulkan renderer backends as target `imgui`.
macro(prismlab_add_imgui)
    prismlab_dep_dir(imgui IMGUI_DIR)
    add_library(imgui STATIC
        "${IMGUI_DIR}/imgui.cpp" "${IMGUI_DIR}/imgui_draw.cpp" "${IMGUI_DIR}/imgui_tables.cpp"
        "${IMGUI_DIR}/imgui_widgets.cpp" "${IMGUI_DIR}/imgui_demo.cpp"
        "${IMGUI_DIR}/backends/imgui_impl_sdl3.cpp" "${IMGUI_DIR}/backends/imgui_impl_sdlrenderer3.cpp"
        "${IMGUI_DIR}/backends/imgui_impl_vulkan.cpp")
    target_include_directories(imgui SYSTEM PUBLIC "${IMGUI_DIR}" "${IMGUI_DIR}/backends" "${CMAKE_SOURCE_DIR}/ThirdParty/vulkan/include")
    # our config (32-bit ImDrawIdx), see ThirdParty/ImGuiUserConfig.h; PUBLIC: every includer of imgui.h must see the same index type
    target_compile_definitions(imgui PUBLIC IMGUI_USER_CONFIG="${CMAKE_SOURCE_DIR}/ThirdParty/ImGuiUserConfig.h" IMGUI_IMPL_VULKAN_NO_PROTOTYPES)
    target_link_libraries(imgui PUBLIC ${PRISMLAB_SDL_TARGET})
    target_compile_features(imgui PUBLIC cxx_std_17)
    if(PRISMLAB_ZIG)
        # zig c++ targets a CPU with AVX but without the crc32 feature, while imgui_internal.h switches to the SSE4.2 crc32
        # intrinsics when __AVX__ is set; asking for SSE4.2 and crc32 makes the two agree.
        target_compile_options(imgui PRIVATE -msse4.2 -mcrc32)
    endif()
endmacro()
