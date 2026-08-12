cmake_minimum_required(VERSION 3.25)
project(xg_depth_swapchain_probe CXX)

find_package(OpenXR REQUIRED)
find_package(Vulkan REQUIRED)

add_executable(xg_depth_swapchain_probe main.cpp)
target_compile_features(xg_depth_swapchain_probe PRIVATE cxx_std_20)
target_compile_options(xg_depth_swapchain_probe PRIVATE -Wall -Wextra -Wpedantic -Wno-missing-field-initializers)
target_link_libraries(xg_depth_swapchain_probe PRIVATE OpenXR::openxr_loader Vulkan::Vulkan)
