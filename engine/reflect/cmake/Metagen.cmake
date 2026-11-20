# engine/reflect/cmake/Metagen.cmake
# metagen_target(): runs tools/metagen over a target's tagged headers and .meta tables and compiles the generated
# registration code into the target.
#
#   metagen_target(<target> HEADERS a.h b.h [TABLES nodes.meta] [SYSTEMS Systems.cpp] [VARIANT table|template]
#                  [INCLUDE_ROOT <dir>] [BATCH_SIZE <n>] [COMPONENTS])
#
# - One custom command per target: OUTPUT is a stamp touched on every run, the generated .meta.cpp files are
#   BYPRODUCTS that metagen rewrites only when their bytes change (Ninja restat: no spurious recompiles). A depfile
#   lists the inputs; the explicit DEPENDS already do, so it is a safety net for generators that honour it.
# - The target gets the generated sources, INCLUDE_ROOT (default: the current source folder) as a private include
#   folder (the generated files include the headers relative to it), and engine::reflect.
# - Generated function: MetaRegister_<target as C identifier>(reflect::Registry&); declare it with
#   REFLECT_DECLARE_MODULE(<target>) and call it at start-up (or after a hot reload).
# - VARIANT defaults to REFLECT_METAGEN_VARIANT (tools/metagen/RUNTIME_VARIANTS.md explains the choice).
# - BATCH_SIZE (default REFLECT_METAGEN_BATCH_SIZE): with n > 1 the generated files are not compiled one by one; each
#   <target>.batch<k>.meta.cpp includes up to n of them and is compiled instead. Every translation unit pays for
#   parsing Registry.h and the standard headers (about 300 ms with MSVC) and each generated file adds about 3 ms, so a
#   batch of 16 compiles in about the time of one file (tools/metagen/BENCHMARKS.md, "Compile cost"). The generated
#   files themselves are unchanged and stay readable; an edit to one header recompiles its batch.
# - COMPONENTS: structs tagged //[[meta::struct[.Component = true]]] (or META_STRUCT(component)) also get an entity store component
#   row (engine/entities/ComponentRow.h) and the target gets MetaRegisterComponents_<target>(entities::World&) and
#   <target>.components.natvis, the Visual Studio view of the archetypes of these components (linked into every
#   executable that links the target). The target must link engine::entities.
# - SYSTEMS: files (usually the .cpp that defines them) with functions tagged //[[meta::system[.Stage = ...]]]. Each gets
#   <stem>.systems.inl in the output folder, which is a private include folder of the target: the file includes it after
#   its last tagged system (#include "Systems.systems.inl"), so the generated chunk functions call the systems directly. The target gets
#   MetaRegisterSystems_<target>(entities::Schedule&) (ENTITIES_DECLARE_SYSTEM_MODULE in engine/entities/SystemRaw.h), registering the
#   systems in SYSTEMS order and tag order. The target must link engine::entities. See tools/metagen/README.md, "Systems".

set(REFLECT_METAGEN_VARIANT "table" CACHE STRING "Default metagen runtime variant: table or template")
set_property(CACHE REFLECT_METAGEN_VARIANT PROPERTY STRINGS table template)
# 16: a clean build of 1000 tagged headers takes 3.3 s instead of 33 s, an edit of one header 0.74 s instead of 0.87 s
# (tools/metagen/BENCHMARKS.md, "Compile cost").
set(REFLECT_METAGEN_BATCH_SIZE "16" CACHE STRING "Generated files per compiled batch file (1 = each file on its own)")

