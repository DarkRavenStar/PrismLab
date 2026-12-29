# Cmake/Toolchain/Gcc_x86_64-pc-windows.cmake
# MinGW-w64 GCC (x86_64-w64-mingw32) on Windows; ccache as compiler launcher.
# Nothing machine specific is stored here.
#
# Finding the compiler, in this order:
#   - The environment variable MINGW_ROOT, the folder that contains bin/gcc.exe.
#   - Then PATH.
#   - Tools/Toolchains.py sets these up for Check.py and the VS Code tasks.
#
# ccache:
#   - It is used when found: the environment variable CCACHE, else PATH.
#   - Set PRISMLAB_NO_CCACHE=1 to switch it off.
#   - It keeps files that use a precompiled header only with CCACHE_SLOPPINESS=pch_defines,time_macros.
#   - The preset window sets that.
set(CMAKE_TRY_COMPILE_TARGET_TYPE "STATIC_LIBRARY")
set(CMAKE_SYSTEM_PROCESSOR "${CMAKE_HOST_SYSTEM_PROCESSOR}")

set(_mingw_hints "")
if(DEFINED ENV{MINGW_ROOT})
    list(APPEND _mingw_hints "$ENV{MINGW_ROOT}/bin")
endif()
find_program(PRISMLAB_MINGW_GCC NAMES gcc HINTS ${_mingw_hints})
find_program(PRISMLAB_MINGW_GXX NAMES g++ HINTS ${_mingw_hints})
find_program(PRISMLAB_MINGW_WINDRES NAMES windres HINTS ${_mingw_hints})
if(NOT PRISMLAB_MINGW_GCC OR NOT PRISMLAB_MINGW_GXX)
    message(FATAL_ERROR "MinGW-w64 gcc/g++ not found. Put them on PATH or set MINGW_ROOT to the folder that contains bin/gcc.exe.")
endif()
set(CMAKE_C_COMPILER "${PRISMLAB_MINGW_GCC}")
set(CMAKE_CXX_COMPILER "${PRISMLAB_MINGW_GXX}")
if(PRISMLAB_MINGW_WINDRES)
    set(CMAKE_RC_COMPILER "${PRISMLAB_MINGW_WINDRES}")
endif()

if(NOT "$ENV{PRISMLAB_NO_CCACHE}" STREQUAL "1")
    set(_ccache_hints "")
    if(DEFINED ENV{CCACHE})
        get_filename_component(_ccache_dir "$ENV{CCACHE}" DIRECTORY)
        list(APPEND _ccache_hints "${_ccache_dir}")
    endif()
    find_program(PRISMLAB_CCACHE NAMES ccache.exe HINTS ${_ccache_hints})
    if(PRISMLAB_CCACHE)
        set(CMAKE_C_COMPILER_LAUNCHER "${PRISMLAB_CCACHE}")
        set(CMAKE_CXX_COMPILER_LAUNCHER "${PRISMLAB_CCACHE}")
    endif()
endif()

# Static runtime so the exes start without MinGW on PATH; no linker-made default manifest, ours (asInvoker) is the only one.
string(APPEND CMAKE_EXE_LINKER_FLAGS_INIT " -static --disable-default-manifest")
