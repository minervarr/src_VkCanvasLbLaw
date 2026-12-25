# vulkan_canvas_engine (src-vulkan-canvas-engine) — the canvas/UI engine library, its shaders and
# app_shell. Tests, probes, benchmarks and tools live in the sibling repository
# test-vulkan-canvas-engine, the documentation in doc-vulkan-canvas-engine:
#
#   cmake -S ../test-vulkan-canvas-engine -B build && cmake --build build && ctest --test-dir build
#
# Apps may keep doing what they did before: add_subdirectory(<this>/core) (and one platform
# backend / app_shell) and link the targets by name (vk_canvas_engine, vk_canvas_text, vk_canvas_ui,
# vk_canvas_capture, app_shell ...). This top-level file only builds the libraries and compiles
# the Slang shaders when it is the top-level project (cmake -S src-vulkan-canvas-engine).
#
# Text needs the sibling src-vulkan-font-engine (variable FONT_ENGINE_DIR, default ../src-vulkan-font-engine;
# pass -DVCE_WITH_TEXT=OFF for shapes only).
cmake_minimum_required(VERSION 3.22)
project(vk_canvas LANGUAGES C CXX)

option(VCE_BUILD_SHADERS "Compile the canvas Slang shaders to SPIR-V (needs slangc)" ON)

include(cmake/VceFontEngine.cmake)
set(VK_CANVAS_DIR ${CMAKE_CURRENT_SOURCE_DIR} CACHE PATH "Source root of this repository (the directory containing core/)")

add_subdirectory(core)

if(VCE_BUILD_SHADERS)
    include(cmake/VceShaders.cmake)
    vce_compile_slang(compile_canvas_shaders ${CMAKE_BINARY_DIR}/assets/shaders ${CMAKE_CURRENT_SOURCE_DIR}/shaders_src
        composite_vert composite_frag overlay_vert overlay_frag image_vert image_frag shape_vert shape_frag)
    vce_compile_slang_stage(compile_canvas_compute_shaders ${CMAKE_BINARY_DIR}/assets/shaders ${CMAKE_CURRENT_SOURCE_DIR}/shaders_src
        compute tiling coverage)
endif()
