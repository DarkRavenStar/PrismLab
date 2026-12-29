# Cmake/Sanitizers.cmake
# PRISMLAB_SANITIZE: "address", "undefined", "thread" or a list ("address;undefined"). Empty = off (the default).
#
# Who sets and runs it:
#   - The presets msvc-asan, linux-clang-asan-ubsan and linux-clang-tsan set it.
#   - Tools/Sanitize.py builds them and runs `ctest -L stress` and `ctest -L fuzz`.
#   - engine_add_tests(... LABELS) puts these labels on the lock-free, threaded and damaged-input tests.
#
# AddressSanitizer on Windows:
#   - The job system waits with JobWaitType::HELP.
#   - Why: the stack bounds of a new Windows fiber are not available before its first switch.
#
# Sources:
#   - https://clang.llvm.org/docs/ThreadSanitizer.html
#   - https://clang.llvm.org/docs/UndefinedBehaviorSanitizer.html
#   - https://learn.microsoft.com/en-us/cpp/sanitizers/asan-building
set(PRISMLAB_SANITIZE "" CACHE STRING "Sanitizers to build with: address, undefined, thread (a list is allowed; thread excludes address)")

if(PRISMLAB_SANITIZE)
    add_compile_definitions(PRISMLAB_SANITIZE_BUILD=1)
    if("address" IN_LIST PRISMLAB_SANITIZE)
        add_compile_definitions(PRISMLAB_ADDRESS_SANITIZER_BUILD=1)
    endif()
    # ThreadSanitizer's runtime defines the global operator new and delete itself, so a program that replaces them does not
    # link. Test programs and benchmarks that count allocations leave the replacement (or themselves) out under it.
    if("thread" IN_LIST PRISMLAB_SANITIZE)
        add_compile_definitions(PRISMLAB_THREAD_SANITIZER_BUILD=1)
    endif()
    if("thread" IN_LIST PRISMLAB_SANITIZE AND "address" IN_LIST PRISMLAB_SANITIZE)
        message(FATAL_ERROR "PRISMLAB_SANITIZE: thread and address cannot be combined")
    endif()
    if(MSVC AND NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        # MSVC supports only AddressSanitizer. It needs debug info in a form the runtime can read, no incremental linking, and
        # it conflicts with /RTC1 (the runtime checks), which the default Debug flags carry.
        if(NOT PRISMLAB_SANITIZE STREQUAL "address")
            message(FATAL_ERROR "PRISMLAB_SANITIZE: MSVC supports only 'address' (got '${PRISMLAB_SANITIZE}')")
        endif()
        foreach(language C CXX)
            string(REGEX REPLACE "/RTC[1csu]+" "" CMAKE_${language}_FLAGS_DEBUG "${CMAKE_${language}_FLAGS_DEBUG}")
            string(REGEX REPLACE "/Zi|/ZI" "/Z7" CMAKE_${language}_FLAGS_DEBUG "${CMAKE_${language}_FLAGS_DEBUG}")
        endforeach()
        add_compile_options(/fsanitize=address)
        add_link_options(/INCREMENTAL:NO)
    else()
        string(REPLACE ";" "," PRISMLAB_SANITIZE_LIST "${PRISMLAB_SANITIZE}")
        add_compile_options(-fsanitize=${PRISMLAB_SANITIZE_LIST} -fno-omit-frame-pointer)
        add_link_options(-fsanitize=${PRISMLAB_SANITIZE_LIST})
        if("undefined" IN_LIST PRISMLAB_SANITIZE)
            # A UBSan finding must fail the test, not print and continue.
            add_compile_options(-fno-sanitize-recover=undefined)
        endif()
    endif()
    message(STATUS "PRISMLAB_SANITIZE: ${PRISMLAB_SANITIZE}")
endif()
