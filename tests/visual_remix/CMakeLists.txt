# Visual Remix adapter tests. A standalone project: no ROM, generated code,
# SDL or window is needed. See docs/VISUAL_REMIX.md.
#
#   cmake -S tests/visual_remix -B <build dir>
#   cmake --build <build dir> && ctest --test-dir <build dir>
cmake_minimum_required(VERSION 3.20)
project(smsgg_visual_remix_tests C CXX)
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
enable_testing()

set(_engine "${CMAKE_CURRENT_SOURCE_DIR}/../..")
set(SMSGG_ENABLE_VISUAL_REMIX ON CACHE BOOL "The adapter tests always build the adapter" FORCE)
include("${_engine}/cmake/SmsVisualRemix.cmake")
smsgg_visual_remix_prepare()

set(_adapter "${_engine}/runner/sms_remix.c" "${_engine}/runner/video/sms_vdp.c")
function(_smsgg_remix_test target core)
    add_executable(${target} ${ARGN} ${_adapter})
    target_include_directories(${target} PRIVATE "${_engine}/runner" "${_engine}/runner/include")
    target_compile_definitions(${target} PRIVATE SMSGG_VISUAL_REMIX=1
        "RRMX_TEST_EXAMPLES_DIR=\"${SMSGG_REMIX_API_DIR}/examples\"")
    target_link_libraries(${target} PRIVATE ${core})
    if(NOT MSVC)
        target_compile_options(${target} PRIVATE -Wall -Wextra)
    endif()
endfunction()

# The capture test brings its own recording core.
_smsgg_remix_test(visual_remix_capture_tests recomp-remix-api::headers remix_capture_test.c)
add_test(NAME visual_remix_capture COMMAND visual_remix_capture_tests)

_smsgg_remix_test(visual_remix_stub_tests recomp-remix-api::stub remix_adapter_test.c)
target_compile_definitions(visual_remix_stub_tests PRIVATE RRMX_TEST_CORE=0 "RRMX_TEST_CORE_NAME=\"stub\"")
add_test(NAME visual_remix_stub COMMAND visual_remix_stub_tests)

_smsgg_remix_test(visual_remix_sample_tests recomp-remix-api::sample_core remix_adapter_test.c)
target_compile_definitions(visual_remix_sample_tests PRIVATE RRMX_TEST_CORE=1 "RRMX_TEST_CORE_NAME=\"sample\"")
add_test(NAME visual_remix_sample COMMAND visual_remix_sample_tests)

if(RECOMP_REMIX_CORE_DIR)
    _smsgg_remix_test(visual_remix_core_tests recomp-remix-core::core remix_adapter_test.c)
    target_compile_definitions(visual_remix_core_tests PRIVATE RRMX_TEST_CORE=2 "RRMX_TEST_CORE_NAME=\"core\"")
    add_test(NAME visual_remix_core COMMAND visual_remix_core_tests)
endif()

# End to end through the real content-mod runtime: package on disk, install,
# enable, launch. Each run gets a fresh empty directory.
set(BUILD_TESTING OFF)
foreach(core recomp-mod-core recomp-persistence-core)
    if(NOT EXISTS "${_engine}/external/${core}/CMakeLists.txt")
        message(FATAL_ERROR "Missing ${core}. Run `git submodule update --init external/${core}` and re-configure.")
    endif()
    add_subdirectory("${_engine}/external/${core}" "${CMAKE_BINARY_DIR}/shared/${core}" EXCLUDE_FROM_ALL)
endforeach()
_smsgg_remix_test(visual_remix_runtime_tests recomp-remix-api::sample_core remix_runtime_test.cpp
    "${_engine}/runner/content_mods.cpp" "${_engine}/recompiler/src/toml.c")
target_include_directories(visual_remix_runtime_tests PRIVATE "${_engine}/recompiler/src")
target_link_libraries(visual_remix_runtime_tests PRIVATE recomp-mod-core::core recomp-persistence-core::core)
add_test(NAME visual_remix_runtime COMMAND ${CMAKE_COMMAND}
    "-DEXE=$<TARGET_FILE:visual_remix_runtime_tests>" "-DDIR=${CMAKE_BINARY_DIR}/runtime-sandbox"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/run_fresh.cmake")
