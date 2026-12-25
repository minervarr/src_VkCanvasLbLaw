# Platform-agnostic canvas/text engine. The physical module directories are the
# dependency boundary: base (values, input, layout), draw (canvas and the
# widget code that emits records), gpu (Vulkan orchestration). Each module is
# its own static target so an unused layer is not linked. `vk_canvas_core`
# is a deprecated alias for one release (see the end of the module list).
#
# Core code depends only on platform.hh seams (AssetReader / SurfaceProvider /
# FrameWaker), never on platform SDK headers.

# The font engine is NOT part of this repository. FONT_ENGINE_DIR (default: the
# sibling ../vulkan_font_engine) points at a checkout of it; its core/ builds
# font_core / font_gpu and owns all the FreeType wiring. With
# VCE_WITH_TEXT=OFF it is never read. See cmake/VceFontEngine.cmake.
include(${CMAKE_CURRENT_LIST_DIR}/../cmake/VceFontEngine.cmake)
if(VCE_WITH_TEXT)
    vce_require_font_engine()
    add_subdirectory(${FONT_ENGINE_DIR}/core ${CMAKE_BINARY_DIR}/vk_font_core)
endif()

# img_decode_kit is independent of vk_canvas (no Vulkan/vk_canvas include
# anywhere in it) — same relationship as the font engine above. art_texture.cc
# is the thin Vulkan-aware wrapper that turns its decoded bytes into a texture.
set(IMG_DECODE_KIT_DIR ${CMAKE_CURRENT_LIST_DIR}/../first_party/img_decode_kit
    CACHE PATH "img_decode_kit checkout (its core/ builds the decode library)")
add_subdirectory(${IMG_DECODE_KIT_DIR}/core ${CMAKE_BINARY_DIR}/img_decode_kit)

# Module directories. Their names are also the include roots propagated below,
# so `#include "canvas.hh"` keeps working without callers naming the layer.
set(VCE_CORE_COLOR_DIR ${CMAKE_CURRENT_SOURCE_DIR}/color)
set(VCE_CORE_GEOM_DIR  ${CMAKE_CURRENT_SOURCE_DIR}/geom)
set(VCE_CORE_PAINT_DIR ${CMAKE_CURRENT_SOURCE_DIR}/paint)
set(VCE_CORE_BASE_DIR  ${CMAKE_CURRENT_SOURCE_DIR}/base)
set(VCE_CORE_INPUT_DIR ${CMAKE_CURRENT_SOURCE_DIR}/input)
set(VCE_CORE_LAYOUT_DIR ${CMAKE_CURRENT_SOURCE_DIR}/layout)
set(VCE_CORE_DRAW_DIR  ${CMAKE_CURRENT_SOURCE_DIR}/draw)
set(VCE_CORE_TEXT_DIR  ${CMAKE_CURRENT_SOURCE_DIR}/text)
set(VCE_CORE_GPU_DIR   ${CMAKE_CURRENT_SOURCE_DIR}/gpu)

# Shared per-module compile settings (UTF-8, section GC, IPO). Sources contain
# UTF-8 comments, so cl needs /utf-8; the historical -O2 in Debug is preserved
# deliberately.
include(${CMAKE_CURRENT_SOURCE_DIR}/../cmake/VceModules.cmake)

# Opt-in LTO for consumers that add this directory. The final executable and
# shared library must also enable IPO (CMake's INTERPROCEDURAL_OPTIMIZATION) to
# link the bitcode; the dev tree's VCE_DEV_LTO does that for every target.
option(VCE_CANVAS_LTO
    "Compile vk_canvas targets with interprocedural optimization" OFF)
if(VCE_CANVAS_LTO)
    include(CheckIPOSupported)
    check_ipo_supported(RESULT VCE_CANVAS_IPO_SUPPORTED LANGUAGES CXX)
    if(NOT VCE_CANVAS_IPO_SUPPORTED)
        message(FATAL_ERROR "VCE_CANVAS_LTO requested but IPO is unsupported: "
                            "${VCE_CANVAS_IPO_SUPPORTED}")
    endif()
    # Directory scope: module targets, UI (added below) and the dev probes/tests
    # all need it so the final link also runs through the LTO plugin.
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION ON)
endif()

function(vce_canvas_module target)
    vce_canvas_module_settings(${target})
endfunction()

# ── color / geom / paint: CPU-only value libraries below base ────────────────
#
# No Vulkan, no font, no Canvas, no platform. The layer rule is
# geom, color -> paint -> base -> draw -> gpu, enforced by tools/check_deps.py
# (include edges and the target_link_libraries edges below).
add_library(vce_geom STATIC geom/geom.cc geom/vce_geom.hh)
vce_canvas_module(vce_geom)
target_include_directories(vce_geom PUBLIC ${VCE_CORE_GEOM_DIR})
target_compile_features(vce_geom PUBLIC cxx_std_17)

add_library(vce_color STATIC color/color.cc color/vce_color.hh)
vce_canvas_module(vce_color)
target_include_directories(vce_color PUBLIC ${VCE_CORE_COLOR_DIR})
target_compile_features(vce_color PUBLIC cxx_std_17)

