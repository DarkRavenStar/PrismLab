# Source/Render/Astcenc/CMakeLists.txt
# The vendored astcenc encoder (ASTC 4x4) with the instruction set of the target; see the notes in ../ThirdParty.cmake.
file(GLOB PRISMLAB_ASTCENC_SOURCES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/ThirdParty/astcenc/astcenc_*.cpp)
add_library(prismlab_astcenc STATIC ${PRISMLAB_ASTCENC_SOURCES})
target_include_directories(prismlab_astcenc SYSTEM PUBLIC ${CMAKE_SOURCE_DIR}/ThirdParty/astcenc)
# Android's ABI is authoritative when cross-compiling; other toolchains report the target processor.
if(ANDROID)
    set(PRISMLAB_ASTCENC_PROCESSOR "${ANDROID_ABI}")
elseif(MSVC AND CMAKE_GENERATOR_PLATFORM)
    set(PRISMLAB_ASTCENC_PROCESSOR "${CMAKE_GENERATOR_PLATFORM}")
else()
    set(PRISMLAB_ASTCENC_PROCESSOR "${CMAKE_SYSTEM_PROCESSOR}")
endif()
string(TOLOWER "${PRISMLAB_ASTCENC_PROCESSOR}" PRISMLAB_ASTCENC_PROCESSOR)
set(PRISMLAB_ASTCENC_SSE 0)
set(PRISMLAB_ASTCENC_NEON 0)
if(PRISMLAB_ASTCENC_PROCESSOR MATCHES "^(aarch64|arm64|arm64-v8a)$")
    set(PRISMLAB_ASTCENC_NEON 1)
elseif(PRISMLAB_ASTCENC_PROCESSOR MATCHES "^(x86_64|amd64|x64)$")
    set(PRISMLAB_ASTCENC_SSE 41)
    # cl.exe needs no flag for the SSE4.1 intrinsics; clang-cl (MSVC is true there too) does, as every other Clang.
    if(NOT MSVC OR CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        target_compile_options(prismlab_astcenc PRIVATE -msse4.1)
    endif()
endif()
target_compile_definitions(prismlab_astcenc PRIVATE
    ASTCENC_SSE=${PRISMLAB_ASTCENC_SSE} ASTCENC_NEON=${PRISMLAB_ASTCENC_NEON}
    ASTCENC_AVX=0 ASTCENC_POPCNT=0 ASTCENC_F16C=0 ASTCENC_SVE=0)
# Optimised in Debug builds too: this library encodes every texture of a loaded model, and unoptimised it takes minutes on a phone.
# Debug keeps its runtime library and debug information. MSVC refuses /RTC1 together with /O2, and the Debug flags are set per
# directory, so this folder is its own directory and drops them for the library alone.
if(MSVC)
    string(REPLACE "/RTC1" "" CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG}")
    string(REPLACE "/Od" "/O2" CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG}")
    string(REPLACE "/Ob0" "/Ob2" CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG}")
    target_compile_options(prismlab_astcenc PRIVATE /O2)
else()
    target_compile_options(prismlab_astcenc PRIVATE -O2)
endif()
if(NOT WIN32)  # as engine_mimalloc: on Windows the toolchain needs no pthread library (zig would look for pthreads.lib)
    find_package(Threads REQUIRED)
    target_link_libraries(prismlab_astcenc PRIVATE Threads::Threads)
endif()
