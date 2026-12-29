# Source/Reflect/Tests/Cmake/RequireMetagenTest.cmake
# ctest engine_reflect_requires_metagen (Source/Reflect/CMakeLists.txt).
#
# Why:
#   - Code generation is required on every platform.
#   - So a configure without a usable metagen must fail, and its message must say how to get one.
#
# Run as a script:
#   cmake -DREFLECT_CMAKE_DIR=<Source/Reflect/Cmake> -DWORK=<scratch folder> -DGENERATOR=<generator> -P RequireMetagenTest.cmake
#
# Cases, each one configures NoMetagen/ in its own folder under WORK:
#   cross     a cross build to another OS without METAGEN_EXECUTABLE
#   missing   METAGEN_EXECUTABLE names a file that does not exist
#   nosource  a native build whose Tools/Metagen folder is not there
foreach(required REFLECT_CMAKE_DIR WORK GENERATOR)
    if(NOT ${required})
        message(FATAL_ERROR "RequireMetagenTest.cmake: pass -D${required}=...")
    endif()
endforeach()

set(fixture "${CMAKE_CURRENT_LIST_DIR}/NoMetagen")
set(failures 0)

function(expect_configure_error name expected)
    set(binary "${WORK}/${name}")
    file(REMOVE_RECURSE "${binary}")
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -S "${fixture}" -B "${binary}" -G "${GENERATOR}" "-DREFLECT_CMAKE_DIR=${REFLECT_CMAKE_DIR}" ${ARGN}
        RESULT_VARIABLE code
        OUTPUT_VARIABLE out
        ERROR_VARIABLE err)
    # CMake wraps FATAL_ERROR text at spaces and indents it: compare with every run of white space made one space.
    string(REGEX REPLACE "[ \t\r\n]+" " " text "${out}${err}")
    if(code EQUAL 0)
        message(SEND_ERROR "${name}: the configure succeeded; expected an error containing '${expected}'\n${text}")
        math(EXPR failures "${failures} + 1")
    elseif(NOT text MATCHES "${expected}")
        message(SEND_ERROR "${name}: the configure failed, but without '${expected}':\n${text}")
        math(EXPR failures "${failures} + 1")
    else()
        message(STATUS "${name}: fails with the expected message")
    endif()
    set(failures ${failures} PARENT_SCOPE)
    file(REMOVE_RECURSE "${binary}")
endfunction()

expect_configure_error(cross "cross-compiling to Android needs metagen built for this host" -DFIXTURE_CROSS=ON)
expect_configure_error(missing "does not exist. Build it with python -I Tools/Toolchains.py host-metagen"
                       "-DMETAGEN_EXECUTABLE=${WORK}/no-such-folder/Metagen")
expect_configure_error(nosource "Tools/Metagen not found" "-DENGINE_METAGEN_DIR=${WORK}/no-such-folder")

if(failures GREATER 0)
    message(FATAL_ERROR "${failures} case(s) did not fail as expected")
endif()
