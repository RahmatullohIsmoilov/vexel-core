# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 The VexelUI Authors

set(VEXEL_PUBLIC_HEADERS base window desktop render text layout a11y ui vexel)
set(gen_dir "${CMAKE_CURRENT_BINARY_DIR}/header_check")

# ---------------------------------------------------------------------------
# Gate 1: every public header compiles standalone as strict ISO C11
# (-std=c11, no GNU extensions, -Wpedantic -Werror) and as C++20.
# Built as part of ALL, so any regular build fails on a header violation.
# ---------------------------------------------------------------------------
set(c_sources "")
set(cxx_sources "")
foreach(h IN LISTS VEXEL_PUBLIC_HEADERS)
    set(body "/* Generated: strict standalone check for <vexel/${h}.h>. */\n#include <vexel/${h}.h>\n#include <vexel/${h}.h> /* include guard */\nint vx_header_check_${h}(void);\nint vx_header_check_${h}(void) { return (sizeof(vx_result) == 4U && VX_VERSION_MAJOR(VX_API_VERSION) < 1024U) ? 0 : 1; }\n")
    file(CONFIGURE OUTPUT "${gen_dir}/c11_${h}.c" CONTENT "${body}" @ONLY)
    file(CONFIGURE OUTPUT "${gen_dir}/cxx20_${h}.cpp" CONTENT "${body}" @ONLY)
    list(APPEND c_sources "${gen_dir}/c11_${h}.c")
    list(APPEND cxx_sources "${gen_dir}/cxx20_${h}.cpp")
endforeach()

