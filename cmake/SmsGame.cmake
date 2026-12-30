include_guard(GLOBAL)

# The runtime contains C++ service adapters. Language initialization must stay
# at directory scope so C-only title projects retain compiler feature metadata.
enable_language(CXX)

# Released binaries must not carry the builder's checkout or build paths
# (__FILE__ strings such as the TOML parser's error locations). Later maps win,
# so the engine and build-tree maps override the enclosing project map.
get_filename_component(_smsgg_engine_root "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
set(SMSGG_BUILD_PURPOSE player CACHE STRING "Runtime purpose: player or developer")
set_property(CACHE SMSGG_BUILD_PURPOSE PROPERTY STRINGS player developer)
if(NOT SMSGG_BUILD_PURPOSE MATCHES "^(player|developer)$")
    message(FATAL_ERROR "SMSGG_BUILD_PURPOSE must be player or developer")
endif()
set(_smsgg_developer OFF)
if(SMSGG_BUILD_PURPOSE STREQUAL "developer")
    set(_smsgg_developer ON)
endif()
option(SMSGG_STANDARD_REVIEW "Build the shared developer review endpoint" ${_smsgg_developer})
if(SMSGG_STANDARD_REVIEW AND NOT _smsgg_developer)
    message(FATAL_ERROR "Standard review requires SMSGG_BUILD_PURPOSE=developer")
endif()
set(RECOMP_DIAGNOSTICS_REVIEW ${SMSGG_STANDARD_REVIEW} CACHE BOOL "Developer review facade" FORCE)
set(RECOMP_DIAGNOSTICS_BUILD_PURPOSE ${SMSGG_BUILD_PURPOSE} CACHE STRING "Diagnostics purpose" FORCE)
# Optional and off by default; see docs/VISUAL_REMIX.md.
include("${CMAKE_CURRENT_LIST_DIR}/SmsVisualRemix.cmake")
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    add_compile_options("-ffile-prefix-map=${CMAKE_SOURCE_DIR}/=./"
        "-ffile-prefix-map=${_smsgg_engine_root}/=smsggrecomp/"
        "-ffile-prefix-map=${CMAKE_BINARY_DIR}/=build/")
endif()

# The game owns game.toml; generated artifacts live in the build tree. This framework owns every
# build input and generation step shared by SMS/GG hosts.
function(sms_add_game TARGET)
    set(_engine "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/..")
    set(_config "${CMAKE_CURRENT_SOURCE_DIR}/game.toml")
    file(READ "${_config}" _text)
    string(REGEX MATCH "output_prefix[ \t]*=[ \t]*\"([A-Za-z_][A-Za-z_0-9]*)\"" _match "${_text}")
    set(_prefix "${CMAKE_MATCH_1}")
    if(NOT _prefix)
        message(FATAL_ERROR "game.toml requires a C-identifier output_prefix")
    endif()
    string(REGEX MATCH "rom[ \t]*=[ \t]*\"([^\"]+)\"" _match "${_text}")
    set(SMSGG_ROM "${CMAKE_CURRENT_SOURCE_DIR}/${CMAKE_MATCH_1}" CACHE FILEPATH "Owned cartridge ROM")
    set(SMSGG_ROM_${_prefix} "${SMSGG_ROM}" CACHE FILEPATH "Original cartridge for ${_prefix}")
    set(SMSGG_ROM "${SMSGG_ROM_${_prefix}}")
    option(SMSGG_REGENERATE "Regenerate native code from the verified ROM" ON)
    option(SMSGG_ENABLE_SDL "Build the interactive SDL2 host" ON)
    option(SMSGG_ENABLE_GPU "Enable faithful GPU internal resolution" ON)
    option(SMSGG_NATIVE_EXECUTION "Use qualified native CPU and PSG jobs" ON)
    option(SMSGG_REFERENCE_VDP "Use the scalar reference VDP" OFF)
    # Netplay (recomp-net, rollback over rbengine) is implemented but off by
    # default (owner, 2026-12-16: SMS/GG has never shipped netplay; leave it
    # disabled for now). -DSMSGG_NETPLAY=ON builds it; it needs the exec-fiber
    # backend (rbengine retcomm_rbengine_fiber) and is left out, said loudly,
    # where that backend does not exist. ICE (libjuice) carries online
    # peer-to-peer matches.
    option(SMSGG_NETPLAY "Build netplay (recomp-net + rbengine rollback)" OFF)
    option(SMSGG_NETPLAY_ICE "Build the recomp-net ICE transport for online matches" ON)
    set(SMSGG_OPTIMIZATION "O2" CACHE STRING "Native compiler optimization")
    set_property(CACHE SMSGG_OPTIMIZATION PROPERTY STRINGS O1 O2 O3)
    if(NOT SMSGG_OPTIMIZATION MATCHES "^O[123]$")
        message(FATAL_ERROR "SMSGG_OPTIMIZATION must be O1, O2 or O3")
    endif()
    set(_gen "${CMAKE_CURRENT_BINARY_DIR}/generated")
    set(_sources "${_gen}/${_prefix}_full.c" "${_gen}/${_prefix}_dispatch.c" "${_gen}/${_prefix}_layout.c")
    if(SMSGG_REGENERATE)
        if(NOT EXISTS "${SMSGG_ROM}")
            message(FATAL_ERROR "Set SMSGG_ROM to your supported extracted cartridge")
        endif()
        if(NOT TARGET SmsRecomp)
            add_subdirectory("${_engine}/recompiler" "${CMAKE_BINARY_DIR}/sms-recompiler")
        endif()
        set(_deps "${SMSGG_ROM}" "${_config}")
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/dispatch_manifest.txt")
            list(APPEND _deps "${CMAKE_CURRENT_SOURCE_DIR}/dispatch_manifest.txt")
        endif()
        add_custom_command(OUTPUT ${_sources}
            BYPRODUCTS "${_gen}/${_prefix}_funcs.h"
            COMMAND ${CMAKE_COMMAND} -E make_directory "${_gen}"
            COMMAND "$<TARGET_FILE:SmsRecomp>" "${SMSGG_ROM}" --game "${_config}" --output-dir "${_gen}"
            DEPENDS SmsRecomp ${_deps}
            WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" VERBATIM)
    else()
        foreach(_source IN LISTS _sources)
            if(NOT EXISTS "${_source}")
                message(FATAL_ERROR "Missing generated source ${_source}; enable SMSGG_REGENERATE")
            endif()
        endforeach()
    endif()
    if(SMSGG_ENABLE_SDL)
        find_package(SDL2 CONFIG REQUIRED)
        set(RECOMP_UI_ENABLE_MODS ON CACHE BOOL "" FORCE)
        include("${_engine}/external/recomp-ui/recomp_ui.cmake")
    endif()
    if(NOT TARGET smsgg_runtime)
        set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
        set(SEGA_PSG_BUILD_TESTS OFF CACHE BOOL "" FORCE)
        set(RECOMP_INPUT_BUILD_TESTS OFF CACHE BOOL "" FORCE)
        set(RECOMP_AUDIO_BUILD_TESTS OFF CACHE BOOL "" FORCE)
        foreach(core sega-psg-core recomp-mod-core recomp-audio-core recomp-input-core recomp-diagnostics-core recomp-persistence-core)
            add_subdirectory("${_engine}/external/${core}" "${CMAKE_BINARY_DIR}/shared/${core}")
        endforeach()
        # rbengine: snapshot ring (rewind, rollback) and the exec fiber the
        # game runs on (in-process snapshots of a suspended game).
        set(RBE_BUILD_TESTS OFF CACHE BOOL "" FORCE)
        add_subdirectory("${_engine}/external/rbengine" "${CMAKE_BINARY_DIR}/shared/rbengine" EXCLUDE_FROM_ALL)
        set(_smsgg_fibers OFF)
        if(TARGET retcomm_rbengine_fiber)
            set(_smsgg_fibers ON)
        else()
            message(WARNING "SMS/GG: no rbengine exec-fiber backend for ${CMAKE_SYSTEM_PROCESSOR}; "
                            "direct execution only -- save states, rewind and netplay are unavailable")
        endif()
        set(_smsgg_netplay OFF)
        if(SMSGG_NETPLAY AND _smsgg_fibers)
            set(_smsgg_netplay ON)
            set(RNET_ENABLE_ICE ${SMSGG_NETPLAY_ICE} CACHE BOOL "" FORCE)
            set(RNET_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
            set(RNET_BUILD_TESTS OFF CACHE BOOL "" FORCE)
            add_subdirectory("${_engine}/external/recomp-net" "${CMAKE_BINARY_DIR}/shared/recomp-net" EXCLUDE_FROM_ALL)
        elseif(SMSGG_NETPLAY)
            message(WARNING "SMS/GG: netplay needs the exec-fiber backend; built without netplay")
        endif()
        add_library(smsgg_runtime STATIC
            "${_engine}/runner/main.c" "${_engine}/runner/glue.c"
            "${_engine}/runner/sms_slots.cpp" "${_engine}/runner/sms_identity.c"
            "${_engine}/runner/services.c" "${_engine}/runner/launcher.c"
            "${_engine}/runner/content_mods.cpp" "${_engine}/recompiler/src/toml.c"
            "${_engine}/runner/coverage_route.c" "${_engine}/runner/video/sms_vdp.c"
            "${_engine}/runner/audio/sn76489.c" "${_engine}/runner/external/superzazu/z80.c")
        target_compile_features(smsgg_runtime PUBLIC c_std_11)
        target_compile_definitions(smsgg_runtime PRIVATE
            SMSGG_DEVELOPMENT_BUILD=$<BOOL:${_smsgg_developer}>
            SMSGG_STANDARD_REVIEW=$<BOOL:${SMSGG_STANDARD_REVIEW}>)
        if(SMSGG_STANDARD_REVIEW)
            execute_process(COMMAND git -C "${_engine}" rev-parse HEAD OUTPUT_VARIABLE _smsgg_head OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
            # Refresh the identity after a commit even when the next command
            # is only cmake --build. Stamp just the callback translation unit.
            execute_process(COMMAND git -C "${_engine}" rev-parse --git-path HEAD OUTPUT_VARIABLE _smsgg_head_file OUTPUT_STRIP_TRAILING_WHITESPACE)
            execute_process(COMMAND git -C "${_engine}" symbolic-ref -q HEAD OUTPUT_VARIABLE _smsgg_ref OUTPUT_STRIP_TRAILING_WHITESPACE)
            if(_smsgg_ref)
                execute_process(COMMAND git -C "${_engine}" rev-parse --git-path "${_smsgg_ref}" OUTPUT_VARIABLE _smsgg_ref_file OUTPUT_STRIP_TRAILING_WHITESPACE)
            endif()
            foreach(_identity_file IN ITEMS "${_smsgg_head_file}" "${_smsgg_ref_file}")
                if(_identity_file)
                    get_filename_component(_identity_file "${_identity_file}" ABSOLUTE BASE_DIR "${_engine}")
                    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_identity_file}")
                endif()
            endforeach()
            set_property(SOURCE "${_engine}/runner/services.c" APPEND PROPERTY COMPILE_DEFINITIONS SMSGG_REVIEW_BUILD="${_smsgg_head}")
            target_link_libraries(smsgg_runtime PUBLIC recomp-diagnostics-core::review)
        endif()
        target_compile_definitions(smsgg_runtime PRIVATE SMSGG_HAVE_GAME_LAYOUT SMS_NATIVE_HOOKS SMS_NATIVE_DISPATCH SMS_NATIVE_EVENTS SMS_NATIVE_SPANS
            SMSGG_FIBERS=$<BOOL:${_smsgg_fibers}> SMSGG_NETPLAY=$<BOOL:${_smsgg_netplay}>)
        target_link_libraries(smsgg_runtime PUBLIC retcomm_rbengine)
        if(_smsgg_fibers)
            # PUBLIC: the generated code runs on the fiber, so the title target
            # takes the fiber's stack-probe and shadow-stack requirements too.
            target_link_libraries(smsgg_runtime PUBLIC retcomm_rbengine_fiber)
        endif()
        if(_smsgg_netplay)
            target_sources(smsgg_runtime PRIVATE "${_engine}/runner/netplay/sms_netplay.c")
            target_link_libraries(smsgg_runtime PUBLIC recomp_net)
        endif()
        target_include_directories(smsgg_runtime PUBLIC "${_engine}/runner" "${_engine}/runner/include"
            "${_engine}/recompiler/src"
            "${_engine}/external/recomp-presentation-core/include")
        target_link_libraries(smsgg_runtime PUBLIC sega-psg::core recomp-mod-core::core recomp-audio::core recomp-input::core recomp-diagnostics-core::core recomp-persistence-core::core)
        target_compile_options(smsgg_runtime PRIVATE "$<$<C_COMPILER_ID:GNU,Clang,AppleClang>:-${SMSGG_OPTIMIZATION}>")
        smsgg_target_visual_remix(smsgg_runtime)
        if(SMSGG_ENABLE_SDL)
            target_sources(smsgg_runtime PRIVATE "${_engine}/runner/host_sdl.c"
                "${_engine}/external/recomp-presentation-core/src/sdl2.c")
            target_compile_definitions(smsgg_runtime PUBLIC SMS_HAVE_SDL)
            target_link_libraries(smsgg_runtime PUBLIC SDL2::SDL2)
            if(SMSGG_ENABLE_GPU AND NOT SMSGG_REFERENCE_VDP)
                target_sources(smsgg_runtime PRIVATE "${_engine}/runner/host_gl.c")
                target_compile_definitions(smsgg_runtime PUBLIC SMS_GPU)
            endif()
            recomp_target_launcher_ui(smsgg_runtime CONSOLE smsgg)
            if(_smsgg_netplay)
                target_sources(smsgg_runtime PRIVATE "${_engine}/runner/netplay/sms_host_lobby.c")
                recomp_target_launcher_netplay(smsgg_runtime)
            endif()
        endif()
    endif()
    add_executable(${TARGET} ${_sources})
    target_link_libraries(${TARGET} PRIVATE smsgg_runtime)
    if(SMSGG_ENABLE_SDL)
        _recomp_ui_utf8_manifest(${TARGET})
        recomp_stage_launcher_assets(${TARGET} CONSOLE smsgg)
        if(WIN32)
            add_custom_command(TARGET ${TARGET} POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:SDL2::SDL2>" "$<TARGET_FILE_DIR:${TARGET}>" VERBATIM)
        endif()
    endif()
    target_compile_features(${TARGET} PRIVATE c_std_11)
    target_compile_definitions(${TARGET} PRIVATE SMSGG_HAVE_GAME_LAYOUT)
    target_compile_options(${TARGET} PRIVATE "$<$<C_COMPILER_ID:GNU,Clang,AppleClang>:-${SMSGG_OPTIMIZATION}>")
    if(SMSGG_NATIVE_EXECUTION)
        target_compile_definitions(${TARGET} PRIVATE SMS_NATIVE_HOOKS SMS_NATIVE_DISPATCH SMS_NATIVE_EVENTS SMS_NATIVE_SPANS)
    else()
        target_compile_definitions(${TARGET} PRIVATE SMS_PSG_REFERENCE)
    endif()
    if(SMSGG_REFERENCE_VDP)
        target_compile_definitions(${TARGET} PRIVATE SMS_VDP_REFERENCE)
    endif()
    target_include_directories(${TARGET} PRIVATE "${_engine}/runner" "${_engine}/runner/include" "${_gen}")
endfunction()
