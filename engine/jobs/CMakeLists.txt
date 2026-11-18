# engine/jobs/CMakeLists.txt
# Target engine::jobs (static library), its tests and a throughput benchmark.
option(ENGINE_JOBS_MUTEX_QUEUES "jobs: std::mutex deques instead of spin locks (for measuring)" OFF)

add_library(engine_jobs STATIC JobSystem.cpp Fiber.cpp)
add_library(engine::jobs ALIAS engine_jobs)
target_include_directories(engine_jobs PUBLIC ..)
target_compile_features(engine_jobs PUBLIC cxx_std_20)
target_link_libraries(engine_jobs PUBLIC engine::core PRIVATE engine::profile)
if(ENGINE_JOBS_MUTEX_QUEUES)
    target_compile_definitions(engine_jobs PRIVATE JOBS_MUTEX_QUEUES=1)
endif()
engine_target_warnings(engine_jobs)

if(ENGINE_BUILD_TESTS)
    engine_add_tests(engine_jobs_tests DOCTEST LABELS stress LIBS engine::jobs engine::profile SOURCES tests/JobsTests.cpp)

    # Not a CTest test: prints numbers. Run build/<preset>/bin/<config>/jobs_bench [workers].
    add_executable(jobs_bench bench/JobsBench.cpp)
    target_link_libraries(jobs_bench PRIVATE engine::jobs)
    if(ENGINE_JOBS_MUTEX_QUEUES)
        target_compile_definitions(jobs_bench PRIVATE JOBS_MUTEX_QUEUES=1)
    endif()
    engine_target_warnings(jobs_bench)
    engine_embed_manifest(jobs_bench)

    # Frame-shaped latency and stack, HELP against PAUSE_JOB_AND_RUN_OTHERS: jobs_frame_bench [--threads 2,4,...] [--frames N].
    add_executable(jobs_frame_bench bench/JobsFrameBench.cpp)
    target_link_libraries(jobs_frame_bench PRIVATE engine::jobs)
    engine_target_warnings(jobs_frame_bench)
    engine_embed_manifest(jobs_frame_bench)

    # Burst latency with idle gaps (sleep / wake-up cost): jobs_burst_bench [workers] [rounds].
    add_executable(jobs_burst_bench bench/JobsBurstBench.cpp)
    target_link_libraries(jobs_burst_bench PRIVATE engine::jobs)
    engine_target_warnings(jobs_burst_bench)
    engine_embed_manifest(jobs_burst_bench)
endif()
