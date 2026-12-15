// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The VexelUI Authors
//
// Private to vexel-window. Never include from other modules or src/framework.
//
// Structure:
//   window.cpp            public C API, event queue, dispatch, hit testing
//   backend_headless.cpp  no OS window (CI, servers, tests)
//   backend_win32.cpp     Win32 + DWM chrome + per-monitor DPI v2
//   backend_x11.cpp       Xlib, borderless via _MOTIF_WM_HINTS
//   backend_wayland.cpp   xdg-shell with client-side decorations
//   keymap.cpp            platform scancodes -> enum vx_key (USB HID usages)
//   dnd.cpp               drag-and-drop state shared by every backend
//   dnd_win32.cpp         OLE IDropTarget / IDropSource / IDataObject
//   desktop.cpp           vexel/desktop.h: argument checks, dispatch to
//   desktop_win32.cpp       IFileDialog, TaskDialog, Shell_NotifyIcon, toasts
//   desktop_linux.cpp       XDG portal, kdialog/zenity, StatusNotifierItem,
//                           dbusmenu, freedesktop notifications
//   dbus.cpp / dbus.hpp   a small D-Bus client (wire protocol, own thread)

#pragma once

#include "vexel/window.h"

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace vexel::window {

// Data carried by a drag (into or out of the app).
struct DragPayload {
    bool has_text = false;
    std::string text;
    std::vector<std::string> files;
    uint32_t formats() const {
        return (has_text ? static_cast<uint32_t>(VX_DRAG_FORMAT_TEXT) : 0U) |
               (!files.empty() ? static_cast<uint32_t>(VX_DRAG_FORMAT_FILES) : 0U);
    }
};

// One OS window. Owned by vx_window::native; lives on the UI thread.
class NativeWindow {
  public:
    NativeWindow() = default;
    NativeWindow(const NativeWindow &) = delete;
    NativeWindow &operator=(const NativeWindow &) = delete;
    virtual ~NativeWindow() = default;

    virtual void set_title(const std::string &title) { (void)title; }
    virtual void apply_chrome() {}
    virtual void show() {}
    virtual void minimize() {}
    virtual void maximize() {}
    virtual void restore() {}
    // Fill kind, native_display and native_window.
    virtual void describe_surface(vx_surface_desc &surface) const {
        surface.kind = VX_SURFACE_HEADLESS;
    }
    // Resize band used when vx_window::resize_border is 0.
    virtual float default_resize_border() const { return 6.0f; }
    // Called on the UI thread right before a VX_EVENT_PAINT is dispatched.
    virtual void before_paint() {}
    // True while the compositor has not yet shown the last frame (Wayland
    // frame callbacks). Paint events are held back meanwhile.
    virtual bool paint_throttled() const { return false; }
    // The system draws a frame around a borderless window (vx_window_has_system_frame).
    virtual bool has_system_frame() const { return false; }
    // The system asks for access-key underlines at all times (Windows' keyboard cues).
    virtual bool access_keys_always_underlined() const { return false; }
    // The OS blurs what is behind translucent pixels (vx_window_has_blur_backdrop).
    virtual bool has_blur_backdrop() const { return false; }
    // What the backdrop is and why, for diagnostics (--verbose).
    virtual std::string backdrop_description() const { return "none (no blur on this platform in Phase 1)"; }
    // Text input / IME state changed (UI thread). `caret` is logical
    // client coordinates; width/height may be 0.
    virtual void set_text_input(bool enabled, const vx_rect &caret) {
        (void)enabled;
        (void)caret;
    }
    // Owner changed (vx_window::owner already updated). UI thread.
    virtual void apply_owner() {}
    // Drop-target formats changed (0 = not a drop target).
    virtual vx_result set_drop_target(uint32_t formats) {
        (void)formats;
        return VX_OK;
    }
    // Start an OS drag of `payload`. VX_ERROR_UNSUPPORTED makes the common
    // code run a process-local drag (headless).
    virtual vx_result start_drag(const DragPayload &payload, uint32_t actions) {
        (void)payload;
        (void)actions;
        return VX_ERROR_UNSUPPORTED;
    }
    // Abandon a drag started by start_drag (X11, Wayland).
    virtual void cancel_drag() {}
    // vx_window_set_drop_action changed the answer during a drag: tell the
    // source now instead of at the next motion (X11, Wayland).
    virtual void drop_action_changed() {}
};

// Process-wide OS connection. Selected when the first window is created.
class Platform {
  public:
    Platform() = default;
    Platform(const Platform &) = delete;
    Platform &operator=(const Platform &) = delete;
    virtual ~Platform() = default;

    virtual const char *name() const = 0;
    // Create the OS window for `window` (whose size/flags are already set)
    // and store it in window.native.
    virtual vx_result create_window(vx_window &window, const vx_window_desc &desc) = 0;
    // Read OS events without blocking and translate them (post_* helpers).
    virtual void pump() = 0;
    // Block until OS input, a wake() or the timeout. Never holds the loop
    // mutex. Must return immediately if a wake() happened since the last
    // pump().
    virtual void wait(uint32_t timeout_ms) = 0;
    // Thread-safe.
    virtual void wake() = 0;
    // System clipboard (UI thread). Return false when the backend has none,
    // and the process-local clipboard is used instead.
    virtual bool set_clipboard(vx_window &window, const std::string &utf8) {
        (void)window;
        (void)utf8;
        return false;
    }
    virtual bool get_clipboard(vx_window &window, std::string &out_utf8) {
        (void)window;
        (void)out_utf8;
        return false;
    }
};

} // namespace vexel::window

