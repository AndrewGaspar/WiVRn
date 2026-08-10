cmake_minimum_required(VERSION 3.25)
project(xg_cross_gpu_harness C CXX)

# Test-only harness for patches/monado/0009..0011. Not part of the WiVRn build:
# it links the patched Monado helpers out of an existing WiVRn server build so
# that it drives the real code rather than a copy of it.

if(NOT MONADO_SRC OR NOT MONADO_BUILD)
    message(FATAL_ERROR "Set -DMONADO_SRC=<wivrn build>/_deps/monado-src and -DMONADO_BUILD=<wivrn build>/_deps/monado-build")
endif()

find_package(Vulkan REQUIRED)
find_package(Threads REQUIRED)

# The server's cross-GPU helpers are compiled straight in, so that the config
# key resolution and the format agreement the harness checks are the ones the
# server runs. The file depends on nothing but Vulkan and the standard library
# for exactly this reason.
add_executable(xg_harness xg_harness.c ${CMAKE_CURRENT_LIST_DIR}/../../server/utils/cross_gpu.cpp)

target_compile_features(xg_harness PRIVATE cxx_std_23)

target_include_directories(
    xg_harness
    PRIVATE ${MONADO_SRC}/src/xrt/include
            ${MONADO_SRC}/src/xrt/auxiliary
            ${MONADO_BUILD}/src/xrt/include
            ${MONADO_BUILD}/src/xrt/auxiliary/vk
            ${CMAKE_CURRENT_LIST_DIR}/../../server
    )

target_link_libraries(
    xg_harness
    PRIVATE ${MONADO_BUILD}/src/xrt/auxiliary/vk/libaux_vk.a
            ${MONADO_BUILD}/src/xrt/auxiliary/util/libaux_util.a
            ${MONADO_BUILD}/src/xrt/auxiliary/os/libaux_os.a
            ${MONADO_BUILD}/src/xrt/auxiliary/math/libaux_math.a
            Vulkan::Vulkan
            Threads::Threads
            m
            # aux_util has C++ translation units.
            stdc++
    )

target_compile_options(xg_harness PRIVATE -Wall -Wextra -Wno-unused-parameter)

# Designated initialisers value-initialise the rest, which is the point of using
# them on Vulkan structs; -Wextra disagrees.
set_source_files_properties(
    ${CMAKE_CURRENT_LIST_DIR}/../../server/utils/cross_gpu.cpp
    PROPERTIES COMPILE_OPTIONS -Wno-missing-field-initializers
    )
