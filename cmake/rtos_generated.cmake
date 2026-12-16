# SPDX-License-Identifier: MIT
# Files the builder generated before CMake runs (tools/builder/rto5s_builder, docs/build-pipeline.md).
# CMake only puts them on the include path and stops when they are missing or older than their
# sources; generating is the builder's job:
#
#   dotnet run --project tools/builder/rto5s_builder -- Build --preset <preset>
#
#   rtos_generated(<target> <dir> [EMBED])
#       <build>/generated/<dir> on <target>'s include path (with EMBED: its #embed path); <dir> is the
#       source directory the builder generated it from (a register schema, a web app)
function(rtos_generated target dir)
    set(out ${CMAKE_BINARY_DIR}/generated/${dir})
    set(hint "run: dotnet run --project tools/builder/rto5s_builder -- Generate --preset <preset> --binary-dir ${CMAKE_BINARY_DIR}")
    if(NOT EXISTS ${out}/generated.stamp)
        message(FATAL_ERROR "${dir}: not generated for this build tree yet - ${hint}")
    endif()
    # A source edited after the last generation: the build configures again (CMAKE_CONFIGURE_DEPENDS)
    # and stops here.
    file(GLOB sources CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/${dir}/*)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${sources} ${out}/generated.stamp)
    foreach(source ${sources})
        if(${source} IS_NEWER_THAN ${out}/generated.stamp)
            message(FATAL_ERROR "${source} changed after the last generation - ${hint}")
        endif()
    endforeach()
    if("EMBED" IN_LIST ARGN)
        target_compile_options(${target} PRIVATE --embed-dir=${out})
    else()
        target_include_directories(${target} PRIVATE ${out})
    endif()
endfunction()

# The board profile (docs/build-pipeline.md, "Board profile"): RTOS_BOARD names a board of the
# board archive; the builder renders its data into generated/board/rtos_board_profile.hpp. Without
# RTOS_BOARD the empty profile of boards/no_profile is used and the firmware takes its run-time
# paths (identity from the chip, PHY calibration at start).
#   rtos_board_profile(<target>)   the profile on <target>'s public include path
set(RTOS_BOARD "" CACHE STRING "board of the board archive whose profile the firmware compiles in (empty: none)")
function(rtos_board_profile target)
    if(RTOS_BOARD STREQUAL "")
        target_include_directories(${target} PUBLIC ${PROJECT_SOURCE_DIR}/boards/no_profile)
        return()
    endif()
    set(out ${CMAKE_BINARY_DIR}/generated/board)
    set(hint "run: dotnet run --project tools/builder/rto5s_builder -- Generate --preset <preset> --binary-dir ${CMAKE_BINARY_DIR} --board ${RTOS_BOARD}")
    if(NOT EXISTS ${out}/board.id)
        message(FATAL_ERROR "board profile ${RTOS_BOARD}: not generated for this build tree yet - ${hint}")
    endif()
    file(READ ${out}/board.id generated_for)
    string(STRIP "${generated_for}" generated_for)
    if(NOT generated_for STREQUAL RTOS_BOARD)
        message(FATAL_ERROR "the board profile in ${out} is of board ${generated_for}, RTOS_BOARD is ${RTOS_BOARD} - ${hint}")
    endif()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${out}/board.id)
    target_include_directories(${target} PUBLIC ${out})
endfunction()

# Version facts from git (generated/build_info/rtos_build_info.hpp, GenerateBuildInfo):
#   rtos_build_info(<target>)
function(rtos_build_info target)
    set(out ${CMAKE_BINARY_DIR}/generated/build_info)
    if(NOT EXISTS ${out}/rtos_build_info.hpp)
        message(FATAL_ERROR "rtos_build_info.hpp: not generated for this build tree yet - run: dotnet run --project tools/builder/rto5s_builder -- Generate --preset <preset> --binary-dir ${CMAKE_BINARY_DIR}")
    endif()
    target_include_directories(${target} PRIVATE ${out})
endfunction()
