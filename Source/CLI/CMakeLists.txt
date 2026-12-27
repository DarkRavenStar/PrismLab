# Source/CLI/CMakeLists.txt
# PrismLabCLI: headless command line tool.
# The options struct is reflected: the flags and --help come from its type table.
add_library(prismlab_cli_options STATIC CLIOptions.cpp)
target_include_directories(prismlab_cli_options PUBLIC ..)
target_link_libraries(prismlab_cli_options PUBLIC engine::reflect)
engine_target_warnings(prismlab_cli_options)
metagen_target(prismlab_cli_options HEADERS CLIOptions.h INCLUDE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/..")

add_executable(PrismLabCLI Main.cpp FileFlagGuard.cpp)
target_link_libraries(PrismLabCLI PRIVATE prismlab::app prismlab::material prismlab::render_core prismlab::scene prismlab_cli_options
                      engine::platform)
engine_target_warnings(PrismLabCLI)
engine_embed_manifest(PrismLabCLI)
# Every CLI test goes through ExpectExitCode.cmake: the exit code AND the text are checked (PASS_REGULAR_EXPRESSION alone ignores
# the exit code, WILL_FAIL passes on a crash). CMake adds CMAKE_TEST_LAUNCHER (the memory cap of Tools/Check.py) only to tests of a
# target, so these `cmake -P` tests name it; it covers the program the script starts.
function(prismlab_add_cli_test name expectedExitCode expectedOutput)
    add_test(NAME ${name}
             COMMAND ${CMAKE_TEST_LAUNCHER} ${CMAKE_COMMAND} -DEXPECTED_EXIT_CODE=${expectedExitCode} "-DEXPECTED_OUTPUT=${expectedOutput}"
                     "-DCOMMAND_LINE=$<TARGET_FILE:PrismLabCLI>;${ARGN}"
                     -P ${CMAKE_CURRENT_SOURCE_DIR}/Tests/ExpectExitCode.cmake)
endfunction()
prismlab_add_cli_test(prismlab_cli_version 0 "^PrismLabCLI 1\\.0\\.0" --version) # change it with the version of the root CMakeLists.txt

# Usage errors: an argument no flag takes (a forgotten --import-mtlx, a flag typed with one dash), a material name without a
# file to find it in, and an import without a file name (an unset variable of a script). Without the error the built-in
# sample would be exported over the output file and the run would report success.
foreach(strayCase "forgotten;in.mtlx" "one_dash;-import-mtlx;in.mtlx" "empty_name;--import-mtlx=" "material_alone;--material;brass")
    list(POP_FRONT strayCase caseName)
    set(keptFile ${CMAKE_BINARY_DIR}/cli_stray_${caseName}.mtlx)
    add_test(NAME prismlab_cli_stray_argument_${caseName}
             COMMAND ${CMAKE_TEST_LAUNCHER} ${CMAKE_COMMAND} -DKEPT_FILE=${keptFile}
                     "-DCOMMAND_LINE=$<TARGET_FILE:PrismLabCLI>;${strayCase};--export-mtlx;${keptFile}"
                     -P ${CMAKE_CURRENT_SOURCE_DIR}/Tests/ExpectKeptFile.cmake)
endforeach()

# An output that is also the other output or the input would replace it and report success.
foreach(sameCase "both_outputs;--import-mtlx;${CMAKE_SOURCE_DIR}/Source/Material/Tests/Mtlx/OpenPBRBasic.mtlx;--export-mtlx" "input;--import-mtlx")
    list(POP_FRONT sameCase caseName)
    set(keptFile ${CMAKE_BINARY_DIR}/cli_same_${caseName}.mtlx)
    add_test(NAME prismlab_cli_same_file_${caseName}
             COMMAND ${CMAKE_TEST_LAUNCHER} ${CMAKE_COMMAND} -DKEPT_FILE=${keptFile}
                     "-DCOMMAND_LINE=$<TARGET_FILE:PrismLabCLI>;${sameCase};${keptFile};--hlsl;${keptFile}"
                     -P ${CMAKE_CURRENT_SOURCE_DIR}/Tests/ExpectKeptFile.cmake)
endforeach()

# Where names ignore case, two outputs that do not exist yet and differ only in it are one file.
if(WIN32)
    set(caseOutput ${CMAKE_BINARY_DIR}/cli_case_result.mtlx)
    file(REMOVE ${caseOutput}) # a run that wrote it would pass the next one by the file that exists
    prismlab_add_cli_test(prismlab_cli_same_file_other_case 2 "names the same file"
                          --import-mtlx ${CMAKE_SOURCE_DIR}/Source/Material/Tests/Mtlx/OpenPBRBasic.mtlx
                          --export-mtlx ${caseOutput} --hlsl ${CMAKE_BINARY_DIR}/CLI_CASE_RESULT.mtlx)
endif()

# An output without a file name is a usage error too: the run would write nothing and report success.
prismlab_add_cli_test(prismlab_cli_empty_export_name 2 "--export-mtlx needs a file name"
                      --import-mtlx ${CMAKE_SOURCE_DIR}/Source/Material/Tests/Mtlx/OpenPBRBasic.mtlx --export-mtlx=)
prismlab_add_cli_test(prismlab_cli_empty_hlsl_name 2 "--hlsl needs a file name"
                      --import-mtlx ${CMAKE_SOURCE_DIR}/Source/Material/Tests/Mtlx/OpenPBRBasic.mtlx --hlsl=)

# The cache-line report reads the generated tables of the linked modules; a name that matches nothing is a failure.
prismlab_add_cli_test(prismlab_cli_cache_lines 0 "cli::CLIOptions +[0-9]+" --cache-lines cli::)
prismlab_add_cli_test(prismlab_cli_cache_lines_no_match 1 "no reflected struct" --cache-lines NoSuchType)

# MaterialX through the command line: export the sample, import it again (exit code, "compile: ok"), convert it back,
# and read a hand-written file with unsupported nodes (the report is printed, the rest still imports).
# The export is a fixture of the import: the import test runs only after a passing export, so it never reads a stale file.
prismlab_add_cli_test(prismlab_cli_export_mtlx 0 "" --export-mtlx ${CMAKE_BINARY_DIR}/cli_sample.mtlx)
set_tests_properties(prismlab_cli_export_mtlx PROPERTIES FIXTURES_SETUP cli_sample_mtlx)
prismlab_add_cli_test(prismlab_cli_import_mtlx 0 "compile: ok"
                      --import-mtlx ${CMAKE_BINARY_DIR}/cli_sample.mtlx --export-mtlx ${CMAKE_BINARY_DIR}/cli_roundtrip.mtlx)
set_tests_properties(prismlab_cli_import_mtlx PROPERTIES FIXTURES_REQUIRED cli_sample_mtlx)
prismlab_add_cli_test(prismlab_cli_import_unsupported 0 "imported .*3 nodes"
                      --import-mtlx ${CMAKE_SOURCE_DIR}/Source/Material/Tests/Mtlx/UnsupportedNodes.mtlx)
# A material that imports but does not compile (0 ^ -1 folds to infinity) must exit with code 1, not 0.
add_test(NAME prismlab_cli_compile_failure_exits_1
         COMMAND ${CMAKE_TEST_LAUNCHER} ${CMAKE_COMMAND} -DEXPECTED_EXIT_CODE=1
                 "-DCOMMAND_LINE=$<TARGET_FILE:PrismLabCLI>;--import-mtlx;${CMAKE_SOURCE_DIR}/Source/Material/Tests/Mtlx/NonFinitePower.mtlx"
                 -P ${CMAKE_CURRENT_SOURCE_DIR}/Tests/ExpectExitCode.cmake)
# A material that does not compile is still converted when --export-mtlx is given: the file is written and the exit code stays 1.
prismlab_add_cli_test(prismlab_cli_compile_failure_still_exports 1 "exported"
                      --import-mtlx ${CMAKE_SOURCE_DIR}/Source/Material/Tests/Mtlx/NonFinitePower.mtlx
                      --export-mtlx ${CMAKE_BINARY_DIR}/cli_compile_failure.mtlx)
# The flags come from the reflected struct: --help lists them, an unknown flag is a usage error.
prismlab_add_cli_test(prismlab_cli_help 0 "--cli.import-mtlx" --help)
prismlab_add_cli_test(prismlab_cli_unknown_flag 2 "no-such-flag" --no-such-flag)  # exit code 2 = usage error, not a crash
prismlab_add_cli_test(prismlab_cli_hlsl_without_import 2 "--hlsl needs --import-mtlx"
                      --export-mtlx ${CMAKE_BINARY_DIR}/cli_hlsl_without_import.mtlx --hlsl ${CMAKE_BINARY_DIR}/cli_unused.hlsl)
# File names outside ASCII (and outside the Windows ANSI code page) are read and written under their own names.
# An export that cannot replace its target says why and leaves no temporary file beside it.
add_test(NAME prismlab_cli_failed_export_leaves_no_file
         COMMAND ${CMAKE_TEST_LAUNCHER} ${CMAKE_COMMAND} -DPROGRAM=$<TARGET_FILE:PrismLabCLI> -DDIRECTORY=${CMAKE_BINARY_DIR}/CLIFailedExport
                 -P ${CMAKE_CURRENT_SOURCE_DIR}/Tests/ExpectNoLeftover.cmake)
add_test(NAME prismlab_cli_unicode_paths
         COMMAND ${CMAKE_TEST_LAUNCHER} ${CMAKE_COMMAND} -DPROGRAM=$<TARGET_FILE:PrismLabCLI> -DDIRECTORY=${CMAKE_BINARY_DIR}
                 -P ${CMAKE_CURRENT_SOURCE_DIR}/Tests/ExpectUnicodePaths.cmake)

# The five MaterialX examples of Examples/ import and compile (exit code 0, "compile: ok"), and --hlsl writes the generated shader.
foreach(exampleName 01_BrushedCopper 02_GlossyCarPaint 03_EmissiveEnergyCore 04_MatteCeramic 05_ProceduralAnodizedMetal)
    prismlab_add_cli_test(prismlab_cli_example_${exampleName} 0 "compile: ok"
                          --import-mtlx ${CMAKE_SOURCE_DIR}/Examples/${exampleName}.mtlx)
    add_test(NAME prismlab_cli_example_hlsl_${exampleName}
             COMMAND ${CMAKE_TEST_LAUNCHER} ${CMAKE_COMMAND}
                     "-DCOMMAND_LINE=$<TARGET_FILE:PrismLabCLI>;--import-mtlx;${CMAKE_SOURCE_DIR}/Examples/${exampleName}.mtlx;--hlsl;${CMAKE_BINARY_DIR}/example_${exampleName}.hlsl"
                     -DHLSL_FILE=${CMAKE_BINARY_DIR}/example_${exampleName}.hlsl
                     -P ${CMAKE_CURRENT_SOURCE_DIR}/Tests/ExpectHLSLFile.cmake)
endforeach()

# A textured material's --hlsl file declares the texture slots it samples: it compiles on its own (checked where DXC is).
find_program(PRISMLAB_CLI_DXC dxc HINTS "$ENV{VULKAN_SDK}/Bin")
add_test(NAME prismlab_cli_textured_hlsl_declares_textures
         COMMAND ${CMAKE_TEST_LAUNCHER} ${CMAKE_COMMAND}
                 "-DCOMMAND_LINE=$<TARGET_FILE:PrismLabCLI>;--import-mtlx;${CMAKE_SOURCE_DIR}/Source/Material/Tests/Mtlx/OpenPBRBasic.mtlx;--hlsl;${CMAKE_BINARY_DIR}/cli_textured.hlsl"
                 -DHLSL_FILE=${CMAKE_BINARY_DIR}/cli_textured.hlsl
                 "-DALSO_EXPECTED=float4 prism_texture(uint slot"
                 "-DDXC=$<$<BOOL:${PRISMLAB_CLI_DXC}>:${PRISMLAB_CLI_DXC}>"
                 -P ${CMAKE_CURRENT_SOURCE_DIR}/Tests/ExpectHLSLFile.cmake)

# The parse of the reflected options without starting the program (defaults, aliases, unknown flags); the CTest cases above run it.
if(ENGINE_BUILD_TESTS)
    engine_add_tests(PrismLabCLIOptionsTests TEST prismlab_cli_options_tests LIBS prismlab_cli_options SOURCES Tests/CLIOptionsTests.cpp)
endif()
