# Reusable runtime services. DS hardware scheduling, 2D/3D rendering and the
# screen arrangement stay local; host output geometry, pacing and PNG encoding
# come from recomp-presentation-core.
set(NDS_SHARED_CORE_ROOT "${CMAKE_CURRENT_LIST_DIR}/../external" CACHE PATH
    "Directory containing pinned recomp runtime service submodules")
set(_nds_saved_build_testing "${BUILD_TESTING}")
set(_nds_review_default OFF)
if(NDS_DIAGNOSTIC_RINGS OR NDS_REVIEW_INTERFACE)
    set(_nds_review_default ON)
endif()
option(NDS_STANDARD_REVIEW "Build the shared developer review endpoint" ${_nds_review_default})
if(NDS_STANDARD_REVIEW AND NOT _nds_review_default)
    message(FATAL_ERROR "The standard review endpoint requires a developer profile")
endif()
set(RECOMP_DIAGNOSTICS_REVIEW ${NDS_STANDARD_REVIEW} CACHE BOOL "Developer review facade" FORCE)
if(_nds_review_default)
    set(RECOMP_DIAGNOSTICS_BUILD_PURPOSE developer CACHE STRING "Diagnostics purpose" FORCE)
else()
    set(RECOMP_DIAGNOSTICS_BUILD_PURPOSE player CACHE STRING "Diagnostics purpose" FORCE)
endif()
set(BUILD_TESTING OFF)
set(RECOMP_INPUT_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(RECOMP_AUDIO_BUILD_TESTS OFF CACHE BOOL "" FORCE)
foreach(_core persistence input audio diagnostics presentation)
    add_subdirectory("${NDS_SHARED_CORE_ROOT}/recomp-${_core}-core"
                     "${CMAKE_BINARY_DIR}/shared/${_core}" EXCLUDE_FROM_ALL)
endforeach()
set(BUILD_TESTING "${_nds_saved_build_testing}")
add_library(nds_shared_runtime INTERFACE)
target_link_libraries(nds_shared_runtime INTERFACE
    recomp-persistence-core::core recomp-input::core recomp-audio::core
    recomp-diagnostics-core::core retro-runtime::presentation)
# Existing standalone device/state fixtures compile the same production files.
link_libraries(nds_shared_runtime)
