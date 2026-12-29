# The compile database for clangd (the VS Code clangd extension), and
# nothing else: the real builds are koibl/driver/koiblcc, the bench.mk
# Makefiles and scripts/hb-*.sh, which CMake doesn't replace.
#
#   cmake -S . -B build/cmake      writes build/cmake/compile_commands.json
#
# (build/cmake, so CMake's files stay apart from the rest of build/.)
#
# Every target is an object library left out of `all`, there to give each
# source the flags of its real build (so `cmake --build` builds nothing).
# Re-run the configure after adding a source. Headers have no entry of their
# own: clangd borrows the flags of a source nearby.
#
#   koibl programs (tests/X/X.c without a Makefile, examples/, koibl/):
#       the CPU runtime's build (koiblcc --cpu), so __KOIBL_DEVICE__ code shows
#       as inactive.
#   tile code (bench/manycore/, tests with a bench.mk Makefile): rv32 for
#       the vanilla core, the 2x2 machine koiblcc builds for (make
#       print-opts, minus GCC-only options).
#   BlackParrot code (tests/X/bp/main.c): rv64, plus bp/flags, with the mbox.h that
#       hb-bench.sh last wrote to build/bp/X/.
#   koibl/plugin: the pinned LLVM (LLVM, default ~/.cache/koi-deps/llvm-21.1.8).
#   tools/kvg: host C with koivg's include paths.
cmake_minimum_required(VERSION 3.20)
project(koi-blade LANGUAGES C CXX)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(R ${CMAKE_CURRENT_SOURCE_DIR})
set(ZP ${R}/zynq-parrot)
set(IMP ${ZP}/import)
set(LLVM "$ENV{HOME}/.cache/koi-deps/llvm-21.1.8" CACHE PATH "koicc's pinned LLVM, for koibl/plugin")
set(SCENE shapes-16-256 CACHE STRING "kvg scene in build/kvg/sweep, for kvg_scene_data.h")

# koibl_view(NAME SOURCES... [OPTIONS ...] [INCLUDES ...] [SYSTEM ...] [DEFINES ...])
function(koibl_view name)
    cmake_parse_arguments(V "" "" "SOURCES;OPTIONS;INCLUDES;SYSTEM;DEFINES" ${ARGN})
    add_library(${name} OBJECT EXCLUDE_FROM_ALL ${V_SOURCES})
    target_compile_options(${name} PRIVATE ${V_OPTIONS})
    target_include_directories(${name} PRIVATE ${V_INCLUDES})
    target_include_directories(${name} SYSTEM PRIVATE ${V_SYSTEM})
    target_compile_definitions(${name} PRIVATE ${V_DEFINES})
endfunction()

set(HOST_OPTIONS -std=gnu11 -pthread)

set(TILE_OPTIONS --target=riscv32-unknown-elf -march=rv32imaf -mabi=ilp32f
    -std=gnu99 -fno-common -ffp-contract=off)
set(TILE_SYSTEM ${ZP}/install/riscv32-unknown-elf-dramfs/include)
set(TILE_INCLUDES ${R}/bench/manycore/common ${R}/koibl
    ${IMP}/bsg_manycore/software/spmd/common ${IMP}/bsg_manycore/software/bsg_manycore_lib)
set(TILE_DEFINES KOIBL_STATS __KOIBL_DEVICE__
    bsg_tiles_X=2 bsg_tiles_Y=2 bsg_global_X=2 bsg_global_Y=2 bsg_group_size=4
    bsg_pods_X=1 bsg_pods_Y=1 num_pods_X=1 num_pods_Y=1
    VCACHE_BLOCK_SIZE_WORDS=8 VCACHE_CAPACITY_WORDS=8192
    BARRIER_RUCHE_FACTOR_X=1 IO_X_INDEX=2 IO_Y_INDEX=0)

set(BP_OPTIONS --target=riscv64-unknown-elf -march=rv64gc -mabi=lp64d)
set(BP_SYSTEM ${ZP}/install/riscv64-unknown-elf/include)

set(KOIVG ${R}/dependencies/koivg)
set(KVG_INCLUDES ${KOIVG} ${R}/tests/kvg ${R}/build/kvg/sweep/${SCENE})

