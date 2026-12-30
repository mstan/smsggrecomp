include_guard(GLOBAL)

# Optional Visual Remix presentation adapter (recomp-remix-api).
#
# Off by default. A build without this option contains none of the adapter,
# needs no extra submodule and behaves exactly as before. With it, the adapter
# stays inert until the player enables a data-only .smsmod package whose
# overlay.toml names the trusted callback "smsggrecomp.visual_remix".
# See docs/VISUAL_REMIX.md.
option(SMSGG_ENABLE_VISUAL_REMIX
    "Build the optional Visual Remix presentation adapter" OFF)
set(RECOMP_REMIX_CORE_DIR "" CACHE PATH
    "Optional path to a separately distributed remix core checkout (empty links the public stub)")
option(SMSGG_REMIX_USE_SAMPLE_CORE
    "Link the small public recomp-remix-api sample core instead of the stub (tests only)" OFF)

get_filename_component(SMSGG_REMIX_ENGINE_ROOT "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
set(SMSGG_REMIX_API_DIR "${SMSGG_REMIX_ENGINE_ROOT}/external/recomp-remix-api")

# Creates smsgg_remix_impl: the one remix implementation this build links.
function(smsgg_visual_remix_prepare)
    # The API and core projects' own tests stay out of this build. The value
    # is local to this function, so the caller's BUILD_TESTING is untouched.
    set(BUILD_TESTING OFF)
    if(NOT TARGET recomp-remix-api::headers)
        if(NOT EXISTS "${SMSGG_REMIX_API_DIR}/CMakeLists.txt")
            message(FATAL_ERROR
                "Missing recomp-remix-api submodule at '${SMSGG_REMIX_API_DIR}'. Run "
                "`git submodule update --init external/recomp-remix-api` and re-configure.")
        endif()
        # The sample core is only compiled when something links it.
        set(RECOMP_REMIX_API_BUILD_SAMPLE ON CACHE BOOL "" FORCE)
        add_subdirectory("${SMSGG_REMIX_API_DIR}" "${CMAKE_BINARY_DIR}/shared/recomp-remix-api" EXCLUDE_FROM_ALL)
    endif()
    if(TARGET smsgg_remix_impl)
        return()
    endif()
    add_library(smsgg_remix_impl INTERFACE)
    if(RECOMP_REMIX_CORE_DIR)
        if(NOT EXISTS "${RECOMP_REMIX_CORE_DIR}/CMakeLists.txt")
            message(FATAL_ERROR
                "RECOMP_REMIX_CORE_DIR='${RECOMP_REMIX_CORE_DIR}' does not contain CMakeLists.txt")
        endif()
        if(NOT TARGET recomp-remix-core::core)
            set(RECOMP_REMIX_BUILD_PURPOSE "player" CACHE STRING "Build purpose" FORCE)
            set(RECOMP_REMIX_ENABLE_DEV_TOOLS OFF CACHE BOOL "" FORCE)
            add_subdirectory("${RECOMP_REMIX_CORE_DIR}"
                "${CMAKE_BINARY_DIR}/shared/recomp-remix-core" EXCLUDE_FROM_ALL)
        endif()
        target_link_libraries(smsgg_remix_impl INTERFACE recomp-remix-core::core)
        message(STATUS "smsggrecomp: Visual Remix linked: recomp-remix-core (${RECOMP_REMIX_CORE_DIR})")
    elseif(SMSGG_REMIX_USE_SAMPLE_CORE)
        target_link_libraries(smsgg_remix_impl INTERFACE recomp-remix-api::sample_core)
        message(STATUS "smsggrecomp: Visual Remix linked: recomp-remix-api::sample_core")
    else()
        target_link_libraries(smsgg_remix_impl INTERFACE recomp-remix-api::stub)
        message(STATUS "smsggrecomp: Visual Remix linked: recomp-remix-api::stub")
    endif()
endfunction()

# Adds the adapter to the runtime library. Does nothing with the option off.
function(smsgg_target_visual_remix target)
    if(NOT SMSGG_ENABLE_VISUAL_REMIX)
        return()
    endif()
    smsgg_visual_remix_prepare()
    target_sources(${target} PRIVATE "${SMSGG_REMIX_ENGINE_ROOT}/runner/sms_remix.c")
    target_compile_definitions(${target} PRIVATE SMSGG_VISUAL_REMIX=1)
    target_link_libraries(${target} PUBLIC smsgg_remix_impl)
endfunction()
