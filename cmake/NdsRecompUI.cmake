include_guard(GLOBAL)

# The launcher and in-game menu consume one UI ABI from the engine pin.
# An explicit override remains available for local UI development.
get_filename_component(_nds_pinned_ui
    "${CMAKE_CURRENT_LIST_DIR}/../third_party/recomp-ui" ABSOLUTE)
if(DEFINED ENV{RECOMP_UI_ROOT} AND NOT "$ENV{RECOMP_UI_ROOT}" STREQUAL "")
    set(_nds_pinned_ui "$ENV{RECOMP_UI_ROOT}")
endif()
set(NDS_RECOMP_UI_ROOT "${_nds_pinned_ui}" CACHE PATH
    "Shared launcher and runtime UI; defaults to the engine's pinned submodule")
if(NOT EXISTS "${NDS_RECOMP_UI_ROOT}/recomp_ui.cmake" OR
   NOT EXISTS "${NDS_RECOMP_UI_ROOT}/src/recomp_runtime_ui.h" OR
   NOT EXISTS "${NDS_RECOMP_UI_ROOT}/src/common/recomp_runtime_ui.c")
    message(FATAL_ERROR
        "The engine's recomp-ui submodule is missing. Initialize recursive "
        "submodules, or pass NDS_RECOMP_UI_ROOT for a local UI checkout.")
endif()
set(RECOMP_UI_ROOT "${NDS_RECOMP_UI_ROOT}")
