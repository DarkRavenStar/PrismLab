# source/cli/CMakeLists.txt
# prismlab_cli: headless command line tool.
add_executable(prismlab_cli main.cpp)
target_link_libraries(prismlab_cli PRIVATE prismlab::app)
engine_target_warnings(prismlab_cli)
engine_embed_manifest(prismlab_cli)
add_test(NAME prismlab_cli_version COMMAND prismlab_cli --version)
set_tests_properties(prismlab_cli_version PROPERTIES PASS_REGULAR_EXPRESSION "^prismlab [0-9]+\.[0-9]+\.[0-9]+")
