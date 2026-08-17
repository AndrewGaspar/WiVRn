if (WIVRN_USE_SYSTEM_BOOST)
    add_library(Boost::pfr ALIAS Boost::headers)
else()
    set(BOOST_INCLUDE_LIBRARIES locale url pfr iostreams)
    FetchContent_MakeAvailable(boost)
endif()

configure_file(wivrn_config.h.in wivrn_config.h)

add_library(wivrn-common-base STATIC EXCLUDE_FROM_ALL
    utils/strings.cpp
    utils/xdg_base_directory.cpp
    ${CMAKE_BINARY_DIR}/version.cpp
)
add_dependencies(wivrn-common-base wivrn-version)

add_library(wivrn-common STATIC EXCLUDE_FROM_ALL
    crypto.cpp
    hypxr_recording_name.cpp
    hypxr_sha256.cpp
    smp.cpp
    secrets.cpp
    wivrn_sockets.cpp
    utils/strings.cpp
    vk/allocation.cpp
    vk/error_category.cpp
    vk/vk_allocator.cpp
    vk/vk_mem_alloc.cpp
)

if (WIVRN_BUILD_DASHBOARD OR WIVRN_BUILD_SERVER)
    add_library(wivrn-common-server STATIC EXCLUDE_FROM_ALL
        application.cpp
        utils/flatpak.cpp
        utils/load_icon.cpp
        utils/ini.cpp
        utils/steam_info.cpp
        utils/vdf.cpp
        utils/xdg_icon_lookup.cpp
    )
    target_link_libraries(wivrn-common-server
        PRIVATE nlohmann_json::nlohmann_json PNG::PNG PkgConfig::librsvg-2.0 LibArchive::LibArchive Boost::iostreams
        PUBLIC wivrn-common-base)

    if (WIVRN_BUILD_TEST)
        add_executable(list-apps
            test_application.cpp
        )

        target_link_libraries(list-apps wivrn-common-server)

        add_executable(vdf utils/vdf.cpp)
        target_compile_definitions(vdf PRIVATE WIVRN_BUILD_TEST)
        target_link_libraries(vdf Boost::iostreams)
    endif()
endif()

if(ANDROID)
    # The Vulkan headers in Android do not include the C++ headers, download them
    # Minimum version is 1.3.256
    set(VULKAN_VERSION "1.3.268.0")

    if(NOT EXISTS ${FETCHCONTENT_BASE_DIR}/vulkan-sdk-${VULKAN_VERSION}.tar.gz)
        if (EXISTS ${CMAKE_SOURCE_DIR}/vulkan-sdk-${VULKAN_VERSION}.tar.gz)
            file(CREATE_LINK ${CMAKE_SOURCE_DIR}/vulkan-sdk-${VULKAN_VERSION}.tar.gz ${FETCHCONTENT_BASE_DIR}/vulkan-sdk-${VULKAN_VERSION}.tar.gz SYMBOLIC)
        else()
            file(DOWNLOAD https://github.com/KhronosGroup/Vulkan-Headers/archive/vulkan-sdk-${VULKAN_VERSION}.tar.gz ${FETCHCONTENT_BASE_DIR}/vulkan-sdk-${VULKAN_VERSION}.tar.gz
                EXPECTED_HASH SHA256=94993cbe2b1a604c0d5d9ea37a767e1aba4d771d2bfd4ddceefd66243095164f)
        endif()
    endif()

    file(ARCHIVE_EXTRACT INPUT ${FETCHCONTENT_BASE_DIR}/vulkan-sdk-${VULKAN_VERSION}.tar.gz DESTINATION ${CMAKE_BINARY_DIR})

    target_include_directories(wivrn-common SYSTEM PUBLIC ${CMAKE_BINARY_DIR}/Vulkan-Headers-vulkan-sdk-${VULKAN_VERSION}/include)
    target_compile_definitions(wivrn-common PUBLIC VMA_VULKAN_VERSION=1001000)
else()
    target_link_libraries(wivrn-common PUBLIC Vulkan::Headers)
endif()

target_include_directories(wivrn-common-base PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_BINARY_DIR})
target_link_libraries(wivrn-common PUBLIC Boost::pfr OpenSSL::Crypto wivrn-external wivrn-common-base)
target_compile_definitions(wivrn-common PUBLIC VULKAN_HPP_NO_STRUCT_CONSTRUCTORS)

if (WIVRN_BUILD_TEST)
    add_executable(recorder-packets test_recorder_packets.cpp)
    target_link_libraries(recorder-packets PRIVATE wivrn-common)

    add_executable(recorder-names test_recorder_names.cpp)
    target_link_libraries(recorder-names PRIVATE wivrn-common)

    # The recorder transfer worker is client code, but it is plain POSIX on top
    # of wivrn-common, so it can be built and run from a server-side test build
    # rather than only on a headset.
    #
    # It only exists on the branches that carry the recorder-enabled client; on a
    # host-only branch there is nothing to build, and asking for it by name is
    # what stops the whole test build from configuring.
    if (EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/../client/hypxr_recorder_transfer.cpp)
    FetchContent_MakeAvailable(spdlog)
    add_executable(recorder-transfer
        ${CMAKE_CURRENT_SOURCE_DIR}/../client/test/test_hypxr_recorder_transfer.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/../client/hypxr_recorder_transfer.cpp)
    target_include_directories(recorder-transfer PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../client)
    target_link_libraries(recorder-transfer PRIVATE wivrn-common spdlog::spdlog)

    # The take's WAV header is header-only arithmetic with no Android in it, so
    # it is checked here rather than on a headset. Same guard, same reason.
    add_executable(take-wav ${CMAKE_CURRENT_SOURCE_DIR}/../client/test/test_hypxr_take_wav.cpp)
    target_include_directories(take-wav PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../client)
    endif()

    # Every one of these tests is written with assert(). A release-flavoured
    # build defines NDEBUG, which compiles the assertions away and leaves four
    # programs that print "passed" without having checked anything -- which is
    # exactly what they did until this line was added. Keep assertions on
    # whatever the build type is. (recorder-transfer only exists where the
    # client sources do — see the EXISTS guard above.)
    foreach(target recorder-packets recorder-names recorder-transfer take-wav)
        if(TARGET ${target})
            target_compile_options(${target} PRIVATE -UNDEBUG)
        endif()
    endforeach()
endif()
