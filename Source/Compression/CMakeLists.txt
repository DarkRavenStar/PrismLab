# Source/Compression/CMakeLists.txt
# Target engine::compress: block-parallel compression on zstd (ThirdParty/zstd, BSD-3-Clause), its tests.
#
# zstd:
#   - Version 1.5.7, the upstream folders lib/{common,compress,decompress}.
#
# Changes:
#   - The x86-64 assembly decoder (huf_decompress_amd64.S) is left out (ZSTD_DISABLE_ASM), so every compiler builds the same C.
#   - The library thread pool is not enabled (ZSTD_MULTITHREAD off: the job system does the parallel work).
set(ENGINE_ZSTD_DIR "${ENGINE_THIRDPARTY_DIR}/zstd")
file(GLOB ENGINE_ZSTD_SOURCES "${ENGINE_ZSTD_DIR}/common/*.c" "${ENGINE_ZSTD_DIR}/compress/*.c" "${ENGINE_ZSTD_DIR}/decompress/*.c")
enable_language(C)
add_library(engine_zstd STATIC ${ENGINE_ZSTD_SOURCES})
# Third-party C: compiled without our warning flags.
target_include_directories(engine_zstd SYSTEM PUBLIC "${ENGINE_ZSTD_DIR}")
# ZSTD_ASAN_DONT_POISON_WORKSPACE: under AddressSanitizer zstd poisons parts of its workspace and hands the block to a
# custom free still poisoned, so our allocator's debug fill is reported as use-after-poison (zstd's own MinGW switch).
target_compile_definitions(engine_zstd PRIVATE ZSTD_DISABLE_ASM=1 ZSTD_LEGACY_SUPPORT=0
    ZSTD_ASAN_DONT_POISON_WORKSPACE=1)
set_target_properties(engine_zstd PROPERTIES POSITION_INDEPENDENT_CODE ON)  # linked into the Android .so

add_library(engine_compress STATIC Compress.cpp)
add_library(engine::compress ALIAS engine_compress)
target_include_directories(engine_compress PUBLIC ..)
target_compile_features(engine_compress PUBLIC cxx_std_20)
target_link_libraries(engine_compress PUBLIC engine::core engine::jobs PRIVATE engine_zstd)
engine_target_warnings(engine_compress)

if(ENGINE_BUILD_TESTS)
    engine_add_tests(EngineCompressTests TEST engine_compress_tests LABELS fuzz SOURCES Tests/CompressTests.cpp LIBS engine::compress engine::jobs engine::core_study)
endif()
