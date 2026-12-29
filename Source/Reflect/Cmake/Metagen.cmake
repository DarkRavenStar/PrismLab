# Source/Reflect/Cmake/Metagen.cmake
# metagen_target(): runs Tools/Metagen over a target's tagged headers and .meta tables and compiles the generated
# registration code into the target.
#
#   metagen_target(<target> HEADERS a.h b.h [TABLES Nodes.meta]
#                  [INCLUDE_ROOT <dir>] [BATCH_SIZE <n>] [HLSL_HEADER <file name>])
#
# Custom command:
#   - One per target. OUTPUT is a stamp touched on every run.
#   - The generated .meta.cpp files are BYPRODUCTS that metagen rewrites only when their bytes change.
#     Ninja restat then means no spurious recompiles.
#   - A depfile lists the inputs. The explicit DEPENDS already do, so it is a safety net for generators that honour it.
#
# What the target gets:
#   - The generated sources and engine::reflect.
#   - INCLUDE_ROOT (default: the current source folder) as a private include folder.
#     The generated files include the headers relative to it.
#
# Generated function:
#   - MetaRegister_<target as C identifier>(reflect::Registry&).
#   - Declare it with REFLECT_DECLARE_MODULE(<target>) and call it at start-up (or after a hot reload).
#
# BATCH_SIZE (default REFLECT_METAGEN_BATCH_SIZE):
#   - With n > 1 the generated files are not compiled one by one.
#   - Each <target>.batch<k>.meta.cpp includes up to n of them and is compiled instead.
#   - Every translation unit pays for parsing Registry.h and the standard headers (about 300 ms with MSVC).
#   - Each generated file adds about 3 ms, so a batch of 16 compiles in about the time of one file.
#     Source: Docs/Metagen/BENCHMARKS.md, "Compile cost".
#   - The generated files themselves are unchanged and stay readable. An edit to one header recompiles its batch.
#
# HLSL_HEADER:
#   - Also writes every //[[meta::struct[.Hlsl = true]]] struct of the target as HLSL into <file name> in the output folder.
#   - The shaders `#include` it, so no GPU struct is copied by hand.
#   - The target property METAGEN_OUTPUT_DIRECTORY names that folder (for the shader build's include path).
#   - The file is a byproduct of the target's metagen command.


# 16: a clean build of 1000 tagged headers takes 3.3 s instead of 33 s, an edit of one header 0.74 s instead of 0.87 s
# (Docs/Metagen/BENCHMARKS.md, "Compile cost").
set(REFLECT_METAGEN_BATCH_SIZE "16" CACHE STRING "Generated files per compiled batch file (1 = each file on its own)")

