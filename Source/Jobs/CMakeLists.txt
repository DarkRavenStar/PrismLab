# Source/Jobs/CMakeLists.txt
# Target engine::jobs (static library), its tests and a throughput benchmark.
option(ENGINE_JOBS_MUTEX_QUEUES "jobs: std::mutex deques instead of spin locks (for measuring)" OFF)
# The benchmark-only job methods (SPIN_LOCKED_DEQUE, SHARED_RING_BUFFER, CONDITION_VARIABLE, ONE_JOB_PER_CHUNK(_BATCHED),
# SUSPEND_FIBER; see JOBS_ENABLE_VARIANTS in JobSystem.h). Production keeps one configuration, so the default is OFF unless the
# tests are built: then the variant tests run too, and the three benchmarks that compare the methods exist. Turn it OFF in a
# test build to run the production-only configuration. Only the enumerators depend on it, never a struct layout.
option(ENGINE_JOBS_ENABLE_VARIANTS "jobs: offer the benchmark-only methods, build JobsBench and the variant tests" ${ENGINE_BUILD_TESTS})

add_library(engine_jobs STATIC JobSystem.cpp JobSystemSetup.cpp JobSystemOptions.cpp Fiber.cpp)
add_library(engine::jobs ALIAS engine_jobs)
target_include_directories(engine_jobs PUBLIC ..)
target_compile_features(engine_jobs PUBLIC cxx_std_20)
target_link_libraries(engine_jobs PUBLIC engine::core PRIVATE engine::platform engine::profile)
if(ENGINE_JOBS_ENABLE_VARIANTS)
    # PUBLIC: the library and every caller must agree on which enumerators exist (an enumerator the library lacks is run as the
    # production method), so one switch reaches all of them.
    target_compile_definitions(engine_jobs PUBLIC JOBS_ENABLE_VARIANTS=1)
endif()
if(ENGINE_JOBS_MUTEX_QUEUES)
    # PUBLIC: the queue lock is a field of the public JobQueue row (JobSystemTypes.h), so every reader needs the same layout.
    target_compile_definitions(engine_jobs PUBLIC JOBS_MUTEX_QUEUES=1)
endif()
engine_target_warnings(engine_jobs)

# The debugger view of the queues and lanes (Jobs.natvis; GDB: GDB/JobsPrinters.py): an INTERFACE link option (/NATVIS)
# reaches every executable that links engine::jobs, so the view is inside each PDB with no setting to change.
engine_target_natvis(engine_jobs "${CMAKE_CURRENT_SOURCE_DIR}/Jobs.natvis")

if(ENGINE_BUILD_TESTS)
    engine_add_tests(EngineJobsTests TEST engine_jobs_tests LABELS stress LIBS engine::jobs engine::profile SOURCES Tests/JobsTests.cpp)

    add_executable(EngineJobsStackTest Tests/JobSystemStackTest.cpp)
    target_link_libraries(EngineJobsStackTest PRIVATE engine::jobs engine::profile)
    target_compile_features(EngineJobsStackTest PRIVATE cxx_std_20)
    engine_target_warnings(EngineJobsStackTest)
    engine_embed_manifest(EngineJobsStackTest)
    add_test(NAME engine_jobs_stack_test COMMAND EngineJobsStackTest)
    set_tests_properties(engine_jobs_stack_test PROPERTIES LABELS stress)

    # Separate executable: this test replaces global allocation operators and must not share them with other tests.
    if(NOT PRISMLAB_SANITIZE)
        add_executable(EngineJobsGlobalNewTest Tests/JobSystemGlobalNewTest.cpp)
        target_link_libraries(EngineJobsGlobalNewTest PRIVATE engine::jobs engine::profile)
        target_compile_features(EngineJobsGlobalNewTest PRIVATE cxx_std_20)
        engine_target_warnings(EngineJobsGlobalNewTest)
        engine_embed_manifest(EngineJobsGlobalNewTest)
        add_test(NAME engine_jobs_global_new_test COMMAND EngineJobsGlobalNewTest)
    endif()

    # The stress scenarios under the process default policy: `PRISMLAB_JOB_POLICY=blocking=0 EngineJobsStressTests` runs them
    # under another combination with no rebuild (see JobPolicy in JobSystem.h and the "Job policy" section of
    # Docs/Modules/Jobs.md).
    engine_add_tests(EngineJobsStressTests TEST engine_jobs_stress_tests LABELS stress LIBS engine::jobs engine::profile SOURCES Tests/JobsStressTests.cpp)

    # The wake handshake as a model searched over every interleaving (no job system code is linked): see the header of the test.
    # Tests/Model/WakeHandshake.c is the C11 copy for a model checker; CMake does not build it.
    engine_add_tests(EngineJobsWakeModelTests TEST engine_jobs_wake_model_tests SOURCES Tests/WakeModelTests.cpp)

    # The debugger view (Jobs.natvis): well-formed, in the schema subset the project's views use. JobsQueueRows in
    # JobsTests.cpp reads a queue the way the view does.
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    add_test(
        NAME engine_jobs_natvis
        COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_SOURCE_DIR}/Tools/CheckSource.py" --rule view-files
                "${CMAKE_CURRENT_SOURCE_DIR}/Jobs.natvis"
    )

    # The three benchmarks below compare the methods against each other, so they exist only with the variants.
    if(ENGINE_JOBS_ENABLE_VARIANTS)
        # Not a CTest test: prints numbers. Run Build/<PresetFolder>/Bin/<config>/JobsBench [workers].
        add_executable(JobsBench Bench/JobsBench.cpp)
        target_link_libraries(JobsBench PRIVATE engine::jobs)
        if(ENGINE_JOBS_MUTEX_QUEUES)
            target_compile_definitions(JobsBench PRIVATE JOBS_MUTEX_QUEUES=1)
        endif()
        engine_target_warnings(JobsBench)
        engine_embed_manifest(JobsBench)

        # Frame-shaped latency and stack, HELP against SUSPEND_FIBER: EngineJobsFrameBench [--threads 2,4,...] [--frames N].
        engine_add_benchmark(EngineJobsFrameBench SOURCES Bench/JobsFrameBench.cpp LIBS engine::jobs)

        # Burst latency with idle gaps (sleep / wake-up cost): EngineJobsBurstBench [workers] [rounds].
        engine_add_benchmark(EngineJobsBurstBench SOURCES Bench/JobsBurstBench.cpp LIBS engine::jobs)
    endif()

    # Counters of neighbouring threads 8, 64 and 128 bytes apart: the measurement behind "one cache line per thread record"
    # (Docs/Benchmarks/Jobs.md, "Per-thread records"): EngineJobsFalseSharingBench [--threads 2,4,8] [--no-pin].
    engine_add_benchmark(EngineJobsFalseSharingBench SOURCES Bench/FalseSharingBench.cpp LIBS engine::jobs)
endif()
