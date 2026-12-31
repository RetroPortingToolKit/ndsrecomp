# Optional Visual Remix presentation adapter (recomp-remix-api).
#
# Off by default. A build without this option contains none of the adapter,
# needs no extra submodule and behaves exactly as before. With it, the adapter
# stays inert until the player enables a data-only mod package that names the
# trusted plugin "ndsrecomp.visual_remix". See docs/VISUAL_REMIX.md.
#
# Included by the runner (after nds_runner exists) and by the launcher, which
# only needs the plugin name so its Mods page accepts such a package.
include_guard(GLOBAL)
option(NDS_ENABLE_VISUAL_REMIX
    "Build the optional Visual Remix presentation adapter" OFF)
# nds_runner is a GPL-3.0-or-later combined work (see LICENSE). A core linked
# into a distributed build must be under a GPL-compatible license.
set(RECOMP_REMIX_CORE_DIR "" CACHE PATH
    "Optional path to a remix core source tree (empty links the public stub)")
option(NDS_REMIX_USE_SAMPLE_CORE
    "Link the small public recomp-remix-api sample core instead of the stub (public tests only)" OFF)
if(NOT NDS_ENABLE_VISUAL_REMIX)
    return()
endif()

if(TARGET nds-recomp)
    # The launcher only validates the selection. It links no remix code.
    target_compile_definitions(nds-recomp PRIVATE NDS_ENABLE_VISUAL_REMIX=1)
endif()
if(NOT TARGET nds_runner)
    return()
endif()

