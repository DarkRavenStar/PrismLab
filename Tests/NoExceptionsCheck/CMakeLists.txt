# Tests/NoExceptionsCheck/CMakeLists.txt
# The engine modules listed below use no exceptions.
#
# How it works:
#   - This target compiles their sources and headers once more with exceptions switched off.
#   - So a throw, try or catch added to them fails the build.
#   - Nothing links it, and the real libraries keep the flags of the build.
#
# Limits:
#   - GCC reports nothing for a throw in a template that is never instantiated.
#   - clang (presets clang, clang-cl, zig) does.
set(checkedLibraries engine_core engine_jobs engine_profile engine_graph engine_undo engine_ui_text engine_compress
    engine_platform engine_platform_study engine_reflect)
set(checkedFolders Core Jobs Profile Graph Undo UI Compression Platform Reflect)
if(TARGET engine_ui)
    list(APPEND checkedLibraries engine_ui)
endif()

set(engineSourceRoot "${CMAKE_SOURCE_DIR}/Source")  # the include root of the engine modules
set(headerCheckSource "${CMAKE_CURRENT_BINARY_DIR}/CheckedHeaders.cpp")
set(headerPatterns "")
foreach(folder IN LISTS checkedFolders)
    list(APPEND headerPatterns "${engineSourceRoot}/${folder}/*.h")
endforeach()
file(GLOB checkedHeaders CONFIGURE_DEPENDS RELATIVE "${engineSourceRoot}" ${headerPatterns})
# This one compiles only after the Vulkan headers, which Core does not depend on.
list(REMOVE_ITEM checkedHeaders "Core/VulkanAllocationCallbacks.h")
# These need imgui, which only engine::ui brings.
if(NOT TARGET engine_ui)
    list(FILTER checkedHeaders EXCLUDE REGEX "^UI/")
endif()
set(headerCheckText "")
foreach(header IN LISTS checkedHeaders)
    string(APPEND headerCheckText "#include \"${header}\"\n")
endforeach()
file(CONFIGURE OUTPUT "${headerCheckSource}" CONTENT "${headerCheckText}" @ONLY)

set(checkedSources "${headerCheckSource}")
foreach(library IN LISTS checkedLibraries)
    get_target_property(librarySources ${library} SOURCES)
    get_target_property(libraryFolder ${library} SOURCE_DIR)
    foreach(source IN LISTS librarySources)
        get_filename_component(sourcePath "${source}" ABSOLUTE BASE_DIR "${libraryFolder}")
        list(APPEND checkedSources "${sourcePath}")
    endforeach()
endforeach()

# CMake gives cl and clang-cl /EHsc through the flags of every target; this folder takes it away again.
if(MSVC)
    string(REGEX REPLACE "/EH[a-z]+" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
endif()

add_library(engine_no_exceptions_check OBJECT ${checkedSources})
# Third-party headers first, so they stay system headers when a library's own include list repeats them.
target_include_directories(engine_no_exceptions_check SYSTEM PRIVATE
    "${ENGINE_THIRDPARTY_DIR}/xxhash" "${ENGINE_THIRDPARTY_DIR}/stb_truetype")
foreach(library IN LISTS checkedLibraries)
    # What the library itself is built with, public and private. add_dependencies: its generated sources exist first.
    target_link_libraries(engine_no_exceptions_check PRIVATE ${library} $<TARGET_PROPERTY:${library},LINK_LIBRARIES>)
    target_compile_definitions(engine_no_exceptions_check PRIVATE $<TARGET_PROPERTY:${library},COMPILE_DEFINITIONS>)
    target_include_directories(engine_no_exceptions_check PRIVATE $<TARGET_PROPERTY:${library},INCLUDE_DIRECTORIES>)
    add_dependencies(engine_no_exceptions_check ${library})
endforeach()
if(TARGET engine::mimalloc)
    target_link_libraries(engine_no_exceptions_check PRIVATE engine::mimalloc)
endif()
engine_target_warnings(engine_no_exceptions_check)

if(MSVC)
    # _HAS_EXCEPTIONS=0 keeps the standard library's own headers free of try blocks.
    target_compile_definitions(engine_no_exceptions_check PRIVATE _HAS_EXCEPTIONS=0)
    target_compile_options(engine_no_exceptions_check PRIVATE /EHs-c-)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
        # cl only warns about a try block it cannot unwind (C4530): make that an error even without /WX.
        target_compile_options(engine_no_exceptions_check PRIVATE /we4530)
    endif()
else()
    target_compile_options(engine_no_exceptions_check PRIVATE -fno-exceptions)
endif()
