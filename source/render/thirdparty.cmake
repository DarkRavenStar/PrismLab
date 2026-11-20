# source/render/thirdparty.cmake
# The vendored libraries of the renderer (miniz, bc7enc_rdo, astcenc, libktx and our KTX2 writer, MikkTSpace, meshoptimizer), included by
# source/render/CMakeLists.txt. Third-party code is compiled without our warning flags; the writer is ours and has them.

# miniz (deflate for EXR files): third-party C, compiled without our warning flags.
add_library(prismlab_miniz STATIC ${CMAKE_SOURCE_DIR}/thirdparty/miniz/miniz.c)
target_include_directories(prismlab_miniz SYSTEM PUBLIC ${CMAKE_SOURCE_DIR}/thirdparty/miniz)
# Texture encoders (vendored, see THIRD_PARTY_NOTICES.md): bc7enc_rdo (BC7, BC4/BC5, BC7 decoder) and astcenc (ASTC 4x4).
# Third-party code, compiled without our warning flags. astcenc is built without SIMD (ASTCENC_*=0, the portable vector
# library) so one source list serves Windows, Android and HarmonyOS with every compiler; speed is the price (design note).
add_library(prismlab_bc7enc STATIC
    ${CMAKE_SOURCE_DIR}/thirdparty/bc7enc_rdo/bc7enc.cpp ${CMAKE_SOURCE_DIR}/thirdparty/bc7enc_rdo/rgbcx.cpp ${CMAKE_SOURCE_DIR}/thirdparty/bc7enc_rdo/bc7decomp.cpp)
target_include_directories(prismlab_bc7enc SYSTEM PUBLIC ${CMAKE_SOURCE_DIR}/thirdparty/bc7enc_rdo)
target_compile_definitions(prismlab_bc7enc PUBLIC RGBCX_USE_SMALLER_TABLES=1)
file(GLOB PRISMLAB_ASTCENC_SOURCES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/thirdparty/astcenc/astcenc_*.cpp)
add_library(prismlab_astcenc STATIC ${PRISMLAB_ASTCENC_SOURCES})
target_include_directories(prismlab_astcenc SYSTEM PUBLIC ${CMAKE_SOURCE_DIR}/thirdparty/astcenc)
target_compile_definitions(prismlab_astcenc PRIVATE ASTCENC_SSE=0 ASTCENC_AVX=0 ASTCENC_POPCNT=0 ASTCENC_F16C=0 ASTCENC_NEON=0 ASTCENC_SVE=0)
if(NOT WIN32)  # as engine_mimalloc: on Windows the toolchain needs no pthread library (zig would look for pthreads.lib)
    find_package(Threads REQUIRED)
    target_link_libraries(prismlab_astcenc PRIVATE Threads::Threads)
endif()

# libktx 4.4.2 (KTX2 container: the texture cache files) and zstd 1.5.7 (its reader decodes zstd-compressed levels; the one copy of zstd is
# engine_zstd in engine/compress/third_party/zstd, shared with engine::compress), the
# same trimmed set Godot ships (thirdparty/README of godotengine/godot). No Basis Universal: basis_transcode.cpp is left out.
# libktx is built without KTX_FEATURE_WRITE (the writer sources are not part of this set): the write entry points are stubs and
# TextureKtx2Writer.cpp (its own target below, with our warnings) serialises the files; KHRONOS_STATIC: no dllimport.
set(PRISMLAB_LIBKTX_DIR ${CMAKE_SOURCE_DIR}/thirdparty/libktx)
add_library(prismlab_libktx STATIC
    ${PRISMLAB_LIBKTX_DIR}/lib/checkheader.c ${PRISMLAB_LIBKTX_DIR}/lib/filestream.c ${PRISMLAB_LIBKTX_DIR}/lib/hashlist.c
    ${PRISMLAB_LIBKTX_DIR}/lib/memstream.c ${PRISMLAB_LIBKTX_DIR}/lib/miniz_wrapper.cpp ${PRISMLAB_LIBKTX_DIR}/lib/swap.c
    ${PRISMLAB_LIBKTX_DIR}/lib/texture.c ${PRISMLAB_LIBKTX_DIR}/lib/texture1.c ${PRISMLAB_LIBKTX_DIR}/lib/texture2.c
    ${PRISMLAB_LIBKTX_DIR}/lib/vkformat_check.c ${PRISMLAB_LIBKTX_DIR}/lib/vkformat_check_variant.c
    ${PRISMLAB_LIBKTX_DIR}/lib/vkformat_typesize.c
    ${PRISMLAB_LIBKTX_DIR}/external/dfdutils/createdfd.c ${PRISMLAB_LIBKTX_DIR}/external/dfdutils/colourspaces.c
    ${PRISMLAB_LIBKTX_DIR}/external/dfdutils/interpretdfd.c ${PRISMLAB_LIBKTX_DIR}/external/dfdutils/printdfd.c
    ${PRISMLAB_LIBKTX_DIR}/external/dfdutils/queries.c ${PRISMLAB_LIBKTX_DIR}/external/dfdutils/vk2dfd.c)