add_library(vce_paint STATIC paint/paint.cc paint/vce_paint.hh)
vce_canvas_module(vce_paint)
target_include_directories(vce_paint PUBLIC ${VCE_CORE_PAINT_DIR})
target_link_libraries(vce_paint PUBLIC vce_color vce_geom)

# ── base: value types, text data, input, layout ──────────────────────────────
#
# Pure logic. No Vulkan, no font headers, no Canvas. input/ and layout/ are
# separate directories but ship in this target: they are small and every
# consumer of one needs the value types anyway.
add_library(vk_canvas_base STATIC
    base/types.hh
    base/texture.hh
    base/vce_log.hh
    base/animated_float.cc
    input/frame_input.cc
    input/gesture.cc
    layout/layout.cc
    layout/type_scale.cc
    base/text_buffer.cc
    base/undo_redo.cc
)
vce_canvas_module(vk_canvas_base)
target_include_directories(vk_canvas_base PUBLIC
    ${VCE_CORE_BASE_DIR}
    ${VCE_CORE_INPUT_DIR}
    ${VCE_CORE_LAYOUT_DIR}
)
target_link_libraries(vk_canvas_base PUBLIC vce_color vce_geom)
if(ANDROID)
    # log.hh routes to logcat.
    target_link_libraries(vk_canvas_base PUBLIC android log)
endif()

# ── draw: the shape emitter ──────────────────────────────────────────────────
#
# Shapes, images, clip and rotation. No text and no font: draw links no font
# target and includes no font header (enforced by tools/check_deps.py). No
# Vulkan either: the Canvas only emits records, which is what makes
# canvas_records_test CPU-only.
add_library(vk_canvas_draw STATIC
    draw/canvas.cc
)
vce_canvas_module(vk_canvas_draw)
target_include_directories(vk_canvas_draw PUBLIC
    ${VCE_CORE_DRAW_DIR}
)
target_link_libraries(vk_canvas_draw PUBLIC vk_canvas_base vce_paint)

# ── gpu: Vulkan orchestration and the platform seam ──────────────────────────
add_library(vk_canvas_gpu STATIC
    gpu/renderer.cc
    gpu/renderer_api.cc
    gpu/renderer_camera.cc
    gpu/renderer_device.cc
    gpu/renderer_readback.cc
    gpu/renderer_swapchain.cc
    gpu/renderer_vk.cc
    gpu/renderer_shapes.cc
    gpu/overlay.cc
    gpu/image_layer.cc
    gpu/output_target.cc
    gpu/headless.cc
    gpu/art_texture.cc
    gpu/platform.hh
    gpu/vk_check.hh
)
vce_canvas_module(vk_canvas_gpu)
# Opt-in: request VK_LAYER_KHRONOS_validation (Debug runs). The layer must be
# installed; a missing layer is reported and skipped.
option(VCE_VK_VALIDATION
    "Enable the Khronos validation layer when the Renderer creates its instance" OFF)
if(VCE_VK_VALIDATION)
    target_compile_definitions(vk_canvas_gpu PRIVATE VCE_VK_VALIDATION)
endif()
target_include_directories(vk_canvas_gpu PUBLIC
    ${VCE_CORE_GPU_DIR}
)
target_link_libraries(vk_canvas_gpu PUBLIC
    vk_canvas_draw
    vk_canvas_base
    img_decode_kit
)
if(ANDROID)
    # NDK provides libvulkan directly; log.hh routes to logcat and the camera
    # path imports AHardwareBuffers.
    target_link_libraries(vk_canvas_gpu PUBLIC vulkan)
else()
    find_package(Vulkan REQUIRED)  # headers + loader from $ENV{VULKAN_SDK}
    target_link_libraries(vk_canvas_gpu PUBLIC Vulkan::Vulkan)
endif()

# ── text: TextCanvas, text_util and the font wiring ──────────────────────────
#
# Text on a Canvas: Sharp routing (useTextAtlas), Exact (useExactText),
# textTransformed, measurement, mathGlyph, button labels, text_util, the
# text-edge formulas (text_cover.hh), responsive_text.hh and the VfeAssets
# adapter. It emits into Canvas's own streams through the emitter seam, so draw
# never depends on it. Depends on draw, gpu, font_core and font_gpu.
#
# The GPU half of text (the atlas image, quad pipeline and per-frame vertex
# buffers, text/text_atlas_*.cc) is a vce::vk::RenderPassHook: the Renderer calls
# it from draw() through the render-pass seam in gpu/renderer_vk.hh, so
# vk_canvas_gpu includes no font header and links no font library.
if(VCE_WITH_TEXT)
    add_library(vk_canvas_text STATIC
        text/text_canvas.cc
        text/text_util.cc
        text/text_atlas.cc
        text/text_atlas_upload.cc
        text/text_atlas_pipeline.cc
    )
    vce_canvas_module(vk_canvas_text)
    target_include_directories(vk_canvas_text PUBLIC ${VCE_CORE_TEXT_DIR})
    target_link_libraries(vk_canvas_text PUBLIC
        vk_canvas_draw
        vk_canvas_gpu
        font_core
        font_gpu
    )
