# Source/Undo/CMakeLists.txt
# Target engine::undo (the undo tree: steps, changes, payload arena, navigation) and its tests.
add_library(engine_undo STATIC UndoHistory.cpp UndoReflect.cpp UndoFile.cpp HistoryRows.cpp)
add_library(engine::undo ALIAS engine_undo)
target_include_directories(engine_undo PUBLIC ..)
target_compile_features(engine_undo PUBLIC cxx_std_20)
target_link_libraries(engine_undo PUBLIC engine::core engine::reflect)
engine_target_warnings(engine_undo)

# The debugger view of the tables: an INTERFACE link option (/NATVIS) reaches every executable that links engine::undo, so the
# view is inside each PDB with no setting to change.
engine_target_natvis(engine_undo "${CMAKE_CURRENT_SOURCE_DIR}/Undo.natvis")

if(ENGINE_BUILD_TESTS)
    engine_add_tests(EngineUndoTests TEST engine_undo_tests LIBS engine::undo SOURCES Tests/UndoTests.cpp Tests/UndoPropertyTests.cpp)
    metagen_target(EngineUndoTests HEADERS Tests/UndoTestTypes.h INCLUDE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/Tests")
endif()
