# ui/ — the toolkit layer above the engine.
#
# It draws through Canvas and reads FrameInput; it owns no window, device or
# swapchain, and it must never include Vulkan or the gpu/ headers. `vk_canvas_ui`
# is a sibling target to the engine modules; the compatibility umbrella
# `vk_canvas_core` links it for one transition cycle so existing consumers keep
# their include paths.

include(${CMAKE_CURRENT_SOURCE_DIR}/../cmake/VceModules.cmake)

add_library(vk_canvas_ui STATIC
    state.cc
    context.cc
    widgets_text_fit.cc
    widgets_text_field.cc
    widgets_toggle.cc
    widgets_radio.cc
    widgets_stepper.cc
    widgets_slider.cc
    widgets_segmented.cc
    widgets_dropdown.cc
    widgets_scroll_list.cc
    widgets_table.cc
    widgets_button.cc
    widgets_group_header.cc
    ctx_label.cc
    ctx_toggle.cc
    ctx_radio.cc
    ctx_slider.cc
    ctx_button.cc
    ctx_text_field.cc
    ctx_scroll_list.cc
    textarea.cc
    plotview.cc
    pager.cc
    pager_draw.cc
)

target_include_directories(vk_canvas_ui PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/theme
)

vce_canvas_module_settings(vk_canvas_ui)

# The demo is a consumer of the toolkit, not part of it. It builds for the
# tests and on explicit request; a normal app target does not compile it.
option(VCE_BUILD_UI_DEMO "Build the vk_canvas_ui_demo settings-screen example" OFF)
if(BUILD_TESTING OR VCE_BUILD_UI_DEMO)
    add_library(vk_canvas_ui_demo STATIC demo/settings_screen.cc)
    target_link_libraries(vk_canvas_ui_demo PUBLIC vk_canvas_ui)
    vce_canvas_module_settings(vk_canvas_ui_demo)
endif()

# ui draws shapes through Canvas (draw) and text through TextCanvas (text), so it
# links vk_canvas_text; the widget toolkit is what pulls the font libraries in.
# This target's SOURCE and headers are Vulkan-free (enforced by
# tools/check_deps.py); the link line still carries libvulkan because
# vk_canvas_text links vk_canvas_gpu and font_gpu publicly. What ui/ may include
# and call is the rule, not a transitive loader.
target_link_libraries(vk_canvas_ui PUBLIC
    vk_canvas_text
    vk_canvas_draw
    vk_canvas_base
)

# The widget tests live in the sibling repository test-vulkan-canvas-engine (tests/ui).
