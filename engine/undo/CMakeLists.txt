# engine/undo/CMakeLists.txt
# Target engine::undo (the undo tree: steps, changes, payload arena, navigation) and its tests.
add_library(engine_undo STATIC UndoHistory.cpp UndoReflect.cpp HistoryRows.cpp)
add_library(engine::undo ALIAS engine_undo)
target_include_directories(engine_undo PUBLIC ..)
target_compile_features(engine_undo PUBLIC cxx_std_20)
target_link_libraries(engine_undo PUBLIC engine::core engine::reflect)
engine_target_warnings(engine_undo)

# The debugger view of the tables. An INTERFACE source reaches every executable that links engine::undo, and CMake passes a
# .natvis source to the MSVC-style linker as /NATVIS, so the view is inside each PDB with no setting to change.
if(MSVC)
    target_sources(engine_undo INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/undo.natvis")
endif()

if(ENGINE_BUILD_TESTS AND TARGET metagen)
    engine_add_tests(engine_undo_tests LIBS engine::undo SOURCES tests/UndoTests.cpp)
    metagen_target(engine_undo_tests HEADERS tests/UndoTestTypes.h INCLUDE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/tests")
endif()
