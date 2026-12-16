cmake_minimum_required(VERSION 3.16)
project(SmsRecomp C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

set(Z80_RECOMP_CORE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../external/z80-recomp-core")
if(RECOMP_SHARED_CORE_ROOT AND
   EXISTS "${RECOMP_SHARED_CORE_ROOT}/z80-recomp-core/CMakeLists.txt")
    set(Z80_RECOMP_CORE_DIR "${RECOMP_SHARED_CORE_ROOT}/z80-recomp-core")
endif()
if(NOT TARGET z80-recomp-core::frontend)
    add_subdirectory("${Z80_RECOMP_CORE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/z80-recomp-core")
endif()

add_executable(SmsRecomp
    src/main_sms.c
    src/rom_parser.c
    src/function_finder.c
    src/game_config.c
    src/code_generator.c
    src/toml.c
)
target_link_libraries(SmsRecomp PRIVATE z80-recomp-core::frontend)

if(MSVC)
    target_compile_definitions(SmsRecomp PRIVATE _CRT_SECURE_NO_WARNINGS)
    target_compile_options(SmsRecomp PRIVATE /W3)
else()
    target_compile_options(SmsRecomp PRIVATE -Wall -Wextra)
endif()
if(MINGW)
    # Same sources, same executable bytes: consumers key generated output on
    # this executable's hash, so the PE link time must not enter it.
    target_link_options(SmsRecomp PRIVATE "-Wl,--no-insert-timestamp")
endif()

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    include(CTest)
    if(BUILD_TESTING)
        add_executable(sms_cartridge_selftest ../tests/cartridge_selftest.c)
        add_test(NAME sms_cartridge COMMAND sms_cartridge_selftest)
        add_executable(sms_flat_live_generate ../tests/flat_step_live_selftest.c
            src/code_generator.c src/function_finder.c src/rom_parser.c)
        target_compile_definitions(sms_flat_live_generate PRIVATE SMS_TEST_GENERATE=1)
        target_include_directories(sms_flat_live_generate PRIVATE src)
        target_link_libraries(sms_flat_live_generate PRIVATE z80-recomp-core::frontend)
        set(flat_live_fixture "${CMAKE_CURRENT_BINARY_DIR}/flat-live-fixture")
        file(MAKE_DIRECTORY "${flat_live_fixture}")
        add_custom_command(
            OUTPUT "${flat_live_fixture}/flatfixture_step.c" "${flat_live_fixture}/flatfixture_step.h"
            COMMAND sms_flat_live_generate "${flat_live_fixture}"
            DEPENDS sms_flat_live_generate VERBATIM)
        add_executable(sms_flat_live_selftest ../tests/flat_step_live_selftest.c
            "${flat_live_fixture}/flatfixture_step.c")
        target_include_directories(sms_flat_live_selftest PRIVATE
            "${Z80_RECOMP_CORE_DIR}/include" "${flat_live_fixture}")
        add_test(NAME sms_flat_live COMMAND sms_flat_live_selftest)
        add_executable(sms_decoder_selftest ../tests/z80_decoder_selftest.c)
        target_link_libraries(sms_decoder_selftest PRIVATE z80-recomp-core::frontend)
        add_test(NAME sms_decoder COMMAND sms_decoder_selftest)
        add_executable(sms_frontend_selftest ../tests/frontend_selftest.c
            src/function_finder.c src/rom_parser.c)
        target_include_directories(sms_frontend_selftest PRIVATE src)
        target_link_libraries(sms_frontend_selftest PRIVATE z80-recomp-core::frontend)
        add_test(NAME sms_frontend COMMAND sms_frontend_selftest)

        add_executable(sms_bank_generate ../tests/generator_bank_selftest.c
            src/code_generator.c src/function_finder.c src/rom_parser.c)
        target_compile_definitions(sms_bank_generate PRIVATE SMS_TEST_GENERATE=1)
        target_include_directories(sms_bank_generate PRIVATE src)
        target_link_libraries(sms_bank_generate PRIVATE z80-recomp-core::frontend)
        set(bank_fixture "${CMAKE_CURRENT_BINARY_DIR}/bank-fixture")
        file(MAKE_DIRECTORY "${bank_fixture}")
        add_custom_command(
            OUTPUT "${bank_fixture}/bankfixture_full.c" "${bank_fixture}/bankfixture_dispatch.c"
                   "${bank_fixture}/bankfixture_layout.c" "${bank_fixture}/bankfixture_funcs.h"
            COMMAND sms_bank_generate "${bank_fixture}"
            DEPENDS sms_bank_generate VERBATIM)
        add_custom_target(sms_bank_fixture DEPENDS "${bank_fixture}/bankfixture_full.c")
        add_executable(sms_bank_selftest ../tests/generator_bank_selftest.c
            "${bank_fixture}/bankfixture_full.c" "${bank_fixture}/bankfixture_dispatch.c")
        target_compile_definitions(sms_bank_selftest PRIVATE SMS_NATIVE_HOOKS=1)
        target_include_directories(sms_bank_selftest PRIVATE ../runner/include "${bank_fixture}")
        add_test(NAME sms_bank COMMAND sms_bank_selftest)
        add_executable(sms_native_spans_selftest ../tests/native_spans_selftest.c)
        add_dependencies(sms_native_spans_selftest sms_bank_fixture)
        target_compile_definitions(sms_native_spans_selftest PRIVATE SMS_NATIVE_HOOKS=1)
        target_include_directories(sms_native_spans_selftest PRIVATE ../runner/include "${bank_fixture}")
        add_test(NAME sms_native_spans COMMAND sms_native_spans_selftest)

        # Save-state / rollback contract (sms_state.h): snapshot and disk-state
        # round trips replay the uninterrupted run's digests tick for tick.
        set(RBE_BUILD_TESTS OFF CACHE BOOL "" FORCE)
        set(SEGA_PSG_BUILD_TESTS OFF CACHE BOOL "" FORCE)
        if(NOT TARGET retcomm_rbengine)
            add_subdirectory(../external/rbengine "${CMAKE_CURRENT_BINARY_DIR}/rbengine" EXCLUDE_FROM_ALL)
        endif()
        if(NOT TARGET sega-psg::core)
            add_subdirectory(../external/sega-psg-core "${CMAKE_CURRENT_BINARY_DIR}/sega-psg-core" EXCLUDE_FROM_ALL)
        endif()
        add_executable(sms_state_selftest ../tests/state_roundtrip_selftest.c ../runner/glue.c
            ../runner/video/sms_vdp.c ../runner/audio/sn76489.c ../runner/external/superzazu/z80.c)
        target_include_directories(sms_state_selftest PRIVATE ../runner ../runner/include
            ../external/recomp-presentation-core/include)
        target_link_libraries(sms_state_selftest PRIVATE z80-recomp-core::core sega-psg::core retcomm_rbengine)
        if(TARGET retcomm_rbengine_fiber)
            target_link_libraries(sms_state_selftest PRIVATE retcomm_rbengine_fiber)
            target_compile_definitions(sms_state_selftest PRIVATE SMSGG_FIBERS=1)
        else()
            target_compile_definitions(sms_state_selftest PRIVATE SMSGG_FIBERS=0)
        endif()
        add_test(NAME sms_state_roundtrip COMMAND sms_state_selftest)
        set_tests_properties(sms_state_roundtrip PROPERTIES WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
    endif()
endif()