get_filename_component(_remix_root "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
set(_remix_api "${_remix_root}/external/recomp-remix-api")
# The runner links its shared runtime into every target of its directory. The
# API libraries and a core take none of it.
get_directory_property(_remix_parent_links LINK_LIBRARIES)
set_property(DIRECTORY PROPERTY LINK_LIBRARIES "")
if(NOT TARGET recomp-remix-api::headers)
    if(NOT EXISTS "${_remix_api}/CMakeLists.txt")
        message(FATAL_ERROR
            "Missing recomp-remix-api submodule at '${_remix_api}'. Run "
            "`git submodule update --init external/recomp-remix-api` and re-configure.")
    endif()
    # The API project's own tests stay out of this build; the sample core is
    # only compiled when a test below links it.
    set(_remix_had_testing FALSE)
    if(DEFINED BUILD_TESTING)
        set(_remix_had_testing TRUE)
        set(_remix_saved_testing "${BUILD_TESTING}")
    endif()
    set(BUILD_TESTING OFF)
    set(RECOMP_REMIX_API_BUILD_SAMPLE ON CACHE BOOL "" FORCE)
    add_subdirectory("${_remix_api}" "${CMAKE_BINARY_DIR}/shared/recomp-remix-api" EXCLUDE_FROM_ALL)
    if(_remix_had_testing)
        set(BUILD_TESTING "${_remix_saved_testing}")
    else()
        unset(BUILD_TESTING)
    endif()
endif()

if(NOT TARGET nds_remix_impl)
    add_library(nds_remix_impl INTERFACE)
    if(RECOMP_REMIX_CORE_DIR)
        if(NOT EXISTS "${RECOMP_REMIX_CORE_DIR}/CMakeLists.txt")
            message(FATAL_ERROR
                "RECOMP_REMIX_CORE_DIR='${RECOMP_REMIX_CORE_DIR}' does not contain CMakeLists.txt")
        endif()
        if(NOT TARGET recomp-remix-core::core)
            set(RECOMP_REMIX_BUILD_PURPOSE "player" CACHE STRING "Build purpose" FORCE)
            set(RECOMP_REMIX_ENABLE_DEV_TOOLS OFF CACHE BOOL "" FORCE)
            add_subdirectory("${RECOMP_REMIX_CORE_DIR}"
                "${CMAKE_BINARY_DIR}/remix-core" EXCLUDE_FROM_ALL)
        endif()
        target_link_libraries(nds_remix_impl INTERFACE recomp-remix-core::core)
        message(STATUS "ndsrecomp: Visual Remix linked: recomp-remix-core (${RECOMP_REMIX_CORE_DIR})")
        message(WARNING
            "ndsrecomp: nds_runner links vendored melonDS and is a GPL-3.0-or-later "
            "combined work. A core linked into a build you distribute must be under a "
            "GPL-compatible license. The public stub and sample core (MIT) are.")
    elseif(NDS_REMIX_USE_SAMPLE_CORE)
        target_link_libraries(nds_remix_impl INTERFACE recomp-remix-api::sample_core)
        message(STATUS "ndsrecomp: Visual Remix linked: recomp-remix-api::sample_core")
    else()
        target_link_libraries(nds_remix_impl INTERFACE recomp-remix-api::stub)
        message(STATUS "ndsrecomp: Visual Remix linked: recomp-remix-api::stub")
    endif()
endif()
set_property(DIRECTORY PROPERTY LINK_LIBRARIES "${_remix_parent_links}")

set(_remix_src "${_remix_root}/runner/src")
set(_remix_tests "${_remix_root}/runner/tests/visual_remix")
target_sources(nds_runner PRIVATE
    "${_remix_src}/nds_remix.cpp" "${_remix_src}/nds_remix_mod.cpp")
target_compile_definitions(nds_runner PRIVATE NDS_ENABLE_VISUAL_REMIX=1)
target_link_libraries(nds_runner PRIVATE nds_remix_impl)

# Adapter tests. Each compiles the adapter itself against one core.
function(_nds_remix_test target source core)
    add_executable(${target} "${_remix_tests}/${source}" "${_remix_src}/nds_remix.cpp" ${ARGN})
    target_include_directories(${target} PRIVATE "${_remix_src}")
    target_compile_definitions(${target} PRIVATE NDS_ENABLE_VISUAL_REMIX=1
        "RRMX_TEST_EXAMPLES_DIR=\"${_remix_api}/examples\"")
    target_link_libraries(${target} PRIVATE ${core})
endfunction()

# The capture test brings its own recording core.
_nds_remix_test(visual_remix_capture_test remix_capture_test.cpp recomp-remix-api::headers)
add_test(NAME visual_remix_capture_test COMMAND visual_remix_capture_test)

_nds_remix_test(visual_remix_stub_test remix_adapter_test.cpp recomp-remix-api::stub)
target_compile_definitions(visual_remix_stub_test PRIVATE RRMX_TEST_CORE=0)
add_test(NAME visual_remix_stub_test COMMAND visual_remix_stub_test)

# End to end through the real mod runtime: package on disk, enable, commit.
_nds_remix_test(visual_remix_sample_test remix_adapter_test.cpp recomp-remix-api::sample_core
    "${_remix_src}/nds_remix_mod.cpp" "${_remix_src}/mod_runtime.cpp"
    "${_remix_tests}/remix_mod_fixture.cpp")
target_include_directories(visual_remix_sample_test PRIVATE
    "${_remix_root}/recompiler/armv4t" ${NDS_ARM_RECOMP_INCLUDE_DIRS})
target_compile_definitions(visual_remix_sample_test PRIVATE RRMX_TEST_CORE=1)
ndsrecomp_link_tomlpp(visual_remix_sample_test)
ndsrecomp_link_mods(visual_remix_sample_test)
add_test(NAME visual_remix_sample_test COMMAND visual_remix_sample_test)

# The words the renderers record, from the real 2D engine, video memory and the
# software 3D renderer.
if(TARGET video_savestate_test)
    get_target_property(_remix_video video_savestate_test SOURCES)
    get_target_property(_remix_video_includes video_savestate_test INCLUDE_DIRECTORIES)
    list(REMOVE_ITEM _remix_video tests/video_savestate_test.cpp tests/video_savestate_test_stubs.cpp)
    add_executable(visual_remix_layers_test "${_remix_tests}/remix_layers_test.cpp" ${_remix_video})
    target_include_directories(visual_remix_layers_test PRIVATE ${_remix_video_includes})
    target_compile_definitions(visual_remix_layers_test PRIVATE
        NDS_BUILD_VIDEO_SAVESTATE_TEST=1 NDS_ENABLE_VISUAL_REMIX=1)
    target_link_libraries(visual_remix_layers_test PRIVATE nds_headroom)
    add_test(NAME visual_remix_layers_test COMMAND visual_remix_layers_test)
    set_tests_properties(visual_remix_layers_test PROPERTIES TIMEOUT 60)
endif()

if(RECOMP_REMIX_CORE_DIR)
    _nds_remix_test(visual_remix_core_test remix_adapter_test.cpp recomp-remix-core::core)
    target_compile_definitions(visual_remix_core_test PRIVATE RRMX_TEST_CORE=2)
    add_test(NAME visual_remix_core_test COMMAND visual_remix_core_test)
endif()
