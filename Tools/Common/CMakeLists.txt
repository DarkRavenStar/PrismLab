# Tools/Common: the pieces metagen, codeformat and prismlab_lint share (file helpers, the worker pool, C++ and SIMD byte
# scans). Header-only INTERFACE library with no engine dependency, so every tool keeps building on its own. A tool adds it with
#   if(NOT TARGET tools_common) add_subdirectory(<path to Tools/Common> tools_common) endif()
add_library(tools_common INTERFACE)
target_include_directories(tools_common INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_features(tools_common INTERFACE cxx_std_20)
if(NOT WIN32)
    find_package(Threads REQUIRED)
    target_link_libraries(tools_common INTERFACE Threads::Threads)  # ParallelFor uses std::thread
endif()
