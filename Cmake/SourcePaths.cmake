# Cmake/SourcePaths.cmake
# __FILE__ otherwise holds the full path of every source file, so a released program would name the folder it was built in
# (log and assert lines, profiler zones, SDL's messages). In the Release configurations the repository folder is cut off, which
# leaves repository-relative names (Source\Core\Allocator.cpp). Debug keeps full paths for the debugger. Include this before
# any target: the options apply to every target created after it. `Tools/CheckBinaries.py --rule paths` checks a built program.
#   cl          /d1trimfile:<folder>\        cuts the folder off __FILE__ and changes nothing else. Microsoft does not document
#                                            it (in use: https://github.com/bazelbuild/bazel/issues/9466). The other way,
#                                            /pathmap with /experimental:deterministic, is no better documented for C++ and
#                                            adds warnings.
#   clang-cl    /clang:-ffile-prefix-map     the GNU option below, passed through the cl-style driver
#   GCC, clang  -ffile-prefix-map=<folder>/= rewrites __FILE__, __builtin_FILE() and the paths of the debug information:
#                                            https://gcc.gnu.org/onlinedocs/gcc/Overall-Options.html
#                                            https://clang.llvm.org/docs/ClangCommandLineReference.html
set(releaseSource "$<AND:$<CONFIG:Release,MinSizeRel>,$<COMPILE_LANGUAGE:C,CXX>>")  # not the resource compiler
if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
    file(TO_NATIVE_PATH "${CMAKE_SOURCE_DIR}" nativeSourceDir)
    add_compile_options("$<${releaseSource}:/d1trimfile:${nativeSourceDir}\\>")
elseif(CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
    add_compile_options("$<${releaseSource}:/clang:-ffile-prefix-map=${CMAKE_SOURCE_DIR}/=>")
else()
    add_compile_options("$<${releaseSource}:-ffile-prefix-map=${CMAKE_SOURCE_DIR}/=>")
endif()
