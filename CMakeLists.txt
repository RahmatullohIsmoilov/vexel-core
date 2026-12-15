# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 The VexelUI Authors
#
# vexel-core: Layer 1 (libvexel) modules + Layer 2 (vexel-ui) framework.
#
# Phase 1: native windowing (Win32 / Wayland / X11) and the 2D renderer
# (Direct2D / Vulkan / Blend2D). Install rules and the find_package(VexelCore)
# package for vexel-pro are added with the ABI freeze (Phase 4) / vexel-pro
# (Phase 5).

cmake_minimum_required(VERSION 3.24)

project(VexelCore
    VERSION 0.0.1
    DESCRIPTION "VexelUI core: dual-mode C++20/C11 GUI engine"
    HOMEPAGE_URL "https://vexelui.dev"
    LANGUAGES C CXX)

# ---------------------------------------------------------------------------
# Options
# ---------------------------------------------------------------------------
option(VEXEL_ENABLE_SANITIZERS "Build with AddressSanitizer + UndefinedBehaviorSanitizer (MSVC: ASan only)" OFF)
option(VEXEL_BUILD_PYTHON "Build the nanobind Python module skeleton (full bindings: Phase 4)" OFF)
option(VEXEL_BUILD_FRAMEWORK "Build the Layer 2 vexel-ui framework target" ON)
option(VEXEL_BUILD_EXAMPLES "Build examples" ${PROJECT_IS_TOP_LEVEL})
option(VEXEL_BUILD_TESTS "Build tests and CI gates (C11 header check, size gate)" ${PROJECT_IS_TOP_LEVEL})
option(VEXEL_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" ON)
option(BUILD_SHARED_LIBS "Build Layer 1/2 modules as shared libraries" OFF)
set(VEXEL_MAX_BINARY_BYTES "5000000" CACHE STRING "Ceiling for the stripped hello_window binary (bytes)")

if(VEXEL_BUILD_PYTHON AND VEXEL_ENABLE_SANITIZERS)
    message(FATAL_ERROR
        "VEXEL_BUILD_PYTHON and VEXEL_ENABLE_SANITIZERS cannot be combined: an ASan-instrumented "
        "extension needs the sanitizer runtime preloaded into the Python interpreter.")
endif()
if(VEXEL_BUILD_PYTHON AND NOT VEXEL_BUILD_FRAMEWORK)
    message(FATAL_ERROR "VEXEL_BUILD_PYTHON requires VEXEL_BUILD_FRAMEWORK=ON")
endif()

# ---------------------------------------------------------------------------
# Language standards and global settings
# ---------------------------------------------------------------------------
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_C_VISIBILITY_PRESET hidden)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)
set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(PROJECT_IS_TOP_LEVEL AND NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

list(APPEND CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake")
include(VexelCompilerOptions)
include(VexelPlatform)
include(VexelText)
include(VexelA11y)
vexel_setup_sanitizers()
# After the sanitizer flags so third-party code is instrumented consistently.
vexel_add_blend2d()
vexel_add_text_dependencies()
vexel_add_accesskit()

find_package(Threads REQUIRED)

# ---------------------------------------------------------------------------
# Module helper
# ---------------------------------------------------------------------------
# vexel_add_module(<target> <EXPORT_TAG> <private-src-dir> SOURCES ... DEPENDS ...)
#   - public include dir: include/ (C11 ABI headers only)
#   - private include dir: the module's own src/ directory
#   - VX_BUILDING_<TAG> while compiling, VX_STATIC for static builds
function(vexel_add_module target tag private_dir)
    cmake_parse_arguments(ARG "" "" "SOURCES;DEPENDS" ${ARGN})
    add_library(${target} ${ARG_SOURCES})
    string(REPLACE "vexel-" "" short_name "${target}")
    add_library(Vexel::${short_name} ALIAS ${target})
    target_include_directories(${target}
        PUBLIC
            ${PROJECT_SOURCE_DIR}/include
        PRIVATE
            ${private_dir})
    target_compile_definitions(${target} PRIVATE VX_BUILDING_${tag})
    if(NOT BUILD_SHARED_LIBS)
        target_compile_definitions(${target} PUBLIC VX_STATIC)
    endif()
    if(ARG_DEPENDS)
        target_link_libraries(${target} PUBLIC ${ARG_DEPENDS})
    endif()
    set_target_properties(${target} PROPERTIES
        EXPORT_NAME ${short_name}
        VERSION ${PROJECT_VERSION}
        SOVERSION ${PROJECT_VERSION_MAJOR})
    vexel_configure_target(${target})
endfunction()

# ---------------------------------------------------------------------------
# Layer 1: libvexel (each module is link-independent of every other module
# and of Layer 2; they share only vexel-base)
# ---------------------------------------------------------------------------
set(VEXEL_LIB_DIR "${PROJECT_SOURCE_DIR}/src/lib")

vexel_add_module(vexel-base BASE "${VEXEL_LIB_DIR}/base"
    SOURCES "${VEXEL_LIB_DIR}/base/base.cpp")

vexel_add_module(vexel-window WINDOW "${VEXEL_LIB_DIR}/window"
    SOURCES
        "${VEXEL_LIB_DIR}/window/window.cpp"
        "${VEXEL_LIB_DIR}/window/keymap.cpp"
        "${VEXEL_LIB_DIR}/window/backend_headless.cpp"
        "${VEXEL_LIB_DIR}/window/backend_win32.cpp"
        "${VEXEL_LIB_DIR}/window/screen_bounds_win32.cpp"
        "${VEXEL_LIB_DIR}/window/clipboard_win32.cpp"
        "${VEXEL_LIB_DIR}/window/backend_x11.cpp"
        "${VEXEL_LIB_DIR}/window/backend_wayland.cpp"
        "${VEXEL_LIB_DIR}/window/dnd.cpp"
        "${VEXEL_LIB_DIR}/window/dnd_win32.cpp"
        "${VEXEL_LIB_DIR}/window/desktop.cpp"
        "${VEXEL_LIB_DIR}/window/desktop_win32.cpp"
        "${VEXEL_LIB_DIR}/window/desktop_linux.cpp"
        "${VEXEL_LIB_DIR}/window/dbus.cpp"
    DEPENDS vexel-base Threads::Threads)

vexel_add_module(vexel-render RENDER "${VEXEL_LIB_DIR}/render"
    SOURCES
        "${VEXEL_LIB_DIR}/render/canvas.cpp"
        "${VEXEL_LIB_DIR}/render/render_pass.cpp"
        "${VEXEL_LIB_DIR}/render/backend_software.cpp"
        "${VEXEL_LIB_DIR}/render/backend_d2d.cpp"
        "${VEXEL_LIB_DIR}/render/backend_vulkan.cpp"
    DEPENDS vexel-base Threads::Threads)
vexel_link_system(vexel-render blend2d::blend2d)

if(WIN32)
    foreach(t vexel-window vexel-render)
        target_compile_definitions(${t} PRIVATE
            WINVER=0x0A00 _WIN32_WINNT=0x0A00 UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
    endforeach()
    # Phase 5: ole32/shell32/comctl32/shlwapi for drag and drop, dialogs and
    # the tray icon (WinRT toasts load combase.dll at run time).
    target_link_libraries(vexel-window PRIVATE user32 dwmapi advapi32 imm32 ole32 oleaut32 shell32 uuid gdi32)
    target_link_libraries(vexel-render PRIVATE user32 gdi32 d2d1 d3d11 dxgi dxguid dcomp)
endif()
if(VEXEL_HAVE_X11)
    foreach(t vexel-window vexel-render)
        target_compile_definitions(${t} PRIVATE VEXEL_HAVE_X11)
        target_include_directories(${t} SYSTEM PRIVATE ${X11_INCLUDE_DIR})
        target_link_libraries(${t} PRIVATE ${X11_LIBRARIES})
    endforeach()
endif()
if(VEXEL_HAVE_WAYLAND)
    vexel_wayland_protocols(vexel_wl_sources vexel_wl_include)
    target_sources(vexel-window PRIVATE ${vexel_wl_sources})
    foreach(t vexel-window vexel-render)
        target_compile_definitions(${t} PRIVATE VEXEL_HAVE_WAYLAND)
        target_include_directories(${t} SYSTEM PRIVATE ${vexel_wl_include})
        vexel_link_system(${t} vexel_wayland_client)
    endforeach()
    if(VEXEL_HAVE_XKBCOMMON)
        target_compile_definitions(vexel-window PRIVATE VEXEL_HAVE_XKBCOMMON)
        vexel_link_system(vexel-window vexel_xkbcommon)
    endif()
endif()
if(VEXEL_HAVE_VULKAN)
    target_compile_definitions(vexel-render PRIVATE VEXEL_HAVE_VULKAN)
    vexel_link_system(vexel-render Vulkan::Headers)
    target_link_libraries(vexel-render PRIVATE ${CMAKE_DL_LIBS})
endif()
message(STATUS "VexelUI backends: x11=${VEXEL_HAVE_X11} wayland=${VEXEL_HAVE_WAYLAND} xkbcommon=${VEXEL_HAVE_XKBCOMMON} "
               "vulkan=${VEXEL_HAVE_VULKAN} direct2d=${WIN32} software=blend2d")

vexel_add_module(vexel-text TEXT "${VEXEL_LIB_DIR}/text"
    SOURCES
        "${VEXEL_LIB_DIR}/text/text.cpp"
        "${VEXEL_LIB_DIR}/text/fonts.cpp"
        "${VEXEL_LIB_DIR}/text/system_fonts.cpp"
        "${VEXEL_LIB_DIR}/text/atlas.cpp"
        "${VEXEL_LIB_DIR}/text/shaper.cpp"
        "${VEXEL_LIB_DIR}/text/layout_query.cpp"
    DEPENDS vexel-base)
foreach(dep vexel_harfbuzz vexel_freetype vexel_sheenbidi vexel_libunibreak)
    vexel_link_system(vexel-text ${dep})
endforeach()
if(WIN32)
    target_compile_definitions(vexel-text PRIVATE
        WINVER=0x0A00 _WIN32_WINNT=0x0A00 UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_link_libraries(vexel-text PRIVATE dwrite)
elseif(VEXEL_HAVE_FONTCONFIG)
    target_compile_definitions(vexel-text PRIVATE VEXEL_HAVE_FONTCONFIG)
    target_link_libraries(vexel-text PRIVATE Fontconfig::Fontconfig)
endif()
if(VEXEL_HAVE_PNG_GLYPHS)
    target_compile_definitions(vexel-text PRIVATE VEXEL_HAVE_PNG_GLYPHS)
endif()
message(STATUS "VexelUI text: harfbuzz ${VEXEL_HARFBUZZ_TAG}, freetype ${VEXEL_FREETYPE_TAG}, "
               "fontconfig=${VEXEL_HAVE_FONTCONFIG}, png glyphs=${VEXEL_HAVE_PNG_GLYPHS}")

vexel_add_module(vexel-layout LAYOUT "${VEXEL_LIB_DIR}/layout"
    SOURCES "${VEXEL_LIB_DIR}/layout/layout.cpp" "${VEXEL_LIB_DIR}/layout/solver.cpp"
    DEPENDS vexel-base)

vexel_add_module(vexel-a11y A11Y "${VEXEL_LIB_DIR}/a11y"
    SOURCES "${VEXEL_LIB_DIR}/a11y/a11y.cpp"
    DEPENDS vexel-base)
if(VEXEL_HAVE_ACCESSKIT)
    target_compile_definitions(vexel-a11y PRIVATE VEXEL_HAVE_ACCESSKIT)
    vexel_link_system(vexel-a11y vexel_accesskit)
endif()
if(WIN32)
    target_compile_definitions(vexel-a11y PRIVATE
        WINVER=0x0A00 _WIN32_WINNT=0x0A00 UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_link_libraries(vexel-a11y PRIVATE user32)
endif()
message(STATUS "VexelUI a11y: accesskit=${VEXEL_HAVE_ACCESSKIT} (${VEXEL_ACCESSKIT_VERSION}-${VEXEL_ACCESSKIT_BUILD})")

# ---------------------------------------------------------------------------
# Layer 2: vexel-ui (framework). Builds strictly on the public C11 ABI: its
# private include dir is src/framework only, never src/lib.
# ---------------------------------------------------------------------------
if(VEXEL_BUILD_FRAMEWORK)
    vexel_add_module(vexel-ui UI "${PROJECT_SOURCE_DIR}/src/framework"
        SOURCES
            "${PROJECT_SOURCE_DIR}/src/framework/app.cpp"
            "${PROJECT_SOURCE_DIR}/src/framework/paint.cpp"
            "${PROJECT_SOURCE_DIR}/src/framework/plugin_registry.cpp"
            "${PROJECT_SOURCE_DIR}/src/framework/signal.cpp"
            "${PROJECT_SOURCE_DIR}/src/framework/theme.cpp"
            "${PROJECT_SOURCE_DIR}/src/framework/ui_window.cpp"
            "${PROJECT_SOURCE_DIR}/src/framework/widget.cpp"
            "${PROJECT_SOURCE_DIR}/src/framework/widget_text_input.cpp"
            "${PROJECT_SOURCE_DIR}/src/framework/widgets_basic.cpp"
            "${PROJECT_SOURCE_DIR}/src/framework/widgets_popup.cpp"
            "${PROJECT_SOURCE_DIR}/src/framework/widgets_pack.cpp"
            "${PROJECT_SOURCE_DIR}/src/framework/widget_tree_view.cpp"
            "${PROJECT_SOURCE_DIR}/src/framework/widget_table.cpp"
            "${PROJECT_SOURCE_DIR}/src/framework/widgets_menu.cpp"
            "${PROJECT_SOURCE_DIR}/src/framework/widget_spin_box.cpp"
            "${PROJECT_SOURCE_DIR}/src/framework/widget_text_area.cpp"
            "${PROJECT_SOURCE_DIR}/src/framework/widgets_pickers.cpp"
            "${PROJECT_SOURCE_DIR}/src/framework/widgets_scroll.cpp"
            "${PROJECT_SOURCE_DIR}/src/framework/desktop_ui.cpp"
            "${PROJECT_SOURCE_DIR}/src/framework/dialogs_ui.cpp"
        DEPENDS vexel-window vexel-render vexel-text vexel-layout vexel-a11y)
endif()

# ---------------------------------------------------------------------------
# Subprojects
# ---------------------------------------------------------------------------
if(VEXEL_BUILD_EXAMPLES)
    add_subdirectory(examples)
endif()

if(VEXEL_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

if(VEXEL_BUILD_PYTHON)
    add_subdirectory(bindings/python)
endif()

message(STATUS "VexelCore ${PROJECT_VERSION}: sanitizers=${VEXEL_ENABLE_SANITIZERS} "
               "python=${VEXEL_BUILD_PYTHON} framework=${VEXEL_BUILD_FRAMEWORK} "
               "shared=${BUILD_SHARED_LIBS}")
