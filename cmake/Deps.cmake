# cmake/Deps.cmake
# Locates third-party sources: KIT_DEP_<NAME>_DIR (junction mode, from CMakeUserPresets.json) or third_party/<name>.

# prismlab_dep_dir(<name> <out-var>)  e.g. prismlab_dep_dir(sdl SDL_DIR)
function(prismlab_dep_dir name outVar)
    string(TOUPPER "${name}" upper)
    if(DEFINED KIT_DEP_${upper}_DIR AND NOT "${KIT_DEP_${upper}_DIR}" STREQUAL "")
        set(dir "${KIT_DEP_${upper}_DIR}")
    else()
        set(dir "${CMAKE_SOURCE_DIR}/third_party/${name}")
    endif()
    if(NOT EXISTS "${dir}/CMakeLists.txt" AND NOT EXISTS "${dir}/imgui.h")
        message(FATAL_ERROR "Dependency '${name}' not found at ${dir}. Run: python -I tools/deps.py init")
    endif()
    set(${outVar} "${dir}" PARENT_SCOPE)
endfunction()

# SDL3 as a static library, no tests, no install rules.
macro(prismlab_add_sdl)
    prismlab_dep_dir(sdl SDL_DIR)
    set(SDL_SHARED OFF CACHE BOOL "" FORCE)
    set(SDL_STATIC ON CACHE BOOL "" FORCE)
    set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
    set(SDL_TESTS OFF CACHE BOOL "" FORCE)
    set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
    if(UNIX AND NOT APPLE)
        # Optional X11 extension; the WSL image has no libxtst-dev and the editor does not need synthetic input.
        set(SDL_X11_XTEST OFF CACHE BOOL "")
    endif()
    set(SDL_DISABLE_INSTALL ON CACHE BOOL "" FORCE)
    add_subdirectory("${SDL_DIR}" third_party/sdl EXCLUDE_FROM_ALL)
endmacro()

# Dear ImGui (docking) core + SDL3 platform backend + SDL_Renderer backend as target `imgui`.
macro(prismlab_add_imgui)
    prismlab_dep_dir(imgui IMGUI_DIR)
    add_library(imgui STATIC
        "${IMGUI_DIR}/imgui.cpp" "${IMGUI_DIR}/imgui_draw.cpp" "${IMGUI_DIR}/imgui_tables.cpp"
        "${IMGUI_DIR}/imgui_widgets.cpp" "${IMGUI_DIR}/imgui_demo.cpp"
        "${IMGUI_DIR}/backends/imgui_impl_sdl3.cpp" "${IMGUI_DIR}/backends/imgui_impl_sdlrenderer3.cpp")
    target_include_directories(imgui SYSTEM PUBLIC "${IMGUI_DIR}" "${IMGUI_DIR}/backends")
    target_link_libraries(imgui PUBLIC SDL3::SDL3-static)
    target_compile_features(imgui PUBLIC cxx_std_17)
endmacro()