struct vx_window {
    std::string title;
    uint32_t flags = 0;
    uint32_t chrome = VX_CHROME_NATIVE;
    int32_t width = 0;  // logical
    int32_t height = 0; // logical
    int32_t pixel_width = 0;
    int32_t pixel_height = 0;
    float dpi_scale = 1.0f;
    float resize_border = 0.0f; // 0 = platform default
    std::vector<vx_rect> drag_regions;
    bool maximized = false;
    bool minimized = false;
    bool focused = false;
    bool text_input_enabled = false; // UI thread
    vx_rect text_input_rect{0.0f, 0.0f, 0.0f, 0.0f};

    vx_event_fn event_callback = nullptr;
    void *event_userdata = nullptr;
    vx_hit_test_fn hit_test_callback = nullptr;
    void *hit_test_userdata = nullptr;

    // Guarded by EventLoop::mutex.
    std::deque<vx_event> queue; // input, focus, DPI and state events
    bool pending_resize = true;
    bool has_damage = false;
    vx_irect damage{0, 0, 0, 0};
    bool close_requested = false;
    bool closed = false;
    std::string composition; // IME preedit, UTF-8
    int32_t composition_cursor = -1;
    // Screen position (vx_window_get_screen_bounds), tracked on X11.
    bool has_screen_bounds = false;
    bool pending_move = false;
    vx_irect screen_client{0, 0, 0, 0};
    vx_irect screen_frame{0, 0, 0, 0};

    // Owned windows (UI thread).
    vx_window *owner = nullptr;

    // Drag and drop (UI thread).
    uint32_t drop_formats = 0;     // vx_window_set_drop_target
    uint32_t drop_action = 0;      // vx_window_set_drop_action (the answer)
    uint32_t drag_allowed = 0;     // the current drag's source actions
    bool drag_inside = false;      // between DRAG_ENTER and LEAVE / DROP
    uint32_t simulated_formats = 0; // vx_window_simulate_drop: the ENTER's data
    vexel::window::DragPayload drop_data; // data of the latest drop

    std::unique_ptr<vexel::window::NativeWindow> native;
};

namespace vexel::window {

// Process-wide loop state. Holds non-owning pointers to live windows; each
// window is owned by the caller between vx_window_create/vx_window_destroy.
struct LoopTask {
    vx_loop_task_fn fn = nullptr;
    void *userdata = nullptr;
};

struct EventLoop {
    std::mutex mutex;
    std::condition_variable wakeup; // headless backend only
    std::vector<vx_window *> windows;
    std::deque<LoopTask> tasks; // vx_loop_post
    bool wake_requested = false;
    int dispatch_depth = 0; // UI thread only
    // Objects that keep the loop alive without windows (tray icons).
    uint32_t keep_alive = 0;
    // Win32: inside DoDragDrop started by this process. Drag events to our
    // own windows are dispatched right away (nested) instead of queued.
    int modal_drag_depth = 0; // UI thread only
    std::unique_ptr<Platform> platform;

