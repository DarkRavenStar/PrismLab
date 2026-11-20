# engine/jobs/CMakeLists.txt
# Target engine::jobs (static library), its tests and a throughput benchmark.
option(ENGINE_JOBS_MUTEX_QUEUES "jobs: std::mutex deques instead of spin locks (for measuring)" OFF)

add_library(engine_jobs STATIC JobSystem.cpp Fiber.cpp)
add_library(engine::jobs ALIAS engine_jobs)
target_include_directories(engine_jobs PUBLIC ..)
target_compile_features(engine_jobs PUBLIC cxx_std_20)
target_link_libraries(engine_jobs PUBLIC engine::core PRIVATE engine::profile)
if(ENGINE_JOBS_MUTEX_QUEUES)
    # PUBLIC: the queue lock is a field of the public JobQueue row (JobSystemTypes.h), so every reader needs the same layout.
    target_compile_definitions(engine_jobs PUBLIC JOBS_MUTEX_QUEUES=1)
endif()
engine_target_warnings(engine_jobs)

# The debugger view of the queues and lanes (jobs.natvis; GDB: gdb/jobs_printers.py). An INTERFACE source reaches every
# executable that links engine::jobs, and CMake passes a .natvis source to the MSVC-style linker as /NATVIS (like
# engine/undo), so the view is inside each PDB with no setting to change.
if(MSVC)
    target_sources(engine_jobs INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/jobs.natvis")
endif()

if(ENGINE_BUILD_TESTS)
    engine_add_tests(engine_jobs_tests LABELS stress LIBS engine::jobs engine::profile SOURCES tests/JobsTests.cpp)

    # The debugger view (jobs.natvis): well-formed, in the schema subset the project's views use. JobsQueueRows in
    # JobsTests.cpp reads a queue the way the view does.
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    add_test(
        NAME engine_jobs_natvis
        COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/../entities/tests/generated/check_natvis.py"
                "${CMAKE_CURRENT_SOURCE_DIR}/jobs.natvis"
    )

    # Not a CTest test: prints numbers. Run build/<preset>/bin/<config>/jobs_bench [workers].
    add_executable(jobs_bench bench/JobsBench.cpp)
    target_link_libraries(jobs_bench PRIVATE engine::jobs)
    if(ENGINE_JOBS_MUTEX_QUEUES)
        target_compile_definitions(jobs_bench PRIVATE JOBS_MUTEX_QUEUES=1)
    endif()
    engine_target_warnings(jobs_bench)
    engine_embed_manifest(jobs_bench)

    # Frame-shaped latency and stack, HELP against SUSPEND_FIBER: engine_jobs_frame_bench [--threads 2,4,...] [--frames N].
    engine_add_benchmark(engine_jobs_frame_bench SOURCES bench/JobsFrameBench.cpp LIBS engine::jobs)

    # Burst latency with idle gaps (sleep / wake-up cost): engine_jobs_burst_bench [workers] [rounds].
    engine_add_benchmark(engine_jobs_burst_bench SOURCES bench/JobsBurstBench.cpp LIBS engine::jobs)
endif()
