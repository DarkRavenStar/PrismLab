# Engine/NoExceptionsCheck/CMakeLists.txt
# engine::core and engine::jobs use no exceptions. This target compiles their sources and headers once more with
# exceptions switched off, so a throw, try or catch added to them fails the build. Nothing links it, and the real
# libraries keep the flags of the build.
# GCC reports nothing for a throw in a template that is never instantiated; clang (presets clang, clang-cl, zig) does.
set(headerCheckSource "${CMAKE_CURRENT_BINARY_DIR}/CheckedHeaders.cpp")
file(GLOB checkedHeaders CONFIGURE_DEPENDS RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}/.."
    "${CMAKE_CURRENT_SOURCE_DIR}/../Core/*.h" "${CMAKE_CURRENT_SOURCE_DIR}/../Jobs/*.h")
# This one compiles only after the Vulkan headers, which Core does not depend on.
list(REMOVE_ITEM checkedHeaders "Core/VulkanAllocationCallbacks.h")
set(headerCheckText "")
foreach(header IN LISTS checkedHeaders)
    string(APPEND headerCheckText "#include \"${header}\"\n")
endforeach()
file(CONFIGURE OUTPUT "${headerCheckSource}" CONTENT "${headerCheckText}" @ONLY)

set(checkedSources "${headerCheckSource}")
foreach(library IN ITEMS engine_core engine_jobs)
    get_target_property(librarySources ${library} SOURCES)
    get_target_property(libraryFolder ${library} SOURCE_DIR)
    foreach(source IN LISTS librarySources)
        list(APPEND checkedSources "${libraryFolder}/${source}")
    endforeach()
endforeach()

# CMake gives cl and clang-cl /EHsc through the flags of every target; this folder takes it away again.
if(MSVC)
    string(REGEX REPLACE "/EH[a-z]+" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
endif()

add_library(engine_no_exceptions_check OBJECT ${checkedSources})
target_link_libraries(engine_no_exceptions_check PRIVATE engine::jobs engine::profile)
# What the two libraries get privately.
target_compile_definitions(engine_no_exceptions_check PRIVATE $<TARGET_PROPERTY:engine_core,COMPILE_DEFINITIONS>)
target_include_directories(engine_no_exceptions_check SYSTEM PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../Core/ThirdParty/xxhash")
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
