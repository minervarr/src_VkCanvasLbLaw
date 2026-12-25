cmake_minimum_required(VERSION 3.22.1)
project(vk_canvas_windows CXX C)

set(REPO_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../..)

add_subdirectory(${REPO_ROOT}/core ${CMAKE_BINARY_DIR}/core)

# Compile shaders next to the executable: FileAssetReader reads <exe>/assets/.
# Every shader this repository's renderer loads lives in shaders_src/ here:
# overlay/image/shape plus composite/tiling/coverage (the overlay compute path).
include(${REPO_ROOT}/cmake/VceShaders.cmake)
vce_compile_slang(compile_shaders
    ${CMAKE_BINARY_DIR}/assets/shaders
    ${REPO_ROOT}/shaders_src
    composite_vert
    composite_frag
    overlay_vert
    overlay_frag
    image_vert
    image_frag
    shape_vert
    shape_frag
)
vce_compile_slang_stage(compile_compute_shaders
    ${CMAKE_BINARY_DIR}/assets/shaders
    ${REPO_ROOT}/shaders_src
    compute
    tiling
    coverage
)

add_executable(vk_canvas
    main.cc
    win32_platform.cc
)

add_dependencies(vk_canvas compile_shaders compile_compute_shaders)

# FileAssetReader reads <exe dir>/assets/, and the shaders above compile into
# ${CMAKE_BINARY_DIR}/assets — so the exe must sit at the build root.
set_target_properties(vk_canvas PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})

target_include_directories(vk_canvas PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

if(MSVC)
    target_compile_options(vk_canvas PRIVATE /utf-8)
endif()

target_link_libraries(vk_canvas
    vk_canvas_engine
    user32
)

# Pure-logic unit tests: plain assert()-based exes, no window/GPU needed — build
# here, then run each .exe from the build folder. They live in the sibling
# repository test-vulkan-canvas-engine (tests/core); they are built only when it is found
# (override with -DVCE_TEST_DIR=<checkout>). They link vk_canvas_engine only for
# its include dirs + the tested objects.
set(VCE_TEST_DIR ${REPO_ROOT}/../test-vulkan-canvas-engine CACHE PATH "test-vulkan-canvas-engine checkout (optional)")
foreach(test_name layout_test animated_float_test frame_input_test output_target_test)
    if(EXISTS ${VCE_TEST_DIR}/tests/core/${test_name}.cc)
        add_executable(${test_name} ${VCE_TEST_DIR}/tests/core/${test_name}.cc)
        target_link_libraries(${test_name} vk_canvas_engine)
        if(MSVC)
            target_compile_options(${test_name} PRIVATE /utf-8)
        endif()
    endif()
endforeach()
