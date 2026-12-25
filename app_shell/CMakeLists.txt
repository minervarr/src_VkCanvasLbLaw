# ── app_shell ────────────────────────────────────────────────────────────────
#
# The application shell: the Host/AppView seam, its three real implementations,
# and the small pure-logic modules every app built on it needs (where files
# live, one type scale, which way round the window is).
#
# Two kinds of target, and the split is deliberate:
#
#   app_shell            — portable, links NOTHING. Pure logic plus headers.
#   app_shell_win32      — one platform's Host each. These link that platform's
#   app_shell_wayland      vk_canvas backend and its system libraries.
#   app_shell_android
#
# A consumer links `app_shell` plus exactly one of the others. The tests below
# link neither: they compile the pure sources directly, which is the property
# that keeps them honest.

cmake_minimum_required(VERSION 3.22)

set(APP_SHELL_DIR ${CMAKE_CURRENT_SOURCE_DIR} CACHE INTERNAL "app_shell source root")
# Default to the enclosing Vk_Canvas checkout. A consumer may still override
# this before add_subdirectory(); the enclosing tree is the normal case now
# that app_shell is part of the framework rather than a sibling repository.
set(VK_CANVAS_DIR ${CMAKE_CURRENT_LIST_DIR}/.. CACHE PATH
    "Vk_Canvas source root; app_shell needs its core headers and one backend")

# The min-text-size generator remains available for apps that want to measure
# their own fonts (cmake/AppShellMinTextSize.cmake), but app_shell itself no
# longer consumes its header: UiMetrics takes the floor as an argument.
list(APPEND CMAKE_MODULE_PATH ${CMAKE_CURRENT_SOURCE_DIR}/cmake)
set(CMAKE_MODULE_PATH ${CMAKE_MODULE_PATH} PARENT_SCOPE)

# ── The portable half ────────────────────────────────────────────────────────
#
# ui_metrics.cc is the only portable file that includes anything of vk_canvas's
# (layout/type_scale.hh, the base-layer type scale). It links no engine target
# and needs no build-generated header.
# app_paths.cc is the DESKTOP answer to exeDir()/stateDir(): probe the OS for
# where the binary is, and $HOME for where to write. Neither question means
# anything on Android, where both are handed to the app for free — so there the
# same two functions come from os/app_paths_android.cc instead (compiled into
# app_shell_android), and this file is left out entirely. Building both is a
# duplicate-symbol link error, which is exactly the right failure for two
# implementations of one seam.
set(APP_SHELL_SOURCES ui_metrics.cc ui_orientation.cc utf16_utf8.cc)
if(NOT ANDROID)
    list(APPEND APP_SHELL_SOURCES app_paths.cc)
endif()

add_library(app_shell STATIC ${APP_SHELL_SOURCES})

# app_shell links no engine target, so it carries the include paths itself: the
# five module directories (core/gpu holds platform.hh and the AssetReader seam,
# asset_io.hh). It needs nothing from any other repository.
target_include_directories(app_shell PUBLIC
    ${APP_SHELL_DIR}
    ${VK_CANVAS_DIR}/core/base
    ${VK_CANVAS_DIR}/core/color
    ${VK_CANVAS_DIR}/core/geom
    ${VK_CANVAS_DIR}/core/paint
    ${VK_CANVAS_DIR}/core/input
    ${VK_CANVAS_DIR}/core/layout
    ${VK_CANVAS_DIR}/core/draw
    ${VK_CANVAS_DIR}/core/gpu)

target_compile_features(app_shell PUBLIC cxx_std_17)

# ── The three things an application tells its shell ─────────────────────────
#
# All three are cache variables with working defaults, so app_shell configures
# and builds on its own; a consumer sets them BEFORE add_subdirectory().
#
#   APP_SHELL_STATE_HOME  — directory name under $HOME for what the app WRITES.
#                           Empty (default) means beside the executable, which
#                           keeps a build tree and a portable tarball one
#                           self-contained folder; a name is what a system
#                           package needs, since /opt is root-owned.
#   APP_SHELL_APP_NAME    — names the log file and the Android logcat tag.
#   APP_SHELL_WIN_CLASS   — the Win32 window class. Only has to be unique per
#                           process; it is a cache variable purely so an app
#                           that already shipped one keeps it.
set(APP_SHELL_STATE_HOME "" CACHE STRING
    "Directory name under $HOME for files the app writes. Empty = beside the executable.")
set(APP_SHELL_APP_NAME "app" CACHE STRING
    "Base name for the log file and the Android logcat tag.")
set(APP_SHELL_WIN_CLASS "AppShellMain" CACHE STRING
    "Win32 window class name for the main window.")
