cmake_minimum_required(VERSION 3.20)
project(nds_runner VERSION 0.6.12 LANGUAGES C CXX)

set(NDS_MAIN_RAM_MIB "4" CACHE STRING "Physical main RAM in MiB (4 or 16)")
set_property(CACHE NDS_MAIN_RAM_MIB PROPERTY STRINGS 4 16)
if(NOT NDS_MAIN_RAM_MIB MATCHES "^(4|16)$")
    message(FATAL_ERROR "NDS_MAIN_RAM_MIB must be 4 or 16")
endif()
add_compile_definitions(NDS_MAIN_RAM_MIB=${NDS_MAIN_RAM_MIB})
# A machine built on this runner (src/platform_extension.h). The defaults are the DS.
set(NDS_ARM9_CLOCK_SHIFT "1" CACHE STRING "ARM9 clocks per system clock, as a power of two (1 or 2)")
if(NOT NDS_ARM9_CLOCK_SHIFT MATCHES "^[12]$")
    message(FATAL_ERROR "NDS_ARM9_CLOCK_SHIFT must be 1 or 2")
endif()
if(NOT NDS_ARM9_CLOCK_SHIFT EQUAL 1)
    add_compile_definitions(NDS_ARM9_CLOCK_SHIFT=${NDS_ARM9_CLOCK_SHIFT})
endif()
set(NDS_BANKED_WRAM "0" CACHE STRING "Movable work RAM in 32 KiB blocks (0 for none)")
if(NDS_BANKED_WRAM)
    add_compile_definitions(NDS_BANKED_WRAM=${NDS_BANKED_WRAM})
endif()
set(NDS_PLATFORM_EXTENSION_SOURCES "" CACHE STRING "Sources that define nds_platform_extension()")
set(NDS_PLATFORM_EXTENSION_INCLUDE_DIRS "" CACHE STRING "Include directories for those sources")

include("${CMAKE_CURRENT_LIST_DIR}/../cmake/NdsBuildProfile.cmake")

include("${CMAKE_CURRENT_LIST_DIR}/../cmake/NdsRecompUI.cmake")

