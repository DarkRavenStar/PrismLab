# source/cli/CMakeLists.txt
# prismlab_cli: headless command line tool.
add_executable(prismlab_cli main.cpp)
target_link_libraries(prismlab_cli PRIVATE prismlab::app prismlab::material)
engine_target_warnings(prismlab_cli)
engine_embed_manifest(prismlab_cli)
add_test(NAME prismlab_cli_version COMMAND prismlab_cli --version)
set_tests_properties(prismlab_cli_version PROPERTIES PASS_REGULAR_EXPRESSION "^prismlab [0-9]+\.[0-9]+\.[0-9]+")

# MaterialX through the command line: export the sample, import it again (exit code, "compile: ok"), convert it back,
# and read a hand-written file with unsupported nodes (the report is printed, the rest still imports).
if(TARGET metagen)
    add_test(NAME prismlab_cli_export_mtlx COMMAND prismlab_cli --export-mtlx ${CMAKE_BINARY_DIR}/cli_sample.mtlx)
    add_test(NAME prismlab_cli_import_mtlx
             COMMAND prismlab_cli --import-mtlx ${CMAKE_BINARY_DIR}/cli_sample.mtlx --export-mtlx ${CMAKE_BINARY_DIR}/cli_roundtrip.mtlx)
    set_tests_properties(prismlab_cli_import_mtlx PROPERTIES DEPENDS prismlab_cli_export_mtlx PASS_REGULAR_EXPRESSION "compile: ok")
    add_test(NAME prismlab_cli_import_unsupported
             COMMAND prismlab_cli --import-mtlx ${CMAKE_SOURCE_DIR}/source/material/tests/mtlx/unsupported_nodes.mtlx)
    set_tests_properties(prismlab_cli_import_unsupported PROPERTIES PASS_REGULAR_EXPRESSION "imported .*3 nodes")
endif()
