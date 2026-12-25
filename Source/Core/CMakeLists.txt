# Source/Core/CMakeLists.txt
# Target engine::core (static library) and its tests.
add_library(engine_core STATIC Log.cpp Assert.cpp Arena.cpp SlotTable.cpp
    Hash.cpp Allocator.cpp TrackingAllocator.cpp VirtualMemory.cpp BinnedHeap.cpp LibraryAllocators.cpp MimallocHeap.cpp MemoryContext.cpp
    HalfFloat.cpp SRGBConversion.cpp StringID.cpp)
add_library(engine::core ALIAS engine_core)
target_include_directories(engine_core PUBLIC ..)
target_compile_features(engine_core PUBLIC cxx_std_20)
# Example and benchmark code with no caller in the applications (Docs/Modules/Core.md, "Used by"): stack and block allocators,
# the fixed-capacity pools and the string pool. Only tests and benchmarks link it;
# engine::core does not.
add_library(engine_core_study STATIC Study/StackAllocator.cpp Study/BlockPool.cpp Study/StringPool.cpp)
add_library(engine::core_study ALIAS engine_core_study)
target_link_libraries(engine_core_study PUBLIC engine::core)
engine_target_warnings(engine_core_study)
# xxHash (XXH3, BSD-2-Clause): one header, used in Hash.cpp only; a SYSTEM include so its warnings are not ours.
target_include_directories(engine_core SYSTEM PRIVATE "${ENGINE_THIRDPARTY_DIR}/xxhash")
engine_target_warnings(engine_core)

# The debugger view of handles, slot tables and handle pools (Core.natvis): an INTERFACE link option (/NATVIS) reaches every
# executable that links engine::core, so the view is inside each PDB (engine_target_natvis in Cmake/EngineUtil.cmake).
engine_target_natvis(engine_core "${CMAKE_CURRENT_SOURCE_DIR}/Core.natvis")
# Default core::AllocatorMode (Core/Allocator.h); MemoryContext::m_Mode can still be changed at run time.
set(PRISMLAB_ALLOCATORS "passed" CACHE STRING "Default allocator mode: passed (arenas handed down) or global (heap)")
set_property(CACHE PRISMLAB_ALLOCATORS PROPERTY STRINGS passed global)
if(PRISMLAB_ALLOCATORS STREQUAL "global")
    target_compile_definitions(engine_core PUBLIC PRISMLAB_ALLOCATORS_GLOBAL=1)
elseif(NOT PRISMLAB_ALLOCATORS STREQUAL "passed")
    message(FATAL_ERROR "PRISMLAB_ALLOCATORS must be passed or global, not ${PRISMLAB_ALLOCATORS}")
endif()
if(ANDROID)
    target_link_libraries(engine_core PUBLIC log)  # __android_log_write for the default log sink
endif()
if(OHOS)
    target_link_libraries(engine_core PUBLIC hilog_ndk.z) # OH_LOG_Print for the default log sink
endif()

# mimalloc as the general-purpose heap (core::HeapAllocator); core::CrtHeapAllocator stays on malloc / free.
# One translation unit (src/static.c includes the rest), no malloc override, compiled with mimalloc's own settings.
if(ENGINE_MIMALLOC_DIR)
    enable_language(C)
    add_library(engine_mimalloc STATIC "${ENGINE_MIMALLOC_DIR}/src/static.c")
    add_library(engine::mimalloc ALIAS engine_mimalloc)
    target_include_directories(engine_mimalloc SYSTEM PUBLIC "${ENGINE_MIMALLOC_DIR}/include")
    set_target_properties(engine_mimalloc PROPERTIES POSITION_INDEPENDENT_CODE ON)  # linked into the Android .so
    if("thread" IN_LIST PRISMLAB_SANITIZE)
        # mimalloc's own ThreadSanitizer mode (its issue 130): one byte per page flag, so a thread freeing a block does not race the
        # thread that sets the neighbouring flag in the same byte (EngineJobsTests, mi_page_has_aligned); it also leaves out the
        # debug asserts that read another thread's page state.
        target_compile_definitions(engine_mimalloc PRIVATE MI_TSAN=1)
    endif()
    if(WIN32)
        target_link_libraries(engine_mimalloc PUBLIC psapi shell32 user32 advapi32 bcrypt)  # as mimalloc's CMakeLists
    else()
        find_package(Threads REQUIRED)
        target_link_libraries(engine_mimalloc PUBLIC Threads::Threads)
    endif()
    target_link_libraries(engine_core PRIVATE engine_mimalloc)
    target_compile_definitions(engine_core PRIVATE CORE_HAS_MIMALLOC=1)
