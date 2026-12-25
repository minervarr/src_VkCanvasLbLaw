# Where the font engine lives, and whether this build uses it at all.
#
# vk_canvas does NOT contain the font engine. It is a separate repository,
# https://github.com/minervarr/vulkan_font_engine (split layout: the sibling
# src-vulkan-font-engine), and a build that wants text wires it in through ONE variable:
#
#   FONT_ENGINE_DIR   the vulkan_font_engine checkout (the directory holding its
#                     core/ and shaders_src/). Default: a sibling of this
#                     repository, <this repo>/../src-vulkan-font-engine.
#   VCE_WITH_TEXT     ON (default): build vk_canvas_text and vk_canvas_ui, which
#                     need the engine. OFF: shapes only; the engine is never
#                     looked at, never configured and need not exist.
#
# Consumers either clone the engine next to vk_canvas, or add it as their own
# submodule (e.g. framework/src-vulkan-font-engine) and pass
# -DFONT_ENGINE_DIR=<that path>. One copy per checkout; vk_canvas never vendors
# a second one.

include_guard(GLOBAL)

option(VCE_WITH_TEXT
    "Build text (vk_canvas_text, vk_canvas_ui); needs the font engine at FONT_ENGINE_DIR" ON)

get_filename_component(_vce_repo_root "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
get_filename_component(_vce_default_font_engine
    "${_vce_repo_root}/../src-vulkan-font-engine" ABSOLUTE)
set(FONT_ENGINE_DIR "${_vce_default_font_engine}" CACHE PATH
    "vulkan_font_engine checkout (src-vulkan-font-engine); default: sibling of this repository")

# Call from anything that needs the engine. Stops with a message that names the
# variable and the clone URL; never called when VCE_WITH_TEXT is OFF.
function(vce_require_font_engine)
    if(NOT EXISTS "${FONT_ENGINE_DIR}/core/CMakeLists.txt")
        message(FATAL_ERROR
            "vk_canvas text needs the font engine, but FONT_ENGINE_DIR='${FONT_ENGINE_DIR}' "
            "has no core/CMakeLists.txt.\n"
            "  Clone it:  git clone https://github.com/minervarr/src-vulkan-font-engine <dir>\n"
            "  then pass  -DFONT_ENGINE_DIR=<dir>  (or clone it beside vk_canvas, the default),\n"
            "  or configure shapes-only with -DVCE_WITH_TEXT=OFF.")
    endif()
endfunction()