function(metagen_target target)
    cmake_parse_arguments(ARG "COMPONENTS" "VARIANT;INCLUDE_ROOT;BATCH_SIZE" "HEADERS;TABLES;SYSTEMS" ${ARGN})
    if(NOT TARGET metagen)
        message(FATAL_ERROR "metagen_target(${target}): the metagen tool is not part of this build (set ENGINE_METAGEN_DIR)")
    endif()
    if(NOT ARG_VARIANT)
        set(ARG_VARIANT "${REFLECT_METAGEN_VARIANT}")
    endif()
    if(NOT ARG_BATCH_SIZE)
        set(ARG_BATCH_SIZE "${REFLECT_METAGEN_BATCH_SIZE}")
    endif()
    if(NOT ARG_INCLUDE_ROOT)
        set(ARG_INCLUDE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}")
    endif()
    string(MAKE_C_IDENTIFIER "${target}" targetId)
    set(outDir "${CMAKE_CURRENT_BINARY_DIR}/metagen/${targetId}")
    # Output names follow metagen's rule (src/Driver.cpp): <stem>.meta.cpp, or, for inputs whose stems collide
    # (core/BasicTypes.h, graph/GraphTypes.h), the include path without its extension made a C identifier (core_types.meta.cpp).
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
        math(EXPR index "${index} + 1")
    endforeach()
    list(APPEND outputs "${outDir}/${targetId}.registry.meta.cpp")
    # SYSTEMS: <stem>.systems.inl, included by the input itself, never compiled on its own (metagen's rule: the plain stem).
    set(systemInputs "")
    set(systemOutputs "")
    set(systemArgs "")
    foreach(file IN LISTS ARG_SYSTEMS)
        get_filename_component(abs "${file}" ABSOLUTE)
        get_filename_component(stem "${file}" NAME_WLE)
        string(MAKE_C_IDENTIFIER "${stem}" stemId)
        list(APPEND systemInputs "${abs}")
        list(APPEND systemOutputs "${outDir}/${stemId}.systems.inl")
        string(APPEND systemArgs "--systems\n\"${abs}\"\n")
    endforeach()
    set(componentsOption "")
    set(natvis "")
    if(ARG_COMPONENTS)
        set(componentsOption --components)
        set(natvis "${outDir}/${targetId}.components.natvis")
    endif()
    set(stamp "${outDir}/${targetId}.stamp")

    # Inputs go through a response file (long lists, spaces); file(CONFIGURE) rewrites it only when it changes.
    set(rsp "${outDir}/${targetId}.rsp")
    list(JOIN inputs "\"\n\"" rspBody)
    if(inputs)
        set(rspBody "\"${rspBody}\"\n")
    endif()
    file(CONFIGURE OUTPUT "${rsp}" CONTENT "${rspBody}${systemArgs}" @ONLY)

    set(depfileArgs "")
    set(depfileOption "")
    if(CMAKE_GENERATOR MATCHES "Ninja|Makefiles")
        set(depfileArgs DEPFILE "${outDir}/${targetId}.d")
        set(depfileOption --depfile "${outDir}/${targetId}.d")
    endif()
    add_custom_command(
        OUTPUT "${stamp}"
        BYPRODUCTS ${outputs} ${natvis} ${systemOutputs}
        COMMAND metagen --out-dir "${outDir}" --target "${targetId}" --variant "${ARG_VARIANT}"
                --include-root "${ARG_INCLUDE_ROOT}" --stamp "${stamp}" ${componentsOption} ${depfileOption} "@${rsp}"
        DEPENDS ${inputs} ${systemInputs} metagen "${rsp}"
        ${depfileArgs}
        COMMENT "metagen ${target} (${ARG_VARIANT})"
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
    if(systemOutputs)
        # Sources only so the build orders the including file after metagen and tracks the .inl as a header.
        target_sources(${target} PRIVATE ${systemOutputs})
        set_source_files_properties(${systemOutputs} PROPERTIES HEADER_FILE_ONLY TRUE)
        target_include_directories(${target} PRIVATE "${outDir}")
    endif()
    target_link_libraries(${target} PRIVATE engine::reflect)
    if(ARG_COMPONENTS AND MSVC)
        # Like engine/undo's natvis: an INTERFACE source reaches every executable that links the target, and CMake passes
        # a .natvis source to the MSVC-style linker as /NATVIS.
        target_sources(${target} INTERFACE "${natvis}")
    endif()
endfunction()
