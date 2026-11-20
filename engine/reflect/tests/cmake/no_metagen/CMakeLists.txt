# engine/reflect/tests/cmake/no_metagen/CMakeLists.txt
# A configure-only project around cmake/MetagenTool.cmake. RequireMetagenTest.cmake configures it once per case; every case
# must stop with the FATAL_ERROR that tells the user how to get a metagen. No compiler is needed (LANGUAGES NONE).
cmake_minimum_required(VERSION 3.22)
project(reflect_no_metagen LANGUAGES NONE)
if(FIXTURE_CROSS)
    # What the Android and OpenHarmony toolchain files set; set by hand here so the case needs no SDK.
    set(CMAKE_CROSSCOMPILING ON)
    set(CMAKE_SYSTEM_NAME Android)
endif()
include("${REFLECT_CMAKE_DIR}/MetagenTool.cmake")
message(STATUS "reflect_no_metagen: configured without an error (the test expects one)")