# koibl itself.
koibl_view(koibl SOURCES ${R}/koibl/koibl.c OPTIONS ${HOST_OPTIONS} INCLUDES ${R}/koibl)

# tests/ and examples/: one target per directory, for its own -I.
file(GLOB DIRS LIST_DIRECTORIES true ${R}/tests/* ${R}/examples/*)
foreach(d ${DIRS})
    get_filename_component(n ${d} NAME)
    file(GLOB SRCS CONFIGURE_DEPENDS ${d}/*.c)
    file(GLOB BP_SRCS CONFIGURE_DEPENDS ${d}/bp/*.c)
    if(BP_SRCS)
        set(bp_flags)                       # bp/flags: hb-bench.sh's extra flags
        if(EXISTS ${d}/bp/flags)
            file(READ ${d}/bp/flags bp_flags)
            string(STRIP "${bp_flags}" bp_flags)
            string(REPLACE "$HB_REPO" "${R}" bp_flags "${bp_flags}")
            separate_arguments(bp_flags)
        endif()
        koibl_view(bp_${n} SOURCES ${BP_SRCS} OPTIONS ${BP_OPTIONS} ${bp_flags} SYSTEM ${BP_SYSTEM}
                   INCLUDES ${d}/bp ${R}/koibl ${R}/build/bp/${n})
    endif()
    if(NOT SRCS)
        continue()
    endif()
    if(EXISTS ${d}/Makefile)
        set(extra)
        if(n STREQUAL g1_bp OR n STREQUAL g1_api)
            set(extra ${R}/tests/g1)
        endif()
        koibl_view(tile_${n} SOURCES ${SRCS} OPTIONS ${TILE_OPTIONS} SYSTEM ${TILE_SYSTEM}
                   INCLUDES ${d} ${extra} ${TILE_INCLUDES} DEFINES ${TILE_DEFINES})
    else()
        set(extra)
        set(defs)
        if(n STREQUAL kvg OR n STREQUAL kvg2)
            set(extra ${KVG_INCLUDES})
            set(defs KVG_PNG=0)
        endif()
        koibl_view(host_${n} SOURCES ${SRCS} OPTIONS ${HOST_OPTIONS}
                   INCLUDES ${d} ${R}/koibl ${extra} DEFINES ${defs})
    endif()
endforeach()

# bench/manycore/: tile microbenchmarks.
file(GLOB BENCH_SRCS CONFIGURE_DEPENDS ${R}/bench/manycore/*/main.c)
foreach(s ${BENCH_SRCS})
    get_filename_component(d ${s} DIRECTORY)
    get_filename_component(n ${d} NAME)
    koibl_view(bench_${n} SOURCES ${s} OPTIONS ${TILE_OPTIONS} SYSTEM ${TILE_SYSTEM}
               INCLUDES ${d} ${TILE_INCLUDES} DEFINES ${TILE_DEFINES})
endforeach()

# The plugin, against the LLVM it's built with (koibl/plugin/Makefile).
set(PLUGIN_DEFINES)
if(EXISTS ${LLVM}/bin/llvm-config)
    execute_process(COMMAND ${LLVM}/bin/llvm-config --cxxflags OUTPUT_VARIABLE f
                    OUTPUT_STRIP_TRAILING_WHITESPACE)
    separate_arguments(f)
    foreach(o ${f})
        if(o MATCHES "^-D(.*)")
            list(APPEND PLUGIN_DEFINES ${CMAKE_MATCH_1})
        endif()
    endforeach()
endif()
koibl_view(plugin SOURCES ${R}/koibl/plugin/koibl_plugin.cpp OPTIONS -std=c++17 -fno-rtti
           SYSTEM ${LLVM}/include DEFINES ${PLUGIN_DEFINES})

# tools/kvg (tools/kvg/Makefile).
file(GLOB KVG_TOOL_SRCS CONFIGURE_DEPENDS ${R}/tools/kvg/*.c)
koibl_view(kvg_tool SOURCES ${KVG_TOOL_SRCS} OPTIONS -std=gnu11
           INCLUDES ${KOIVG} ${KOIVG}/dependencies/kb)