    static EventLoop &instance();
};

// The platform, selected on first use (a window, a tray icon, a dialog).
// Returns nullptr when a forced backend is unavailable.
Platform *ensure_platform();
// Wake the loop from any thread.
void wake_platform();
// Queue a task from any thread (vx_loop_post without the argument check).
bool post_task(vx_loop_task_fn fn, void *userdata);
// Keep vx_wait_events() running without windows (tray icons). UI thread.
void add_keep_alive(int delta);
// Hand a closure to the UI thread from any thread (desktop.cpp). Closures
// still queued at exit are destroyed, not leaked.
void post_ui(std::function<void()> fn);

// ---- drag and drop (dnd.cpp; UI thread) -------------------------------------

// A drag that this process started and that has not finished yet.
struct SelfDrag {
    bool active = false;
    vx_window *source = nullptr;
    DragPayload payload;
    uint32_t allowed = 0;
};
SelfDrag &self_drag();
// A window is going away: forget it as a drag source.
void window_destroyed_dnd(vx_window *w);
// Backend -> common: a drag moved over / left / dropped on a drop target.
// Updates the window's drag state and queues (or, inside a Win32 modal
// drag, dispatches) the event. Returns the window's current answer
// (enum vx_drag_action, already limited to `allowed`).
uint32_t post_drag(vx_window *w, uint32_t type, vx_point logical, uint32_t formats, uint32_t allowed,
                   uint32_t modifiers);
// DROP with its data (the backend has read it). Returns the action.
uint32_t post_drop(vx_window *w, vx_point logical, DragPayload &&data, uint32_t allowed, uint32_t modifiers);
// A drag started by this process ended (queues VX_EVENT_DRAG_FINISHED).
void finish_self_drag(uint32_t action);
// The window's answer limited to what the source allows.
uint32_t effective_drop_action(const vx_window &w);
// text/uri-list <-> paths (RFC 8089 file:// URIs, percent-encoded).
std::vector<std::string> paths_from_uri_list(const std::string &uri_list);
std::string uri_list_from_paths(const std::vector<std::string> &paths);
std::string file_uri(const std::string &path);

// ---- helpers for backends (UI thread) ------------------------------------

vx_event make_event(vx_window *window, uint32_t type);
void post_event(vx_window *window, const vx_event &event);
// New physical size (and optionally scale). Updates logical size, queues a
// coalesced VX_EVENT_RESIZE and full damage.
void post_resize(vx_window *window, int32_t pixel_width, int32_t pixel_height);
void post_scale(vx_window *window, float scale, int32_t pixel_width, int32_t pixel_height);
void post_damage(vx_window *window, const vx_irect &physical);
void post_close_request(vx_window *window);
void post_window_state(vx_window *window, bool maximized, bool minimized);
// Where the window now is on screen (physical pixels; frame = client plus
// system decorations). Queues a coalesced VX_EVENT_MOVE when it changed.
// X11 only: it tracks the position from events.
void post_screen_bounds(vx_window *window, const vx_irect &client, const vx_irect &frame);
// screen_bounds_win32.cpp: read-only query of a Win32 window's position,
// computed on each call (false on other backends and platforms).
bool query_screen_bounds_win32(const vx_window &window, vx_irect &client, vx_irect &frame);
// clipboard_win32.cpp: CF_UNICODETEXT through OpenClipboard, apart from the
// window procedure (false on other platforms or when the clipboard is busy).
bool set_clipboard_win32(const std::string &utf8);
bool get_clipboard_win32(std::string &out_utf8);
void post_focus(vx_window *window, bool focused);
// Committed text: control characters are dropped and the rest is queued as
// VX_EVENT_TEXT_INPUT events of at most 15 bytes, split at code points.
void post_text(vx_window *window, const char *utf8, size_t length);
// New composition string (empty = ended); cursor is a byte offset or -1.
// Queues VX_EVENT_IME_COMPOSITION when it changed.
void post_composition(vx_window *window, const std::string &utf8, int32_t cursor);
// UTF-16 (Win32) to UTF-8; unpaired surrogates become U+FFFD.
std::string utf16_to_utf8(const char16_t *text, size_t length);
// Hit test in logical client coordinates (callback, else default).
uint32_t hit_test(vx_window *window, vx_point logical);
float effective_resize_border(const vx_window &window);
// Dispatch this window's pending resize/paint right now (Win32 modal
// size/move loop). No-op when already dispatching.
void dispatch_now();
bool is_registered_locked(const vx_window *window);
// Deliver queued events of every window right now, even while already
// dispatching (Win32 modal drag loops). UI thread.
void dispatch_nested();

#if defined(_WIN32)
// dnd_win32.cpp (OLE). hwnd is an HWND.
vx_result win32_set_drop_target(void *hwnd, vx_window *window, bool enabled);
// Runs DoDragDrop (modal; dispatches nested). out_action: the drop's effect.
vx_result win32_do_drag(const DragPayload &payload, uint32_t actions, uint32_t &out_action);
void win32_cancel_drag();
void win32_ole_shutdown();
#endif
// True when a dispatch would deliver something (or a wake is pending).
// Requires EventLoop::mutex.
bool has_pending_locked();

int32_t to_logical(int32_t physical, float scale);
int32_t to_physical(int32_t logical, float scale);

std::string get_env(const char *name);

// Backend factories. Return nullptr when the backend is not compiled in or
// cannot connect (no display), so selection can fall through.
std::unique_ptr<Platform> create_headless_platform();
std::unique_ptr<Platform> create_win32_platform();
std::unique_ptr<Platform> create_x11_platform();
std::unique_ptr<Platform> create_wayland_platform();

// keymap.cpp
uint32_t key_from_evdev(uint32_t evdev_code);
uint32_t key_from_win32(uint32_t scancode, bool extended, uint32_t virtual_key);

} // namespace vexel::window