add_library(vexel-c11-header-check OBJECT ${c_sources})
set_target_properties(vexel-c11-header-check PROPERTIES
    C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
target_include_directories(vexel-c11-header-check PRIVATE "${PROJECT_SOURCE_DIR}/include")
vexel_configure_target(vexel-c11-header-check)
if(NOT MSVC)
    target_compile_options(vexel-c11-header-check PRIVATE -pedantic-errors)
endif()

add_library(vexel-cxx-header-check OBJECT ${cxx_sources})
set_target_properties(vexel-cxx-header-check PROPERTIES
    CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_include_directories(vexel-cxx-header-check PRIVATE "${PROJECT_SOURCE_DIR}/include")
vexel_configure_target(vexel-cxx-header-check)

# ---------------------------------------------------------------------------
# Unit tests. Each Layer 1 test links ONLY its own module, proving the
# modules are link-independent (in particular vexel-window never needs
# vexel-ui).
# ---------------------------------------------------------------------------
# LeakSanitizer is unavailable on Windows; MSVC ASan aborts if asked for it.
if(WIN32)
    set(VEXEL_SANITIZER_ENV "UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1")
else()
    set(VEXEL_SANITIZER_ENV
        "ASAN_OPTIONS=detect_leaks=1:abort_on_error=1:strict_string_checks=1"
        "UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1")
endif()
# Unit tests run on the headless window backend and the CPU renderer so they
# are deterministic and need no display. Native backends are exercised by the
# native_* tests below.
set(VEXEL_TEST_ENV ${VEXEL_SANITIZER_ENV}
    "VEXEL_WINDOW_BACKEND=headless" "VEXEL_RENDER_BACKEND=software")

function(vexel_add_test name)
    cmake_parse_arguments(ARG "" "" "SOURCES;LIBS" ${ARGN})
    add_executable(${name} ${ARG_SOURCES})
    target_link_libraries(${name} PRIVATE ${ARG_LIBS})
    target_include_directories(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    vexel_configure_target(${name})
    add_test(NAME ${name} COMMAND ${name})
    set_tests_properties(${name} PROPERTIES
        TIMEOUT 60
        ENVIRONMENT "${VEXEL_TEST_ENV}")
endfunction()

vexel_add_test(test_window_standalone SOURCES test_window_standalone.cpp LIBS vexel-window)
# Same test at 150%: logical vs physical sizes, damage and hitboxes.
add_test(NAME test_window_standalone.scale150 COMMAND test_window_standalone)
set_tests_properties(test_window_standalone.scale150 PROPERTIES
    TIMEOUT 60
    ENVIRONMENT "${VEXEL_TEST_ENV};VEXEL_SCALE=1.5")
# Phase 5 desktop integration, Layer 1 only: owned windows, loop tasks,
# drag and drop between windows, and every service missing (no session bus).
vexel_add_test(test_desktop_window SOURCES test_desktop_window.cpp LIBS vexel-window)
# Linux: the D-Bus and helper paths end to end on a private session bus:
# no services, a fake zenity, then mock portal / tray host / notification
# services (tools/mock_desktop links vexel-window's private D-Bus client, so
# it needs the static library).
if(UNIX AND NOT APPLE AND NOT BUILD_SHARED_LIBS)
    find_program(VEXEL_DBUS_RUN_SESSION dbus-run-session)
    add_executable(mock_desktop tools/mock_desktop.cpp)
    target_include_directories(mock_desktop PRIVATE "${PROJECT_SOURCE_DIR}/src/lib/window")
    target_link_libraries(mock_desktop PRIVATE vexel-window)
    vexel_configure_target(mock_desktop)
    add_executable(test_desktop_dbus test_desktop_dbus.cpp)
    target_link_libraries(test_desktop_dbus PRIVATE vexel-window)
    target_include_directories(test_desktop_dbus PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_definitions(test_desktop_dbus PRIVATE "VEXEL_MOCK_DESKTOP=\"$<TARGET_FILE:mock_desktop>\"")
    add_dependencies(test_desktop_dbus mock_desktop)
    vexel_configure_target(test_desktop_dbus)
    if(VEXEL_DBUS_RUN_SESSION)
        add_test(NAME test_desktop_dbus COMMAND ${VEXEL_DBUS_RUN_SESSION} -- $<TARGET_FILE:test_desktop_dbus>)
    else()
        add_test(NAME test_desktop_dbus COMMAND test_desktop_dbus)
    endif()
    set_tests_properties(test_desktop_dbus PROPERTIES
        TIMEOUT 120 SKIP_RETURN_CODE 77
        ENVIRONMENT "${VEXEL_TEST_ENV}")
endif()
vexel_add_test(test_render SOURCES test_render.cpp LIBS vexel-render)
vexel_add_test(test_layout SOURCES test_layout.cpp LIBS vexel-layout)

# Layout fuzzing: random flex/grid trees from a fixed seed sequence, checked
# for finite frames, determinism and incremental == fresh solves. Run under
# ASan/UBSan by the sanitizer CI jobs. With clang, -DVEXEL_LIBFUZZER=ON also
# builds a coverage-guided libFuzzer binary:
#   ./build/tests/fuzz_layout -max_total_time=300
vexel_add_test(test_layout_fuzz SOURCES test_layout_fuzz.cpp LIBS vexel-layout)
set_tests_properties(test_layout_fuzz PROPERTIES TIMEOUT 300)
option(VEXEL_LIBFUZZER "Build the libFuzzer layout target (clang only)" OFF)
if(VEXEL_LIBFUZZER AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    add_executable(fuzz_layout test_layout_fuzz.cpp)
    target_link_libraries(fuzz_layout PRIVATE vexel-layout)
    target_compile_definitions(fuzz_layout PRIVATE VEXEL_LIBFUZZER)
    target_compile_options(fuzz_layout PRIVATE -fsanitize=fuzzer,address,undefined)
    target_link_options(fuzz_layout PRIVATE -fsanitize=fuzzer,address,undefined)
    vexel_configure_target(fuzz_layout)
endif()
vexel_add_test(test_a11y SOURCES test_a11y.cpp LIBS vexel-a11y)

# vexel-text on its own: shaping, wrapping, bidi, carets and selections with
# the subset fonts in tests/fonts (no window, no renderer).
vexel_add_test(test_text SOURCES test_text.cpp LIBS vexel-text)
target_compile_definitions(test_text PRIVATE
    VEXEL_TEST_FONT_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fonts"
    VEXEL_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
if(VEXEL_HAVE_PNG_GLYPHS)
    target_compile_definitions(test_text PRIVATE VEXEL_TEST_PNG_GLYPHS)
endif()

# Frame-time budget (16.7 ms) for a long multi-script document scrolled and
# edited headless: shaping (vexel-text), layout (vexel-layout) and software
# painting (vexel-render). Enforced in optimized builds without sanitizers.
vexel_add_test(bench_long_document SOURCES bench_long_document.cpp LIBS vexel-text vexel-layout vexel-render)
target_compile_definitions(bench_long_document PRIVATE
    VEXEL_TEST_FONT_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fonts"
    VEXEL_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
if(NOT VEXEL_ENABLE_SANITIZERS)
    target_compile_definitions(bench_long_document PRIVATE
        $<$<CONFIG:Release,RelWithDebInfo,MinSizeRel>:VEXEL_BENCH_ENFORCE>)
endif()
set_tests_properties(bench_long_document PROPERTIES LABELS bench TIMEOUT 300)
add_test(NAME bench_long_document.scale2 COMMAND bench_long_document --scale 2)
set_tests_properties(bench_long_document.scale2 PROPERTIES LABELS bench TIMEOUT 300
    ENVIRONMENT "${VEXEL_TEST_ENV}")

if(VEXEL_BUILD_FRAMEWORK)
    vexel_add_test(test_plugins SOURCES test_plugins.cpp LIBS vexel-ui)
    vexel_add_test(test_framework SOURCES test_framework.cpp LIBS vexel-ui)
    # Phase 5 in Framework mode: windows, reparenting, pop-outs, widget drag
    # and drop (pointer, keyboard, OS), built-in dialogs, last-window quit.
    vexel_add_test(test_desktop_ui SOURCES test_desktop_ui.cpp LIBS vexel-ui)
    vexel_add_test(test_widget_pack SOURCES test_widget_pack.cpp LIBS vexel-ui)

    # Section 5.1 budgets for Layer 2 (see bench_framework.cpp): every frame
    # < 16.7 ms with ~600 widgets, long text and a 10,000-row list; input ->
    # present <= 16.7 ms. Enforced in optimized builds without sanitizers.
    vexel_add_test(bench_framework SOURCES bench_framework.cpp LIBS vexel-ui)
    target_compile_definitions(bench_framework PRIVATE
        VEXEL_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
    if(NOT VEXEL_ENABLE_SANITIZERS)
        target_compile_definitions(bench_framework PRIVATE
            $<$<CONFIG:Release,RelWithDebInfo,MinSizeRel>:VEXEL_BENCH_ENFORCE>)
    endif()
    set_tests_properties(bench_framework PROPERTIES LABELS bench TIMEOUT 300)
    add_test(NAME bench_framework.scale1_5 COMMAND bench_framework)
    set_tests_properties(bench_framework.scale1_5 PROPERTIES LABELS bench TIMEOUT 300
        ENVIRONMENT "${VEXEL_TEST_ENV};VEXEL_SCALE=1.5")
    # Reported, not enforced (see bench_framework.cpp).
    add_test(NAME bench_framework.scale2 COMMAND bench_framework)
    set_tests_properties(bench_framework.scale2 PROPERTIES LABELS bench TIMEOUT 300
        ENVIRONMENT "${VEXEL_TEST_ENV};VEXEL_SCALE=2;VEXEL_BENCH_REPORT_ONLY=1")

    # Phase 4: the same budgets for each of the 12 widgets of the core widget
    # pack (see bench_widget_pack.cpp), per widget: worst frame < 16.7 ms and
    # input -> present <= 16.7 ms, at scale 1 and 1.5.
    vexel_add_test(bench_widget_pack SOURCES bench_widget_pack.cpp LIBS vexel-ui)
    if(NOT VEXEL_ENABLE_SANITIZERS)
        target_compile_definitions(bench_widget_pack PRIVATE
            $<$<CONFIG:Release,RelWithDebInfo,MinSizeRel>:VEXEL_BENCH_ENFORCE>)
    endif()
    set_tests_properties(bench_widget_pack PROPERTIES LABELS bench TIMEOUT 300)
    add_test(NAME bench_widget_pack.scale1_5 COMMAND bench_widget_pack)
    set_tests_properties(bench_widget_pack.scale1_5 PROPERTIES LABELS bench TIMEOUT 300
        ENVIRONMENT "${VEXEL_TEST_ENV};VEXEL_SCALE=1.5")

    # A pure C11 program consuming the whole ABI and linking every module.
    vexel_add_test(test_c11_consumer SOURCES c11_consumer.c LIBS vexel-ui)
    set_target_properties(test_c11_consumer PROPERTIES
        C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
    if(NOT MSVC)
        target_compile_options(test_c11_consumer PRIVATE -pedantic-errors)
    endif()

    # Gate 2: Layer 2 sources use only public headers.
    add_test(NAME layering
        COMMAND ${CMAKE_COMMAND}
            -DFRAMEWORK_DIR=${PROJECT_SOURCE_DIR}/src/framework
            -P ${PROJECT_SOURCE_DIR}/cmake/CheckLayering.cmake)
endif()

# Gate 3: stripped hello_window must stay under the size ceiling. The
# budget is for optimized builds: Debug and sanitizer builds skip it.
if(TARGET hello_window)
    if(NOT VEXEL_ENABLE_SANITIZERS AND NOT CMAKE_BUILD_TYPE STREQUAL "Debug")
        add_test(NAME binary_size.hello_window
            COMMAND ${CMAKE_COMMAND}
                -DBINARY=$<TARGET_FILE:hello_window>
                -DOUT=${CMAKE_CURRENT_BINARY_DIR}/hello_window.stripped$<TARGET_FILE_SUFFIX:hello_window>
                -DSTRIP=${CMAKE_STRIP}
                -DMAX_BYTES=${VEXEL_MAX_BINARY_BYTES}
                -P ${PROJECT_SOURCE_DIR}/cmake/CheckBinarySize.cmake)
    endif()
    add_test(NAME run.hello_window COMMAND hello_window --frames 5)
    set_tests_properties(run.hello_window PROPERTIES
        TIMEOUT 30
        ENVIRONMENT "${VEXEL_TEST_ENV}")

    # Gate 4: idle budget (< 20 MB private working set when idle, ~0% CPU).
    # Windows always has a desktop, so there it measures the real window and
    # Direct2D on the machine's GPU driver, driver memory included.
    # budget.own_memory.* repeats it on WARP (VEXEL_D3D_DRIVER=warp), which
    # shows VexelUI's own share apart from the GPU driver's. Linux runs
    # headless here because a display is not guaranteed; CI repeats it on X11
    # and Wayland. Sanitizer runtimes inflate memory, so skip it there.
    if(WIN32)
        set(VEXEL_BUDGET_ENV ${VEXEL_SANITIZER_ENV})
        # Windows counts process CPU time in 15.6 ms ticks: in a 2 s window
        # one stray tick reads as 0.78% (over the 0.5% budget) even with no
        # wakeup and no frame. 10 s keeps one tick at 0.16%, as in CI.
        set(VEXEL_IDLE_SECONDS 10)
    else()
        set(VEXEL_BUDGET_ENV ${VEXEL_TEST_ENV})
        set(VEXEL_IDLE_SECONDS 2)
    endif()
    if(NOT VEXEL_ENABLE_SANITIZERS)
        add_test(NAME budget.idle.hello_window COMMAND hello_window --measure-idle ${VEXEL_IDLE_SECONDS})
        set_tests_properties(budget.idle.hello_window PROPERTIES
            TIMEOUT 60
            ENVIRONMENT "${VEXEL_BUDGET_ENV}")
        # Same budget after maximize, sidebar animation and restore (twice):
        # memory must come back down after real use, not only at startup.
        add_test(NAME budget.idle_after_use.hello_window
                 COMMAND hello_window --exercise --measure-idle ${VEXEL_IDLE_SECONDS} --mem-report)
        set_tests_properties(budget.idle_after_use.hello_window PROPERTIES
            TIMEOUT 60
            ENVIRONMENT "${VEXEL_BUDGET_ENV}")
        if(WIN32)
            set(VEXEL_OWN_MEMORY_ENV ${VEXEL_SANITIZER_ENV} "VEXEL_D3D_DRIVER=warp")
            add_test(NAME budget.own_memory.hello_window
                     COMMAND hello_window --exercise --measure-idle ${VEXEL_IDLE_SECONDS} --mem-report)
            set_tests_properties(budget.own_memory.hello_window PROPERTIES
                TIMEOUT 60
                ENVIRONMENT "${VEXEL_OWN_MEMORY_ENV}")
        endif()
    endif()
endif()

# Framework mode (Layer 2) budgets, on the widget gallery: the same idle and
# memory rules as Library mode (the 5 MB size budget is enforced for Library
# mode's hello_window; hello_app's size is reported against it, because
# AccessKit's prebuilt screen-reader stack alone is ~4.5 MB on Linux), plus memory with the 10,000-row list
# scrolled (< 30 MB private) and startup to the first presented frame
# (< 100 ms warm, Library and Framework mode). Like the idle budget they run
# on the real desktop on Windows and headless on Linux (CI repeats the
# Linux ones on a real X server, see the native section).
if(TARGET widget_gallery)
    if(NOT VEXEL_ENABLE_SANITIZERS AND NOT CMAKE_BUILD_TYPE STREQUAL "Debug")
        add_test(NAME binary_size.hello_app
            COMMAND ${CMAKE_COMMAND}
                -DBINARY=$<TARGET_FILE:hello_app>
                -DOUT=${CMAKE_CURRENT_BINARY_DIR}/hello_app.stripped$<TARGET_FILE_SUFFIX:hello_app>
                -DSTRIP=${CMAKE_STRIP}
                -DMAX_BYTES=${VEXEL_MAX_BINARY_BYTES}
                -DREPORT_ONLY=ON
                -P ${PROJECT_SOURCE_DIR}/cmake/CheckBinarySize.cmake)
    endif()
    add_test(NAME run.widget_gallery COMMAND widget_gallery --frames 5)
    add_test(NAME run.hello_app COMMAND hello_app --frames 5)
    set_tests_properties(run.widget_gallery run.hello_app PROPERTIES TIMEOUT 30 ENVIRONMENT "${VEXEL_TEST_ENV}")
    if(NOT VEXEL_ENABLE_SANITIZERS)
        add_test(NAME budget.idle.widget_gallery COMMAND widget_gallery --measure-idle ${VEXEL_IDLE_SECONDS})
        add_test(NAME budget.list10k.widget_gallery COMMAND widget_gallery --measure-list 2)
        set_tests_properties(budget.idle.widget_gallery budget.list10k.widget_gallery PROPERTIES
            TIMEOUT 60 RUN_SERIAL TRUE ENVIRONMENT "${VEXEL_BUDGET_ENV}")
        add_test(NAME bench.startup.framework
                 COMMAND bench_framework --startup $<TARGET_FILE:widget_gallery> --startup)
        add_test(NAME bench.startup.library
                 COMMAND bench_framework --startup $<TARGET_FILE:hello_window> --startup)
        set_tests_properties(bench.startup.framework bench.startup.library PROPERTIES
            LABELS bench TIMEOUT 120 RUN_SERIAL TRUE ENVIRONMENT "${VEXEL_BUDGET_ENV}")
    endif()
endif()

# Phase 4: the same budgets on the widget pack gallery (all 12 pack widgets,
# a 2,000-node tree, a 100,000-row table): < 20 MB private and ~0% CPU,
# <= 1 wakeup/s idle; after using every widget with the keyboard (menus,
# tree expanded and paged, table paged to the end, text typed and undone,
# calendar and palette, splitter, tabs, tooltip) < 30 MB private and idle
# again (0% CPU, <= 1 wakeup/s); first frame < 100 ms warm. Per-widget frame
# time and input latency are bench_widget_pack.
if(TARGET widget_pack_gallery)
    add_test(NAME run.widget_pack_gallery COMMAND widget_pack_gallery --frames 5)
    set_tests_properties(run.widget_pack_gallery PROPERTIES TIMEOUT 30 ENVIRONMENT "${VEXEL_TEST_ENV}")
    if(NOT VEXEL_ENABLE_SANITIZERS)
        # Startup first: right after the 50 s load test the CPU is hot and
        # its clock lower, which is not what a user starting the app sees.
        if(TARGET bench_framework)
            add_test(NAME bench.startup.widget_pack
                     COMMAND bench_framework --startup $<TARGET_FILE:widget_pack_gallery> --startup)
            set_tests_properties(bench.startup.widget_pack PROPERTIES
                LABELS bench TIMEOUT 120 RUN_SERIAL TRUE ENVIRONMENT "${VEXEL_BUDGET_ENV}")
        endif()
        add_test(NAME budget.idle.widget_pack_gallery
                 COMMAND widget_pack_gallery --measure-idle ${VEXEL_IDLE_SECONDS})
        add_test(NAME budget.load.widget_pack_gallery
                 COMMAND widget_pack_gallery --measure-load ${VEXEL_IDLE_SECONDS})
        set_tests_properties(budget.idle.widget_pack_gallery budget.load.widget_pack_gallery PROPERTIES
            TIMEOUT 90 RUN_SERIAL TRUE ENVIRONMENT "${VEXEL_BUDGET_ENV}")
    endif()
endif()

# ---------------------------------------------------------------------------
# Native chrome tests: real OS windows driven by synthetic input (SendInput on
# Windows, XTest on X11). They move windows on the desktop, so they carry the
# "native" label and the default test presets exclude them. Run them with
#   ctest --preset windows-native     (Windows)
#   ctest --preset linux-native       (Linux: each test starts its own Xvfb
#                                      or headless Wayland compositor, so your
#                                      desktop is never touched)
# They exit 77 (skipped) when no display, Xvfb or compositor is available.
# ---------------------------------------------------------------------------
function(vexel_add_native_test name)
    cmake_parse_arguments(ARG "" "" "SOURCES;LIBS;ENV" ${ARGN})
    if(NOT TARGET ${name})
        add_executable(${name} ${ARG_SOURCES})
        target_link_libraries(${name} PRIVATE vexel-window vexel-render ${ARG_LIBS})
        target_include_directories(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/native")
        vexel_configure_target(${name})
    endif()
endfunction()

if(WIN32)
    vexel_add_native_test(test_chrome_win32 SOURCES native/test_chrome_win32.cpp LIBS user32 gdi32 dwmapi advapi32)
    add_test(NAME native.chrome.win32 COMMAND test_chrome_win32)
    set_tests_properties(native.chrome.win32 PROPERTIES
        LABELS native TIMEOUT 300 SKIP_RETURN_CODE 77 RUN_SERIAL TRUE)
    # Phase 5: dialogs, tray, toasts, owned windows and OLE drag and drop
    # (SendInput, only onto the test's own windows and its "foreign app").
    vexel_add_native_test(test_desktop_win32 SOURCES native/test_desktop_win32.cpp
        LIBS user32 ole32 shell32 comctl32)
    add_test(NAME native.desktop.win32 COMMAND test_desktop_win32)
    set_tests_properties(native.desktop.win32 PROPERTIES
        LABELS native TIMEOUT 180 SKIP_RETURN_CODE 77 RUN_SERIAL TRUE)
    # WM_CHAR and IMM32 compositions, posted to the test's own window only.
    vexel_add_native_test(test_text_input_win32 SOURCES native/test_text_input_win32.cpp LIBS user32 imm32)
    add_test(NAME native.text_input.win32 COMMAND test_text_input_win32)
    set_tests_properties(native.text_input.win32 PROPERTIES
        LABELS native TIMEOUT 120 SKIP_RETURN_CODE 77 RUN_SERIAL TRUE)
    # The installed Microsoft Japanese IME and Microsoft Pinyin driven with
    # real key presses (only into the test's own foreground window). Skipped
    # where neither language is installed, as on CI runners.
    vexel_add_native_test(test_ime_keys_win32 SOURCES native/test_ime_keys_win32.cpp LIBS user32 imm32)
    add_test(NAME native.ime_keys.win32 COMMAND test_ime_keys_win32)
    set_tests_properties(native.ime_keys.win32 PROPERTIES
        LABELS native TIMEOUT 120 SKIP_RETURN_CODE 77 RUN_SERIAL TRUE)
    # Framework mode: OS input event (SendInput, only into the test's own
    # foreground window) to presented frame, <= 16.7 ms.
    if(VEXEL_BUILD_FRAMEWORK)
        vexel_add_native_test(test_ui_latency SOURCES native/test_ui_latency.cpp LIBS vexel-ui user32)
        if(NOT VEXEL_ENABLE_SANITIZERS)
            target_compile_definitions(test_ui_latency PRIVATE
                $<$<CONFIG:Release,RelWithDebInfo,MinSizeRel>:VEXEL_BENCH_ENFORCE>)
        endif()
        add_test(NAME native.latency.win32 COMMAND test_ui_latency)
        set_tests_properties(native.latency.win32 PROPERTIES
            LABELS native TIMEOUT 120 SKIP_RETURN_CODE 77 RUN_SERIAL TRUE)
    endif()
    # AccessKit -> UI Automation, read by a UIA client thread in the test.
    if(VEXEL_HAVE_ACCESSKIT)
        vexel_add_native_test(test_a11y_uia_win32 SOURCES native/test_a11y_uia_win32.cpp
            LIBS vexel-a11y user32 ole32 oleaut32 uuid)
        add_test(NAME native.a11y.uia.win32 COMMAND test_a11y_uia_win32)
        set_tests_properties(native.a11y.uia.win32 PROPERTIES
            LABELS native TIMEOUT 120 SKIP_RETURN_CODE 77 RUN_SERIAL TRUE)
        # docs/checklists/phase-3.md steps 1-10 and 12 on the real widget
        # gallery: SendInput clicks, drags and keys, read back through UI
        # Automation, screen pixels and the gallery's process counters.
        if(TARGET widget_gallery)
            vexel_add_native_test(test_gallery_win32 SOURCES native/test_gallery_win32.cpp
                LIBS user32 gdi32 ole32 oleaut32 uuid psapi dwmapi advapi32)
            add_dependencies(test_gallery_win32 widget_gallery)
            add_test(NAME native.gallery.win32
                     COMMAND test_gallery_win32 $<TARGET_FILE:widget_gallery>)
            set_tests_properties(native.gallery.win32 PROPERTIES
                LABELS native TIMEOUT 240 RUN_SERIAL TRUE)
        endif()
        # docs/checklists/phase-4.md: the 12 pack widgets read and operated
        # the way Narrator does, through UI Automation and SendInput.
        if(TARGET widget_pack_gallery)
            vexel_add_native_test(test_pack_gallery_win32 SOURCES native/test_pack_gallery_win32.cpp
                LIBS user32 ole32 oleaut32 uuid psapi advapi32)
            add_dependencies(test_pack_gallery_win32 widget_pack_gallery)
            add_test(NAME native.pack.win32
                     COMMAND test_pack_gallery_win32 $<TARGET_FILE:widget_pack_gallery>)
            set_tests_properties(native.pack.win32 PROPERTIES
                LABELS native TIMEOUT 240 RUN_SERIAL TRUE)
        endif()
        # The text_editor example read from another process, like Narrator.
        if(TARGET text_editor)
            vexel_add_native_test(test_text_editor_uia_win32 SOURCES native/test_text_editor_uia_win32.cpp
                LIBS user32 ole32 oleaut32 uuid)
            add_dependencies(test_text_editor_uia_win32 text_editor)
            add_test(NAME native.editor.uia.win32
                     COMMAND test_text_editor_uia_win32 $<TARGET_FILE:text_editor>)
            set_tests_properties(native.editor.uia.win32 PROPERTIES
                LABELS native TIMEOUT 120 RUN_SERIAL TRUE)
            # Axe.Windows, the rules engine of Accessibility Insights FastPass
            # (needs the .NET SDK; the first run restores its NuGet package).
            find_program(VEXEL_DOTNET dotnet)
            if(VEXEL_DOTNET)
                # run_axe.cmake picks a .NET 8 SDK when installed and skips
                # (prints "SKIP  <reason>") where no SDK's compiler can run.
                add_test(NAME native.editor.axe.win32
                         COMMAND "${CMAKE_COMMAND}" "-DDOTNET=${VEXEL_DOTNET}"
                                 "-DPROJECT=${CMAKE_CURRENT_SOURCE_DIR}/tools/axe_scan/axe_scan.csproj"
                                 "-DEDITOR=$<TARGET_FILE:text_editor>"
                                 "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/axe"
                                 -P "${CMAKE_CURRENT_SOURCE_DIR}/tools/axe_scan/run_axe.cmake")
                set_tests_properties(native.editor.axe.win32 PROPERTIES
                    LABELS native TIMEOUT 600 RUN_SERIAL TRUE SKIP_REGULAR_EXPRESSION "SKIP  ")
            endif()
        endif()
    endif()
elseif(VEXEL_HAVE_X11 AND X11_XTest_FOUND)
    vexel_add_native_test(test_chrome_x11 SOURCES native/test_chrome_x11.cpp)
    target_compile_definitions(test_chrome_x11 PRIVATE VEXEL_HAVE_X11)
    target_include_directories(test_chrome_x11 SYSTEM PRIVATE ${X11_INCLUDE_DIR})
    target_link_libraries(test_chrome_x11 PRIVATE ${X11_LIBRARIES} ${X11_XTest_LIB})
    # Each test starts its own private X server (Xvfb) through
    # native/x11_session.sh, so nothing is clicked or changed on the desktop
    # you are logged in to. "wm" runs openbox there (or VEXEL_TEST_X11_WM).
    set(x11_session "${CMAKE_CURRENT_SOURCE_DIR}/native/x11_session.sh")
    foreach(scale 1.0 1.5)
        add_test(NAME native.chrome.x11.scale${scale}
                 COMMAND sh "${x11_session}" wm $<TARGET_FILE:test_chrome_x11>)
        set_tests_properties(native.chrome.x11.scale${scale} PROPERTIES
            LABELS native TIMEOUT 300 SKIP_RETURN_CODE 77 RUN_SERIAL TRUE
            ENVIRONMENT "VEXEL_WINDOW_BACKEND=x11;VEXEL_SCALE=${scale}")
    endforeach()
    # Phase 5: XDND between the app's windows, from and to another X client.
    vexel_add_native_test(test_dnd_x11 SOURCES native/test_dnd_x11.cpp)
    target_include_directories(test_dnd_x11 SYSTEM PRIVATE ${X11_INCLUDE_DIR})
    target_link_libraries(test_dnd_x11 PRIVATE ${X11_LIBRARIES} ${X11_XTest_LIB})
    add_test(NAME native.dnd.x11 COMMAND sh "${x11_session}" nowm $<TARGET_FILE:test_dnd_x11>)
    set_tests_properties(native.dnd.x11 PROPERTIES
        LABELS native TIMEOUT 120 SKIP_RETURN_CODE 77 RUN_SERIAL TRUE
        ENVIRONMENT "VEXEL_WINDOW_BACKEND=x11")
    # Typed text, non-Latin keysyms and dead-key composition through XIM.
    vexel_add_native_test(test_text_input_x11 SOURCES native/test_text_input_x11.cpp)
    target_include_directories(test_text_input_x11 SYSTEM PRIVATE ${X11_INCLUDE_DIR})
    target_link_libraries(test_text_input_x11 PRIVATE ${X11_LIBRARIES} ${X11_XTest_LIB})
    add_test(NAME native.text_input.x11
             COMMAND sh "${x11_session}" nowm $<TARGET_FILE:test_text_input_x11>)
    # Real CJK composition: a private ibus-daemon (libpinyin) over XIM.
    add_test(NAME native.ime.ibus.x11
             COMMAND sh "${x11_session}" nowm sh "${CMAKE_CURRENT_SOURCE_DIR}/native/ibus_session.sh"
                     $<TARGET_FILE:test_text_input_x11> --ibus)
    # The same Pinyin steps through a private Fcitx 5 (fcitx5-chinese-addons).
    add_test(NAME native.ime.fcitx5.x11
             COMMAND sh "${x11_session}" nowm sh "${CMAKE_CURRENT_SOURCE_DIR}/native/fcitx5_session.sh"
                     $<TARGET_FILE:test_text_input_x11> --fcitx)
    set_tests_properties(native.ime.fcitx5.x11 PROPERTIES
        LABELS native TIMEOUT 120 SKIP_RETURN_CODE 77 RUN_SERIAL TRUE)
    set_tests_properties(native.text_input.x11 native.ime.ibus.x11 PROPERTIES
        LABELS native TIMEOUT 120 SKIP_RETURN_CODE 77 RUN_SERIAL TRUE)
    # Live scale changes through Xft.dpi and XSETTINGS (no VEXEL_SCALE), with
    # a window manager and with none (the backend's own move/resize).
    foreach(mode wm nowm)
        add_test(NAME native.chrome.x11.scale_change.${mode}
                 COMMAND sh "${x11_session}" ${mode} $<TARGET_FILE:test_chrome_x11> --scale-change)
        set_tests_properties(native.chrome.x11.scale_change.${mode} PROPERTIES
            LABELS native TIMEOUT 300 SKIP_RETURN_CODE 77 RUN_SERIAL TRUE
            ENVIRONMENT "VEXEL_WINDOW_BACKEND=x11")
    endforeach()
    # AccessKit -> AT-SPI read by pyatspi, on a private D-Bus/AT-SPI bus.
    # The window is moved and every extent must be where it is drawn on
    # screen: at scale 1 and 1.5, borderless with no window manager, and
    # decorated (reparented into an openbox frame).
    vexel_add_native_test(test_a11y_atspi SOURCES native/test_a11y_atspi.cpp LIBS vexel-a11y)
    target_link_libraries(test_a11y_atspi PRIVATE ${X11_LIBRARIES})
    foreach(scale 1.0 1.5)
        add_test(NAME native.a11y.atspi.x11.scale${scale}
                 COMMAND sh "${x11_session}" nowm sh "${CMAKE_CURRENT_SOURCE_DIR}/native/atspi_session.sh"
                         $<TARGET_FILE:test_a11y_atspi> "${CMAKE_CURRENT_SOURCE_DIR}/native/atspi_check.py")
        add_test(NAME native.a11y.atspi.x11.wm.scale${scale}
                 COMMAND sh "${x11_session}" wm sh "${CMAKE_CURRENT_SOURCE_DIR}/native/atspi_session.sh"
                         $<TARGET_FILE:test_a11y_atspi> "${CMAKE_CURRENT_SOURCE_DIR}/native/atspi_check.py"
                         --decorated)
        set_tests_properties(native.a11y.atspi.x11.scale${scale} native.a11y.atspi.x11.wm.scale${scale} PROPERTIES
            LABELS native TIMEOUT 150 SKIP_RETURN_CODE 77 RUN_SERIAL TRUE ENVIRONMENT "VEXEL_SCALE=${scale}")
    endforeach()
    # The real text_editor read like Orca reads it (window, buttons, the
    # document's Text interface, actions), its idle CPU and wakeups with the
    # client connected, and Close. Same private X server and AT-SPI bus.
    if(TARGET text_editor)
        # Moved on screen at scale 1 and 1.5: "Clear" must stay where drawn.
        foreach(scale 1.0 1.5)
            add_test(NAME native.editor.atspi.x11.scale${scale}
                     COMMAND sh "${x11_session}" nowm sh "${CMAKE_CURRENT_SOURCE_DIR}/native/atspi_session.sh"
                             sh "${CMAKE_CURRENT_SOURCE_DIR}/native/editor_atspi.sh" $<TARGET_FILE:text_editor>
                             "${CMAKE_CURRENT_SOURCE_DIR}/native/editor_atspi_check.py")
            set_tests_properties(native.editor.atspi.x11.scale${scale} PROPERTIES
                LABELS native TIMEOUT 120 SKIP_RETURN_CODE 77 RUN_SERIAL TRUE ENVIRONMENT "VEXEL_SCALE=${scale}")
        endforeach()
    endif()
    # Framework mode: OS input event (XTest) to presented frame, <= 16.7 ms.
    if(VEXEL_BUILD_FRAMEWORK)
        vexel_add_native_test(test_ui_latency SOURCES native/test_ui_latency.cpp LIBS vexel-ui)
        target_include_directories(test_ui_latency SYSTEM PRIVATE ${X11_INCLUDE_DIR})
        target_link_libraries(test_ui_latency PRIVATE ${X11_LIBRARIES} ${X11_XTest_LIB})
        if(NOT VEXEL_ENABLE_SANITIZERS)
            target_compile_definitions(test_ui_latency PRIVATE
                $<$<CONFIG:Release,RelWithDebInfo,MinSizeRel>:VEXEL_BENCH_ENFORCE>)
        endif()
        add_test(NAME native.latency.x11 COMMAND sh "${x11_session}" nowm $<TARGET_FILE:test_ui_latency>)
        set_tests_properties(native.latency.x11 PROPERTIES
            LABELS native TIMEOUT 120 SKIP_RETURN_CODE 77 RUN_SERIAL TRUE)
    endif()
    # Framework mode: the widget gallery's 12 widgets as Orca reads them
    # (roles, names, states, actions, focus, modal, popups) and Close.
    if(TARGET widget_gallery)
        add_test(NAME native.gallery.atspi.x11
                 COMMAND sh "${x11_session}" nowm sh "${CMAKE_CURRENT_SOURCE_DIR}/native/atspi_session.sh"
                         sh "${CMAKE_CURRENT_SOURCE_DIR}/native/gallery_atspi.sh" $<TARGET_FILE:widget_gallery>
                         "${CMAKE_CURRENT_SOURCE_DIR}/native/gallery_atspi_check.py")
        set_tests_properties(native.gallery.atspi.x11 PROPERTIES
            LABELS native TIMEOUT 150 SKIP_RETURN_CODE 77 RUN_SERIAL TRUE)
        # docs/checklists/phase-3.md steps 1-12, driven like a person would:
        # XTest clicks, drags and key presses on the real gallery under a
        # window manager, checked through AT-SPI, screen pixels and /proc.
        add_test(NAME native.gallery.checklist.x11
                 COMMAND sh "${x11_session}" wm sh "${CMAKE_CURRENT_SOURCE_DIR}/native/atspi_session.sh"
                         sh "${CMAKE_CURRENT_SOURCE_DIR}/native/gallery_atspi.sh" $<TARGET_FILE:widget_gallery>
                         "${CMAKE_CURRENT_SOURCE_DIR}/native/gallery_checklist_x11.py")
        # Step 6 with real Pinyin: a private ibus-daemon (libpinyin) types 你好.
        add_test(NAME native.gallery.pinyin.x11
                 COMMAND sh "${x11_session}" wm sh "${CMAKE_CURRENT_SOURCE_DIR}/native/ibus_session.sh"
                         sh "${CMAKE_CURRENT_SOURCE_DIR}/native/atspi_session.sh"
                         sh "${CMAKE_CURRENT_SOURCE_DIR}/native/gallery_atspi.sh" $<TARGET_FILE:widget_gallery>
                         "${CMAKE_CURRENT_SOURCE_DIR}/native/gallery_checklist_x11.py" --pinyin)
        set_tests_properties(native.gallery.checklist.x11 native.gallery.pinyin.x11 PROPERTIES
            LABELS native TIMEOUT 300 SKIP_RETURN_CODE 77 RUN_SERIAL TRUE)
    endif()
    # Phase 4: the 12 pack widgets read and operated like Orca does, with
    # real key presses and clicks (XTest), then the idle budget with the
    # screen reader client connected (docs/checklists/phase-4.md).
    if(TARGET widget_pack_gallery)
        add_test(NAME native.pack.x11
                 COMMAND sh "${x11_session}" nowm sh "${CMAKE_CURRENT_SOURCE_DIR}/native/atspi_session.sh"
                         sh "${CMAKE_CURRENT_SOURCE_DIR}/native/gallery_atspi.sh" $<TARGET_FILE:widget_pack_gallery>
                         "${CMAKE_CURRENT_SOURCE_DIR}/native/pack_check_x11.py")
        set_tests_properties(native.pack.x11 PROPERTIES
            LABELS native TIMEOUT 300 SKIP_RETURN_CODE 77 RUN_SERIAL TRUE)
    endif()
endif()

# Wayland: test_chrome_wayland under a headless compositor started by
# native/wayland_session.sh (sway: two outputs at 1 and 1.5, live scale
# change, input, screenshots; weston: no xdg-decoration, integer scales).
# Skipped (77) when sway/grim or weston are not installed.
if(VEXEL_HAVE_WAYLAND AND NOT WIN32)
    # Test-only wlroots protocols (MIT): virtual pointer/keyboard, input method.
    set(vp_gen "${CMAKE_CURRENT_BINARY_DIR}/native-protocols")
    file(MAKE_DIRECTORY "${vp_gen}")
    foreach(proto wlr-virtual-pointer-unstable-v1 virtual-keyboard-unstable-v1 input-method-unstable-v2)
        set(xml "${CMAKE_CURRENT_SOURCE_DIR}/native/protocols/${proto}.xml")
        add_custom_command(OUTPUT "${vp_gen}/${proto}-client-protocol.h"
            COMMAND "${VEXEL_WAYLAND_SCANNER_BIN}" client-header "${xml}" "${vp_gen}/${proto}-client-protocol.h"
            DEPENDS "${xml}" VERBATIM)
        add_custom_command(OUTPUT "${vp_gen}/${proto}-protocol.c"
            COMMAND "${VEXEL_WAYLAND_SCANNER_BIN}" private-code "${xml}" "${vp_gen}/${proto}-protocol.c"
            DEPENDS "${xml}" VERBATIM)
        set_source_files_properties("${vp_gen}/${proto}-protocol.c" PROPERTIES COMPILE_OPTIONS "-w")
        set(${proto}_src "${vp_gen}/${proto}-client-protocol.h" "${vp_gen}/${proto}-protocol.c")
    endforeach()
    vexel_add_native_test(test_chrome_wayland SOURCES native/test_chrome_wayland.cpp
        ${wlr-virtual-pointer-unstable-v1_src})
    target_include_directories(test_chrome_wayland SYSTEM PRIVATE "${vp_gen}")
    vexel_link_system(test_chrome_wayland vexel_wayland_client)
    set(wl_session "${CMAKE_CURRENT_SOURCE_DIR}/native/wayland_session.sh")
    add_test(NAME native.chrome.wayland.sway COMMAND sh "${wl_session}" sway $<TARGET_FILE:test_chrome_wayland>)
    foreach(scale 1 2)
        add_test(NAME native.chrome.wayland.weston.scale${scale}
                 COMMAND sh "${wl_session}" weston ${scale} $<TARGET_FILE:test_chrome_wayland>)
    endforeach()
    set_tests_properties(native.chrome.wayland.sway native.chrome.wayland.weston.scale1
                         native.chrome.wayland.weston.scale2 PROPERTIES
        LABELS native TIMEOUT 240 SKIP_RETURN_CODE 77 RUN_SERIAL TRUE)

    # Phase 5: wl_data_device drag and drop between the app's windows and
    # with another process (the same test run with --peer), and owned windows.
    vexel_add_native_test(test_dnd_wayland SOURCES native/test_dnd_wayland.cpp
        ${wlr-virtual-pointer-unstable-v1_src})
    target_include_directories(test_dnd_wayland SYSTEM PRIVATE "${vp_gen}")
    vexel_link_system(test_dnd_wayland vexel_wayland_client)
    add_test(NAME native.dnd.wayland.sway COMMAND sh "${wl_session}" sway $<TARGET_FILE:test_dnd_wayland>)
    set_tests_properties(native.dnd.wayland.sway PROPERTIES
        LABELS native TIMEOUT 120 SKIP_RETURN_CODE 77 RUN_SERIAL TRUE)

    # Typed text (xkbcommon), key repeat and text-input-v3 IME under sway,
    # with a virtual keyboard and a stand-in input method.
    if(VEXEL_HAVE_XKBCOMMON)
        vexel_add_native_test(test_text_input_wayland SOURCES native/test_text_input_wayland.cpp
            ${virtual-keyboard-unstable-v1_src} ${input-method-unstable-v2_src})
        target_include_directories(test_text_input_wayland SYSTEM PRIVATE "${vp_gen}")
        vexel_link_system(test_text_input_wayland vexel_wayland_client)
        vexel_link_system(test_text_input_wayland vexel_xkbcommon)
        add_test(NAME native.text_input.wayland.sway
                 COMMAND sh "${wl_session}" sway $<TARGET_FILE:test_text_input_wayland>)
        set_tests_properties(native.text_input.wayland.sway PROPERTIES
            LABELS native TIMEOUT 120 SKIP_RETURN_CODE 77 RUN_SERIAL TRUE)
        # Fcitx 5 as the real Wayland input method (input-method-v2) of sway.
        add_test(NAME native.ime.fcitx5.wayland.sway
                 COMMAND sh "${wl_session}" sway sh "${CMAKE_CURRENT_SOURCE_DIR}/native/fcitx5_session.sh"
                         $<TARGET_FILE:test_text_input_wayland> --fcitx)
        set_tests_properties(native.ime.fcitx5.wayland.sway PROPERTIES
            LABELS native TIMEOUT 120 SKIP_RETURN_CODE 77 RUN_SERIAL TRUE)
    endif()
endif()