include("${CMAKE_CURRENT_LIST_DIR}/../cmake/NdsCompilerCache.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/../cmake/NdsJobPools.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/../cmake/NdsTomlPlusPlus.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/../external/arm-recomp-core/cmake/ArmRecompCore.cmake")
enable_testing()
add_executable(native_3d_test tests/native_3d_test.cpp src/native_3d.cpp)
target_include_directories(native_3d_test PRIVATE src)
set_target_properties(native_3d_test PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
add_test(NAME native_3d_test COMMAND native_3d_test)
add_executable(native_model_test tests/native_model_test.cpp src/native_model.cpp)
target_include_directories(native_model_test PRIVATE src)
set_target_properties(native_model_test PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
add_test(NAME native_model_test COMMAND native_model_test)
add_executable(execution_model_test tests/execution_model_test.cpp src/execution_model.cpp)
target_include_directories(execution_model_test PRIVATE src)
add_test(NAME execution_model_test COMMAND execution_model_test)
add_executable(execution_model_native_test tests/execution_model_test.cpp src/execution_model.cpp)
target_include_directories(execution_model_native_test PRIVATE src)
target_compile_definitions(execution_model_native_test PRIVATE
    NDS_ARM9_DYNARMIC=1 NDS_ARM7_NATIVE=1 NDS_MKDS_PERFORMANCE=1 NDS_MPH_PERFORMANCE=1)
add_test(NAME execution_model_native_test COMMAND execution_model_native_test)
foreach(_variant functions no_map extension)
    add_executable(execution_model_${_variant}_test tests/execution_model_test.cpp src/execution_model.cpp)
    target_include_directories(execution_model_${_variant}_test PRIVATE src)
    target_compile_definitions(execution_model_${_variant}_test PRIVATE NDS_ARM9_DYNARMIC=1 NDS_ARM7_NATIVE=1
        NDS_NATIVE_CPU=1 NDS_NATIVE_ROM_SHA1="" NDS_MKDS_PERFORMANCE=1 NDS_MPH_PERFORMANCE=1)
    add_test(NAME execution_model_${_variant}_test COMMAND execution_model_${_variant}_test)
endforeach()
target_compile_definitions(execution_model_no_map_test PRIVATE NDS_FUNCTION_NATIVE_NO_MAP=1)
foreach(_variant functions extension)
    target_compile_definitions(execution_model_${_variant}_test PRIVATE NDS_FUNCTION_NATIVE=1
        NDS_FUNCTION_NATIVE_ROM_SHA1="691e00d9a5dd80b04f80cc7559503e8b06848785")
endforeach()
target_compile_definitions(execution_model_extension_test PRIVATE NDS_PLATFORM_EXTENSION=1)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)   # the recompiled banks are huge; -O matters
endif()
if(NOT MSVC)
    add_compile_options(-Wall -Wextra -Wno-unused-parameter)
endif()

include("${CMAKE_CURRENT_LIST_DIR}/../cmake/NdsSharedRuntime.cmake")

arm_recomp_core_sources(NDS_ARM_RECOMP_SOURCES armv5te_nds)
arm_recomp_core_include_dirs(NDS_ARM_RECOMP_INCLUDE_DIRS armv5te_nds)
# For function/, whose header names are too common for a directory of their own.
list(APPEND NDS_ARM_RECOMP_INCLUDE_DIRS "${ARM_RECOMP_CORE_ROOT}")

option(NDS_BOOTSTRAP_FIRMWARE
    "Build with BIOS banks only so guest-produced firmware RAM can be captured"
    OFF)
option(NDS_ENABLE_COMPUTE_RENDERER
    "Build the selected melonDS accelerated renderer (OpenGL 4.3 context)"
    ON)
set(NDS_ACCELERATED_RENDERER "OPENGL" CACHE STRING
    "Developer build selection: COMPUTE or OPENGL native rasterization")
set_property(CACHE NDS_ACCELERATED_RENDERER PROPERTY STRINGS COMPUTE OPENGL)
option(NDS_BUILD_NATIVE_GL_TESTS "Build focused SDL3/native-GL context checks" OFF)
option(NDS_LEAN_DIAGNOSTICS "Experiment: diagnostic sampling is explicitly armed" OFF)
option(NDS_CAPTURE_VIEW_REUSE "Experiment: reuse unchanged immutable capture texture views" OFF)
option(NDS_GX_COMMAND_CACHE
    "Use guarded Main-RAM FIFO ingress and exact integer projection reuse" OFF)
set(NDS_3D_GEOMETRY "NATIVE" CACHE STRING "Geometry service: REFERENCE or NATIVE")
set_property(CACHE NDS_3D_GEOMETRY PROPERTY STRINGS REFERENCE NATIVE)
if(NOT NDS_3D_GEOMETRY MATCHES "^(REFERENCE|NATIVE)$")
    message(FATAL_ERROR "NDS_3D_GEOMETRY must be REFERENCE or NATIVE")
endif()
set(NDS_MKDS_MODEL_IMPLEMENTATION "HLE" CACHE STRING "MKDS simple-model drawing: LLE or HLE")
set_property(CACHE NDS_MKDS_MODEL_IMPLEMENTATION PROPERTY STRINGS LLE HLE)
if(NOT NDS_MKDS_MODEL_IMPLEMENTATION MATCHES "^(LLE|HLE)$")
    message(FATAL_ERROR "NDS_MKDS_MODEL_IMPLEMENTATION must be LLE or HLE")
endif()
option(NDS_MKDS_PERFORMANCE
    "Include selectable portable flat-AOT MKDS execution alongside faithful banks" OFF)
option(NDS_MPH_PERFORMANCE
    "Include experimental native ARM9 MPH execution alongside faithful banks" OFF)
option(NDS_NATIVE_CPU "Include the qualified native CPU backend declared by title data" OFF)
option(NDS_ARM7_NATIVE
    "Run ARM7 ARMv4T through the shared JIT in performance builds" OFF)
option(NDS_NATIVE_PRECISE_WRITES
    "Use physical-page native store notifications instead of rescanning unrelated code" ON)
option(NDS_NATIVE_PUBLISHED_STORES
    "Candidate: generated ordinary RAM stores with complete physical publication" OFF)
option(NDS_NATIVE_CONTROL
    "Use supported status/multiply and stateless ARM9 cache operations in the JIT" OFF)
option(NDS_ARM9_OBSERVATION_SERVICE
    "Native ARM9 math and IRQ/cache control at actual observation boundaries" OFF)
option(NDS_OFFLINE_ARM7
    "Native offline ARM7 driver services and ARM9 event-horizon execution" OFF)
option(NDS_WHOLE_ASSETS
    "Native complete file-to-decompressed-RAM asset operations" OFF)
option(NDS_TIER3_CANONICAL_STATE
    "Share canonical registers/banks with faithful execution" ON)
set(NDS_MKDS_PERFORMANCE_BANK_DIR "" CACHE PATH
    "Generated mkds_perf_arm9 and mkds_perf_arm9_itcm banks")
set(NDS_ARM9_DYNARMIC_ROOT "" CACHE PATH "Optional pinned Dynarmic source for experimental ARM9 native execution")
set(NDS_ARM9_DYNARMIC_ENABLED OFF)
if(NDS_ARM9_DYNARMIC_ROOT)
    if((WIN32 OR CMAKE_SYSTEM_NAME STREQUAL "Linux") AND CMAKE_SIZEOF_VOID_P EQUAL 8 AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(AMD64|amd64|x86_64|X86_64)$")
        if(NOT NDS_MKDS_PERFORMANCE AND NOT NDS_MPH_PERFORMANCE AND NOT NDS_NATIVE_CPU)
            message(FATAL_ERROR "ARM9 native execution requires a supported title performance model")
        endif()
        file(READ "${NDS_ARM9_DYNARMIC_ROOT}/src/dynarmic/interface/A32/config.h" _nds_dynarmic_config)
        if(NDS_NATIVE_PUBLISHED_STORES)
            if(NOT NDS_NATIVE_PRECISE_WRITES OR NOT _nds_dynarmic_config MATCHES "NDS_PUBLISHED_STORES_V1")
                message(FATAL_ERROR "Published native stores need physical-page watches and the published-store SDK patch")
            endif()
            set_property(SOURCE src/arm9_native.cpp APPEND PROPERTY COMPILE_DEFINITIONS NDS_NATIVE_PUBLISHED_STORES=1)
        endif()
        set(DYNARMIC_TESTS OFF CACHE BOOL "" FORCE)
        set(DYNARMIC_FRONTENDS A32 CACHE STRING "" FORCE)
        set(DYNARMIC_WARNINGS_AS_ERRORS OFF CACHE BOOL "" FORCE)
        set(DYNARMIC_USE_BUNDLED_EXTERNALS ON CACHE BOOL "" FORCE)
        # The SDK and its exported libraries do not consume DS runtime services.
        # Keep the fixture-wide runtime linkage out of their directory scope.
        get_directory_property(_nds_sdk_parent_links LINK_LIBRARIES)
        set_property(DIRECTORY PROPERTY LINK_LIBRARIES "")
        add_subdirectory("${NDS_ARM9_DYNARMIC_ROOT}" "${CMAKE_BINARY_DIR}/optional/dynarmic" EXCLUDE_FROM_ALL)
        set_property(DIRECTORY PROPERTY LINK_LIBRARIES "${_nds_sdk_parent_links}")
        unset(_nds_sdk_parent_links)
        set(NDS_ARM9_DYNARMIC_ENABLED ON)
    else()
        message(STATUS "Optional ARM9 native host unavailable; retaining portable faithful execution")
    endif()
endif()
if(NOT NDS_ACCELERATED_RENDERER MATCHES "^(COMPUTE|OPENGL)$")
    message(FATAL_ERROR "NDS_ACCELERATED_RENDERER must be COMPUTE or OPENGL")
endif()
set(NDS_SDL_BACKEND "SDL3" CACHE STRING
    "Host presentation backend: SDL3, SDL2, or NONE")
set_property(CACHE NDS_SDL_BACKEND PROPERTY STRINGS SDL3 SDL2 NONE)
option(NDS_ENABLE_PCAP_BACKEND
    "Build the vendored melonDS Net_PCap backend (dynamically loads Npcap/WinPcap at runtime; off by default per docs/adr-melonds-wifi-vendoring.md §2)"
    OFF)
option(NDS_PROFILE_HLE_HEAT
    "Build candidate-only sampled leaf heat instrumentation"
    OFF)
set(NDS_MPH_MATH_IMPLEMENTATION "HLE" CACHE STRING
    "Developer build choice for MPH vector math: LLE or HLE (no runtime switch)")
set_property(CACHE NDS_MPH_MATH_IMPLEMENTATION PROPERTY STRINGS LLE HLE)
if(NOT NDS_MPH_MATH_IMPLEMENTATION MATCHES "^(LLE|HLE)$")
    message(FATAL_ERROR "NDS_MPH_MATH_IMPLEMENTATION must be LLE or HLE")
endif()
set(NDS_MPH_SUBMIT_IMPLEMENTATION "HLE" CACHE STRING
    "Developer build choice for MPH geometry submission: LLE or HLE")
set_property(CACHE NDS_MPH_SUBMIT_IMPLEMENTATION PROPERTY STRINGS LLE HLE)
if(NOT NDS_MPH_SUBMIT_IMPLEMENTATION MATCHES "^(LLE|HLE)$")
    message(FATAL_ERROR "NDS_MPH_SUBMIT_IMPLEMENTATION must be LLE or HLE")
endif()
option(NDS_PROFILE_MEM_TIMING
    "Build candidate-only runtime memory-timing census instrumentation"
    OFF)
set(NDS_MKDS_IMPLEMENTATION "HLE" CACHE STRING
    "Developer build choice for MKDS vector math: LLE or HLE")
set_property(CACHE NDS_MKDS_IMPLEMENTATION PROPERTY STRINGS LLE HLE)
set(NDS_MKDS_HLE_GROUPS "VECTOR" CACHE STRING
    "MKDS HLE groups available in this build: VECTOR")
if(NOT NDS_MKDS_HLE_GROUPS STREQUAL "VECTOR")
    message(FATAL_ERROR "Only VECTOR HLE is integrated; MATH and SUBMIT remain draft work")
endif()
set(NDS_MKDS_HLE_GROUP_MASK 1)
set(NDS_MKDS_STREAM_IMPLEMENTATION "HLE" CACHE STRING
    "Build choice for the complete MKDS streaming LZ job: LLE or HLE")
set_property(CACHE NDS_MKDS_STREAM_IMPLEMENTATION PROPERTY STRINGS LLE HLE)
if(NOT NDS_MKDS_STREAM_IMPLEMENTATION MATCHES "^(LLE|HLE)$")
    message(FATAL_ERROR "NDS_MKDS_STREAM_IMPLEMENTATION must be LLE or HLE")
endif()
if(NDS_MKDS_STREAM_IMPLEMENTATION STREQUAL "HLE")
    if(NOT NDS_MKDS_IMPLEMENTATION STREQUAL "HLE")
        message(FATAL_ERROR "Streaming LZ HLE requires MKDS HLE bindings")
    endif()
    set(NDS_MKDS_HLE_GROUP_MASK 9)
endif()
set(NDS_MKDS_CARD_PIO_IMPLEMENTATION "HLE" CACHE STRING
    "Build choice for the complete MKDS CPU card PIO reader: LLE or HLE")
set_property(CACHE NDS_MKDS_CARD_PIO_IMPLEMENTATION PROPERTY STRINGS LLE HLE)
if(NOT NDS_MKDS_CARD_PIO_IMPLEMENTATION MATCHES "^(LLE|HLE)$")
    message(FATAL_ERROR "NDS_MKDS_CARD_PIO_IMPLEMENTATION must be LLE or HLE")
endif()
if(NDS_MKDS_CARD_PIO_IMPLEMENTATION STREQUAL "HLE")
    if(NOT NDS_MKDS_IMPLEMENTATION STREQUAL "HLE")
        message(FATAL_ERROR "Card PIO HLE requires MKDS HLE bindings")
    endif()
    math(EXPR NDS_MKDS_HLE_GROUP_MASK "${NDS_MKDS_HLE_GROUP_MASK} | 16")
endif()
if(NOT NDS_MKDS_IMPLEMENTATION MATCHES "^(LLE|HLE)$")
    message(FATAL_ERROR "NDS_MKDS_IMPLEMENTATION must be LLE or HLE")
endif()
set(NDS_BUILD_VARIANT "")
if(NDS_3D_GEOMETRY STREQUAL "NATIVE")
    set(NDS_BUILD_VARIANT "native-frame-v1")
endif()
if(NDS_GX_COMMAND_CACHE)
    if(NDS_BUILD_VARIANT)
        string(APPEND NDS_BUILD_VARIANT "-")
    endif()
    string(APPEND NDS_BUILD_VARIANT "gx-cache-v1")
endif()
if(NDS_MPH_SUBMIT_IMPLEMENTATION STREQUAL "HLE")
    if(NDS_3D_GEOMETRY STREQUAL "NATIVE")
        set(NDS_BUILD_VARIANT "native-frame-v1-mph-submit-hle-v3")
    else()
        set(NDS_BUILD_VARIANT "mph-submit-hle-v3")
    endif()
endif()
if(NDS_ENABLE_COMPUTE_RENDERER AND NDS_ACCELERATED_RENDERER STREQUAL "OPENGL")
    if(NDS_BUILD_VARIANT)
        string(APPEND NDS_BUILD_VARIANT "-")
    endif()
    string(APPEND NDS_BUILD_VARIANT "native-gl-v1")
endif()
if(NDS_MKDS_IMPLEMENTATION STREQUAL "HLE")
    if(NDS_BUILD_VARIANT)
        string(APPEND NDS_BUILD_VARIANT "-")
    endif()
    string(APPEND NDS_BUILD_VARIANT "mkds-hle")
    if(NOT NDS_MKDS_HLE_GROUP_MASK EQUAL 7)
        string(APPEND NDS_BUILD_VARIANT "-groups${NDS_MKDS_HLE_GROUP_MASK}")
    endif()
endif()
if(NDS_MKDS_STREAM_IMPLEMENTATION STREQUAL "HLE")
    string(APPEND NDS_BUILD_VARIANT "-stream-lz-native-v1")
endif()
if(NDS_MKDS_CARD_PIO_IMPLEMENTATION STREQUAL "HLE")
    string(APPEND NDS_BUILD_VARIANT "-card-pio-native-v1")
endif()
if(NDS_MKDS_MODEL_IMPLEMENTATION STREQUAL "HLE")
    if(NOT NDS_3D_GEOMETRY STREQUAL "NATIVE" OR NOT NDS_MKDS_IMPLEMENTATION STREQUAL "HLE")
        message(FATAL_ERROR "Native MKDS models require native geometry and MKDS HLE")
    endif()
    string(APPEND NDS_BUILD_VARIANT "-native-model-v1")
endif()
if(NDS_TIER3_CANONICAL_STATE)
    string(APPEND NDS_BUILD_VARIANT "-canonical-tier3-v1")
endif()
foreach(_experiment NDS_CAPTURE_VIEW_REUSE NDS_LEAN_DIAGNOSTICS)
    if(${_experiment})
        string(APPEND NDS_BUILD_VARIANT "-${_experiment}-v1")
    endif()
endforeach()
set(_nds_default_core_ipo OFF)
if(NDS_BUILD_PROFILE MATCHES "^(review|release)$")
    if(CMAKE_C_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        set(_nds_default_core_ipo ON)
    elseif(NOT DEFINED NDS_CORE_IPO)
        message(STATUS "NDS_CORE_IPO defaults OFF: engine LTO needs GCC C/C++ compilers; using the portable build")
    endif()
endif()
option(NDS_CORE_IPO
    "GCC LTO for runner/core targets only; keep imported banks and SDK opaque"
    ${_nds_default_core_ipo})
set(NDS_CORE_IPO_JOBS "${NDSRECOMP_COMPILE_JOBS}" CACHE STRING "Memory-bounded engine LTO partitions")
if(NOT NDS_CORE_IPO_JOBS MATCHES "^[1-9][0-9]*$")
    message(FATAL_ERROR "NDS_CORE_IPO_JOBS must be a positive integer")
endif()
if(NDS_CORE_IPO)
    if(NOT CMAKE_C_COMPILER_ID STREQUAL "GNU" OR
       NOT CMAKE_CXX_COMPILER_ID STREQUAL "GNU" OR
       NOT CMAKE_C_COMPILER_VERSION VERSION_EQUAL CMAKE_CXX_COMPILER_VERSION)
        message(FATAL_ERROR "NDS_CORE_IPO requires matching GCC C/C++ compilers")
    endif()
    if(CMAKE_INTERPROCEDURAL_OPTIMIZATION)
        message(FATAL_ERROR
            "NDS_CORE_IPO is target-scoped; disable global IPO")
    endif()
    foreach(_nds_core_config IN ITEMS ${CMAKE_BUILD_TYPE} ${CMAKE_CONFIGURATION_TYPES})
        string(TOUPPER "${_nds_core_config}" _nds_core_config)
        if(CMAKE_INTERPROCEDURAL_OPTIMIZATION_${_nds_core_config})
            message(FATAL_ERROR
                "NDS_CORE_IPO is target-scoped; disable global configuration IPO")
        endif()
    endforeach()
    include(CheckIPOSupported)
    check_ipo_supported(RESULT _nds_core_ipo_supported
        OUTPUT _nds_core_ipo_error LANGUAGES C CXX)
    if(NOT _nds_core_ipo_supported)
        message(FATAL_ERROR "NDS_CORE_IPO unavailable: ${_nds_core_ipo_error}")
    endif()
    string(APPEND NDS_BUILD_VARIANT
        "-core-ipo-gcc${CMAKE_CXX_COMPILER_VERSION}-v1")
endif()
set(NDS_PGO_MODE "OFF" CACHE STRING
    "Runner-only GCC PGO mode: OFF, GENERATE, or USE")
set_property(CACHE NDS_PGO_MODE PROPERTY STRINGS OFF GENERATE USE)
option(NDS_PGO_PARTIAL_TRAINING
    "Keep functions the training route never executed on normal optimization \
instead of letting -fprofile-use size-optimize them as cold"
    ON)
option(NDS_PGO_REQUIRE_PROFILE
    "Fail configuration when NDS_PGO_MODE=USE and no .gcda profile data is \
present, instead of silently producing an unoptimized binary"
    ON)
set(NDS_GENERATED_DIR "" CACHE PATH
    "Optional ignored generated directory override for worktree builds")
option(NDS_RETAIL_BIOS_BANKS "Compile retail BIOS banks from explicitly provided dumps" ON)
set(NDS_SM64DS_BANK_DIR "" CACHE PATH
    "Optional ignored directory containing generated sm64ds_arm7/arm9 banks")
set(NDS_TITLE_BANK_DIR "" CACHE PATH
    "Optional ignored directory containing generated title banks")
set(NDS_TITLE_ROM_SHA1 "" CACHE STRING
    "Exact lowercase ROM SHA-1 allowed to register NDS_TITLE_BANK_DIR")
# Multi-title form: parallel lists, one bank directory per exact ROM SHA-1.
# One runner binary can then serve several cartridges (e.g. a two-in-one
# repository like Pokemon Black/White), registering only the bank group whose
# SHA-1 matches the inserted ROM. The singular variables above remain fully
# supported and are folded in as one extra group.
set(NDS_TITLE_BANK_DIRS "" CACHE STRING
    "Semicolon list of generated title bank directories (parallel to NDS_TITLE_ROM_SHA1S)")
set(NDS_TITLE_ROM_SHA1S "" CACHE STRING
    "Semicolon list of exact lowercase ROM SHA-1s (parallel to NDS_TITLE_BANK_DIRS)")

# The recompiled ARM9 BIOS bank (generated; compiled as C). Generated TUs
# trade warning-cleanliness for uniform emission — silence the expected
# unused-temp warnings rather than touch generated/.
if(NDS_GENERATED_DIR)
    set(GEN "${NDS_GENERATED_DIR}")
else()
    set(GEN ${CMAKE_CURRENT_SOURCE_DIR}/../generated)
endif()
if(NDS_BOOTSTRAP_FIRMWARE)
    set(FW_BANK_BODIES)
    set(FW_BANK_DISPATCH)
else()
    file(GLOB FW_BANK_BODIES CONFIGURE_DEPENDS "${GEN}/fw_*_[0-9][0-9].c")
    file(GLOB FW_BANK_DISPATCH CONFIGURE_DEPENDS "${GEN}/fw_*_dispatch.c")
endif()
list(SORT FW_BANK_BODIES)
list(SORT FW_BANK_DISPATCH)
set(SM64DS_BANK_SOURCES)
if(NDS_SM64DS_BANK_DIR)
    file(GLOB SM64DS_BANK_SOURCES CONFIGURE_DEPENDS
        "${NDS_SM64DS_BANK_DIR}/sm64ds_arm7_*.c"
        "${NDS_SM64DS_BANK_DIR}/sm64ds_arm9_*.c")
    list(SORT SM64DS_BANK_SOURCES)
    if(NOT SM64DS_BANK_SOURCES)
        message(FATAL_ERROR
            "NDS_SM64DS_BANK_DIR has no generated sm64ds bank sources")
    endif()
endif()
# Fold the singular variables and the list variables into one set of
# (bank dir, ROM SHA-1) groups. Every group is validated identically; the
# generated registry gates each group's banks behind its own SHA-1, so one
# runner binary serves exactly the cartridges it was configured for.
set(TITLE_GROUP_DIRS)
set(TITLE_GROUP_SHA1S)
if(NDS_TITLE_BANK_DIR)
    list(APPEND TITLE_GROUP_DIRS "${NDS_TITLE_BANK_DIR}")
    list(APPEND TITLE_GROUP_SHA1S "${NDS_TITLE_ROM_SHA1}")
endif()
if(NDS_TITLE_BANK_DIRS)
    list(LENGTH NDS_TITLE_BANK_DIRS _title_dirs_len)
    list(LENGTH NDS_TITLE_ROM_SHA1S _title_sha1s_len)
    if(NOT _title_dirs_len EQUAL _title_sha1s_len)
        message(FATAL_ERROR
            "NDS_TITLE_BANK_DIRS (${_title_dirs_len}) and "
            "NDS_TITLE_ROM_SHA1S (${_title_sha1s_len}) must be parallel "
            "lists of equal length")
    endif()
    list(APPEND TITLE_GROUP_DIRS ${NDS_TITLE_BANK_DIRS})
    list(APPEND TITLE_GROUP_SHA1S ${NDS_TITLE_ROM_SHA1S})
endif()

set(TITLE_BANK_BODIES)
set(TITLE_BANK_DISPATCH)
set(TITLE_BANK_SOURCES)
set(TITLE_GROUP_COUNT 0)
list(LENGTH TITLE_GROUP_DIRS TITLE_GROUP_COUNT)
if(TITLE_GROUP_COUNT GREATER 0)
    math(EXPR _title_last "${TITLE_GROUP_COUNT} - 1")
    foreach(_gi RANGE 0 ${_title_last})
        list(GET TITLE_GROUP_DIRS ${_gi} _group_dir)
        list(GET TITLE_GROUP_SHA1S ${_gi} _group_sha1)
        string(LENGTH "${_group_sha1}" _group_sha1_len)
        if(NOT _group_sha1_len EQUAL 40 OR _group_sha1 MATCHES "[^0-9a-f]")
            message(FATAL_ERROR
                "title bank group ${_gi}: ROM SHA-1 must be exactly 40 "
                "lowercase hex digits (got '${_group_sha1}')")
        endif()
        file(GLOB _group_bodies CONFIGURE_DEPENDS
            "${_group_dir}/*_[0-9][0-9].c")
        file(GLOB _group_dispatch CONFIGURE_DEPENDS
            "${_group_dir}/*_dispatch.c")
        list(SORT _group_bodies)
        list(SORT _group_dispatch)
        # Optional explicit registration priority. Runtime dispatch is
        # first-match-wins in registration order; the default order is this
        # alphabetical sort. A title may ship registration-order.txt in its
        # bank dir listing bank names (one per line, comments with #) that
        # must register FIRST, in the listed order; unlisted banks follow in
        # sorted order. Content validation still gates every row, so for
        # banks whose byte content differs this changes only which candidate
        # is CONSULTED first, never which code runs. It exists so a
        # whole-module bank (e.g. an ARM7 alias) can precede single-page
        # generation banks that would otherwise suppress its superblock
        # coalescing (see MPH, beads-0vo).
        set(_order_file "${_group_dir}/registration-order.txt")
        if(EXISTS "${_order_file}")
            file(STRINGS "${_order_file}" _order_names)
            set(_ordered)
            foreach(_name IN LISTS _order_names)
                string(STRIP "${_name}" _name)
                if(_name STREQUAL "" OR _name MATCHES "^#")
                    continue()
                endif()
                set(_want "${_group_dir}/${_name}_dispatch.c")
                list(FIND _group_dispatch "${_want}" _idx)
                if(_idx EQUAL -1)
                    message(FATAL_ERROR
                        "registration-order.txt names bank '${_name}' but "
                        "${_want} does not exist in the group")
                endif()
                list(APPEND _ordered "${_want}")
                list(REMOVE_ITEM _group_dispatch "${_want}")
            endforeach()
            list(INSERT _group_dispatch 0 ${_ordered})
        endif()
        if(NOT _group_bodies OR NOT _group_dispatch)
            message(FATAL_ERROR
                "title bank group ${_gi} (${_group_dir}) must contain "
                "generated bank body and dispatch sources")
        endif()
        set(TITLE_GROUP_${_gi}_SHA1 "${_group_sha1}")
        set(TITLE_GROUP_${_gi}_DISPATCH ${_group_dispatch})
        list(APPEND TITLE_BANK_BODIES ${_group_bodies})
        list(APPEND TITLE_BANK_DISPATCH ${_group_dispatch})
    endforeach()
    set(TITLE_BANK_SOURCES ${TITLE_BANK_BODIES} ${TITLE_BANK_DISPATCH})
endif()
set(NDS_PREBUILT_BANK_ARCHIVE "" CACHE FILEPATH
    "Developer reuse of an already validated bank archive with matching runtime ABI")
set(NDS_PREBUILT_BANK_ARCHIVE_SHA256 "" CACHE STRING
    "Required SHA256 of NDS_PREBUILT_BANK_ARCHIVE")
set(NDS_PREBUILT_BANK_PREWRITE_HEADER_SHA256 "" CACHE STRING
    "Runtime header SHA256 recorded by the offline-aware bank archive build")
if(NDS_PREBUILT_BANK_ARCHIVE)
    if(NDS_OFFLINE_ARM7 AND NDS_ARM9_DYNARMIC_ENABLED)
        file(SHA256 "${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t/runtime_arm.h" _prewrite_header_sha256)
        if(NOT NDS_PREBUILT_BANK_PREWRITE_HEADER_SHA256 STREQUAL _prewrite_header_sha256)
            message(FATAL_ERROR "Offline audio requires a bank build receipt matching the current prewrite runtime header")
        endif()
    endif()
    if(NOT EXISTS "${NDS_PREBUILT_BANK_ARCHIVE}" OR NOT NDS_PREBUILT_BANK_ARCHIVE_SHA256)
        message(FATAL_ERROR "Prebuilt bank archive requires an existing file and expected SHA256")
    endif()
    file(SHA256 "${NDS_PREBUILT_BANK_ARCHIVE}" _bank_archive_sha256)
    if(NOT _bank_archive_sha256 STREQUAL NDS_PREBUILT_BANK_ARCHIVE_SHA256)
        message(FATAL_ERROR "Prebuilt bank archive SHA256 mismatch")
    endif()
    # A changed generated-code/compiler profile must never share a save-state
    # identity merely because the framework Git revision stayed unchanged.
    string(SUBSTRING "${_bank_archive_sha256}" 0 16 _bank_profile)
    string(APPEND NDS_BUILD_VARIANT "-banks${_bank_profile}")
    add_library(nds_banks STATIC IMPORTED)
    set_target_properties(nds_banks PROPERTIES IMPORTED_LOCATION "${NDS_PREBUILT_BANK_ARCHIVE}")
    message(STATUS "Reusing bank archive ${_bank_archive_sha256}; release inventory checks remain required")
else()
set(NDS_RETAIL_BIOS_SOURCES)
if(NDS_RETAIL_BIOS_BANKS)
    list(APPEND NDS_RETAIL_BIOS_SOURCES
        ${GEN}/arm9_bios.c ${GEN}/arm9_bios_dispatch.c
        ${GEN}/arm7_bios.c ${GEN}/arm7_bios_dispatch.c)
endif()
add_library(nds_banks STATIC
    ${NDS_RETAIL_BIOS_SOURCES}
    ${GEN}/freebios_arm9.c
    ${GEN}/freebios_arm9_dispatch.c
    ${GEN}/freebios_arm7.c
    ${GEN}/freebios_arm7_dispatch.c
    ${FW_BANK_BODIES}
    ${FW_BANK_DISPATCH}
    ${SM64DS_BANK_SOURCES}
    ${TITLE_BANK_SOURCES})
ndsrecomp_limit_generated_compiles(nds_banks)
if(NDS_OFFLINE_ARM7 AND NDS_ARM9_DYNARMIC_ENABLED)
    target_compile_definitions(nds_banks PRIVATE NDS_OFFLINE_ARM7=1)
endif()
ndsrecomp_limit_link(nds_banks)
target_include_directories(nds_banks PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t
    ${NDS_ARM_RECOMP_INCLUDE_DIRS}
    ${NDS_SM64DS_BANK_DIR}
    ${TITLE_GROUP_DIRS})
endif()
set_source_files_properties(
    ${GEN}/arm9_bios.c ${GEN}/arm9_bios_dispatch.c
    ${GEN}/arm7_bios.c ${GEN}/arm7_bios_dispatch.c
    ${GEN}/freebios_arm9.c ${GEN}/freebios_arm9_dispatch.c
    ${GEN}/freebios_arm7.c ${GEN}/freebios_arm7_dispatch.c
    ${FW_BANK_BODIES}
    ${FW_BANK_DISPATCH}
    ${SM64DS_BANK_SOURCES}
    ${TITLE_BANK_SOURCES}
    PROPERTIES COMPILE_OPTIONS "-Wno-unused-variable;-Wno-unused-but-set-variable")
if(SM64DS_BANK_SOURCES AND NOT MSVC)
    # Game banks are on the hot path (the ARM7 runtime-RAM bank carries the
    # sound engine); boot correctness is gate-proven (G1/G2/G3), so compile
    # them optimized. -g0 keeps the large generated TUs cheap to link.
    set_source_files_properties(${SM64DS_BANK_SOURCES}
        PROPERTIES COMPILE_OPTIONS "-w;-O2;-g0")
endif()
if(TITLE_BANK_SOURCES AND NOT MSVC)
    set_source_files_properties(${TITLE_BANK_SOURCES}
        PROPERTIES COMPILE_OPTIONS "-w;-O2;-g0")
endif()

# Every immutable bank is CPU-specific even though both use one runtime ABI.
# Tell the C compiler which core owns each source so it can fold the emitted
# timing selection without changing generated C or the two-CPU scheduler.
set(ARM9_BANK_SOURCES ${GEN}/arm9_bios.c ${GEN}/arm9_bios_dispatch.c
    ${GEN}/freebios_arm9.c ${GEN}/freebios_arm9_dispatch.c)
set(ARM7_BANK_SOURCES ${GEN}/arm7_bios.c ${GEN}/arm7_bios_dispatch.c
    ${GEN}/freebios_arm7.c ${GEN}/freebios_arm7_dispatch.c)
set(SM64DS_ARM9_BANK_SOURCES)
set(SM64DS_HLE_PROFILE_SOURCES)
foreach(src IN LISTS FW_BANK_BODIES FW_BANK_DISPATCH)
    if(src MATCHES "/fw_arm9_")
        list(APPEND ARM9_BANK_SOURCES ${src})
    elseif(src MATCHES "/fw_arm7_")
        list(APPEND ARM7_BANK_SOURCES ${src})
    endif()
endforeach()
foreach(src IN LISTS SM64DS_BANK_SOURCES)
    if(src MATCHES "sm64ds_arm9_")
        list(APPEND ARM9_BANK_SOURCES ${src})
        list(APPEND SM64DS_ARM9_BANK_SOURCES ${src})
        if(src MATCHES "/sm64ds_arm9_([0-9][0-9]|dispatch)\\.c$")
            list(APPEND SM64DS_HLE_PROFILE_SOURCES ${src})
        endif()
    elseif(src MATCHES "sm64ds_arm7_")
        list(APPEND ARM7_BANK_SOURCES ${src})
    endif()
endforeach()
foreach(src IN LISTS TITLE_BANK_SOURCES)
    if(src MATCHES "([_/]|^)arm9_" OR src MATCHES "_arm9_")
        list(APPEND ARM9_BANK_SOURCES ${src})
    elseif(src MATCHES "([_/]|^)arm7_" OR src MATCHES "_arm7_")
        list(APPEND ARM7_BANK_SOURCES ${src})
    else()
        message(FATAL_ERROR
            "Cannot infer title-bank CPU from source name: ${src}. "
            "Include _arm9_ or _arm7_ in every bank name.")
    endif()
endforeach()
set_source_files_properties(${ARM9_BANK_SOURCES}
    PROPERTIES COMPILE_DEFINITIONS "NDS_STATIC_CPU=0")
set_source_files_properties(${ARM7_BANK_SOURCES}
    PROPERTIES COMPILE_DEFINITIONS "NDS_STATIC_CPU=1")

if(NDS_MKDS_PERFORMANCE)
    target_compile_definitions(execution_model_test PRIVATE NDS_MKDS_PERFORMANCE=1)
endif()
if(NDS_MPH_PERFORMANCE AND NDS_ARM9_DYNARMIC_ENABLED)
    target_compile_definitions(execution_model_test PRIVATE NDS_MPH_PERFORMANCE=1)
endif()
# The native adapter falls back to the faithful runtime, and never registers
# the rejected flat banks. Keep flat banks available for portable builds while
# avoiding a large unused native-build dependency.
if(NDS_MKDS_PERFORMANCE AND NOT NDS_ARM9_DYNARMIC_ENABLED)
    set(_perf_dispatch)
    set(_perf_sources)
    foreach(_bank mkds_perf_arm9 mkds_perf_arm9_itcm)
        set(_dispatch "${NDS_MKDS_PERFORMANCE_BANK_DIR}/${_bank}_dispatch.c")
        file(GLOB _bodies CONFIGURE_DEPENDS
            "${NDS_MKDS_PERFORMANCE_BANK_DIR}/${_bank}_[0-9][0-9].c")
        if(NOT EXISTS "${_dispatch}" OR NOT _bodies)
            message(FATAL_ERROR "Missing performance bank ${_bank}; generate with --flat-execution --validate-live-bytes")
        endif()
        file(READ "${_dispatch}" _dispatch_text)
        if(NOT _dispatch_text MATCHES "ndsrecomp-flat-aot-v3")
            message(FATAL_ERROR "Performance bank ${_bank} lacks flat-AOT identity")
        endif()
        list(APPEND _perf_dispatch "${_dispatch}")
        list(APPEND _perf_sources ${_bodies} "${_dispatch}")
    endforeach()
    add_library(nds_performance_banks STATIC ${_perf_sources})
    target_include_directories(nds_performance_banks PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t"
        ${NDS_ARM_RECOMP_INCLUDE_DIRS} "${NDS_MKDS_PERFORMANCE_BANK_DIR}")
    target_compile_definitions(nds_performance_banks PRIVATE NDS_STATIC_CPU=0)
    if(NOT MSVC)
        target_compile_options(nds_performance_banks PRIVATE -w -O2 -g0)
    endif()
    ndsrecomp_limit_generated_compiles(nds_performance_banks)
    ndsrecomp_limit_link(nds_performance_banks)
    set(_perf_identity "")
    foreach(_src IN LISTS _perf_sources)
        file(SHA256 "${_src}" _sha)
        string(APPEND _perf_identity "${_sha}")
    endforeach()
    string(SHA256 _perf_sha "${_perf_identity}")
    string(SUBSTRING "${_perf_sha}" 0 16 _perf_short)
    string(APPEND NDS_BUILD_VARIANT "-flat${_perf_short}")
endif()

if(NDS_ARM9_DYNARMIC_ENABLED)
    string(APPEND NDS_BUILD_VARIANT "-arm9-native-v2-timing2-nds-sdk-edc803ba-narrow-reads-v1")
    if(NDS_ARM9_OBSERVATION_SERVICE)
        string(APPEND NDS_BUILD_VARIANT "-observation-v1")
    endif()
    if(NDS_OFFLINE_ARM7)
        string(APPEND NDS_BUILD_VARIANT "-offline-arm7-v1")
    endif()
    if(NDS_WHOLE_ASSETS)
        string(APPEND NDS_BUILD_VARIANT "-whole-assets-v1")
    endif()
    if(NDS_NATIVE_PRECISE_WRITES)
        string(APPEND NDS_BUILD_VARIANT "-physical-write-publication-v1")
    endif()
    if(NDS_NATIVE_CONTROL)
        string(APPEND NDS_BUILD_VARIANT "-native-control-v1")
    endif()
    if(NDS_ARM7_NATIVE)
        string(APPEND NDS_BUILD_VARIANT "-arm7-native-v1-timing2")
    endif()
    if(NDS_MPH_PERFORMANCE)
        string(APPEND NDS_BUILD_VARIANT "-mph-native-services-v1")
    endif()
    if(NDS_NATIVE_PUBLISHED_STORES)
        file(SHA256 "${CMAKE_CURRENT_SOURCE_DIR}/cmake/dynarmic-published-stores.patch" _nds_store_patch_sha)
        string(SUBSTRING "${_nds_store_patch_sha}" 0 12 _nds_store_patch_short)
        string(APPEND NDS_BUILD_VARIANT "-published-stores${_nds_store_patch_short}")
    endif()
    if(NDS_MKDS_PERFORMANCE)
        file(SHA256 "${CMAKE_CURRENT_SOURCE_DIR}/src/mkds_native_preparation.inc" _nds_prepare_seed_sha)
        string(SUBSTRING "${_nds_prepare_seed_sha}" 0 12 _nds_prepare_seed_short)
        string(APPEND NDS_BUILD_VARIANT "-seed${_nds_prepare_seed_short}")
    endif()
endif()

# Build one registry translation unit from the configured dispatch filenames.
# This keeps game names and the number of overlay/runtime generations out of
# shared runner source. Every generated table is registered only after the
# exact configured ROM hash matches.
set(TITLE_BANK_REGISTRY
    "${CMAKE_CURRENT_BINARY_DIR}/title_bank_registry.cpp")
file(WRITE "${TITLE_BANK_REGISTRY}"
    "#include \"title_banks.h\"\n"
    "#include \"state.h\"\n"
    "#include \"execution_model.h\"\n"
    "#include <cstring>\n\n")
foreach(src IN LISTS _perf_dispatch)
    get_filename_component(_stem "${src}" NAME_WE)
    string(REGEX REPLACE "_dispatch$" "" _bank "${_stem}")
    file(APPEND "${TITLE_BANK_REGISTRY}"
        "extern \"C\" const DispatchEntry g_dispatch_${_bank}[];\n"
        "extern \"C\" const unsigned g_dispatch_${_bank}_len;\n")
endforeach()
foreach(src IN LISTS TITLE_BANK_DISPATCH)
    get_filename_component(dispatch_stem "${src}" NAME_WE)
    string(REGEX REPLACE "_dispatch$" "" bank "${dispatch_stem}")
    file(APPEND "${TITLE_BANK_REGISTRY}"
        "extern \"C\" const DispatchEntry g_dispatch_${bank}[];\n"
        "extern \"C\" const unsigned g_dispatch_${bank}_len;\n")
endforeach()
file(APPEND "${TITLE_BANK_REGISTRY}"
    "\nbool nds_register_configured_title_banks(const char* rom_sha1) {\n")
if(TITLE_BANK_DISPATCH)
    # One SHA-1 gate per configured bank group: only the group generated from
    # the exact inserted cartridge registers, so a multi-title runner never
    # selects another game's banks by address coincidence.
    # Groups accumulate rather than return on the first match. Several groups
    # may legitimately carry the SAME ROM SHA-1 -- that is how one cartridge
    # gets banks from more than one generated directory (e.g. the main image in
    # one, an ahead-of-time overlay bank in another, without regenerating or
    # polluting either tree). Returning on the first match silently dropped
    # every later group: its nds_register_dispatch call was emitted but sat
    # after an unconditional return, so the banks linked, the registry reported
    # success, and the rows were simply never in the dispatch list.
    file(APPEND "${TITLE_BANK_REGISTRY}"
        "    if (!rom_sha1) return false;\n"
        "    bool registered = false;\n")
    math(EXPR _title_last "${TITLE_GROUP_COUNT} - 1")
    foreach(_gi RANGE 0 ${_title_last})
        file(APPEND "${TITLE_BANK_REGISTRY}"
            "    if (std::strcmp(rom_sha1, "
            "\"${TITLE_GROUP_${_gi}_SHA1}\") == 0) {\n")
        if(NDS_MKDS_PERFORMANCE AND NOT NDS_ARM9_DYNARMIC_ENABLED AND TITLE_GROUP_${_gi}_SHA1 STREQUAL "691e00d9a5dd80b04f80cc7559503e8b06848785")
            file(APPEND "${TITLE_BANK_REGISTRY}" "        if (nds_performance_execution()) {\n")
            foreach(_bank mkds_perf_arm9 mkds_perf_arm9_itcm)
                file(APPEND "${TITLE_BANK_REGISTRY}"
                    "            nds_register_dispatch(NDS_ARM9, g_dispatch_${_bank}, g_dispatch_${_bank}_len, 0xFFFF0000u);\n")
            endforeach()
            file(APPEND "${TITLE_BANK_REGISTRY}" "        }\n")
        endif()
        foreach(src IN LISTS TITLE_GROUP_${_gi}_DISPATCH)
            get_filename_component(dispatch_stem "${src}" NAME_WE)
            string(REGEX REPLACE "_dispatch$" "" bank "${dispatch_stem}")
            if(bank MATCHES "(^|_)arm9($|_)")
                set(bank_cpu "NDS_ARM9")
                set(bank_mask "0xFFFF0000u")
            elseif(bank MATCHES "(^|_)arm7($|_)")
                set(bank_cpu "NDS_ARM7")
                set(bank_mask "0x00000000u")
            else()
                message(FATAL_ERROR
                    "Cannot infer title-bank CPU from dispatch name: ${bank}")
            endif()
            file(APPEND "${TITLE_BANK_REGISTRY}"
                "        nds_register_dispatch(${bank_cpu}, "
                "g_dispatch_${bank}, g_dispatch_${bank}_len, ${bank_mask});\n")
        endforeach()
        file(APPEND "${TITLE_BANK_REGISTRY}"
            "        registered = true;\n"
            "    }\n")
    endforeach()
    file(APPEND "${TITLE_BANK_REGISTRY}" "    return registered;\n")
else()
    file(APPEND "${TITLE_BANK_REGISTRY}"
        "    (void)rom_sha1;\n"
        "    return false;\n")
endif()
file(APPEND "${TITLE_BANK_REGISTRY}" "}\n")

# SHA-1 helper (reused from the recompiler support lib).
add_library(nds_support STATIC
    ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/support/sha1.cpp)
target_include_directories(nds_support PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/support)

# Vendored libslirp 4.8.0 (BSD-3-Clause), built via melonDS's own hand-written
# CMakeLists.txt (not upstream's meson.build, which wants real GLib2 -- see
# docs/adr-melonds-wifi-vendoring.md §9). That CMakeLists ships its own glib
# shim (glib/glib.c, not real GLib) and already wires ws2_32/iphlpapi on
# WIN32 internally, so no extra link setup is needed beyond depending on the
# `slirp` target it defines. cmake_minimum_required(VERSION 3.16) there is
# satisfied by this project's own C:\msys64\mingw64\bin\cmake.exe (4.2.2,
# verified by direct invocation, not assumed); __WIN32__ (which
# Net_Slirp.h/.cpp guard socket includes on) is defined by this mingw-w64
# installation's own g++ (verified via `g++ -dM -E -`, not assumed).
add_subdirectory(vendor/melonds/net/libslirp EXCLUDE_FROM_ALL)
if(NOT MSVC)
    # libslirp's own CMakeLists.txt does not set its own warning posture, so
    # it inherits this project's top-level -Wall -Wextra (add_compile_options
    # is directory-scoped and propagates into add_subdirectory'd targets).
    # Same "don't edit vendored code to satisfy our own warning flags"
    # rationale as the GPU3D/Wifi/net -w suppressions below, applied to a
    # separate CMake target instead of a source-file property since libslirp
    # builds as its own target (`slirp`), not as sources listed directly in
    # nds_runner.
    target_compile_options(slirp PRIVATE -w)
endif()


# The runner: runtime ABI + DS bus + CP15 + driver.
# The portable ARMv4T/v5TE core (decoders + IR + the Tier-3 interpreter).
add_library(nds_armv4t STATIC ${NDS_ARM_RECOMP_SOURCES})
add_library(nds_headroom STATIC src/headroom.cpp)
target_include_directories(nds_headroom PRIVATE src)
add_executable(headroom_cost_probe EXCLUDE_FROM_ALL tests/headroom_cost_probe.cpp)
target_include_directories(headroom_cost_probe PRIVATE src)
target_link_libraries(headroom_cost_probe PRIVATE nds_headroom)
if(NDS_CORE_IPO)
  set_property(TARGET headroom_cost_probe PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
endif()
target_link_libraries(nds_armv4t PUBLIC nds_headroom)
target_include_directories(nds_armv4t PUBLIC
    ${NDS_ARM_RECOMP_INCLUDE_DIRS})

set(NDS_RUNTIME_UI_THEME_SOURCE "")
if(EXISTS "${NDS_RECOMP_UI_ROOT}/src/common/launcher_theme_overrides.c")
    set(NDS_RUNTIME_UI_THEME_SOURCE
        "${NDS_RECOMP_UI_ROOT}/src/common/launcher_theme_overrides.c")
endif()
add_executable(nds_runner
    src/arm9_native.cpp
    src/path_audit.cpp
    src/runtime_arm.cpp
    src/execution_region.cpp
    src/execution_model.cpp
    # Out-of-line runtime_tick / runtime_should_yield / runtime_unwinding for
    # live shards published before those became header inlines. Must stay a
    # separate TU: it defines NDS_RUNTIME_ABI_SHIMS to suppress the inlines.
    src/runtime_abi_shims.cpp
    src/savestate.cpp
    src/savestate_slots.cpp
    src/live_overlay.cpp
    src/live_overlay_platform.cpp
    src/battery_save.cpp
    src/firmware_state.cpp
    src/generated_firmware.cpp
    src/firmware_user_settings.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../vendor/freebios/freebios_images.cpp
    src/bus.cpp
    src/guest_pages.cpp
    src/function_attention.cpp
    src/function_provider.cpp
    "${ARM_RECOMP_CORE_ROOT}/function/runner.cpp"
    src/cart_backup.cpp
    src/cp15.cpp
    src/direct_boot.cpp
    src/io.cpp
    src/wifi_net.cpp
    src/network_savestate_guard.cpp
    src/net/net_ring.cpp
    src/net/net_classify.cpp
    src/net/net_capture.cpp
    src/net/net_pcap.cpp
    src/net/net_sanitize.cpp
    src/net/net_replay.cpp
    src/net/wfc_provider.cpp
    src/spu.cpp
    src/vram.cpp
    src/gpu2d.cpp
    src/gpu3d.cpp
    src/title_patches.cpp
    src/tier3.cpp
    src/coverage_manifest.cpp
    src/diagnostics.cpp
    src/dispatch_timing.cpp
    src/emu_profile.cpp
    src/pc_profile.cpp
    src/host_prof_ring.cpp
    src/host_unwind_x64.cpp
    src/host_profile.cpp
    src/guest_job_profile.cpp
    src/host_info.cpp
    src/profile_report.cpp
    src/mod_runtime.cpp
    src/scheduler.cpp
    src/debug_server.cpp
    src/frontend_config.cpp
    src/relative_mouse_touch.cpp
    "${NDS_RECOMP_UI_ROOT}/src/common/recomp_runtime_ui.c"
    ${NDS_RUNTIME_UI_THEME_SOURCE}
    src/frontend.cpp
    src/cpu_render_handoff.cpp
    src/main.cpp
    src/firmware_boot.cpp
    src/runtime_exports.def
    "${TITLE_BANK_REGISTRY}"
    vendor/melonds/GPU3D.cpp
    vendor/melonds/GPU3D_Soft.cpp
    vendor/melonds/Savestate.cpp
    # Vendored melonDS Wifi device model + net glue (GPL-3.0-or-later),
    # tag 1.0rc commit e3fa6f4224e0d706df3ee262ae41cfb0deadc593, patched per
    # vendor/melonds/patches/ (WifiAP.cpp AP identity + net-ring hooks;
    # Wifi.cpp net-ring hooks; Net_Slirp.cpp non-blocking poll). Wired to
    # bus.cpp/scheduler.cpp via src/wifi_net.cpp, which is now the sole
    # Wi-Fi device model -- the hand-written src/wifi.cpp was retired.
    # Net_PCap.cpp is added below, gated behind NDS_ENABLE_PCAP_BACKEND.
    vendor/melonds/Wifi.cpp
    vendor/melonds/WifiAP.cpp
    vendor/melonds/net/Net.cpp
    vendor/melonds/net/PacketDispatcher.cpp
    vendor/melonds/net/Net_Slirp.cpp)
set_target_properties(nds_runner PROPERTIES ENABLE_EXPORTS ON)
include("${CMAKE_CURRENT_LIST_DIR}/../cmake/NdsMods.cmake")
ndsrecomp_link_mods(nds_runner)
set(NDS_AUDIT_MAIN_SHA "unavailable" CACHE STRING "Local origin/main at build time")
set(NDS_AUDIT_DECLARED_PIN "unavailable" CACHE STRING "Title-declared engine source pin")
set(NDS_AUDIT_MANIFEST_SHA256 "unavailable" CACHE STRING "Compiled title manifest identity")
target_compile_definitions(nds_runner PRIVATE
    NDS_AUDIT_MAIN_SHA="${NDS_AUDIT_MAIN_SHA}"
    NDS_AUDIT_DECLARED_PIN="${NDS_AUDIT_DECLARED_PIN}"
    NDS_AUDIT_MANIFEST_SHA256="${NDS_AUDIT_MANIFEST_SHA256}"
    NDS_DIAGNOSTIC_RINGS=$<BOOL:${NDS_DIAGNOSTIC_RINGS}>
    NDS_REVIEW_INTERFACE=$<BOOL:${NDS_REVIEW_INTERFACE}>
    NDS_STANDARD_REVIEW=$<BOOL:${NDS_STANDARD_REVIEW}>)
if(NDS_RUNTIME_TITLE)
    string(REPLACE "\\" "\\\\" runtime_title "${NDS_RUNTIME_TITLE}")
    string(REPLACE "\"" "\\\"" runtime_title "${runtime_title}")
    set_property(SOURCE src/frontend.cpp APPEND PROPERTY COMPILE_DEFINITIONS
        NDS_RUNTIME_TITLE="${runtime_title}")
endif()
if(NDS_RUNTIME_MENU_SELECT)
    set_property(SOURCE src/frontend.cpp APPEND PROPERTY COMPILE_DEFINITIONS NDS_RUNTIME_MENU_SELECT=1)
endif()
set(NDS_SINGLE_SCREEN_SOURCE "" CACHE FILEPATH "Optional title viewport hooks")
if(NDS_SINGLE_SCREEN_SOURCE)
    target_sources(nds_runner PRIVATE src/single_view.cpp "${NDS_SINGLE_SCREEN_SOURCE}")
    set_property(SOURCE src/main.cpp src/frontend.cpp src/gpu2d.cpp src/native_3d.cpp
        src/melonds_compute/CpuSurvivorHost.cpp APPEND PROPERTY COMPILE_DEFINITIONS NDS_SINGLE_SCREEN=1)
    set_property(SOURCE "${NDS_SINGLE_SCREEN_SOURCE}" APPEND PROPERTY INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/src")
endif()
if(NDS_STANDARD_REVIEW)
    target_sources(nds_runner PRIVATE src/standard_review.cpp)
    target_link_libraries(nds_runner PRIVATE recomp-diagnostics-core::review)
endif()
if(NDS_NATIVE_CPU AND NDS_ARM9_DYNARMIC_ENABLED)
    target_compile_definitions(nds_runner PRIVATE NDS_NATIVE_CPU=1
        NDS_NATIVE_ROM_SHA1="${NDS_TITLE_ROM_SHA1}")
endif()
if(NDS_RETAIL_BIOS_BANKS)
    target_compile_definitions(nds_runner PRIVATE NDS_RETAIL_BIOS_BANKS=1)
endif()
if(NDS_BUILD_PROFILE STREQUAL "qa-stop-on-miss")
    target_compile_definitions(nds_runner PRIVATE NDS_QA_STOP_ON_MISS=1)
endif()
if(NDS_3D_GEOMETRY STREQUAL "NATIVE")
    target_sources(nds_runner PRIVATE src/native_3d.cpp src/native_3d_raster.cpp)
    set_property(SOURCE src/io.cpp src/gpu3d.cpp src/arm9_native.cpp
        APPEND PROPERTY COMPILE_DEFINITIONS
        "$<$<STREQUAL:$<TARGET_PROPERTY:NAME>,nds_runner>:NDS_NATIVE_3D=1>")
endif()
if(NDS_MKDS_MODEL_IMPLEMENTATION STREQUAL "HLE")
    target_sources(nds_runner PRIVATE src/native_model.cpp src/hle_mkds_model.cpp)
    set_property(SOURCE src/hle_mkds.cpp src/gpu3d.cpp src/debug_server.cpp
        APPEND PROPERTY COMPILE_DEFINITIONS
        "$<$<STREQUAL:$<TARGET_PROPERTY:NAME>,nds_runner>:NDS_MKDS_MODEL_HLE=1>")
endif()
find_package(Threads REQUIRED)
target_link_libraries(nds_runner PRIVATE Threads::Threads)
if(NDS_MPH_MATH_IMPLEMENTATION STREQUAL "HLE")
    target_sources(nds_runner PRIVATE src/hle_mph_math.cpp)
    target_compile_definitions(nds_runner PRIVATE NDS_MPH_MATH_HLE=1)
endif()
message(STATUS "MPH math implementation: ${NDS_MPH_MATH_IMPLEMENTATION}")
if(NDS_MPH_SUBMIT_IMPLEMENTATION STREQUAL "HLE")
    target_sources(nds_runner PRIVATE src/hle_mph_submit.cpp)
    # Do not invalidate/recompile ROM-derived banks for a runner-only service.
    set_property(SOURCE src/main.cpp src/runtime_arm.cpp src/arm9_native.cpp src/debug_server.cpp src/io.cpp src/gpu3d.cpp
        APPEND PROPERTY COMPILE_DEFINITIONS
        "$<$<STREQUAL:$<TARGET_PROPERTY:NAME>,nds_runner>:NDS_MPH_SUBMIT_HLE=1>")
endif()
message(STATUS "MPH submit implementation: ${NDS_MPH_SUBMIT_IMPLEMENTATION}")
if(NDS_GX_COMMAND_CACHE OR NDS_MPH_SUBMIT_IMPLEMENTATION STREQUAL "HLE")
    # Shared device work; independent of any title-specific CPU replacement.
    set_property(SOURCE src/io.cpp src/gpu3d.cpp src/debug_server.cpp
        APPEND PROPERTY COMPILE_DEFINITIONS
        "$<$<STREQUAL:$<TARGET_PROPERTY:NAME>,nds_runner>:NDS_GX_COMMAND_CACHE=1>")
endif()
if(NDS_MKDS_IMPLEMENTATION STREQUAL "HLE")
    target_sources(nds_runner PRIVATE src/hle_mkds.cpp)
    target_compile_definitions(nds_runner PRIVATE NDS_MKDS_HLE=1
        NDS_MKDS_HLE_GROUP_MASK=${NDS_MKDS_HLE_GROUP_MASK})
    if(NDS_MKDS_STREAM_IMPLEMENTATION STREQUAL "HLE")
        target_sources(nds_runner PRIVATE src/hle_mkds_stream.cpp)
        target_compile_definitions(nds_runner PRIVATE NDS_MKDS_STREAM_HLE=1)
    endif()
    if(NDS_MKDS_CARD_PIO_IMPLEMENTATION STREQUAL "HLE")
        target_sources(nds_runner PRIVATE src/hle_mkds_card_pio.cpp)
        target_compile_definitions(nds_runner PRIVATE NDS_MKDS_PIO_HLE=1)
    endif()
endif()
message(STATUS "MKDS implementation: ${NDS_MKDS_IMPLEMENTATION}")
message(STATUS "MKDS card PIO implementation: ${NDS_MKDS_CARD_PIO_IMPLEMENTATION}")
# The ARM9 as one host function per guest function (function_provider.h): a
# directory that nds_recompile --emit-functions --nds-timing --prefix fn9 wrote.
# Empty: this runner has none, and the ARM9 runs as it did before there were any.
set(NDS_FUNCTION_NATIVE_DIR "" CACHE PATH "Generated guest functions of the ARM9")
option(NDS_FUNCTION_NATIVE_NO_MAP "The build wanted guest functions, but the image gave no usable map" OFF)
if(NDS_FUNCTION_NATIVE_DIR)
    file(READ "${NDS_FUNCTION_NATIVE_DIR}/fn9.json" _functions)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${NDS_FUNCTION_NATIVE_DIR}/fn9.json")
    string(JSON _bundle GET "${_functions}" bundle)
    string(JSON _count LENGTH "${_functions}" sources)
    math(EXPR _last "${_count} - 1")
    set(_function_sources)
    foreach(_k RANGE ${_last})
        string(JSON _name GET "${_functions}" sources ${_k})
        list(APPEND _function_sources "${NDS_FUNCTION_NATIVE_DIR}/${_name}")
    endforeach()
    # A library of its own, outside of IPO and PGO like the banks. No warnings:
    # generated code has unused labels and variables.
    add_library(nds_functions STATIC ${_function_sources})
    arm_recomp_core_function_options(_function_options)
    target_compile_options(nds_functions PRIVATE ${_function_options} $<$<NOT:$<C_COMPILER_ID:MSVC>>:-w;-O2;-g0>)
    target_compile_definitions(nds_functions PRIVATE "FN_CONSUMER_HEADER=\"function_consumer.h\"")
    target_include_directories(nds_functions PRIVATE src "${ARM_RECOMP_CORE_ROOT}/function")
    target_link_libraries(nds_runner PRIVATE nds_functions)
    set_property(SOURCE src/function_provider.cpp src/execution_model.cpp APPEND PROPERTY COMPILE_DEFINITIONS
        "$<$<STREQUAL:$<TARGET_PROPERTY:NAME>,nds_runner>:NDS_FUNCTION_NATIVE=1>"
        "$<$<STREQUAL:$<TARGET_PROPERTY:NAME>,nds_runner>:nds_function_bundle=${_bundle}>"
        "$<$<STREQUAL:$<TARGET_PROPERTY:NAME>,nds_runner>:NDS_FUNCTION_NATIVE_ROM_SHA1=\"${NDS_TITLE_ROM_SHA1}\">")
    message(STATUS "ndsrecomp: ${_count} files of guest functions for the ARM9")
elseif(NDS_FUNCTION_NATIVE_NO_MAP)
    set_property(SOURCE src/execution_model.cpp APPEND PROPERTY COMPILE_DEFINITIONS
        "$<$<STREQUAL:$<TARGET_PROPERTY:NAME>,nds_runner>:NDS_FUNCTION_NATIVE_NO_MAP=1>")
endif()
ndsrecomp_limit_link(nds_runner)
if(NDS_CORE_IPO)
    # Do not enable global IPO: imported banks, the native SDK and slirp keep
    # their existing object/archive identities. Exported runtime ABI stays on.
    foreach(_nds_core_target IN ITEMS nds_runner nds_armv4t nds_support nds_headroom)
        set_property(TARGET ${_nds_core_target} PROPERTY
            INTERPROCEDURAL_OPTIMIZATION TRUE)
        # The shared build chooses jobs by generated-unit/LTO memory cost.
        target_compile_options(${_nds_core_target} PRIVATE -flto=${NDS_CORE_IPO_JOBS})
    endforeach()
    target_link_options(nds_runner PRIVATE -flto=${NDS_CORE_IPO_JOBS})
endif()
if(NOT NDS_PGO_MODE STREQUAL "OFF")
    if(MSVC)
        message(FATAL_ERROR "NDS_PGO_MODE currently supports GCC/MinGW only")
    endif()
    if(NOT NDS_PGO_MODE STREQUAL "GENERATE" AND
       NOT NDS_PGO_MODE STREQUAL "USE")
        message(FATAL_ERROR "NDS_PGO_MODE must be OFF, GENERATE, or USE")
    endif()

    # A compiler cache must not stand between the profile data and the
    # optimized objects. ccache's handling of -fprofile-use inputs is not
    # something a release artifact should depend on, so PGO builds always
    # compile directly.
    # Only these objects consume profiles. Leave SDK/bank compiler caching
    # intact so switching phases never rebuilds unchanged generated code.
    set_property(TARGET nds_runner PROPERTY C_COMPILER_LAUNCHER "")
    set_property(TARGET nds_runner PROPERTY CXX_COMPILER_LAUNCHER "")

    # Deliberately no -fprofile-dir. On mingw-gcc 15.2 it mangles the object
    # directory into a nested path under the profile directory (prof/C~/Users/
    # .../objdir/x.gcda); for this tree's path depth gcc cannot create it and
    # reports "Cannot create directory ... Skip", writing no profile at all.
    # Verified empirically 2026-08-27. So profiles stay beside the object
    # files, which makes the build directory the profile store: the GENERATE
    # and USE phases MUST run in the same build directory. That is also the
    # cheap path, because PGO flags are private to nds_runner and switching
    # modes in place never recompiles a generated bank TU.
    #
    # gcc derives the profile name from the object file name, so the two
    # phases must also produce identically named objects. Reconfiguring one
    # build directory satisfies that automatically.

    if(NDS_PGO_MODE STREQUAL "GENERATE")
        # Instrument only runner-owned host code. Generated ARM banks and
        # portable support libraries remain byte-for-byte baseline objects,
        # so switching modes in place never recompiles a bank TU.
        # -fprofile-update=atomic is required: the runner counts from the
        # emulation, audio and presentation threads at once, and mingw-gcc's
        # non-atomic counters lose and corrupt updates under that.
        target_compile_options(nds_runner PRIVATE
            -fprofile-generate -fprofile-update=atomic)
        target_link_options(nds_runner PRIVATE -fprofile-generate)
        if(NDS_CORE_IPO)
            target_link_options(nds_runner PRIVATE -fprofile-update=atomic)
        endif()
    else()
        # -fprofile-use with no profile data present is not an error: gcc
        # warns under -Wmissing-profile and still exits 0, so an untrained
        # tree would quietly produce a binary with none of the optimization
        # the release is being labelled with. Verified empirically on
        # mingw-gcc 15.2. Refuse to configure instead.
        file(GLOB_RECURSE _nds_pgo_probe
            "${CMAKE_CURRENT_BINARY_DIR}/*.gcda")
        list(LENGTH _nds_pgo_probe _nds_pgo_count)
        if(_nds_pgo_count EQUAL 0)
            if(NDS_PGO_REQUIRE_PROFILE)
                message(FATAL_ERROR
                    "NDS_PGO_MODE=USE found no .gcda profile data under "
                    "${CMAKE_CURRENT_BINARY_DIR}. Configure this same build "
                    "directory with NDS_PGO_MODE=GENERATE, build it, run the "
                    "training route, then reconfigure with USE. Set "
                    "-DNDS_PGO_REQUIRE_PROFILE=OFF only to deliberately "
                    "accept an untrained binary.")
            endif()
            message(WARNING
                "NDS_PGO_MODE=USE with no profile data: this binary will not "
                "actually be profile-optimized")
        else()
            message(STATUS
                "ndsrecomp: PGO USE with ${_nds_pgo_count} profile file(s)")
        endif()
        # -fprofile-correction is required, not defensive: the runner updates
        # counters from the emulation, audio and presentation threads, and
        # mingw-gcc profile output under threads is inconsistent often enough
        # that gcc would otherwise reject the profile outright.
        # -Wmissing-profile keeps per-TU training gaps visible in the log
        # rather than silent.
        target_compile_options(nds_runner PRIVATE
            -fprofile-use -fprofile-correction -Wmissing-profile)
        if(NDS_PGO_PARTIAL_TRAINING)
            # The training routes cover attract, FMV and one adventure route.
            # Without this, every function they never reach - multiplayer,
            # wifi, the settings menus - is treated as cold and size-
            # optimized, so a narrow training set would pessimize everything
            # it did not visit.
            target_compile_options(nds_runner PRIVATE
                -fprofile-partial-training)
        endif()
        target_link_options(nds_runner PRIVATE -fprofile-use)
        if(NDS_CORE_IPO)
            # LTO performs optimization at link time too. Keep the selected
            # PGO policy there, including normal treatment of untrained code.
            target_link_options(nds_runner PRIVATE -fprofile-correction)
            if(NDS_PGO_PARTIAL_TRAINING)
                target_link_options(nds_runner PRIVATE -fprofile-partial-training)
            endif()
        endif()
    endif()
endif()
if(NDS_PROFILE_MEM_TIMING)
    # Keep the production memory-timing helper object unchanged. Only the
    # helper implementation and passive query command see the census define.
    set_property(SOURCE src/bus.cpp src/debug_server.cpp APPEND PROPERTY
        COMPILE_DEFINITIONS NDS_PROFILE_MEM_TIMING=1)
endif()
if(NDS_PROFILE_HLE_HEAT)
    # Only title ARM9 sources can contain the selected wrappers/descriptors.
    # Do not force the hundreds of unrelated firmware-bank TUs to rebuild for
    # a default-off profiling experiment.
    set_property(SOURCE ${SM64DS_HLE_PROFILE_SOURCES} APPEND PROPERTY
        COMPILE_DEFINITIONS NDS_PROFILE_HLE_HEAT=1)
    set_property(SOURCE src/main.cpp src/runtime_arm.cpp APPEND PROPERTY
        COMPILE_DEFINITIONS NDS_PROFILE_HLE_HEAT=1)
endif()
if(NDS_ENABLE_COMPUTE_RENDERER)
    if(NDS_ACCELERATED_RENDERER STREQUAL "OPENGL")
        target_sources(nds_runner PRIVATE vendor/melonds/GPU3D_OpenGL.cpp
            src/melonds_compute/CaptureReference.cpp
            src/melonds_compute/TextureUpscaleStub.cpp)
        target_compile_definitions(nds_runner PRIVATE NDS_USE_NATIVE_GL=1 OGLRENDERER_ENABLED=1)
    else()
        target_sources(nds_runner PRIVATE vendor/melonds/GPU3D_Compute.cpp
            src/melonds_compute/TextureUpscale.cpp)
    endif()
    target_sources(nds_runner PRIVATE
        vendor/melonds/GPU3D_Texcache.cpp
        vendor/melonds/GPU3D_TexcacheOpenGL.cpp
        src/melonds_compute/GPU_OpenGL.cpp
        src/melonds_compute/PlatformCompute.cpp
        src/melonds_compute/ComputeHost.cpp
        src/melonds_compute/CpuSurvivorHost.cpp
        $<$<BOOL:${NDS_ENABLE_VISUAL_REMIX}>:src/melonds_compute/RemixPass.cpp>
        src/melonds_compute/D3D11InteropTarget.cpp
        vendor/melonds/OpenGLSupport.cpp
        vendor/melonds/glad/glad.c
        vendor/melonds/xxhash/xxhash.c)
    target_compile_definitions(nds_runner PRIVATE
        NDS_HAVE_COMPUTE_RENDERER=1
        MELONDS_GL_HEADER="glad/glad.h")
else()
    target_sources(nds_runner PRIVATE
        src/melonds_compute/TextureUpscaleStub.cpp)
endif()
if(NDS_ENABLE_PCAP_BACKEND)
    # Net_PCap.cpp only needs <pcap/pcap.h> (the freely-distributable libpcap
    # public headers, BSD-licensed, vendored wholesale at vendor/melonds/net/
    # pcap/ -- same tree melonDS itself vendors) at compile time; the actual
    # wpcap.dll/Packet.dll is loaded at runtime via Platform::DynamicLibrary_*
    # (src/wifi_net.cpp), so there is no link-time Npcap/WinPcap SDK
    # dependency. Off by default: docs/adr-melonds-wifi-vendoring.md §2.
    target_sources(nds_runner PRIVATE vendor/melonds/net/Net_PCap.cpp)
    target_compile_definitions(nds_runner PRIVATE NDS_ENABLE_PCAP_BACKEND=1)
endif()
# beads-yjp.28: stamped into the coverage manifest so an ingested playthrough
# can be tied to the build whose static coverage it was measured against.
# beads-yjp.44: re-read at BUILD time, not configure time. The old
# execute_process froze the id at `cmake -B`, so every incremental build after
# that reported a stale commit -- a shipped v0.6.3 runner reported 12ee1b9
# while containing 8de5d86-only behaviour, which made its field diagnostics
# bundle lie about what code the player ran. The script writes the header only
# when the id actually changes, so an unchanged HEAD costs no recompile, and it
# still degrades to "unknown" with no git or outside a work tree.
set(NDS_BUILD_ID_HEADER "${CMAKE_CURRENT_BINARY_DIR}/generated/nds_build_id.h")
set(NDS_BUILD_ID_SCRIPT
    "${CMAKE_CURRENT_SOURCE_DIR}/../cmake/NdsBuildIdScript.cmake")
# Seed at configure time so the header exists before the first compile even if
# the custom target has not run yet.
execute_process(COMMAND "${CMAKE_COMMAND}"
    "-DNDS_SRC_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
    "-DNDS_OUT_FILE=${NDS_BUILD_ID_HEADER}"
    "-DNDS_VERSION_FILE=${CMAKE_CURRENT_SOURCE_DIR}/../VERSION"
    "-DNDS_TITLE_DIR=${NDS_TITLE_BANK_DIR}"
    "-DNDS_TITLE_VERSION=${NDS_TITLE_VERSION}"
    "-DNDS_BUILD_VARIANT=${NDS_BUILD_VARIANT}"
    -P "${NDS_BUILD_ID_SCRIPT}")
add_custom_target(nds_build_id ALL
    BYPRODUCTS "${NDS_BUILD_ID_HEADER}"
    COMMAND "${CMAKE_COMMAND}"
        "-DNDS_SRC_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
        "-DNDS_OUT_FILE=${NDS_BUILD_ID_HEADER}"
        "-DNDS_VERSION_FILE=${CMAKE_CURRENT_SOURCE_DIR}/../VERSION"
        "-DNDS_TITLE_DIR=${NDS_TITLE_BANK_DIR}"
        "-DNDS_TITLE_VERSION=${NDS_TITLE_VERSION}"
        "-DNDS_BUILD_VARIANT=${NDS_BUILD_VARIANT}"
        -P "${NDS_BUILD_ID_SCRIPT}"
    COMMENT "Stamping git HEAD into nds_build_id.h"
    VERBATIM)
add_dependencies(nds_runner nds_build_id)
target_compile_definitions(nds_runner PRIVATE
    NDS_QUALITY_PROFILE="${NDS_BUILD_PROFILE}"
    NDS_QUALITY_IPO="$<BOOL:${NDS_CORE_IPO}>"
    NDS_QUALITY_PGO="${NDS_PGO_MODE}"
    NDS_QUALITY_RINGS="$<BOOL:${NDS_DIAGNOSTIC_RINGS}>")

target_include_directories(nds_runner PRIVATE
    "${CMAKE_CURRENT_BINARY_DIR}/generated"   # nds_build_id.h (build-time)
    $<$<BOOL:${NDS_ENABLE_COMPUTE_RENDERER}>:${CMAKE_CURRENT_SOURCE_DIR}/src/melonds_compute>
    $<$<BOOL:${NDS_ENABLE_PCAP_BACKEND}>:${CMAKE_CURRENT_SOURCE_DIR}/vendor/melonds/net>
    src
    vendor/melonds                                     # vendored melonDS GPU3D + Wifi + shims (GPL-3.0-or-later)
    ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t   # runtime_arm.h
    ${NDS_ARM_RECOMP_INCLUDE_DIRS}                     # shared ARM core headers
    ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/support   # sha1.h
    ${CMAKE_CURRENT_SOURCE_DIR}/../vendor/freebios      # embedded FreeBIOS (BSD-2-Clause)
    "${NDS_RECOMP_UI_ROOT}/src"
    "${NDS_RECOMP_UI_ROOT}/src/common")
ndsrecomp_link_tomlpp(nds_runner)
if(NOT MSVC)
    # Unmodified upstream melonDS sources carry their own warning posture;
    # keep the runner's -Wall -Wextra signal clean without editing vendored
    # code.
    set_source_files_properties(
        vendor/melonds/GPU3D.cpp
        vendor/melonds/GPU3D_Soft.cpp
        vendor/melonds/Savestate.cpp
        vendor/melonds/Wifi.cpp
        vendor/melonds/WifiAP.cpp
        vendor/melonds/net/Net.cpp
        vendor/melonds/net/PacketDispatcher.cpp
        vendor/melonds/net/Net_Slirp.cpp
        PROPERTIES COMPILE_OPTIONS "-w")
    if(NDS_ENABLE_PCAP_BACKEND)
        set_source_files_properties(vendor/melonds/net/Net_PCap.cpp
            PROPERTIES COMPILE_OPTIONS "-w")
    endif()
    if(NDS_ENABLE_COMPUTE_RENDERER)
        set_source_files_properties(
            vendor/melonds/GPU3D_Compute.cpp
            vendor/melonds/GPU3D_Texcache.cpp
            vendor/melonds/GPU3D_TexcacheOpenGL.cpp
            vendor/melonds/OpenGLSupport.cpp
            vendor/melonds/glad/glad.c
            vendor/melonds/xxhash/xxhash.c
            PROPERTIES COMPILE_OPTIONS "-w")
    endif()
endif()
if(NDS_ENABLE_COMPUTE_RENDERER)
    if(MSVC)
        set_source_files_properties(vendor/melonds/OpenGLSupport.cpp
            PROPERTIES COMPILE_OPTIONS
            "/FI${CMAKE_CURRENT_SOURCE_DIR}/src/melonds_compute/PlatformCompute.h")
    else()
        set_source_files_properties(vendor/melonds/OpenGLSupport.cpp
            PROPERTIES COMPILE_OPTIONS
            "-w;-include;${CMAKE_CURRENT_SOURCE_DIR}/src/melonds_compute/PlatformCompute.h")
    endif()
endif()
target_link_libraries(nds_runner PRIVATE nds_banks nds_support nds_armv4t slirp)
if(NDS_PLATFORM_EXTENSION_SOURCES)
    if(NDS_OFFLINE_ARM7)
        message(FATAL_ERROR "A platform extension answers for the ARM7; NDS_OFFLINE_ARM7 does too")
    endif()
    target_sources(nds_runner PRIVATE src/platform_extension.cpp src/offline_arm7_sound.cpp
        ${NDS_PLATFORM_EXTENSION_SOURCES})
    target_include_directories(nds_runner PRIVATE ${NDS_PLATFORM_EXTENSION_INCLUDE_DIRS})
    target_compile_definitions(nds_runner PRIVATE NDS_PLATFORM_EXTENSION=1)
endif()
if(NDS_MKDS_PERFORMANCE)
    if(TARGET nds_performance_banks)
        target_link_libraries(nds_runner PRIVATE nds_performance_banks)
    endif()
    target_compile_definitions(nds_runner PRIVATE NDS_MKDS_PERFORMANCE=1)
endif()
if(NDS_ARM9_DYNARMIC_ENABLED)
    if(NDS_WHOLE_ASSETS)
        if(NOT NDS_OFFLINE_ARM7)
            message(FATAL_ERROR "Whole asset services require the qualified offline profile")
        endif()
        target_sources(nds_runner PRIVATE src/native_asset_data.cpp src/whole_asset_service.cpp
            src/hle_mkds_assets.cpp src/hle_mph_assets.cpp)
        target_compile_definitions(nds_runner PRIVATE NDS_WHOLE_ASSETS=1)
    endif()
    if(NDS_OFFLINE_ARM7)
        if(NOT NDS_ARM9_OBSERVATION_SERVICE OR NOT NDS_3D_GEOMETRY STREQUAL "NATIVE")
            message(FATAL_ERROR "Offline driver services require native geometry and ARM9 observation services")
        endif()
        target_sources(nds_runner PRIVATE src/offline_arm7.cpp src/offline_arm7_sound.cpp src/offline_arm7_card.cpp)
        target_compile_definitions(nds_runner PRIVATE NDS_OFFLINE_ARM7=1)
    endif()
    if(NDS_MPH_PERFORMANCE)
        target_compile_definitions(nds_runner PRIVATE NDS_MPH_PERFORMANCE=1)
    endif()
    target_compile_definitions(nds_runner PRIVATE NDS_ARM9_DYNARMIC=1)
    if(NDS_ARM9_OBSERVATION_SERVICE)
        set_property(SOURCE src/arm9_native.cpp src/execution_model.cpp APPEND PROPERTY COMPILE_DEFINITIONS
            "$<$<STREQUAL:$<TARGET_PROPERTY:NAME>,nds_runner>:NDS_ARM9_OBSERVATION_SERVICE=1>")
    endif()
    if(NDS_NATIVE_PRECISE_WRITES)
        set_property(SOURCE src/arm9_native.cpp APPEND PROPERTY COMPILE_DEFINITIONS NDS_NATIVE_PRECISE_WRITES=1)
    endif()
    if(NDS_NATIVE_CONTROL)
        set_property(SOURCE src/arm9_native.cpp src/execution_model.cpp APPEND PROPERTY COMPILE_DEFINITIONS NDS_NATIVE_CONTROL=1)
    endif()
    if(NDS_ARM7_NATIVE)
        set_property(SOURCE src/arm9_native.cpp src/execution_model.cpp APPEND PROPERTY COMPILE_DEFINITIONS NDS_ARM7_NATIVE=1)
    endif()
    target_include_directories(nds_runner PRIVATE ${Boost_INCLUDE_DIR} ${Boost_INCLUDE_DIRS})
    target_link_libraries(nds_runner PRIVATE dynarmic merry::mcl)
    add_executable(native_code_watch_test tests/native_code_watch_test.cpp)
    target_include_directories(native_code_watch_test PRIVATE src ${Boost_INCLUDE_DIR} ${Boost_INCLUDE_DIRS})
    target_link_libraries(native_code_watch_test PRIVATE dynarmic merry::mcl)
    add_test(NAME native_code_watch_test COMMAND native_code_watch_test)
    add_executable(arm9_native_probe tests/arm9_dynarmic_probe.cpp)
    if(NDS_NATIVE_PRECISE_WRITES)
        target_compile_definitions(arm9_native_probe PRIVATE NDS_NATIVE_PRECISE_WRITES=1)
    endif()
    if(NDS_NATIVE_CONTROL)
        target_compile_definitions(arm9_native_probe PRIVATE NDS_NATIVE_CONTROL=1)
    endif()
    target_include_directories(arm9_native_probe PRIVATE ${NDS_ARM_RECOMP_INCLUDE_DIRS} ${Boost_INCLUDE_DIR} ${Boost_INCLUDE_DIRS})
    target_link_libraries(arm9_native_probe PRIVATE dynarmic merry::mcl nds_armv4t)
    if(NDS_NATIVE_PUBLISHED_STORES)
        add_executable(native_published_store_probe tests/native_published_store_probe.cpp)
        target_include_directories(native_published_store_probe PRIVATE
            ${NDS_ARM_RECOMP_INCLUDE_DIRS} ${Boost_INCLUDE_DIR} ${Boost_INCLUDE_DIRS})
        target_link_libraries(native_published_store_probe PRIVATE dynarmic merry::mcl nds_armv4t)
        add_test(NAME native_published_store_probe COMMAND native_published_store_probe)
        set_tests_properties(native_published_store_probe PROPERTIES TIMEOUT 30)
    endif()
    add_test(NAME arm9_native_probe COMMAND arm9_native_probe)
    set_tests_properties(arm9_native_probe PROPERTIES TIMEOUT 30)
    if(NDS_ARM7_NATIVE)
        add_executable(arm7_native_probe tests/arm9_dynarmic_probe.cpp)
        target_compile_definitions(arm7_native_probe PRIVATE NDS_ARM7_NATIVE=1)
        if(NDS_NATIVE_PRECISE_WRITES)
            target_compile_definitions(arm7_native_probe PRIVATE NDS_NATIVE_PRECISE_WRITES=1)
        endif()
        if(NDS_NATIVE_CONTROL)
            target_compile_definitions(arm7_native_probe PRIVATE NDS_NATIVE_CONTROL=1)
        endif()
        target_include_directories(arm7_native_probe PRIVATE ${NDS_ARM_RECOMP_INCLUDE_DIRS} ${Boost_INCLUDE_DIR} ${Boost_INCLUDE_DIRS})
        target_link_libraries(arm7_native_probe PRIVATE dynarmic merry::mcl nds_armv4t)
        add_test(NAME arm7_native_probe COMMAND arm7_native_probe)
        set_tests_properties(arm7_native_probe PROPERTIES TIMEOUT 30)
    endif()
endif()
if(NDS_BOOTSTRAP_FIRMWARE)
    target_compile_definitions(nds_runner PRIVATE NDS_BOOTSTRAP_FIRMWARE=1)
elseif(EXISTS "${GEN}/fw_arm9_calibration_save_dispatch.c")
    # The seven core captures are enough for an authentic reset-to-menu/game
    # boot.  Interaction-specific captures are optional and are registered
    # only when the complete extended set has been generated locally.
    target_compile_definitions(nds_runner PRIVATE NDS_HAVE_FW_EXTENDED_BANKS=1)
endif()
if(SM64DS_BANK_SOURCES)
    target_compile_definitions(nds_runner PRIVATE NDS_HAVE_SM64DS_BANKS=1)
    if(EXISTS "${NDS_SM64DS_BANK_DIR}/sm64ds_arm7_ram_dispatch.c")
        target_compile_definitions(nds_runner PRIVATE
            NDS_HAVE_SM64DS_RAM_BANKS=1)
    endif()
    if(EXISTS "${NDS_SM64DS_BANK_DIR}/sm64ds_arm9_ram_dispatch.c")
        target_compile_definitions(nds_runner PRIVATE
            NDS_HAVE_SM64DS_ARM9_RAM_BANKS=1)
    endif()
    if(EXISTS "${NDS_SM64DS_BANK_DIR}/sm64ds_arm9_ram_gameplay_dispatch.c")
        target_compile_definitions(nds_runner PRIVATE
            NDS_HAVE_SM64DS_ARM9_GAMEPLAY_RAM_BANKS=1)
    endif()
endif()

# SDL is a host-only presentation layer. SDL3 is the default runtime frontend;
# SDL2 and a no-frontend headless build are explicit compatibility choices.
if(NDS_SDL_BACKEND STREQUAL "SDL3")
    find_package(SDL3 CONFIG REQUIRED)
    if(NOT TARGET SDL3::SDL3)
        message(FATAL_ERROR "NDS_SDL_BACKEND=SDL3 requires target SDL3::SDL3")
    endif()
    target_compile_definitions(nds_runner PRIVATE
        NDS_HAVE_SDL3=1
        NDS_SDL_BACKEND_NAME="SDL3")
    target_link_libraries(nds_runner PRIVATE SDL3::SDL3)
elseif(NDS_SDL_BACKEND STREQUAL "SDL2")
    find_package(SDL2 CONFIG REQUIRED)
    if(NOT TARGET SDL2::SDL2)
        message(FATAL_ERROR "NDS_SDL_BACKEND=SDL2 requires target SDL2::SDL2")
    endif()
    target_compile_definitions(nds_runner PRIVATE
        NDS_HAVE_SDL2=1
        NDS_SDL_BACKEND_NAME="SDL2")
    target_link_libraries(nds_runner PRIVATE SDL2::SDL2)
elseif(NDS_SDL_BACKEND STREQUAL "NONE")
    target_compile_definitions(nds_runner PRIVATE NDS_SDL_BACKEND_NAME="NONE")
else()
    message(FATAL_ERROR "NDS_SDL_BACKEND must be SDL3, SDL2, or NONE")
endif()
if(NDS_ENABLE_COMPUTE_RENDERER AND NDS_SDL_BACKEND STREQUAL "NONE")
    message(FATAL_ERROR "NDS_ENABLE_COMPUTE_RENDERER requires NDS_SDL_BACKEND=SDL3 or SDL2")
endif()
if(CMAKE_DL_LIBS)
    target_link_libraries(nds_runner PRIVATE ${CMAKE_DL_LIBS})
endif()
if(WIN32)
    target_link_libraries(nds_runner PRIVATE ws2_32)
    if(NDS_ENABLE_PCAP_BACKEND)
        target_link_libraries(nds_runner PRIVATE iphlpapi)
    endif()
endif()

# The dual-CPU boot nests deeply enough to exhaust the 8 MB main-thread stack
# macOS gives a process by default, faulting in ___chkstk_darwin before the
# firmware hands off. Linux's 8 MB soft limit is raisable per-shell; the macOS
# main thread size is fixed at link time, so ask for it here.
if(APPLE)
    target_link_options(nds_runner PRIVATE -Wl,-stack_size,0x4000000)
endif()

if(NDS_LEAN_DIAGNOSTICS)
    target_compile_definitions(nds_runner PRIVATE NDS_LEAN_DIAGNOSTICS=1)
endif()
if(NDS_TIER3_CANONICAL_STATE)
    target_compile_definitions(nds_runner PRIVATE NDS_TIER3_CANONICAL_STATE=1)
endif()
if(NDS_CAPTURE_VIEW_REUSE)
    target_compile_definitions(nds_runner PRIVATE NDS_CAPTURE_VIEW_REUSE=1)
endif()

find_package(Python3 COMPONENTS Interpreter QUIET)

add_executable(physical_write_test tests/physical_write_test.cpp)
target_include_directories(physical_write_test PRIVATE src
    ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t ${NDS_ARM_RECOMP_INCLUDE_DIRS})
add_test(NAME physical_write_test COMMAND physical_write_test)

add_executable(cpu_render_handoff_test tests/cpu_render_handoff_test.cpp src/cpu_render_handoff.cpp)
target_include_directories(cpu_render_handoff_test PRIVATE src)
target_link_libraries(cpu_render_handoff_test PRIVATE Threads::Threads)
add_test(NAME cpu_render_handoff_test COMMAND cpu_render_handoff_test)

  add_executable(frontend_config_test
      tests/frontend_config_test.cpp
      src/frontend_config.cpp)
target_include_directories(frontend_config_test PRIVATE src)
ndsrecomp_link_tomlpp(frontend_config_test)
  add_test(NAME frontend_config_test COMMAND frontend_config_test)

  add_executable(screen_layout_test tests/screen_layout_test.cpp)
  target_include_directories(screen_layout_test PRIVATE src)
  add_test(NAME screen_layout_test COMMAND screen_layout_test)
  add_executable(presentation_geometry_test tests/presentation_geometry_test.cpp)
  target_include_directories(presentation_geometry_test PRIVATE src)
  add_test(NAME presentation_geometry_test COMMAND presentation_geometry_test)

  add_executable(wfc_provider_test
      tests/wfc_provider_test.cpp
      src/net/wfc_provider.cpp)
  target_include_directories(wfc_provider_test PRIVATE src)
  add_test(NAME wfc_provider_test COMMAND wfc_provider_test)

  add_executable(net_ring_test
      tests/net_ring_test.cpp
      src/net/net_ring.cpp)
  target_include_directories(net_ring_test PRIVATE
      src
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t
      ${NDS_ARM_RECOMP_INCLUDE_DIRS})
  add_test(NAME net_ring_test COMMAND net_ring_test)

  add_executable(relative_mouse_touch_test
      tests/relative_mouse_touch_test.cpp
      src/relative_mouse_touch.cpp)
  target_include_directories(relative_mouse_touch_test PRIVATE src)
  add_test(NAME relative_mouse_touch_test COMMAND relative_mouse_touch_test)

  add_executable(title_patches_test
      tests/title_patches_test.cpp
      src/title_patches.cpp)
  target_include_directories(title_patches_test PRIVATE
      src
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t
      ${CMAKE_CURRENT_SOURCE_DIR}/../external/arm-recomp-core/common)
  add_test(NAME title_patches_test COMMAND title_patches_test)

  add_executable(hle_mph_math_test
      tests/hle_mph_math_test.cpp
      src/hle_mph_math.cpp)
  target_compile_definitions(hle_mph_math_test PRIVATE NDS_RUNTIME_ABI_SHIMS=1)
  target_include_directories(hle_mph_math_test PRIVATE
      src
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t
      ${NDS_ARM_RECOMP_INCLUDE_DIRS})
  target_link_libraries(hle_mph_math_test PRIVATE nds_support nds_armv4t)
  add_test(NAME hle_mph_math_test COMMAND hle_mph_math_test)

  add_executable(hle_mph_submit_test tests/hle_mph_submit_test.cpp src/hle_mph_submit.cpp)
  target_compile_definitions(hle_mph_submit_test PRIVATE NDS_RUNTIME_ABI_SHIMS=1)
  target_include_directories(hle_mph_submit_test PRIVATE src
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t ${NDS_ARM_RECOMP_INCLUDE_DIRS})
  target_link_libraries(hle_mph_submit_test PRIVATE nds_support)
  add_test(NAME hle_mph_submit_test COMMAND hle_mph_submit_test)

  add_executable(gx_command_batch_test tests/gx_command_batch_test.cpp
      vendor/melonds/GPU3D.cpp vendor/melonds/GPU3D_Soft.cpp vendor/melonds/Savestate.cpp)
  target_include_directories(gx_command_batch_test PRIVATE vendor/melonds)
  add_test(NAME gx_command_batch_test COMMAND gx_command_batch_test)

  if(NDS_BUILD_NATIVE_GL_TESTS AND NDS_ENABLE_COMPUTE_RENDERER AND NDS_SDL_BACKEND STREQUAL "SDL3")
    add_executable(native_gl_test tests/native_gl_test.cpp
        src/melonds_compute/CaptureReference.cpp src/melonds_compute/GPU_OpenGL.cpp
        src/melonds_compute/PlatformCompute.cpp vendor/melonds/GPU3D.cpp
        vendor/melonds/GPU3D_Soft.cpp vendor/melonds/Savestate.cpp
        vendor/melonds/GPU3D_OpenGL.cpp vendor/melonds/OpenGLSupport.cpp
        vendor/melonds/glad/glad.c)
    target_include_directories(native_gl_test PRIVATE vendor/melonds src/melonds_compute)
    target_compile_definitions(native_gl_test PRIVATE OGLRENDERER_ENABLED=1 MELONDS_GL_HEADER="glad/glad.h" NDS_NATIVE_GL_DEPTH_BARRIER_TEST=1)
    if(NDS_CAPTURE_VIEW_REUSE)
        target_compile_definitions(native_gl_test PRIVATE NDS_CAPTURE_VIEW_REUSE=1)
    endif()
    target_link_libraries(native_gl_test PRIVATE SDL3::SDL3)
    add_test(NAME native_gl_test COMMAND native_gl_test)
    set_tests_properties(native_gl_test PROPERTIES SKIP_RETURN_CODE 77)

    add_executable(compute_capture_first_test tests/compute_capture_first_test.cpp
        src/melonds_compute/GPU_OpenGL.cpp src/melonds_compute/PlatformCompute.cpp
        src/melonds_compute/TextureUpscaleStub.cpp vendor/melonds/GPU3D.cpp
        vendor/melonds/GPU3D_Soft.cpp vendor/melonds/Savestate.cpp
        vendor/melonds/GPU3D_Compute.cpp vendor/melonds/GPU3D_Texcache.cpp
        vendor/melonds/GPU3D_TexcacheOpenGL.cpp vendor/melonds/OpenGLSupport.cpp
        vendor/melonds/glad/glad.c vendor/melonds/xxhash/xxhash.c)
    target_include_directories(compute_capture_first_test PRIVATE vendor/melonds src/melonds_compute)
    target_compile_definitions(compute_capture_first_test PRIVATE MELONDS_GL_HEADER="glad/glad.h")
    target_link_libraries(compute_capture_first_test PRIVATE SDL3::SDL3)
    add_test(NAME compute_capture_first_test COMMAND compute_capture_first_test)
    set_tests_properties(compute_capture_first_test PROPERTIES SKIP_RETURN_CODE 77)

    add_executable(frontend_window_pair_test tests/frontend_window_pair_test.cpp)
    target_include_directories(frontend_window_pair_test PRIVATE src)
    target_compile_definitions(frontend_window_pair_test PRIVATE NDS_HAVE_SDL3=1)
    target_link_libraries(frontend_window_pair_test PRIVATE SDL3::SDL3)
    add_test(NAME frontend_window_pair_test COMMAND frontend_window_pair_test)
    set_tests_properties(frontend_window_pair_test PROPERTIES SKIP_RETURN_CODE 77)

    add_executable(compute_dispatch_test tests/compute_dispatch_test.cpp vendor/melonds/glad/glad.c)
    target_include_directories(compute_dispatch_test PRIVATE vendor/melonds)
    target_link_libraries(compute_dispatch_test PRIVATE SDL3::SDL3)
    add_test(NAME compute_dispatch_test COMMAND compute_dispatch_test)
    set_tests_properties(compute_dispatch_test PROPERTIES SKIP_RETURN_CODE 77)
  endif()

  add_executable(hle_mkds_test tests/hle_mkds_test.cpp src/hle_mkds.cpp)
  target_compile_definitions(hle_mkds_test PRIVATE NDS_RUNTIME_ABI_SHIMS=1)
  target_include_directories(hle_mkds_test PRIVATE src
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t ${NDS_ARM_RECOMP_INCLUDE_DIRS})
  target_link_libraries(hle_mkds_test PRIVATE nds_support)
  add_test(NAME hle_mkds_test COMMAND hle_mkds_test)
  add_executable(hle_mkds_model_test tests/hle_mkds_model_test.cpp
      src/hle_mkds_model.cpp src/native_model.cpp src/native_3d.cpp)
  target_compile_definitions(hle_mkds_model_test PRIVATE NDS_RUNTIME_ABI_SHIMS=1)
  target_include_directories(hle_mkds_model_test PRIVATE src
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t ${NDS_ARM_RECOMP_INCLUDE_DIRS})
  target_link_libraries(hle_mkds_model_test PRIVATE nds_support)
  add_test(NAME hle_mkds_model_test COMMAND hle_mkds_model_test)

  add_executable(native_asset_data_test tests/native_asset_data_test.cpp src/native_asset_data.cpp)
  target_include_directories(native_asset_data_test PRIVATE src)
  add_test(NAME native_asset_data_test COMMAND native_asset_data_test)

  add_executable(hle_mkds_stream_test tests/hle_mkds_stream_test.cpp src/hle_mkds_stream.cpp
      src/hle_mkds_card_pio.cpp)
  target_compile_definitions(hle_mkds_stream_test PRIVATE NDS_RUNTIME_ABI_SHIMS=1)
  target_include_directories(hle_mkds_stream_test PRIVATE src
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t ${NDS_ARM_RECOMP_INCLUDE_DIRS})
  target_link_libraries(hle_mkds_stream_test PRIVATE nds_support nds_armv4t)
  add_test(NAME hle_mkds_stream_test COMMAND hle_mkds_stream_test)


  add_executable(frontend_bindings_test tests/frontend_bindings_test.cpp)
  target_include_directories(frontend_bindings_test PRIVATE src)
  add_test(NAME frontend_bindings_test COMMAND frontend_bindings_test)

  # Always-on host CPU sampler (host_profile.h). Three things are gated here:
  # the sample ring's residency/eviction/tear rules, the leaf histogram, and --
  # the one that actually needs proving -- the x64 .pdata/.xdata unwinder, both
  # against a synthetic table the test builds itself AND against the OS's own
  # RtlCaptureStackBackTrace over real compiler-generated prologues.
  add_executable(guest_job_profile_test
      tests/guest_job_profile_test.cpp src/guest_job_profile.cpp)
  target_include_directories(guest_job_profile_test PRIVATE src)
  add_test(NAME guest_job_profile_test COMMAND guest_job_profile_test)

  add_executable(host_prof_test
      tests/host_prof_test.cpp
      src/host_prof_ring.cpp
      src/host_unwind_x64.cpp
      src/host_profile.cpp)
  target_include_directories(host_prof_test PRIVATE src)
  if(WIN32)
    # beads-yjp.70: a scratch DLL with REAL toolchain-emitted unwind data, so
    # the test can load it, walk it, FreeLibrary it, and then drive both
    # sampler-side reads at its unmapped range. A module that vanishes out from
    # under the module map used to fault the sampler and kill the process
    # silently (no SEH in a MinGW build); this is the gate on that.
    add_library(host_prof_probe_dll MODULE tests/host_prof_probe_dll.c)
    set_target_properties(host_prof_probe_dll PROPERTIES
        PREFIX "" OUTPUT_NAME "host_prof_probe")
    add_dependencies(host_prof_test host_prof_probe_dll)
    target_compile_definitions(host_prof_test PRIVATE
        "NDS_HOST_PROF_PROBE_DLL=\"$<TARGET_FILE:host_prof_probe_dll>\"")
  endif()
  add_test(NAME host_prof_test COMMAND host_prof_test)

  add_executable(battery_save_test
      tests/battery_save_test.cpp
      src/battery_save.cpp)
  target_include_directories(battery_save_test PRIVATE src)
  add_test(NAME battery_save_test COMMAND battery_save_test)

  add_executable(firmware_state_test
      tests/firmware_state_test.cpp
      src/firmware_state.cpp
      src/battery_save.cpp)
  target_include_directories(firmware_state_test PRIVATE src)
  add_test(NAME firmware_state_test COMMAND firmware_state_test)

  # A focused real-IO fixture; section GC avoids linking unrelated devices.
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    add_executable(io_spi_savestate_test tests/io_spi_savestate_test.cpp)
    target_include_directories(io_spi_savestate_test PRIVATE src vendor/melonds
        ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t
        ${NDS_ARM_RECOMP_INCLUDE_DIRS})
    target_compile_options(io_spi_savestate_test PRIVATE -ffunction-sections -fdata-sections)
    target_link_options(io_spi_savestate_test PRIVATE -Wl,--gc-sections)
    add_test(NAME io_spi_savestate_test COMMAND io_spi_savestate_test)
    add_executable(io_slice_test tests/io_slice_test.cpp
        src/emu_profile.cpp src/dispatch_timing.cpp src/cart_backup.cpp)
    target_include_directories(io_slice_test PRIVATE src vendor/melonds
        ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t
        ${NDS_ARM_RECOMP_INCLUDE_DIRS})
    target_compile_options(io_slice_test PRIVATE -ffunction-sections -fdata-sections)
    target_link_options(io_slice_test PRIVATE -Wl,--gc-sections)
    add_test(NAME io_slice_test COMMAND io_slice_test)
  endif()

  add_executable(savestate_test
      tests/savestate_test.cpp
      tests/savestate_test_stubs.cpp
      src/savestate.cpp
      src/bus.cpp
      src/guest_pages.cpp
      src/function_attention.cpp
      src/cp15.cpp
      src/scheduler.cpp
      src/spu.cpp
      src/runtime_arm.cpp
      src/dispatch_timing.cpp
      src/emu_profile.cpp
      # scheduler_run_round() samples both cores' parked PCs into the always-on
      # histogram, whose table lives in this translation unit.
      src/pc_profile.cpp)
  target_include_directories(savestate_test PRIVATE
      src
      vendor/melonds
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t
      ${NDS_ARM_RECOMP_INCLUDE_DIRS}
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/support)
  ndsrecomp_link_tomlpp(savestate_test)
  target_link_libraries(savestate_test PRIVATE nds_armv4t nds_support)
  add_test(NAME savestate_test COMMAND savestate_test)

  add_executable(spu_savestate_test tests/spu_savestate_test.cpp
      src/spu.cpp src/emu_profile.cpp src/dispatch_timing.cpp)
  target_link_libraries(spu_savestate_test PRIVATE nds_headroom)
  target_include_directories(spu_savestate_test PRIVATE src vendor/melonds
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t
      ${NDS_ARM_RECOMP_INCLUDE_DIRS})
  add_test(NAME spu_savestate_test COMMAND spu_savestate_test)

  # Bit-exactness rail for the fused timed-access fast path (yjp.70 ph2 B):
  # sweeps every region boundary / width / seq / CPU / CP15 configuration
  # asserting the inline path == the retained reference implementations.
  # Same link set as savestate_test: the real bus + CP15 + runtime, device
  # calls stubbed.
  add_executable(mem_timing_test
      tests/mem_timing_test.cpp
      tests/savestate_test_stubs.cpp
      src/savestate.cpp
      src/bus.cpp
      src/guest_pages.cpp
      src/function_attention.cpp
      src/cp15.cpp
      src/scheduler.cpp
      src/spu.cpp
      src/runtime_arm.cpp
      src/dispatch_timing.cpp
      src/emu_profile.cpp
      src/pc_profile.cpp)
  target_include_directories(mem_timing_test PRIVATE
      src
      vendor/melonds
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t
      ${NDS_ARM_RECOMP_INCLUDE_DIRS}
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/support)
  ndsrecomp_link_tomlpp(mem_timing_test)
  target_link_libraries(mem_timing_test PRIVATE nds_armv4t nds_support)
  add_test(NAME mem_timing_test COMMAND mem_timing_test)
  add_test(NAME native_ram_transactions_test COMMAND mem_timing_test --native-ram-only)
  add_test(NAME native_store_pages_test COMMAND mem_timing_test --native-store-pages-only)

  # The same runtime with the opt-in settings of platform_extension.h.
  get_target_property(_platform_fixture_sources mem_timing_test SOURCES)
  list(REMOVE_ITEM _platform_fixture_sources tests/mem_timing_test.cpp)
  get_target_property(_platform_fixture_includes mem_timing_test INCLUDE_DIRECTORIES)
  add_executable(platform_windows_test tests/platform_windows_test.cpp ${_platform_fixture_sources})
  target_include_directories(platform_windows_test PRIVATE ${_platform_fixture_includes})
  target_compile_definitions(platform_windows_test PRIVATE NDS_BANKED_WRAM=24 NDS_ARM9_CLOCK_SHIFT=2)
  ndsrecomp_link_tomlpp(platform_windows_test)
  target_link_libraries(platform_windows_test PRIVATE nds_armv4t nds_support)
  add_test(NAME platform_windows_test COMMAND platform_windows_test)

  # scheduler_run_until and its callers: the same runtime with the DS settings.
  add_executable(scheduler_until_test tests/scheduler_until_test.cpp ${_platform_fixture_sources})
  target_include_directories(scheduler_until_test PRIVATE ${_platform_fixture_includes})
  ndsrecomp_link_tomlpp(scheduler_until_test)
  target_link_libraries(scheduler_until_test PRIVATE nds_armv4t nds_support)
  add_test(NAME scheduler_until_test COMMAND scheduler_until_test)

  add_executable(exception_entry_test tests/exception_entry_test.cpp ${_platform_fixture_sources})
  target_include_directories(exception_entry_test PRIVATE ${_platform_fixture_includes})
  ndsrecomp_link_tomlpp(exception_entry_test)
  target_link_libraries(exception_entry_test PRIVATE nds_armv4t nds_support)
  add_test(NAME exception_entry_test COMMAND exception_entry_test)

  add_executable(function_attention_test tests/function_attention_test.cpp ${_platform_fixture_sources})
  target_include_directories(function_attention_test PRIVATE ${_platform_fixture_includes})
  target_compile_definitions(function_attention_test PRIVATE NDS_TEST_OWN_CPU_EVENTS=1)
  ndsrecomp_link_tomlpp(function_attention_test)
  target_link_libraries(function_attention_test PRIVATE nds_armv4t nds_support)
  add_test(NAME function_attention_test COMMAND function_attention_test)

  # The provider and the real scheduler, bus and exception entry, on small guest
  # programs.
  arm_recomp_core_function_sources(_function_emitter)
  add_executable(function_program_emit tests/function_program/emit.cpp ${_function_emitter})
  target_include_directories(function_program_emit PRIVATE
      "${ARM_RECOMP_CORE_ROOT}/function" ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/support)
  target_link_libraries(function_program_emit PRIVATE nds_armv4t)
  set(_function_program "${CMAKE_CURRENT_BINARY_DIR}/function_program")
  set(_function_program_sources)
  foreach(_prefix fnt32 fnt1)
    foreach(_part 000 001 002 003 004 table)
      list(APPEND _function_program_sources "${_function_program}/${_prefix}_${_part}.c")
    endforeach()
  endforeach()
  add_custom_command(OUTPUT ${_function_program_sources}
      COMMAND ${CMAKE_COMMAND} -E make_directory "${_function_program}"
      COMMAND function_program_emit "${_function_program}"
      DEPENDS function_program_emit VERBATIM)
  arm_recomp_core_function_options(_function_options)
  set_source_files_properties(${_function_program_sources} PROPERTIES
      COMPILE_OPTIONS "${_function_options}"
      COMPILE_DEFINITIONS "FN_CONSUMER_HEADER=\"function_consumer.h\"")
  add_executable(function_provider_test tests/function_provider_test.cpp src/function_provider.cpp
      "${ARM_RECOMP_CORE_ROOT}/function/runner.cpp" ${_function_program_sources} ${_platform_fixture_sources})
  target_include_directories(function_provider_test PRIVATE tests ${_platform_fixture_includes}
      "${ARM_RECOMP_CORE_ROOT}/function")
  target_compile_definitions(function_provider_test PRIVATE NDS_TEST_OWN_CPU_EVENTS=1 NDS_TEST_OWN_DEVICES=1)
  ndsrecomp_link_tomlpp(function_provider_test)
  target_link_libraries(function_provider_test PRIVATE nds_armv4t nds_support)
  add_test(NAME function_provider_test COMMAND function_provider_test)

  # The tables also as a build with the offline ARM7 services, whose stores are
  # never inline.
  foreach(_variant guest_pages_test guest_pages_offline_test code_notices_test)
    string(REPLACE "_offline" "" _source ${_variant})
    add_executable(${_variant} tests/${_source}.cpp ${_platform_fixture_sources})
    target_include_directories(${_variant} PRIVATE ${_platform_fixture_includes})
    ndsrecomp_link_tomlpp(${_variant})
    target_link_libraries(${_variant} PRIVATE nds_armv4t nds_support)
    add_test(NAME ${_variant} COMMAND ${_variant})
  endforeach()
  target_compile_definitions(guest_pages_offline_test PRIVATE NDS_OFFLINE_ARM7=1)

  if(NDS_ARM9_DYNARMIC_ENABLED AND NDS_ARM7_NATIVE)
    # The real JIT on both CPUs, on the same runtime.
    foreach(_variant native_protected_pages_test native_cpu_executor_test)
      add_executable(${_variant} tests/${_variant}.cpp tests/native_jit_test_stubs.cpp
          src/arm9_native.cpp src/execution_model.cpp ${_platform_fixture_sources})
      target_include_directories(${_variant} PRIVATE ${_platform_fixture_includes}
          ${Boost_INCLUDE_DIR} ${Boost_INCLUDE_DIRS})
      target_compile_definitions(${_variant} PRIVATE
          NDS_ARM9_DYNARMIC=1 NDS_NATIVE_CPU=1 NDS_NATIVE_ROM_SHA1="" NDS_TEST_REAL_EXECUTION_MODEL=1)
      ndsrecomp_link_tomlpp(${_variant})
      target_link_libraries(${_variant} PRIVATE dynarmic merry::mcl nds_armv4t nds_support)
      add_test(NAME ${_variant} COMMAND ${_variant})
      set_tests_properties(${_variant} PROPERTIES TIMEOUT 60)
    endforeach()
  endif()

  # Same real runtime/bus/CP15/scheduler as the timing fixture; real Tier3 and
  # controlled device events. The driver compares OFF/ON full transcripts.
  get_target_property(_tier3_fixture_sources mem_timing_test SOURCES)
  list(REMOVE_ITEM _tier3_fixture_sources tests/mem_timing_test.cpp)
  add_executable(tier3_state_test tests/tier3_state_test.cpp src/tier3.cpp
      ${_tier3_fixture_sources})
  get_target_property(_tier3_fixture_includes mem_timing_test INCLUDE_DIRECTORIES)
  target_include_directories(tier3_state_test PRIVATE ${_tier3_fixture_includes})
  target_compile_definitions(tier3_state_test PRIVATE
      NDS_BUILD_TIER3_STATE_TEST=1 NDS_TIER3_CANONICAL_STATE=1)
  ndsrecomp_link_tomlpp(tier3_state_test)
  target_link_libraries(tier3_state_test PRIVATE nds_armv4t nds_support)
  add_test(NAME tier3_state_test COMMAND ${CMAKE_COMMAND}
      -DTEST_EXE=$<TARGET_FILE:tier3_state_test>
      -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/compare_tier3_state.cmake)

  add_executable(savestate_slots_test
      tests/savestate_slots_test.cpp
      src/savestate_slots.cpp)
  target_include_directories(savestate_slots_test PRIVATE
      src
      vendor/melonds
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t
      ${NDS_ARM_RECOMP_INCLUDE_DIRS})
  add_test(NAME savestate_slots_test COMMAND savestate_slots_test)

  add_executable(network_savestate_guard_test
      tests/network_savestate_guard_test.cpp
      src/network_savestate_guard.cpp)
  target_include_directories(network_savestate_guard_test PRIVATE src)
  add_test(NAME network_savestate_guard_test
           COMMAND network_savestate_guard_test)

  add_executable(spu_capture_wrap_test tests/spu_capture_wrap_test.cpp
      src/spu.cpp src/emu_profile.cpp src/dispatch_timing.cpp)
  target_link_libraries(spu_capture_wrap_test PRIVATE nds_headroom)
  target_include_directories(spu_capture_wrap_test PRIVATE src vendor/melonds
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t
      ${NDS_ARM_RECOMP_INCLUDE_DIRS})
  add_test(NAME spu_capture_wrap_test COMMAND spu_capture_wrap_test)

  add_executable(video_savestate_test
      tests/video_savestate_test.cpp
      tests/video_savestate_test_stubs.cpp
      src/vram.cpp
      src/gpu2d.cpp
      src/gpu3d.cpp
      src/dispatch_timing.cpp
      src/emu_profile.cpp
      # The worker threads in these units register themselves with the
      # always-on host CPU sampler (host_profile.h), so the sampler's own
      # units come along.
      src/host_profile.cpp
      src/host_prof_ring.cpp
      src/host_unwind_x64.cpp
      vendor/melonds/GPU3D.cpp
      vendor/melonds/GPU3D_Soft.cpp
      vendor/melonds/Savestate.cpp)
  target_include_directories(video_savestate_test PRIVATE
      src
      vendor/melonds
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t
      ${NDS_ARM_RECOMP_INCLUDE_DIRS})
  target_compile_definitions(video_savestate_test PRIVATE
      NDS_BUILD_VIDEO_SAVESTATE_TEST=1)
  add_test(NAME video_savestate_test COMMAND video_savestate_test)
  target_link_libraries(video_savestate_test PRIVATE nds_headroom)
  set_tests_properties(video_savestate_test PROPERTIES TIMEOUT 20)
  add_executable(arm9_native_poll_test tests/arm9_native_poll_test.cpp)
  target_include_directories(arm9_native_poll_test PRIVATE src)
  target_link_libraries(arm9_native_poll_test PRIVATE nds_armv4t)
  add_test(NAME arm9_native_poll_test COMMAND arm9_native_poll_test)

  # Shared by the DS services and any platform extension, so always tested.
  add_executable(offline_sound_test tests/offline_sound_test.cpp
      src/offline_arm7_sound.cpp src/spu.cpp)
  target_link_libraries(offline_sound_test PRIVATE nds_headroom)
  target_include_directories(offline_sound_test PRIVATE src
      "${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t" ${NDS_ARM_RECOMP_INCLUDE_DIRS})
  add_test(NAME offline_sound_test COMMAND offline_sound_test)
  set_tests_properties(offline_sound_test PROPERTIES TIMEOUT 20)
  get_target_property(_native_raster_fixture video_savestate_test SOURCES)
  list(REMOVE_ITEM _native_raster_fixture tests/video_savestate_test.cpp)
  add_executable(native_3d_raster_test tests/native_3d_raster_test.cpp
      src/native_3d.cpp src/native_3d_raster.cpp ${_native_raster_fixture})
  target_link_libraries(native_3d_raster_test PRIVATE nds_headroom)
  get_target_property(_native_raster_includes video_savestate_test INCLUDE_DIRECTORIES)
  target_include_directories(native_3d_raster_test PRIVATE ${_native_raster_includes})
  target_compile_definitions(native_3d_raster_test PRIVATE NDS_BUILD_VIDEO_SAVESTATE_TEST=1)
  add_test(NAME native_3d_raster_test COMMAND native_3d_raster_test)
  # Exercise the build-selected production bridge, not just the standalone
  # geometry service or the reference-only video fixture.
  add_executable(native_3d_bridge_test tests/native_3d_bridge_test.cpp
      src/native_3d.cpp src/native_3d_raster.cpp ${_native_raster_fixture})
  target_include_directories(native_3d_bridge_test PRIVATE ${_native_raster_includes})
  target_compile_definitions(native_3d_bridge_test PRIVATE
      NDS_BUILD_VIDEO_SAVESTATE_TEST=1 NDS_NATIVE_3D=1)
  target_link_libraries(native_3d_bridge_test PRIVATE nds_headroom)
  add_test(NAME native_3d_bridge_test COMMAND native_3d_bridge_test)
  set_tests_properties(native_3d_bridge_test PROPERTIES TIMEOUT 20)

  # AUXSPI backup-chip protocol: pins the write-enable latch's lifetime across
  # chip-select transfers, which is what silently dropped every cartridge save.
  add_executable(cart_backup_test
      tests/cart_backup_test.cpp
      src/cart_backup.cpp)
  target_include_directories(cart_backup_test PRIVATE src)
  add_test(NAME cart_backup_test COMMAND cart_backup_test)

  # Direct boot has no LLE run to be checked against from the inside, so the
  # sequence is pinned here against melonDS's SetupDirectBoot instead.
  add_executable(direct_boot_test
      tests/direct_boot_test.cpp
      src/direct_boot.cpp)
  target_include_directories(direct_boot_test PRIVATE src)
  add_test(NAME direct_boot_test COMMAND direct_boot_test)

  # Generated firmware is pinned against melonDS Firmware(0); with an output
  # path argument it writes the image so the oracle byte-diff can be re-run
  # (ndsref firmware_dump produces the golden bytes).
  add_executable(generated_firmware_test
      tests/generated_firmware_test.cpp
      src/generated_firmware.cpp)
  target_include_directories(generated_firmware_test PRIVATE src)
  add_test(NAME generated_firmware_test COMMAND generated_firmware_test)

  # Wiimmfi M8: format round-trip, corruption/truncation detection, and
  # sanitizer determinism -- pure host-side logic with zero melonDS/
  # emulator dependency, so this links only the three net/* sources it
  # actually needs (matching frontend_config_test's minimal-link style).
  # In-memory firmware user-settings patches (touch calibration, startup
  # mode, per-instance MAC, player name). Pure byte/CRC logic with no
  # emulator dependency, so it links one source, matching
  # frontend_config_test's minimal-link style.
  add_executable(firmware_user_settings_test
      tests/firmware_user_settings_test.cpp
      src/firmware_user_settings.cpp
      src/generated_firmware.cpp)
  target_include_directories(firmware_user_settings_test PRIVATE src)
  add_test(NAME firmware_user_settings_test
           COMMAND firmware_user_settings_test)

  add_executable(net_capture_test
      tests/net_capture_test.cpp
      src/net/net_capture.cpp
      src/net/net_pcap.cpp
      src/net/net_sanitize.cpp)
  target_include_directories(net_capture_test PRIVATE src)
  add_test(NAME net_capture_test COMMAND net_capture_test)

  add_executable(live_overlay_preflight_test
      tests/live_overlay_preflight_test.cpp
      src/live_overlay.cpp
      src/live_overlay_platform.cpp
      # live_overlay_poll() opens an NDS_EMU_OVERLAY region, whose accumulators
      # and tick calibration live in these two translation units.
      src/emu_profile.cpp
      src/dispatch_timing.cpp
      # The worker threads in these units register themselves with the
      # always-on host CPU sampler (host_profile.h), so the sampler's own
      # units come along.
      src/host_profile.cpp
      src/host_prof_ring.cpp
      src/host_unwind_x64.cpp)
  target_include_directories(live_overlay_preflight_test PRIVATE
      src
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t
      ${NDS_ARM_RECOMP_INCLUDE_DIRS})
  set_target_properties(live_overlay_preflight_test PROPERTIES ENABLE_EXPORTS ON)
  if(WIN32)
    # beads-yjp.68: the codegen-gate test builds a REAL shard DLL that binds to
    # this executable's runner data symbols, exactly as a field shard binds to
    # nds_runner.exe through src/runtime_exports.def. Same mechanism, smaller
    # surface: an explicit .def names the exports, --out-implib names the
    # import library the shard links against. ENABLE_EXPORTS alone produces
    # neither under MinGW.
    target_link_options(live_overlay_preflight_test PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/live_overlay_preflight_exports.def"
        "-Wl,--out-implib,${CMAKE_CURRENT_BINARY_DIR}/liblive_overlay_preflight_test.dll.a")
    set_property(TARGET live_overlay_preflight_test APPEND PROPERTY
        LINK_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/live_overlay_preflight_exports.def")
  endif()
  if(CMAKE_DL_LIBS)
    target_link_libraries(live_overlay_preflight_test PRIVATE ${CMAKE_DL_LIBS})
  endif()
  add_test(NAME live_overlay_preflight_test
           COMMAND live_overlay_preflight_test)

  add_executable(live_overlay_platform_test
      tests/live_overlay_platform_test.cpp
      src/live_overlay_platform.cpp)
  target_include_directories(live_overlay_platform_test PRIVATE src)
  add_test(NAME live_overlay_platform_test COMMAND live_overlay_platform_test)

  add_executable(dispatch_lookup_test
      tests/dispatch_lookup_test.cpp)
  target_include_directories(dispatch_lookup_test PRIVATE
      src
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t
      ${NDS_ARM_RECOMP_INCLUDE_DIRS})
  add_test(NAME dispatch_lookup_test COMMAND dispatch_lookup_test)

  # beads-yjp.70 phase 2A: the emitted inline code-fetch cost must equal
  # runtime_code_cycles() exactly. Links the real bus/cp15 units (with the
  # savestate test's device stubs) so it pins the runtime, not a model.
  add_executable(code_cycles_fold_test
      tests/code_cycles_fold_test.cpp
      tests/savestate_test_stubs.cpp
      src/savestate.cpp
      src/bus.cpp
      src/guest_pages.cpp
      src/function_attention.cpp
      src/cp15.cpp
      src/scheduler.cpp
      src/spu.cpp
      src/runtime_arm.cpp
      src/dispatch_timing.cpp
      src/emu_profile.cpp
      src/pc_profile.cpp)
  target_include_directories(code_cycles_fold_test PRIVATE
      src
      vendor/melonds
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t
      ${NDS_ARM_RECOMP_INCLUDE_DIRS}
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/support)
  ndsrecomp_link_tomlpp(code_cycles_fold_test)
  target_link_libraries(code_cycles_fold_test PRIVATE nds_armv4t nds_support)
  add_test(NAME code_cycles_fold_test COMMAND code_cycles_fold_test)

  add_executable(gpu2d_window_test
      tests/gpu2d_window_test.cpp
      # The test #includes src/gpu2d.cpp wholesale, so it inherits the
      # NDS_EMU_RASTER2D region in nds_gpu2d_render_scanline and needs the
      # accumulators and tick calibration those two units define.
      src/emu_profile.cpp
      src/dispatch_timing.cpp
      # The worker threads in these units register themselves with the
      # always-on host CPU sampler (host_profile.h), so the sampler's own
      # units come along.
      src/host_profile.cpp
      src/host_prof_ring.cpp
      src/host_unwind_x64.cpp)
  target_include_directories(gpu2d_window_test PRIVATE
      src
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t
      ${NDS_ARM_RECOMP_INCLUDE_DIRS})
  add_test(NAME gpu2d_window_test COMMAND gpu2d_window_test)

  if(NDS_BUILD_NATIVE_GL_TESTS AND NDS_ENABLE_COMPUTE_RENDERER AND NDS_SDL_BACKEND STREQUAL "SDL3")
    add_executable(gpu2d_direct_gl_test tests/gpu2d_direct_gl_test.cpp
        src/emu_profile.cpp src/dispatch_timing.cpp src/host_profile.cpp
        src/host_prof_ring.cpp src/host_unwind_x64.cpp vendor/melonds/glad/glad.c)
    target_include_directories(gpu2d_direct_gl_test PRIVATE src vendor/melonds
        ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t ${NDS_ARM_RECOMP_INCLUDE_DIRS})
    target_link_libraries(gpu2d_direct_gl_test PRIVATE SDL3::SDL3)
    add_test(NAME gpu2d_direct_gl_test COMMAND gpu2d_direct_gl_test)
    set_tests_properties(gpu2d_direct_gl_test PROPERTIES SKIP_RETURN_CODE 77)
  endif()

  if(Python3_Interpreter_FOUND)
    if(NDS_ARM9_DYNARMIC_ENABLED)
      add_test(NAME dynarmic_register_selection_test
          COMMAND "${Python3_EXECUTABLE}"
              "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_dynarmic_register_allocation.py"
              --sdk "${NDS_ARM9_DYNARMIC_ROOT}" --cxx "${CMAKE_CXX_COMPILER}"
              --compiler-id "${CMAKE_CXX_COMPILER_ID}"
              --out "${CMAKE_CURRENT_BINARY_DIR}/register-selection-test")
    endif()
    # The deadline-bounded per-instruction machinery has no value anyone can
    # assert; its correctness is a set of structural properties (fast path
    # present and slice-bounded, every re-arm site zeroing it, faithful path
    # still selectable, no divergent shard semantics). Each is one named
    # assertion in the test.
    add_test(
        NAME machinery_perf_guards_test
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_machinery_perf_guards.py")
    # beads-yjp.54: the emu-time partition's value is WHERE its regions sit,
    # not any value it computes. Deleting one region still builds, still runs,
    # and silently folds that cost back into an enclosing bucket.
    add_test(
        NAME emu_attrib_guards_test
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_emu_attrib_guards.py")
    # beads-yjp.48: WHEN a halted core's clock may stop is a shape property of
    # scheduler_run_round(), not a value. Shortening a halted ARM7's catch-up
    # target to its own next timer overflow still built, still booted, still
    # matched every frame hash -- and reddened all eight G1 firmware scenarios
    # with an SPU mismatch 0.15 s downstream of the real defect.
    add_test(
        NAME scheduler_halt_fidelity_test
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_scheduler_halt_fidelity.py")
    add_test(
        NAME savestate_frontend_guards_test
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_savestate_frontend_guards.py")
    # Two runners may share one live-overlay cache directory, so the shard
    # index read-modify-write has to survive concurrent writers.
    add_test(
        NAME live_index_lock_test
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/live_index_lock_test.py"
                --work "${CMAKE_CURRENT_BINARY_DIR}/live-index-lock-work")
    # beads-yjp.51: the pending-work queue is what makes a player's backlog
    # converge across runs and across sessions. Its format is schema-versioned
    # and must tolerate every corruption, its order must be hottest-first by
    # execution weight, and it must survive a hard kill of the writer.
    add_test(
        NAME live_queue_persist_test
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/live_queue_persist_test.py")
    # The shard wrapper's static_cpu must follow -DNDS_STATIC_CPU, which is
    # what the runner cross-checks against the bank's metadata CPU.
    add_test(
        NAME live_shard_wrapper_test
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/live_shard_wrapper_test.py"
                --gcc "${CMAKE_C_COMPILER}"
                --work "${CMAKE_CURRENT_BINARY_DIR}/live-shard-wrapper-work")
    # beads-yjp.68: the producer-codegen load gate. A shard built at
    # kCodegenVersion-1 must be refused OUTRIGHT and moved into the cache's
    # quarantine subtree; one built at kCodegenVersion must pass the gate.
    # Both halves are driven through the real loader (prepare_bank_dll) with
    # real DLLs, because that is the only code path a cached shard can take.
    add_test(
        NAME live_shard_codegen_gate_test
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/live_shard_codegen_gate_test.py"
                --cc "${CMAKE_C_COMPILER}"
                --runner-test "$<TARGET_FILE:live_overlay_preflight_test>"
                --implib-dir "${CMAKE_CURRENT_BINARY_DIR}"
                --codegen-identity-header
                "${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/src/codegen_identity.h"
                --work "${CMAKE_CURRENT_BINARY_DIR}/live-shard-codegen-gate-work")
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
      add_test(
          NAME live_overlay_linux_loader_test
          COMMAND "${Python3_EXECUTABLE}"
                  "${CMAKE_CURRENT_SOURCE_DIR}/tests/live_overlay_linux_loader_test.py"
                  --cc "${CMAKE_C_COMPILER}"
                  --runner-test "$<TARGET_FILE:live_overlay_preflight_test>"
                  --work "${CMAKE_CURRENT_BINARY_DIR}/live-overlay-linux-loader-work")
      add_test(
          NAME live_overlay_linux_process_test
          COMMAND "$<TARGET_FILE:live_overlay_preflight_test>"
                  --spawn-command
                  "${CMAKE_CURRENT_BINARY_DIR}/live-overlay-linux-process-work")
    endif()
    add_test(
        NAME m7_collect_two_instance_evidence_test
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/../tools/test_collect_two_instance_evidence.py")
    # beads-yjp.55: the coverage ingest could only ever promote the TARGET of
    # an interpreted transfer, which the finder had already discovered. The
    # code still being interpreted lives in the holes between compiled
    # functions and is recorded only in the root map. Promoting one seed per
    # interpreted span is what reaches it -- and it must stay exactly ONE, per
    # span and per mode, or the finder chops each body at every extra seed.
    add_test(
        NAME coverage_span_promotion_test
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/../tools/test_coverage_span_promotion.py")
    add_test(
        NAME coverage_generation_identity_test
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/../tools/test_coverage_generation_identity.py")
    add_test(
        NAME live_compile_owner_test
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/live_compile_owner_test.py")
  endif()

# Optional, off by default. See docs/VISUAL_REMIX.md.
include("${CMAKE_CURRENT_LIST_DIR}/../cmake/NdsVisualRemix.cmake")

add_executable(shared_input_event_test tests/shared_input_event_test.cpp)
target_include_directories(shared_input_event_test PRIVATE src)
target_link_libraries(shared_input_event_test PRIVATE recomp-input::core)
add_test(NAME shared_input_event_test COMMAND shared_input_event_test)
