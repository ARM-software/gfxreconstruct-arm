###############################################################################
# Copyright (c) 2026 LunarG, Inc.
# Copyright (c) 2022-2023 Advanced Micro Devices, Inc.
# All rights reserved
#
# Permission is hereby granted, free of charge, to any person obtaining a copy
# of this software and associated documentation files (the "Software"), to
# deal in the Software without restriction, including without limitation the
# rights to use, copy, modify, merge, publish, distribute, sublicense, and/or
# sell copies of the Software, and to permit persons to whom the Software is
# furnished to do so, subject to the following conditions:
#
# The above copyright notice and this permission notice shall be included in
# all copies or substantial portions of the Software.
#
# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
# IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
# FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
# AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
# LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
# FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
# IN THE SOFTWARE.
#
# Author: LunarG Team
# Author: AMD Developer Tools Team
# Description: CMake script for framework util target
###############################################################################

add_executable(gfxrecon-optimize "")

if (TARGET spirv_simulator_lib)
    add_library(gfxrecon_vulkan_spirv_analysis STATIC
                vulkan_spirv_tracker_modifier.cpp
                vulkan_spirv_tracker_fixup_location_builder.cpp
                vulkan_spirv_tracker_provenance_tracker.cpp)
    target_include_directories(gfxrecon_vulkan_spirv_analysis PUBLIC
                               ${CMAKE_BINARY_DIR}
                               ${PROJECT_SOURCE_DIR}/external/spirv-simulator)
    target_compile_features(gfxrecon_vulkan_spirv_analysis PUBLIC cxx_std_20)
    target_link_libraries(gfxrecon_vulkan_spirv_analysis PUBLIC
                          gfxrecon_decode gfxrecon_encode gfxrecon_graphics
                          gfxrecon_format gfxrecon_util spirv_simulator_lib)
    common_build_directives(gfxrecon_vulkan_spirv_analysis)
    target_link_libraries(gfxrecon-optimize gfxrecon_vulkan_spirv_analysis)
    target_compile_definitions(gfxrecon-optimize PRIVATE GFXRECON_HAS_SPIRV_ANALYSIS)
endif()

