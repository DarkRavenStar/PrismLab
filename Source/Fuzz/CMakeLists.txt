# Source/Fuzz/CMakeLists.txt
# libFuzzer targets for the loaders of documents, pasted text, .undo files, settings, tours, scenes, MaterialX, embedded
# glTF, images and texture cache files (clang only; PRISMLAB_BUILD_FUZZERS, preset linux-clang-fuzz). Each target is a program: fuzz_<name> <corpus folder> [-max_total_time=seconds].
# Seed corpora: python -I Source/Fuzz/MakeSeeds.py <folder>.
if(PRISMLAB_BUILD_TESTS AND TARGET prismlab_editor_lib)
    add_subdirectory(Tests)
endif()

if(NOT PRISMLAB_BUILD_FUZZERS)
    return()
endif()

if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "PRISMLAB_BUILD_FUZZERS needs clang (libFuzzer)")
endif()

function(prismlab_add_fuzzer name source)
    add_executable(${name} ${source})
    target_link_libraries(${name} PRIVATE ${ARGN})
    target_include_directories(${name} PRIVATE ..)
    target_compile_options(${name} PRIVATE -fsanitize=fuzzer)
    target_link_options(${name} PRIVATE -fsanitize=fuzzer)
    engine_target_warnings(${name})
endfunction()

prismlab_add_fuzzer(fuzz_materialx MaterialXFuzz.cpp prismlab::material engine::graph engine::reflect)
prismlab_add_fuzzer(fuzz_scene SceneFuzz.cpp prismlab::material prismlab::scene engine::reflect)
prismlab_add_fuzzer(fuzz_gltf GLTFFuzz.cpp prismlab::material prismlab::render_import engine::reflect)
prismlab_add_fuzzer(fuzz_texture_cache TextureCacheFuzz.cpp prismlab::material prismlab::render_import engine::reflect)
prismlab_add_fuzzer(fuzz_image ImageFuzz.cpp prismlab::material prismlab::render_import engine::reflect)

if(TARGET prismlab_editor_lib)
    foreach(pair document:DocumentFuzz clipboard:ClipboardFuzz tour:TourFuzz settings:SettingsFuzz undo_file:UndoFileFuzz)
        string(REPLACE ":" ";" parts ${pair})
        list(GET parts 0 short_name)
        list(GET parts 1 file_name)
        prismlab_add_fuzzer(fuzz_${short_name} ${file_name}.cpp prismlab::editor)
    endforeach()
endif()
