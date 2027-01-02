cmake_minimum_required(VERSION 3.24)
project(nds_application LANGUAGES C CXX)
get_filename_component(NDS_ENGINE_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
include("${NDS_ENGINE_ROOT}/cmake/NdsBuildProfile.cmake")
include("${NDS_ENGINE_ROOT}/cmake/NdsRecompUI.cmake")
include("${NDS_ENGINE_ROOT}/cmake/NdsCompilerCache.cmake")
include("${NDS_ENGINE_ROOT}/cmake/NdsJobPools.cmake")
find_package(Python3 REQUIRED COMPONENTS Interpreter)
find_package(SDL3 CONFIG REQUIRED)
set(NDS_TITLE_MANIFEST "" CACHE FILEPATH "Title data for the shared application")
set(NDS_TITLE_BOXART "" CACHE FILEPATH "Optional title cover artwork")
execute_process(COMMAND "${Python3_EXECUTABLE}" -B "${NDS_ENGINE_ROOT}/tools/nds.py"
    --title "${NDS_TITLE_MANIFEST}" --build-dir "${CMAKE_CURRENT_BINARY_DIR}"
    --profile "${NDS_BUILD_PROFILE}" header
    COMMAND_ERROR_IS_FATAL ANY)
add_executable(nds-recomp main.cpp "${NDS_ENGINE_ROOT}/recompiler/support/sha1.cpp")
set_target_properties(nds-recomp PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED YES C_STANDARD 11)
target_include_directories(nds-recomp PRIVATE "${CMAKE_CURRENT_BINARY_DIR}"
    "${NDS_ENGINE_ROOT}/launcher" "${NDS_ENGINE_ROOT}/recompiler/support")
target_link_libraries(nds-recomp PRIVATE SDL3::SDL3)
include("${NDS_ENGINE_ROOT}/cmake/NdsMods.cmake")
ndsrecomp_link_mods(nds-recomp)
set(SNESRECOMP_SDL_BACKEND SDL3 CACHE STRING "Shared UI SDL backend" FORCE)
set(RECOMP_UI_ENABLE_MODS ON CACHE BOOL "" FORCE)
# On Linux, link the player's libGL.so.1, which every desktop has. FindOpenGL
# prefers GLVND's libOpenGL.so.0, which some desktops lack, and a package cannot
# bring it: it must match the system's own libGLdispatch. A host without the
# libGL link, such as a Steam Deck, still builds for itself with libOpenGL:
# newer CMake finds nothing there with LEGACY.
if(UNIX AND NOT APPLE AND NOT ANDROID AND NOT DEFINED OpenGL_GL_PREFERENCE)
    find_library(OPENGL_gl_LIBRARY NAMES GL MesaGL PATH_SUFFIXES libglvnd)
    if(OPENGL_gl_LIBRARY)
        set(OpenGL_GL_PREFERENCE LEGACY)
    endif()
endif()
include("${NDS_RECOMP_UI_ROOT}/recomp_ui.cmake")
if(NDS_TITLE_BOXART)
    recomp_target_launcher_ui(nds-recomp CONSOLE nds BOXART "${NDS_TITLE_BOXART}")
else()
    recomp_target_launcher_ui(nds-recomp CONSOLE nds)
endif()
ndsrecomp_limit_link(nds-recomp)
