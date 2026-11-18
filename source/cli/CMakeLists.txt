# source/cli/CMakeLists.txt
# prismlab_cli: headless command line tool.
# The options struct is reflected (flags and --help come from its type table); a build without host metagen keeps the hand parser.
add_library(prismlab_cli_options STATIC CliOptions.cpp)
target_include_directories(prismlab_cli_options PUBLIC ..)
target_link_libraries(prismlab_cli_options PUBLIC engine::reflect)
engine_target_warnings(prismlab_cli_options)
if(TARGET metagen)
    metagen_target(prismlab_cli_options HEADERS CliOptions.h INCLUDE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/..")
    target_compile_definitions(prismlab_cli_options PUBLIC PRISMLAB_HAS_REFLECT)
endif()

add_executable(prismlab_cli main.cpp)
target_link_libraries(prismlab_cli PRIVATE prismlab::app prismlab::material prismlab_cli_options)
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
    # A material that imports but does not compile (0 ^ -1 folds to infinity) must exit with code 1, not 0.
    add_test(NAME prismlab_cli_compile_failure_exits_1
             COMMAND ${CMAKE_COMMAND} -DEXPECTED_EXIT_CODE=1
                     "-DCOMMAND_LINE=$<TARGET_FILE:prismlab_cli>;--import-mtlx;${CMAKE_SOURCE_DIR}/source/material/tests/mtlx/non_finite_power.mtlx"
                     -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/ExpectExitCode.cmake)
    # The flags come from the reflected struct: --help lists them, an unknown flag is a usage error.
    add_test(NAME prismlab_cli_help COMMAND prismlab_cli --help)
    set_tests_properties(prismlab_cli_help PROPERTIES PASS_REGULAR_EXPRESSION "--cli.import-mtlx")
    add_test(NAME prismlab_cli_unknown_flag COMMAND prismlab_cli --no-such-flag)
    set_tests_properties(prismlab_cli_unknown_flag PROPERTIES WILL_FAIL TRUE)
endif()
