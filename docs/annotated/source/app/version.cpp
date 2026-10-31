// source/app/version.cpp
// Returns the version compiled in by CMake (PRISMLAB_VERSION_STRING).
//> What this file is for
//> ---------------------
//> The only place that turns the CMake project version into something C++ can read.
//> Every executable that prints a version (editor title bar, CLI --version, --smoke output) calls app::Version().
//> There is deliberately no version.h macro in use outside this file: one definition, one translation unit.
//>
//> The angle brackets are intentional: source/ is on the include path of every target (target_include_directories(... PUBLIC .)),
//> so the same spelling works from source/editor and source/cli. Our own header comes first (S: own header, std, other <>, project "").
#include <app/version.h>

//> Free functions in a namespace instead of a Version class: the project is data-oriented, behaviour lives in free functions.
//> Names are PascalCase for functions: app::Version.
namespace app
{
const char* Version()
{
    //> PRISMLAB_VERSION_STRING is a string literal defined by CMake, see source/CMakeLists.txt:
    //>   target_compile_definitions(prismlab_app PUBLIC PRISMLAB_VERSION_STRING="${PROJECT_VERSION}")
    //> It is the project() VERSION in the top-level CMakeLists.txt, for example "0.1.0".
    //> Returning a literal means the pointer is valid for the whole program lifetime; the caller never frees it.
    return PRISMLAB_VERSION_STRING;
}
}  // namespace app
