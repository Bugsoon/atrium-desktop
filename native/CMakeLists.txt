cmake_minimum_required(VERSION 3.25)
project(atrium_native VERSION 3.1.0 LANGUAGES CXX RC)

# On localized MSVC (e.g. zh-CN) when console input/output code pages differ (CP936 vs CP65001),
# CMake's ENCODING AUTO can mis-decode UTF-8 /showIncludes output into mojibake, leaving Ninja
# with 0 recorded header dependencies and silently stale object files.
if(MSVC AND CMAKE_GENERATOR MATCHES "^Ninja")
    set(_atrium_showinc_dir "${CMAKE_BINARY_DIR}/CMakeFiles/AtriumShowIncludes")
    file(MAKE_DIRECTORY "${_atrium_showinc_dir}")
    file(WRITE "${_atrium_showinc_dir}/probe.h" "\n")
    file(WRITE "${_atrium_showinc_dir}/probe.c" "#include \"probe.h\"\n")
    execute_process(
        COMMAND "${CMAKE_CXX_COMPILER}" /nologo /showIncludes /c probe.c
        WORKING_DIRECTORY "${_atrium_showinc_dir}"
        OUTPUT_FILE "${_atrium_showinc_dir}/probe.out"
        ERROR_QUIET
        RESULT_VARIABLE _atrium_showinc_res
    )
    if(_atrium_showinc_res EQUAL 0 AND EXISTS "${_atrium_showinc_dir}/probe.out")
        file(READ "${_atrium_showinc_dir}/probe.out" _atrium_showinc_text)
        string(REPLACE "\r" "" _atrium_showinc_text "${_atrium_showinc_text}")
        if(_atrium_showinc_text MATCHES "(^|\n)([^:\n][^:\n]+:[^:\n]*[^: \n][^: \n]:?[ \t]+)([A-Za-z]:\\\\|\\./|\\.\\\\|/)")
            set(_atrium_utf8_prefix "${CMAKE_MATCH_2}")
            file(WRITE "${_atrium_showinc_dir}/prefix.bin" "${_atrium_utf8_prefix}")
            file(READ "${_atrium_showinc_dir}/prefix.bin" _atrium_prefix_hex HEX)
            string(CONCAT _atrium_utf8_re
                "^("
                "[0-7][0-9a-f]"
                "|(c[2-9a-f]|d[0-9a-f])[89ab][0-9a-f]"
                "|(e0[ab][0-9a-f]|e[1-9abcef][89ab][0-9a-f]|ed[89][0-9a-f])[89ab][0-9a-f]"
                "|(f0[9ab][0-9a-f]|f[1-3][89ab][0-9a-f]|f48[0-9a-f])[89ab][0-9a-f][89ab][0-9a-f]"
                ")+$")
            if(_atrium_prefix_hex MATCHES "${_atrium_utf8_re}" AND NOT _atrium_utf8_prefix STREQUAL "${CMAKE_CL_SHOWINCLUDES_PREFIX}")
                message(STATUS "Fixing MSVC /showIncludes prefix for Ninja (was '${CMAKE_CL_SHOWINCLUDES_PREFIX}')")
                set(CMAKE_CL_SHOWINCLUDES_PREFIX "${_atrium_utf8_prefix}")
                set(CMAKE_CXX_CL_SHOWINCLUDES_PREFIX "${_atrium_utf8_prefix}")
            endif()
        endif()
    endif()
endif()

option(ATRIUM_DEVELOPMENT "Run without changing installed-app registration or Windows startup" ON)
option(ATRIUM_ASAN "Build with AddressSanitizer" OFF)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# Static CRT: the core starts even if no runtime is installed.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
add_compile_options("$<$<COMPILE_LANGUAGE:CXX>:/W4;/WX;/permissive-;/utf-8;/DUNICODE;/D_UNICODE>")
# Release keeps its symbols (a .pdb beside the .exe, not shipped), so a hang or a crash can be
# read; the optimisations are the same.
add_compile_options("$<$<AND:$<COMPILE_LANGUAGE:CXX>,$<CONFIG:Release>>:/Zi>")
if(ATRIUM_ASAN)
    add_compile_options("$<$<COMPILE_LANGUAGE:CXX>:/fsanitize=address>")
    add_link_options("$<$<CONFIG:Release>:/DEBUG;/INCREMENTAL:NO;/OPT:NOICF>")
else()
    add_link_options("$<$<CONFIG:Release>:/DEBUG;/OPT:REF;/OPT:ICF>")
endif()

add_subdirectory(core)

option(ATRIUM_BUILD_TESTS "Build native regression checks" OFF)
if(ATRIUM_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