target_sources(gfxrecon-optimize
               PRIVATE
                   ${CMAKE_CURRENT_LIST_DIR}/main.cpp
                   ${CMAKE_CURRENT_LIST_DIR}/optimize_feature.h
                   ${CMAKE_CURRENT_LIST_DIR}/optimize_vulkan_feature.h
                   ${CMAKE_CURRENT_LIST_DIR}/optimize_vulkan_feature.cpp
                   ${CMAKE_CURRENT_LIST_DIR}/file_optimizer.h
                   ${CMAKE_CURRENT_LIST_DIR}/file_optimizer.cpp
                   ${CMAKE_CURRENT_LIST_DIR}/vulkan_file_optimizer.h
                   ${CMAKE_CURRENT_LIST_DIR}/vulkan_file_optimizer.cpp
                   ${CMAKE_CURRENT_LIST_DIR}/replay_options_editor.h
                   ${CMAKE_CURRENT_LIST_DIR}/replay_options_editor.cpp
                   ${CMAKE_CURRENT_LIST_DIR}/annotation_editor.h
                   ${CMAKE_CURRENT_LIST_DIR}/annotation_editor.cpp
                   ${CMAKE_CURRENT_LIST_DIR}/vulkan_raytracing_modifier.h
                   ${CMAKE_CURRENT_LIST_DIR}/vulkan_raytracing_modifier.cpp
                   ${CMAKE_CURRENT_LIST_DIR}/vulkan_acceleration_structure_modifier.h
                   ${CMAKE_CURRENT_LIST_DIR}/vulkan_acceleration_structure_modifier.cpp
                   ${CMAKE_CURRENT_LIST_DIR}/vulkan_debug_object_name_modifier.h
                   ${CMAKE_CURRENT_LIST_DIR}/vulkan_debug_object_name_modifier.cpp
                   ${CMAKE_CURRENT_LIST_DIR}/vulkan_micromap_ext_modifier.h
                   ${CMAKE_CURRENT_LIST_DIR}/vulkan_micromap_ext_modifier.cpp
                   ${CMAKE_CURRENT_LIST_DIR}/vulkan_memory_diff_modifier.h
                   ${CMAKE_CURRENT_LIST_DIR}/vulkan_memory_diff_modifier.cpp
                   ${CMAKE_CURRENT_LIST_DIR}/vulkan_descriptor_buffer_modifier.h
                   ${CMAKE_CURRENT_LIST_DIR}/vulkan_descriptor_buffer_modifier.cpp
                   ${CMAKE_CURRENT_LIST_DIR}/resource_memory_requirements_modifier.h
                   ${CMAKE_CURRENT_LIST_DIR}/resource_memory_requirements_modifier.cpp
                   ${CMAKE_CURRENT_LIST_DIR}/vulkan_shader_replacement_modifier.h
                   ${CMAKE_CURRENT_LIST_DIR}/vulkan_shader_replacement_modifier.cpp
                   ${CMAKE_CURRENT_LIST_DIR}/vulkan_arm_trace_helpers_modifier.h
                   ${CMAKE_CURRENT_LIST_DIR}/vulkan_arm_trace_helpers_modifier.cpp
                   ${CMAKE_CURRENT_LIST_DIR}/vulkan_failed_get_status_removal_modifier.h
                   ${CMAKE_CURRENT_LIST_DIR}/vulkan_failed_get_status_removal_modifier.cpp
                   ${PROJECT_SOURCE_DIR}/framework/generated/generated_vulkan_skiavk_modifier.h
                   ${CMAKE_CURRENT_LIST_DIR}/vulkan_skia_modifier.cpp
                   $<$<BOOL:${D3D12_SUPPORT}>:${CMAKE_CURRENT_LIST_DIR}/optimize_dx12_feature.h>
                   $<$<BOOL:${D3D12_SUPPORT}>:${CMAKE_CURRENT_LIST_DIR}/optimize_dx12_feature.cpp>
                   $<$<BOOL:${D3D12_SUPPORT}>:${CMAKE_CURRENT_LIST_DIR}/dx12_shader_replacement_modifier.h>
                   $<$<BOOL:${D3D12_SUPPORT}>:${CMAKE_CURRENT_LIST_DIR}/dx12_shader_replacement_modifier.cpp>
                   $<$<BOOL:${D3D12_SUPPORT}>:${CMAKE_CURRENT_LIST_DIR}/dx12_file_optimizer.h>
                   $<$<BOOL:${D3D12_SUPPORT}>:${CMAKE_CURRENT_LIST_DIR}/dx12_file_optimizer.cpp>
                   $<$<BOOL:${D3D12_SUPPORT}>:${CMAKE_CURRENT_LIST_DIR}/dx12_file_optimizer_arm.h>
                   $<$<BOOL:${D3D12_SUPPORT}>:${CMAKE_CURRENT_LIST_DIR}/dx12_file_optimizer_arm.cpp>
                   $<$<BOOL:${D3D12_SUPPORT}>:${CMAKE_CURRENT_LIST_DIR}/dx12_optimize_util.h>
                   $<$<BOOL:${D3D12_SUPPORT}>:${CMAKE_CURRENT_LIST_DIR}/dx12_optimize_util.cpp>
                   $<$<BOOL:${D3D12_SUPPORT}>:${CMAKE_CURRENT_LIST_DIR}/dx12_raytracing_modifier.h>
                   $<$<BOOL:${D3D12_SUPPORT}>:${CMAKE_CURRENT_LIST_DIR}/dx12_raytracing_modifier.cpp>
                   $<$<BOOL:${D3D12_SUPPORT}>:${CMAKE_CURRENT_LIST_DIR}/dx12_redundancy_modifier.h>
                   $<$<BOOL:${D3D12_SUPPORT}>:${CMAKE_CURRENT_LIST_DIR}/dx12_redundancy_modifier.cpp>
                   $<$<BOOL:${D3D12_SUPPORT}>:${CMAKE_CURRENT_LIST_DIR}/dx12_resource_aliasing_modifier.h>
                   $<$<BOOL:${D3D12_SUPPORT}>:${CMAKE_CURRENT_LIST_DIR}/dx12_resource_aliasing_modifier.cpp>
                   $<$<BOOL:${D3D12_SUPPORT}>:${PROJECT_SOURCE_DIR}/framework/generated/generated_dx12_device_prune_modifier.h>
                   $<$<BOOL:${D3D12_SUPPORT}>:${CMAKE_CURRENT_LIST_DIR}/dx12_device_prune_modifier.cpp>
                   $<$<BOOL:${D3D12_SUPPORT}>:${CMAKE_CURRENT_LIST_DIR}/dx12_resource_value_tracking_consumer.h>
                   $<$<BOOL:${D3D12_SUPPORT}>:${CMAKE_CURRENT_LIST_DIR}/dx12_resource_value_tracking_consumer.cpp>
                   ${CMAKE_CURRENT_LIST_DIR}/../platform_debug_helper.cpp
                   $<$<BOOL:WIN32>:${PROJECT_SOURCE_DIR}/version.rc>
                   $<$<BOOL:WIN32>:${GFXRECON_WIN_MANIFEST}>
              )

