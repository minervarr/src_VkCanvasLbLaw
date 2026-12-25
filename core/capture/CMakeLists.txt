# vk_canvas_capture — headless UI-capture runner (dev tooling).
#
# Renders app-supplied Scenarios off-screen via VK_EXT_headless_surface and
# writes a lossless PNG tree. Consumers gate this on a Debug build. It links no
# platform backend: no Wayland, no Win32, no monitor query.

add_library(vk_canvas_capture STATIC capture.cc)

target_include_directories(vk_canvas_capture PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

target_compile_features(vk_canvas_capture PUBLIC cxx_std_17)
if(MSVC)
    target_compile_options(vk_canvas_capture PRIVATE /utf-8)
else()
    target_compile_options(vk_canvas_capture PRIVATE -O2)
endif()

target_link_libraries(vk_canvas_capture PUBLIC vk_canvas_engine)
