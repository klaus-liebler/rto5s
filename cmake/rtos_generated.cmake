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
