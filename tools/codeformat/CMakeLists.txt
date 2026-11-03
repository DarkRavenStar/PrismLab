cmake_minimum_required(VERSION 3.25)
project(codeformat LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(codeformat_core STATIC src/CodeFormat.cpp src/Passes.cpp src/LayoutPasses.cpp src/Document.cpp src/AnnotateCommand.cpp)
target_include_directories(codeformat_core PUBLIC src)

add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
add_executable(codeformat src/Main.cpp)
target_link_libraries(codeformat PRIVATE codeformat_core)

add_executable(codeformat_tests tests/TestMain.cpp)
target_link_libraries(codeformat_tests PRIVATE codeformat_core)

add_executable(codeformat_bench bench/Bench.cpp)
target_link_libraries(codeformat_bench PRIVATE codeformat_core)

if(MSVC)
    # clang-cl accepts these too; /utf-8 keeps source and literals UTF-8.
    foreach(target codeformat_core codeformat codeformat_tests codeformat_bench)
        target_compile_options(${target} PRIVATE /W4 /utf-8)
    endforeach()
else()
    foreach(target codeformat_core codeformat codeformat_tests codeformat_bench)
        target_compile_options(${target} PRIVATE -Wall -Wextra)
    endforeach()
endif()

enable_testing()
add_test(NAME golden COMMAND codeformat_tests ${CMAKE_CURRENT_SOURCE_DIR}/tests/golden)