function(metagen_target target)
    cmake_parse_arguments(ARG "" "INCLUDE_ROOT;BATCH_SIZE;HLSL_HEADER" "HEADERS;TABLES" ${ARGN})
    if(NOT TARGET Metagen)
        message(FATAL_ERROR "metagen_target(${target}): the metagen tool is not part of this build (set ENGINE_METAGEN_DIR)")
    endif()
    if(NOT ARG_BATCH_SIZE)
        set(ARG_BATCH_SIZE "${REFLECT_METAGEN_BATCH_SIZE}")
    endif()
    if(NOT ARG_INCLUDE_ROOT)
        set(ARG_INCLUDE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}")
    endif()
    string(MAKE_C_IDENTIFIER "${target}" targetId)
    set(outDir "${CMAKE_CURRENT_BINARY_DIR}/Metagen/${targetId}")
    # Output names follow metagen's rule (NameJobs in Tools/Metagen/Src/Driver.cpp):
    #   - <stem>.meta.cpp.
    #   - For inputs with the same stem (Core/Types.h, Graph/Types.h): the include path without its extension,
    #     made a C identifier.
    #   - For example Core_Types.meta.cpp.
    #
    # Why the rule is repeated here:
    #   - The tool does not exist yet while CMake configures, so this file repeats the rule to declare the BYPRODUCTS.
    #   - Every name goes to metagen as --expect-output <input> <file> (expectBody below).
    #   - Metagen checks the pair against its own rule and reports an error that names the input when the two differ.
    #   - `Metagen --list-outputs` prints the names metagen itself chooses.
    set(expectBody "")
    set(inputs "")
    set(stemIds "")
    foreach(file IN LISTS ARG_HEADERS ARG_TABLES)
        get_filename_component(abs "${file}" ABSOLUTE)
        get_filename_component(stem "${file}" NAME_WLE)
        string(MAKE_C_IDENTIFIER "${stem}" stemId)
        list(APPEND inputs "${abs}")
        list(APPEND stemIds "${stemId}")
    endforeach()
    get_filename_component(includeRootAbs "${ARG_INCLUDE_ROOT}" ABSOLUTE)
    set(outputs "")
    set(index 0)
    foreach(abs IN LISTS inputs)
        list(GET stemIds ${index} stemId)
        set(sameStem 0)
        foreach(other IN LISTS stemIds)
            if(other STREQUAL stemId)
                math(EXPR sameStem "${sameStem} + 1")
            endif()
        endforeach()
        if(sameStem GREATER 1)
            file(RELATIVE_PATH includePath "${includeRootAbs}" "${abs}")
            if(includePath MATCHES "^\\.\\./" OR IS_ABSOLUTE "${includePath}")
                set(includePath "${abs}")
            endif()
            get_filename_component(includeDir "${includePath}" DIRECTORY)
            get_filename_component(includeName "${includePath}" NAME_WLE)
            if(includeDir)
                set(includePath "${includeDir}/${includeName}")
            else()
                set(includePath "${includeName}")
            endif()
            string(MAKE_C_IDENTIFIER "${includePath}" stemId)
        endif()
        list(APPEND outputs "${outDir}/${stemId}.meta.cpp")
        string(APPEND expectBody "--expect-output\n\"${abs}\"\n\"${outDir}/${stemId}.meta.cpp\"\n")
        math(EXPR index "${index} + 1")
    endforeach()
    list(APPEND outputs "${outDir}/${targetId}.registry.meta.cpp")
    set(hlslOption "")
    set(hlslHeader "")
    if(ARG_HLSL_HEADER)
        set(hlslHeader "${outDir}/${ARG_HLSL_HEADER}")
        set(hlslOption --hlsl-header "${hlslHeader}")
    endif()
    set_target_properties(${target} PROPERTIES METAGEN_OUTPUT_DIRECTORY "${outDir}")
    set(stamp "${outDir}/${targetId}.stamp")

    # Inputs go through a response file (long lists, spaces); file(CONFIGURE) rewrites it only when it changes.
    set(rsp "${outDir}/${targetId}.rsp")
    list(JOIN inputs "\"\n\"" rspBody)
    if(inputs)
        set(rspBody "\"${rspBody}\"\n")
    endif()
    file(CONFIGURE OUTPUT "${rsp}" CONTENT "${rspBody}${expectBody}" @ONLY)

    set(depfileArgs "")
    set(depfileOption "")
    if(CMAKE_GENERATOR MATCHES "Ninja|Makefiles")
        set(depfileArgs DEPFILE "${outDir}/${targetId}.d")
        set(depfileOption --depfile "${outDir}/${targetId}.d")
    endif()
    get_target_property(importedMetagen Metagen IMPORTED_LOCATION)  # a program that this build does not make (MetagenTool.cmake)
    if(NOT importedMetagen)
        set(importedMetagen "")
    endif()
    add_custom_command(
        OUTPUT "${stamp}"
        BYPRODUCTS ${outputs} ${hlslHeader}
        COMMAND Metagen --out-dir "${outDir}" --target "${targetId}"
                --include-root "${ARG_INCLUDE_ROOT}" --stamp "${stamp}" ${hlslOption} ${depfileOption} "@${rsp}"
        DEPENDS ${inputs} Metagen "${rsp}" ${importedMetagen}
        ${depfileArgs}
        COMMENT "metagen ${target}"
        VERBATIM)
    target_sources(${target} PRIVATE ${outputs} "${stamp}")
    list(LENGTH outputs outputCount)
    if(ARG_BATCH_SIZE GREATER 1 AND outputCount GREATER 1)
        # The generated files stay sources of the target (so the build orders their compile after metagen and
        # tracks them as includes) but are compiled through the batch files only. file(CONFIGURE) rewrites a batch
        # file only when its list changes.
        set_source_files_properties(${outputs} PROPERTIES HEADER_FILE_ONLY TRUE)
        math(EXPR lastBatch "(${outputCount} - 1) / ${ARG_BATCH_SIZE}")
        foreach(batch RANGE ${lastBatch})
            math(EXPR first "${batch} * ${ARG_BATCH_SIZE}")
            list(SUBLIST outputs ${first} ${ARG_BATCH_SIZE} members)
            set(batchBody "// Generated by metagen_target (BATCH_SIZE ${ARG_BATCH_SIZE}). Do not edit.\n")
            foreach(member IN LISTS members)
                get_filename_component(memberName "${member}" NAME)
                string(APPEND batchBody "#include \"${memberName}\"\n")
            endforeach()
            set(batchFile "${outDir}/${targetId}.batch${batch}.meta.cpp")
            file(CONFIGURE OUTPUT "${batchFile}" CONTENT "${batchBody}" @ONLY)
            target_sources(${target} PRIVATE "${batchFile}")
        endforeach()
    endif()
    target_include_directories(${target} PRIVATE "${ARG_INCLUDE_ROOT}")
    target_link_libraries(${target} PRIVATE engine::reflect)

endfunction()