target_include_directories(prismlab_libktx SYSTEM PUBLIC ${PRISMLAB_LIBKTX_DIR}/include)
# The private libktx headers the library and the writer both include.
set(PRISMLAB_LIBKTX_PRIVATE_INCLUDES
    ${PRISMLAB_LIBKTX_DIR}/lib ${PRISMLAB_LIBKTX_DIR}/utils ${PRISMLAB_LIBKTX_DIR}/other_include ${PRISMLAB_LIBKTX_DIR}/external
    ${CMAKE_CURRENT_SOURCE_DIR}/ktx_shim ${CMAKE_SOURCE_DIR}/thirdparty/miniz)
target_include_directories(prismlab_libktx SYSTEM PRIVATE ${PRISMLAB_LIBKTX_PRIVATE_INCLUDES})
target_compile_definitions(prismlab_libktx PUBLIC LIBKTX KHRONOS_STATIC)
target_link_libraries(prismlab_libktx PRIVATE engine_zstd prismlab_miniz engine::core)
# Our KTX2 writer: our code, so it gets our warning flags (it used to sit inside the third-party target above).
add_library(prismlab_ktx2_writer STATIC ${CMAKE_CURRENT_SOURCE_DIR}/TextureKtx2Writer.cpp)
target_include_directories(prismlab_ktx2_writer SYSTEM PRIVATE ${PRISMLAB_LIBKTX_PRIVATE_INCLUDES})
target_link_libraries(prismlab_ktx2_writer PUBLIC prismlab_libktx PRIVATE engine::core)
engine_target_warnings(prismlab_ktx2_writer)
# MikkTSpace (zlib licence, thirdparty/mikktspace): tangent generation; C code, no warning flags.
enable_language(C)
add_library(prismlab_mikktspace STATIC ${CMAKE_SOURCE_DIR}/thirdparty/mikktspace/mikktspace.c)
target_include_directories(prismlab_mikktspace SYSTEM PUBLIC ${CMAKE_SOURCE_DIR}/thirdparty/mikktspace)
set_target_properties(prismlab_mikktspace PROPERTIES POSITION_INDEPENDENT_CODE ON)
# meshoptimizer (MIT, thirdparty/meshoptimizer): vertex cache / fetch order and simplification; third-party, no warning flags.
file(GLOB PRISMLAB_MESHOPT_SOURCES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/thirdparty/meshoptimizer/*.cpp)
add_library(prismlab_meshoptimizer STATIC ${PRISMLAB_MESHOPT_SOURCES})
target_include_directories(prismlab_meshoptimizer SYSTEM PUBLIC ${CMAKE_SOURCE_DIR}/thirdparty/meshoptimizer)
target_compile_features(prismlab_meshoptimizer PUBLIC cxx_std_17)
set_target_properties(prismlab_meshoptimizer PROPERTIES POSITION_INDEPENDENT_CODE ON)
