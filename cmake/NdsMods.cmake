include_guard(GLOBAL)
function(ndsrecomp_link_mods target)
    if(NOT TARGET recomp-mod-core::core)
        set(BUILD_TESTING OFF)
        add_subdirectory("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../external/recomp-mod-core"
                         "${CMAKE_BINARY_DIR}/shared-mod-core" EXCLUDE_FROM_ALL)
    endif()
    target_link_libraries(${target} PRIVATE recomp-mod-core::core)
endfunction()