endif()

# What core::HeapAllocator is: mimalloc (needs ENGINE_MIMALLOC_DIR; falls back to crt without it), binned (our
# BinnedHeap, kept to compare against mimalloc) or crt (malloc / free). Every heap passes the same tests.
set(PRISMLAB_HEAP "mimalloc" CACHE STRING "core::HeapAllocator backend: mimalloc, binned or crt")
set_property(CACHE PRISMLAB_HEAP PROPERTY STRINGS mimalloc binned crt)
if(PRISMLAB_HEAP STREQUAL "binned")
    target_compile_definitions(engine_core PRIVATE CORE_HEAP_BINNED=1)
elseif(PRISMLAB_HEAP STREQUAL "crt")
    target_compile_definitions(engine_core PRIVATE CORE_HEAP_CRT=1)
elseif(NOT PRISMLAB_HEAP STREQUAL "mimalloc")
    message(FATAL_ERROR "PRISMLAB_HEAP must be mimalloc, binned or crt, not ${PRISMLAB_HEAP}")
endif()

if(ENGINE_BUILD_TESTS)
    engine_add_tests(EngineCoreTests TEST engine_core_tests LIBS engine::core engine::core_study SOURCES
        Tests/HashTests.cpp Tests/FlatMapTests.cpp Tests/ArenaTests.cpp Tests/PoolTests.cpp Tests/HandlePoolTests.cpp Tests/SlotTableTests.cpp
        Tests/ListSpanTests.cpp Tests/RadixSortTests.cpp Tests/StringPoolTests.cpp Tests/StringIDTests.cpp Tests/LogAssertTests.cpp Tests/LogConcurrencyTests.cpp Tests/MathTests.cpp
        Tests/SIMDMathTests.cpp Tests/MathIdentityTests.cpp Tests/MathKnownValueTests.cpp Tests/AllocatorTests.cpp
        Tests/PendingSlotsTests.cpp Tests/SRGBConversionTests.cpp)

    # The SIMD tests again on the scalar fallback of Core/SIMD.h, which no supported target selects by itself. Only these
    # test files include Math.h in this executable, so no other translation unit holds a different copy of its inline code.
    engine_add_tests(EngineCoreSIMDScalarTests TEST engine_core_simd_scalar_tests LIBS engine::core SOURCES
        Tests/SIMDMathTests.cpp Tests/MathIdentityTests.cpp Tests/MathKnownValueTests.cpp)
    target_compile_definitions(EngineCoreSIMDScalarTests PRIVATE PRISMLAB_SIMD_FORCE_SCALAR=1)

    # Not CTest tests: interned StringID against a std::string FlatMap, logging from many threads, and the container layouts considered for FlatMap and
    # HandlePool (Docs/Benchmarks/Core.md). Run the Release builds.
    engine_add_benchmark(EngineCoreStringIDBench SOURCES Bench/StringIDBench.cpp LIBS engine::core)
    engine_add_benchmark(EngineCoreLogBench SOURCES Bench/LogBench.cpp LIBS engine::core)
    engine_add_benchmark(EngineCoreContainerBench SOURCES Bench/ContainerBench.cpp LIBS engine::core)
    engine_add_benchmark(EngineCoreContainerPatternBench SOURCES Bench/ContainerPatternBench.cpp LIBS engine::core)
    # RadixSortLsb (8-bit digits) against an 11-bit digit sort like the culling pass's and std::stable_sort.
    engine_add_benchmark(EngineCoreRadixSortBench SOURCES Bench/RadixSortBench.cpp LIBS engine::core)

    # The debugger view (Core.natvis): well-formed, in the schema subset the project's views use.
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    add_test(
        NAME engine_core_natvis
        COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_SOURCE_DIR}/Tools/CheckSource.py" --rule view-files
                "${CMAKE_CURRENT_SOURCE_DIR}/Core.natvis"
    )
endif()

# Benchmark, not registered with CTest: the scalar reference against the SIMD paths of Core/Math.h.
# Run the Release build: EngineCoreSIMDMathBench [elements] [repeats]. Add -mavx2 or -msse4.1 (or /arch:AVX2) to CMAKE_CXX_FLAGS to
# measure those levels; -DPRISMLAB_SIMD_FORCE_SCALAR=1 measures the fallback.
option(ENGINE_CORE_BENCH "Build EngineCoreSIMDMathBench" OFF)
if(ENGINE_CORE_BENCH)
    engine_add_benchmark(EngineCoreSIMDMathBench SOURCES Bench/SIMDMathBench.cpp LIBS engine::core)
endif()
