# ── app_shell_generate_min_text_size(<font files...>) ────────────────────────
#
# Emits ${CMAKE_BINARY_DIR}/generated/ui_min_text_size.gen.h and defines the
# target `generate_ui_min_text_size`. app_shell itself no longer includes the
# header: computeUiMetrics(shortSide, minReadablePx) takes the floor as a value.
# An app that wants the generated constant can include the header and pass its
# kMinReadableTextSizePx; add_dependencies(... generate_ui_min_text_size) only
# for that use, not for app_shell itself.
#
# The value it computes is the smallest device-pixel size at which the given
# faces can still be rendered legibly — derived from their own outline geometry
# by vulkan_font_engine's min_text_size tool. That makes it a per-APPLICATION
# number, not a library constant: it depends on the fonts the app ships, and the
# emitted floor is the WORST case across them. List exactly the faces the app
# actually loads; one left out here could render below its own floor.
#
# Built through ExternalProject_Add rather than add_subdirectory because the
# tool independently builds FreeType, which collides by target name with the
# copy vk_canvas_text already builds for its text engine.
#
# NOT usable when cross-compiling: the tool has to RUN on the build machine.
# Android copies the header out of a desktop build tree instead — see
# android/CMakeLists.txt in any consumer that has an Android target.

include(ExternalProject)

function(app_shell_generate_min_text_size)
    set(_fonts ${ARGN})
    # Needs the engine's tools/min_text_size; stop early, naming the variable.
    include(${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../../cmake/VceFontEngine.cmake)
    vce_require_font_engine()
    if(NOT _fonts)
        message(FATAL_ERROR "app_shell_generate_min_text_size() needs at least one font file")
    endif()

    set(_install_dir ${CMAKE_BINARY_DIR}/min-text-size-install)
    if(WIN32)
        set(_bin min_text_size.exe)
    else()
        set(_bin min_text_size)
    endif()

    ExternalProject_Add(min_text_size_ext
        # FONT_ENGINE_DIR, the one variable that says where the font engine is
        # (cmake/VceFontEngine.cmake). The engine is its own repository, not a
        # child of vk_canvas, so there is no path to derive from VK_CANVAS_DIR.
        SOURCE_DIR ${FONT_ENGINE_DIR}/tools/min_text_size
        CMAKE_ARGS
            -G${CMAKE_GENERATOR}
            -DCMAKE_BUILD_TYPE=Release
            -DCMAKE_C_COMPILER=${CMAKE_C_COMPILER}
            -DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}
            -DCMAKE_CXX_FLAGS=${CMAKE_CXX_FLAGS}
            -DCMAKE_C_FLAGS=${CMAKE_C_FLAGS}
        INSTALL_COMMAND ${CMAKE_COMMAND} -E copy
            <BINARY_DIR>/${_bin} ${_install_dir}/${_bin}
        BUILD_BYPRODUCTS ${_install_dir}/${_bin})

    set(_header ${CMAKE_BINARY_DIR}/generated/ui_min_text_size.gen.h)
    add_custom_command(
        OUTPUT ${_header}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_BINARY_DIR}/generated
        COMMAND ${_install_dir}/${_bin} --emit-header ${_header} 0.5 512 ${_fonts}
        DEPENDS min_text_size_ext ${_fonts}
        COMMENT "Computing minimum readable UI text size from font geometry")
    add_custom_target(generate_ui_min_text_size DEPENDS ${_header})
endfunction()
