include_guard(GLOBAL)

# A title's CMake entry declares data only. The engine owns every command.
function(ndsrecomp_add_title manifest)
    get_filename_component(NDS_ENGINE_ROOT "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/.." ABSOLUTE)
    include("${NDS_ENGINE_ROOT}/cmake/NdsBuildProfile.cmake")
    include("${NDS_ENGINE_ROOT}/cmake/NdsCompilerCache.cmake")
    include("${NDS_ENGINE_ROOT}/cmake/NdsJobPools.cmake")
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    set(NDS_TITLE_ROM "" CACHE FILEPATH "Original retail cartridge for compilation")
    set(NDS_TITLE_OUTPUT "${CMAKE_BINARY_DIR}/banks" CACHE PATH "Generated title inputs and code")
    if(NOT EXISTS "${NDS_TITLE_ROM}")
        message(FATAL_ERROR "Set NDS_TITLE_ROM to this title's original cartridge")
    endif()
    add_subdirectory("${NDS_ENGINE_ROOT}/recompiler" "${CMAKE_BINARY_DIR}/recompiler")
    file(MAKE_DIRECTORY "${NDS_TITLE_OUTPUT}")
    set(_plan "${CMAKE_BINARY_DIR}/title-bank-plan.cmake")
    execute_process(COMMAND "${Python3_EXECUTABLE}" -B "${NDS_ENGINE_ROOT}/tools/nds.py"
        --title "${manifest}" --build-dir "${NDS_TITLE_OUTPUT}"
        --profile "${NDS_BUILD_PROFILE}" --rom "${NDS_TITLE_ROM}"
        --plan-file "${_plan}" plan
        RESULT_VARIABLE _result COMMAND_ERROR_IS_FATAL ANY)
    include("${_plan}")
endfunction()
