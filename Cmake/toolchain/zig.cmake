# Cmake/toolchain/zig.cmake
# zig as the C and C++ compiler (zig cc / zig c++, clang based, target x86_64-windows-gnu). Found through the environment
# variable ZIG_ROOT (folder with zig.exe), then PATH. Tools/toolchains.py sets this up for check.py.
set(CMAKE_TRY_COMPILE_TARGET_TYPE "STATIC_LIBRARY")

set(_zig_hints "")
if(DEFINED ENV{ZIG_ROOT})
    list(APPEND _zig_hints "$ENV{ZIG_ROOT}")
endif()
find_program(PRISMLAB_ZIG NAMES zig HINTS ${_zig_hints})
if(NOT PRISMLAB_ZIG)
    message(FATAL_ERROR "zig not found. Put zig on PATH or set ZIG_ROOT to the folder that contains zig.exe.")
endif()
set(CMAKE_C_COMPILER "${PRISMLAB_ZIG}")
set(CMAKE_C_COMPILER_ARG1 "cc")
set(CMAKE_CXX_COMPILER "${PRISMLAB_ZIG}")
set(CMAKE_CXX_COMPILER_ARG1 "c++")

# SDL3 (main) links the Windows import library `mincore`, which zig's MinGW does not ship. Its calls resolve from kernel32, so an
# empty archive of that name (Cmake/toolchain/zig_stub_libs: the 8-byte archive signature and an empty symbol table) on the library path
# is enough for the link. The flags come first on zig's link line (the linker-flag variables did not reach it); the compile steps
# ignore -L quietly.
set(_zig_stub_dir "${CMAKE_CURRENT_LIST_DIR}/zig_stub_libs")
string(APPEND CMAKE_C_FLAGS_INIT " -L${_zig_stub_dir} -Qunused-arguments")
string(APPEND CMAKE_CXX_FLAGS_INIT " -L${_zig_stub_dir} -Qunused-arguments")

# zig cc switches on trapping UBSan in Debug builds; SDL3 trips it (float conversion in SDL_CreateTextureFromSurface) and
# the editor dies with an illegal instruction. Off by default for every target; set PRISMLAB_ZIG_UBSAN=1 to keep it.
if(NOT "$ENV{PRISMLAB_ZIG_UBSAN}" STREQUAL "1")
    string(APPEND CMAKE_C_FLAGS_INIT " -fno-sanitize=undefined")
    string(APPEND CMAKE_CXX_FLAGS_INIT " -fno-sanitize=undefined")
endif()