endif()

# ── The composite push block, checked before anything compiles ─────────────
#
# renderer.cc's CompositePush and composite_frag.slang's cbuffer PC are written
# to the same bytes and validated by nothing at runtime. They drifted apart
# once and the only symptom was a wrong-looking picture. See
# cmake/check_composite_pc.cmake for what that cost.
add_custom_target(vk_canvas_check_composite_pc ALL
    COMMAND ${CMAKE_COMMAND}
            -DSHADER=${CMAKE_CURRENT_LIST_DIR}/../shaders_src/composite_frag.slang
            -DCPP=${VCE_CORE_GPU_DIR}/renderer_impl.hh
            -P ${CMAKE_CURRENT_SOURCE_DIR}/../cmake/check_composite_pc.cmake
    BYPRODUCTS ""
    COMMENT "Checking composite_frag.slang's push block against CompositePush")
add_dependencies(vk_canvas_gpu vk_canvas_check_composite_pc)

# ── Precise engine target ───────────────────────────────────────────────────
#
# base + draw + gpu, without text and without the toolkit. Shapes only: a
# consumer that draws text links `vk_canvas_text` as well. A consumer that draws its own UI (or
# no UI) links this instead of the compatibility umbrella. `vk_canvas_ui`
# remains a separate sibling target; the engine never depends on it.
add_library(vk_canvas_engine INTERFACE)
target_compile_features(vk_canvas_engine INTERFACE cxx_std_17)
target_link_libraries(vk_canvas_engine INTERFACE
    vk_canvas_base
    vk_canvas_draw
    vk_canvas_gpu
)

# ── Toolkit switch ──────────────────────────────────────────────────────────
#
# VCE_BUILD_UI=OFF configures only base/draw/gpu(/text): no toolkit targets and
# no UI compile time. ON by default.
option(VCE_BUILD_UI "Build the vk_canvas_ui toolkit" ON)
if(VCE_BUILD_UI AND NOT VCE_WITH_TEXT)
    # The toolkit draws labels through TextCanvas; without text there is no UI.
    set(VCE_BUILD_UI OFF)
endif()
if(VCE_BUILD_UI AND NOT TARGET vk_canvas_ui)
    add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../ui ${CMAKE_BINARY_DIR}/ui)
endif()

# ── Deprecated umbrella: vk_canvas_core ─────────────────────────────────────
#
# Retired in refactor phase 6. It stays for ONE release as an INTERFACE alias of
# the old link set (engine + text + ui) so a consumer keeps building, and prints
# a CMake deprecation message for every target that still links it. Replace it:
#   shapes and GPU only ........ vk_canvas_engine
#   plus text .................. vk_canvas_engine + vk_canvas_text
#   plus the widget toolkit .... vk_canvas_engine + vk_canvas_text + vk_canvas_ui
add_library(vk_canvas_core INTERFACE)
target_compile_features(vk_canvas_core INTERFACE cxx_std_17)
target_link_libraries(vk_canvas_core INTERFACE vk_canvas_engine)
if(VCE_WITH_TEXT)
    target_link_libraries(vk_canvas_core INTERFACE vk_canvas_text)
endif()
if(VCE_BUILD_UI)
    target_link_libraries(vk_canvas_core INTERFACE vk_canvas_ui)
endif()

# Say so once per configure for each target that links it. Deferred to the end of
# the top-level directory so every consumer target exists by then.
function(_vce_warn_core_umbrella dir)
    get_property(_targets DIRECTORY ${dir} PROPERTY BUILDSYSTEM_TARGETS)
    foreach(_t ${_targets})
        get_target_property(_type ${_t} TYPE)
        if(_type STREQUAL "INTERFACE_LIBRARY")
            get_target_property(_libs ${_t} INTERFACE_LINK_LIBRARIES)
        else()
            get_target_property(_libs ${_t} LINK_LIBRARIES)
        endif()
        if(_libs AND "vk_canvas_core" IN_LIST _libs AND NOT _t STREQUAL "vk_canvas_core")
            message(DEPRECATION
                "target '${_t}' links vk_canvas_core, which is deprecated and will "
                "be removed next release. Link vk_canvas_engine (shapes + GPU), "
                "plus vk_canvas_text for text and vk_canvas_ui for the widget "
                "toolkit. See CHANGELOG.tex.")
        endif()
    endforeach()
    get_property(_subs DIRECTORY ${dir} PROPERTY SUBDIRECTORIES)
    foreach(_s ${_subs})
        _vce_warn_core_umbrella(${_s})
    endforeach()
endfunction()
cmake_language(DEFER DIRECTORY ${CMAKE_SOURCE_DIR} CALL _vce_warn_core_umbrella ${CMAKE_SOURCE_DIR})

# The tests, probes, benchmarks and tools are in the sibling repository
# test-vulkan-canvas-engine (it builds this tree and registers every ctest test).