if (MSVC)
    # Force inclusion of "gfxrecon_disable_popup_result" variable in linking.
    # On 32-bit windows, MSVC prefixes symbols with "_" but on 64-bit windows it doesn't.
    if(CMAKE_SIZEOF_VOID_P EQUAL 4)
      target_link_options(gfxrecon-optimize PUBLIC "LINKER:/Include:_gfxrecon_disable_popup_result")
    else()
      target_link_options(gfxrecon-optimize PUBLIC "LINKER:/Include:gfxrecon_disable_popup_result")
    endif()
endif()

target_include_directories(gfxrecon-optimize PUBLIC ${CMAKE_BINARY_DIR} ${CMAKE_CURRENT_LIST_DIR}/..)

target_link_libraries(gfxrecon-optimize
                          gfxrecon_application
                          gfxrecon_decode
                          gfxrecon_encode
                          gfxrecon_graphics
                          gfxrecon_format
                          platform_specific
                          project_version
                          $<$<BOOL:${D3D12_SUPPORT}>:d3d12.lib>
                          $<$<BOOL:${D3D12_SUPPORT}>:dxgi.lib>
                          $<$<BOOL:${DXC_FOUND}>:${DXC_LIBRARY_PATH}>)

common_build_directives(gfxrecon-optimize)

include(${PROJECT_SOURCE_DIR}/cmake/AgilitySDK.cmake)
include(${PROJECT_SOURCE_DIR}/cmake/InstallDXC.cmake)

install(TARGETS gfxrecon-optimize RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})

if (${RUN_TESTS})
    add_executable(gfxrecon_vulkan_simulator_modifiers_test
                   test/vulkan_simulator_modifiers_test.cpp
                   vulkan_acceleration_structure_modifier.cpp
                   ../platform_debug_helper.cpp)
    target_include_directories(gfxrecon_vulkan_simulator_modifiers_test PRIVATE
                               ${CMAKE_BINARY_DIR} ${CMAKE_CURRENT_LIST_DIR} ${CMAKE_CURRENT_LIST_DIR}/..)
    target_link_libraries(gfxrecon_vulkan_simulator_modifiers_test PRIVATE
                          gfxrecon_application gfxrecon_decode gfxrecon_encode gfxrecon_graphics
                          gfxrecon_format platform_specific project_version)
    if (TARGET gfxrecon_vulkan_spirv_analysis)
        target_sources(gfxrecon_vulkan_simulator_modifiers_test PRIVATE test/vulkan_spirv_tracker_modifier_test.cpp)
        target_link_libraries(gfxrecon_vulkan_simulator_modifiers_test PRIVATE gfxrecon_vulkan_spirv_analysis)
    endif()
    target_compile_features(gfxrecon_vulkan_simulator_modifiers_test PRIVATE cxx_std_20)
    common_build_directives(gfxrecon_vulkan_simulator_modifiers_test)
    common_test_directives(gfxrecon_vulkan_simulator_modifiers_test)
    add_executable(gfxrecon_descriptor_buffer_modifier_test "")
    target_sources(gfxrecon_descriptor_buffer_modifier_test PRIVATE
                   ${CMAKE_CURRENT_LIST_DIR}/test/vulkan_descriptor_buffer_modifier_test.cpp
                   ${CMAKE_CURRENT_LIST_DIR}/vulkan_descriptor_buffer_modifier.cpp
                   ${CMAKE_CURRENT_LIST_DIR}/vulkan_spirv_tracker_fixup_location_builder.cpp
                   ${CMAKE_CURRENT_LIST_DIR}/../../tools/platform_debug_helper.cpp)
    target_include_directories(gfxrecon_descriptor_buffer_modifier_test
                               PRIVATE
                                   ${CMAKE_BINARY_DIR}
                                   ${CMAKE_CURRENT_LIST_DIR}/..
                                   ${CMAKE_CURRENT_LIST_DIR})
    target_link_libraries(gfxrecon_descriptor_buffer_modifier_test
                          PRIVATE
                              gfxrecon_application
                              gfxrecon_decode
                              gfxrecon_encode
                              gfxrecon_graphics
                              gfxrecon_format
                              platform_specific
                              project_version)
    common_build_directives(gfxrecon_descriptor_buffer_modifier_test)
    common_test_directives(gfxrecon_descriptor_buffer_modifier_test)
endif()
