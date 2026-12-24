# Cmake/EngineUtil.cmake
# Helpers shared by the engine and by projects that consume it: warnings, Windows manifest, test registration.
set(ENGINE_MANIFEST_RC "${CMAKE_CURRENT_LIST_DIR}/AsInvoker.rc" CACHE INTERNAL "asInvoker resource")
set(ENGINE_MANIFEST_FILE "${CMAKE_CURRENT_LIST_DIR}/AsInvoker.manifest" CACHE INTERNAL "asInvoker manifest")

# Enables the resource compiler when the toolchain has one (rc.exe, llvm-rc, windres); zig has none, so no manifest there.
macro(engine_enable_resources)
    if(WIN32)
        include(CheckLanguage)
        check_language(RC)
        if(CMAKE_RC_COMPILER)
            enable_language(RC)
        endif()
    endif()
endmacro()

# Debugger views (.natvis) for every executable that links `target`. `target_sources(... INTERFACE x.natvis)` does not reach the
# linker with Ninja (CMake 4.1.1: no /NATVIS appears in the link line), so the views do not get into the PDB; the linker option
# is given explicitly because of that. link.exe and lld-link (clang-cl) both take /NATVIS:<file>; other toolchains ignore the views.
function(engine_target_natvis target)
    if(MSVC)
        foreach(natvisFile IN LISTS ARGN)
            target_link_options(${target} INTERFACE "/NATVIS:${natvisFile}")
        endforeach()
    endif()
endfunction()

# Warning level and optional warnings-as-errors on one target.
# MSVC-style front ends (cl, clang-cl) take /W4; GCC, clang, zig and clang++ take -Wall -Wextra -Wpedantic.
function(engine_target_warnings target)
    if(CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC" OR (NOT CMAKE_CXX_COMPILER_FRONTEND_VARIANT AND MSVC))
        target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8 $<$<BOOL:${ENGINE_WARNINGS_AS_ERRORS}>:/WX>)
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic $<$<BOOL:${ENGINE_WARNINGS_AS_ERRORS}>:-Werror>)
    endif()
    # Clang checks the lock annotations of Core/ThreadSafety.h (CORE_GUARDED_BY, CORE_REQUIRES, ...); other compilers ignore them.
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        target_compile_options(${target} PRIVATE -Wthread-safety)
    endif()
    if(WIN32)
        target_compile_definitions(${target} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        if(MSVC OR CMAKE_CXX_SIMULATE_ID STREQUAL "MSVC")  # cl, clang-cl and clang++ with the MSVC C runtime
            target_compile_definitions(${target} PRIVATE _CRT_SECURE_NO_WARNINGS)
        endif()
    endif()
endfunction()

# Embeds the asInvoker manifest into an executable (Windows only; no-op elsewhere).
#   cl:                      the .manifest file as a source (the linker embeds it).
#   clang-cl, mingw:         a resource (AsInvoker.rc); with an MSVC-style linker the automatic manifest is switched off,
#                            because merging it through llvm-mt produced exes that fail to start.
#   clang++ (MSVC linker):   nothing to add. CMake always passes /MANIFEST:EMBED, after a switch in a response file too, so
#                            a resource collides with it; lld-link's own manifest already asks for asInvoker.
#   zig:                     no resource compiler, so no manifest.
function(engine_embed_manifest target)
    if(NOT WIN32)
        return()
    endif()
    if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
        target_sources(${target} PRIVATE "${ENGINE_MANIFEST_FILE}")
    elseif(CMAKE_CXX_SIMULATE_ID STREQUAL "MSVC" AND CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "GNU")
        return()
    elseif(CMAKE_RC_COMPILER)
        target_sources(${target} PRIVATE "${ENGINE_MANIFEST_RC}")
        if(CMAKE_CXX_SIMULATE_ID STREQUAL "MSVC")
            target_link_options(${target} PRIVATE /MANIFEST:NO)
        endif()
    endif()
endfunction()

# Test executable: doctest (engine::doctest: doctest plus the one shared main) registered with CTest. The exit code is 0, 1 or 77 (Test/TestSkip.h).
#   engine_add_tests(<ProgramName> TEST <ctest_name> SOURCES a.cpp b.cpp LIBS engine::core [LABELS stress|fuzz])
function(engine_add_tests name)
    cmake_parse_arguments(ARG "" "TEST" "SOURCES;LIBS;LABELS" ${ARGN})
    if(NOT ARG_TEST)
        message(FATAL_ERROR "${name}: engine_add_tests needs TEST <ctest_name>")
    endif()
    add_executable(${name} ${ARG_SOURCES})
    if(NOT ENGINE_DOCTEST_DIR)
        message(FATAL_ERROR "${name} uses doctest: set ENGINE_DOCTEST_DIR to the doctest repository folder")
    endif()
    target_link_libraries(${name} PRIVATE engine::doctest ${ARG_LIBS})
    engine_target_warnings(${name})
    engine_embed_manifest(${name})
    add_test(NAME ${ARG_TEST} COMMAND ${name})
    # LABELS: "stress" marks tests of lock-free or threaded code and "fuzz" tests that feed damaged input; Tools/Sanitize.py runs
    # `ctest -L stress` and `ctest -L fuzz` under AddressSanitizer, UBSan and ThreadSanitizer (Cmake/Sanitizers.cmake).
    if(ARG_LABELS)
        set_tests_properties(${ARG_TEST} PROPERTIES LABELS "${ARG_LABELS}")
    endif()
endfunction()

# Benchmark executable: prints numbers, is not a CTest test. The one place for the set-up every benchmark needs.
#   engine_add_benchmark(<exe-name> SOURCES a.cpp b.cpp LIBS engine::core)
function(engine_add_benchmark name)
    cmake_parse_arguments(ARG "" "" "SOURCES;LIBS" ${ARGN})
    add_executable(${name} ${ARG_SOURCES})
    target_link_libraries(${name} PRIVATE ${ARG_LIBS})
    engine_target_warnings(${name})
    engine_embed_manifest(${name})
endfunction()
