# VceShaders.cmake — reusable Slang → SPIR-V compilation for vulkan_canvas_engine.
#
# A consumer (the library itself, or an app embedding it) gets the canvas/font
# engine's shaders compiled without re-deriving the slangc invocation.
#
#   vce_compile_slang(<target_name> <out_dir> <shader_src_dir> <name> [<name> ...])
#
# compiles each <name>.slang in <shader_src_dir> to <out_dir>/<name>.spv with
# slangc, and groups the results under an ALL custom target named <target_name>
# (add_dependencies(<your_lib> <target_name>) to force them to build first).
#
# The slangc binary is resolved once, in this order:
#   1. -DVCE_SLANGC=/path/to/slangc (explicit override, cached)
#   2. $VULKAN_SDK/bin/slangc (Bin/slangc.exe on a Windows host)
#   3. slangc on PATH
# If none of them finds it, configuring fails with a message saying what to set.
# There is deliberately no hard-coded SDK install path.

if(NOT VCE_SLANGC)
    unset(VCE_SLANGC CACHE)
    find_program(VCE_SLANGC NAMES slangc
        HINTS "$ENV{VULKAN_SDK}/bin" "$ENV{VULKAN_SDK}/Bin"
        DOC "Path to the Slang compiler (slangc) from the Vulkan SDK")
endif()
if(NOT VCE_SLANGC)
    message(FATAL_ERROR
        "slangc (the Slang compiler) was not found. Install the Vulkan SDK and "
        "set VULKAN_SDK, put slangc on PATH, or pass -DVCE_SLANGC=/path/to/slangc.")
endif()

# vk_canvas's shaders_src (every canvas shader lives there, including the shared
# output_encode.slang), resolved HERE rather than inside the function below. Inside a function CMAKE_CURRENT_LIST_DIR is the CALLER's directory, not
# this file's — which silently produced <consumer>/shaders_src and an include
# that could not be found.
get_filename_component(VCE_SHARED_SHADER_INCLUDE
                       "${CMAKE_CURRENT_LIST_DIR}/../shaders_src" ABSOLUTE)

function(vce_compile_slang_stage TARGET_NAME OUT_DIR SHADER_SRC_DIR STAGE)
    file(MAKE_DIRECTORY ${OUT_DIR})
    # That directory is always on the include path, whichever shader directory
    # is being compiled, so a consumer's own shaders can include the canvas's
    # shared output_encode.slang (slangc resolves #include relative to the
    # including file only).
    set(_vce_shared_include ${VCE_SHARED_SHADER_INCLUDE})
    # Depend on every .slang in the directory, not just the entry point being
    # compiled: shaders that #include a shared source (e.g. an fp16 variant that
    # wraps the fp32 one) would otherwise go stale whenever the included file
    # changed, silently shipping a mismatched .spv.
    file(GLOB _slang_sources ${SHADER_SRC_DIR}/*.slang)
    file(GLOB _vce_shared_sources ${_vce_shared_include}/*.slang)
    list(APPEND _slang_sources ${_vce_shared_sources})
    # SPIR-V 1.3, not Slang's direct-emission default of 1.5. The renderer asks
    # for a Vulkan 1.1 instance/device, where 1.5 modules are invalid (the
    # validation layer rejects them with VUID-VkShaderModuleCreateInfo-pCode-08737).
    # Going through glslang is what pins the module version; the graphics stage
    # comes from each entry point's [shader(...)] attribute, compute must be
    # named because Slang cannot infer it from the signature.
    set(_vce_stage_args -entry main)
    if(STAGE)
        list(APPEND _vce_stage_args -stage ${STAGE})
    endif()
    set(_spv_outputs "")
    foreach(SHADER ${ARGN})
        add_custom_command(
            OUTPUT  ${OUT_DIR}/${SHADER}.spv
            COMMAND ${VCE_SLANGC} ${SHADER_SRC_DIR}/${SHADER}.slang
                              ${_vce_stage_args}
                              -o ${OUT_DIR}/${SHADER}.spv
                              -target spirv
                              -emit-spirv-via-glsl
                              -profile glsl_450
                              # Slang's default is -O1. The shipped shaders were
                              # therefore compiled at a lower level than the C++
                              # they accompany; -O2 already drops the shape
                              # fragment shader from 550 to 450 SPIR-V
                              # instructions with no semantic change.
                              -O2
                              -I ${SHADER_SRC_DIR}
                              -I ${_vce_shared_include}
            DEPENDS ${SHADER_SRC_DIR}/${SHADER}.slang ${_slang_sources}
            COMMENT "Compiling ${SHADER}.slang"
        )
        list(APPEND _spv_outputs ${OUT_DIR}/${SHADER}.spv)
    endforeach()
    add_custom_target(${TARGET_NAME} ALL DEPENDS ${_spv_outputs})
endfunction()

# Graphics shaders: the stage is read from the entry point's [shader(...)].
function(vce_compile_slang TARGET_NAME OUT_DIR SHADER_SRC_DIR)
    vce_compile_slang_stage(${TARGET_NAME} ${OUT_DIR} ${SHADER_SRC_DIR} "" ${ARGN})
endfunction()
