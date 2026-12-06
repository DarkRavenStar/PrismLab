# Tools/common: the pieces metagen and codeformat share (file helpers, the worker pool). Header-only INTERFACE library with no
# engine dependency, so both tools keep building on their own. A tool adds it with
#   if(NOT TARGET tools_common) add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../common tools_common) endif()
add_library(tools_common INTERFACE)
target_include_directories(tools_common INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_features(tools_common INTERFACE cxx_std_20)
if(NOT WIN32)
    find_package(Threads REQUIRED)
    target_link_libraries(tools_common INTERFACE Threads::Threads)  # ParallelFor uses std::thread
endif()
