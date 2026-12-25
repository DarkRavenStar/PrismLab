# Source/Fuzz/Tests/CMakeLists.txt
# One ordinary test program that holds every loader of Source/Fuzz: each source is compiled with its libFuzzer entry
# points renamed, so they can live side by side and need no libFuzzer.
set(sources DamagedInputTests.cpp)
set(libraries prismlab::material prismlab::scene prismlab::render_import prismlab::editor engine::graph engine::reflect)

foreach(name Clipboard Document GLTF Image MaterialX Scene Settings TextureCache Tour UndoFile)
    set_source_files_properties(../${name}Fuzz.cpp PROPERTIES COMPILE_DEFINITIONS
        "LLVMFuzzerTestOneInput=Test${name}Input;LLVMFuzzerCustomMutator=Test${name}Mutator")
    list(APPEND sources ../${name}Fuzz.cpp)
endforeach()

engine_add_tests(PrismLabDamagedInputTests TEST prismlab_damaged_input_tests LABELS fuzz SOURCES ${sources} LIBS ${libraries})
target_include_directories(PrismLabDamagedInputTests PRIVATE ../..)
target_compile_definitions(PrismLabDamagedInputTests PRIVATE
    PRISMLAB_DAMAGED_INPUT_MTLX="${CMAKE_SOURCE_DIR}/Source/Material/Tests/Golden/Copper.mtlx")