# The title the USER reads, and the Wayland app_id the compositor matches
# against a .desktop file. Separate from APP_SHELL_APP_NAME, which names a log
# file and a logcat tag and so wants to be a bare identifier: this one wants
# capitals and spaces. Both desktop hosts used to have "Matrix Player" written
# into them, which is one application's name inside the file that must know no
# application — and it meant a second consumer's window announced itself as the
# first one's.
set(APP_SHELL_WINDOW_TITLE "App" CACHE STRING
    "Window title shown to the user (and the Wayland app_id, lowercased by the app).")
set(APP_SHELL_APP_ID "app" CACHE STRING
    "Wayland app_id / desktop-file base name. Reverse-DNS or a plain slug.")

set(APP_SHELL_NAME_DEFS
    APP_SHELL_LOG_NAME="${APP_SHELL_APP_NAME}"
    APP_SHELL_LOG_NAME_W=L"${APP_SHELL_APP_NAME}"
    APP_SHELL_WINDOW_CLASS=L"${APP_SHELL_WIN_CLASS}"
    APP_SHELL_WINDOW_TITLE="${APP_SHELL_WINDOW_TITLE}"
    APP_SHELL_WINDOW_TITLE_W=L"${APP_SHELL_WINDOW_TITLE}"
    APP_SHELL_APP_ID="${APP_SHELL_APP_ID}")

target_compile_definitions(app_shell PUBLIC ${APP_SHELL_NAME_DEFS})
if(APP_SHELL_STATE_HOME)
    target_compile_definitions(app_shell PRIVATE
        APP_SHELL_STATE_HOME="${APP_SHELL_STATE_HOME}")
endif()

# ── The three hosts ──────────────────────────────────────────────────────────
#
# Each is guarded on the platform AND on its vk_canvas backend actually being
# present, so a build tree that only configured one of them defines only that
# one — the same shape audio_engine uses for ae_alsa/ae_jack.
if(WIN32)
    add_library(app_shell_win32 STATIC os/win32_host.cc)
    target_link_libraries(app_shell_win32 PUBLIC app_shell)
    target_include_directories(app_shell_win32 PUBLIC ${VK_CANVAS_DIR}/platform/windows)
    # ole32/shell32: the folder picker (IFileOpenDialog) and ShellExecuteW.
    target_link_libraries(app_shell_win32 PUBLIC dbghelp winmm ole32 shell32)
elseif(ANDROID)
    # native_app_glue ships inside the NDK, so only the consumer knows where it
    # is. It must be set before this file is read.
    if(NOT APP_SHELL_NATIVE_APP_GLUE_DIR)
        message(FATAL_ERROR
            "app_shell on Android needs APP_SHELL_NATIVE_APP_GLUE_DIR "
            "(the NDK's sources/android/native_app_glue)")
    endif()
    # activity_bridge.cc is the C++ end of
    # platform/android/java/io/nava/appshell/AppShellActivity.java. The Java
    # half is NOT compiled here — it is Gradle's — so a consumer must add that
    # directory to its own sourceSets:
    #
    #   sourceSets.main.java.srcDirs += '<app_shell>/platform/android/java'
    #
    # Without it the JNI method lookups simply fail and every service this
    # file offers becomes a no-op, which is a quiet degradation rather than a
    # crash — see the exception handling in activity_bridge.cc.
    add_library(app_shell_android STATIC
        os/activity_bridge.cc
        os/android_host.cc
        os/app_paths_android.cc
        os/launch_intent.cc
        os/safe_area.cc
        os/storage_permission.cc)
    target_link_libraries(app_shell_android PUBLIC app_shell android log)
    target_include_directories(app_shell_android PUBLIC
        ${APP_SHELL_DIR}/os
        ${APP_SHELL_NATIVE_APP_GLUE_DIR}
        ${VK_CANVAS_DIR}/platform/android)
else()
    add_library(app_shell_wayland STATIC os/wayland_host.cc)
    target_link_libraries(app_shell_wayland PUBLIC app_shell)
    target_include_directories(app_shell_wayland PUBLIC ${VK_CANVAS_DIR}/platform/linux)
endif()

# ── Reference sample for the on-demand frame contract ────────────────────────
#
# os/idle_sample.cc is a complete Wayland app (Host + FrameScheduler + Renderer)
# used to measure idle cost; docs/PERFORMANCE.md "Render on demand". It needs the
# engine, so it exists only where the dev superbuild defined those targets. It
# sits beside <build>/assets so FileAssetReader finds the shaders.
if(TARGET app_shell_wayland AND TARGET vk_canvas_wayland AND TARGET vk_canvas_engine)
    add_executable(idle_sample os/idle_sample.cc)
    target_link_libraries(idle_sample PRIVATE app_shell app_shell_wayland
        vk_canvas_wayland vk_canvas_engine)
    set_target_properties(idle_sample PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
    if(TARGET compile_canvas_shaders)
        add_dependencies(idle_sample compile_canvas_shaders compile_canvas_compute_shaders)
    endif()
endif()

# The four CPU-only tests live in the sibling repository test-vulkan-canvas-engine (tests/app_shell).
