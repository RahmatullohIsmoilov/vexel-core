// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The VexelUI Authors
//
// vexel-window Wayland backend.
//
// xdg-shell toplevels with client-side decorations: requested through
// xdg-decoration where the compositor offers it (KWin, sway, Hyprland,
// labwc, ...), assumed where it does not (GNOME, weston). A compositor that
// answers with server-side mode anyway is reported by
// vx_window_has_system_frame(). No desktop-specific code.
// Custom chrome works by hit testing pointer presses: caption presses start
// xdg_toplevel.move, edge presses start xdg_toplevel.resize, so the
// compositor performs moves, edge tiling and resizes itself. Right-click on
// a caption opens the compositor's window menu.
//
// Scale: wp_fractional_scale_v1 + wp_viewporter when available (125%, 150%
// ...), otherwise wl_surface.preferred_buffer_scale (wl_compositor v6), and
// on older compositors the largest integer wl_output scale of the outputs
// the surface is on (buffer scale). Surface coordinates are logical pixels,
// so hit testing never depends on the scale.
//
// Paint pacing: a wl_surface.frame callback is requested before each paint;
// further paints wait until the compositor shows the frame (or 250 ms), so
// hidden windows do no work and animations follow the display refresh.
//
// Idle: wait() uses wl_display_prepare_read + poll() on the display fd and
// an eventfd for wakeups.

#include "window_impl.hpp"

#if defined(VEXEL_HAVE_WAYLAND)

#include <wayland-client.h>

#include "cursor-shape-v1-client-protocol.h"
#include "fractional-scale-v1-client-protocol.h"
#include "text-input-unstable-v3-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "xdg-decoration-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"

#ifdef VEXEL_HAVE_XKBCOMMON
#include <xkbcommon/xkbcommon-compose.h>
#include <xkbcommon/xkbcommon.h>
#endif

#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>

namespace vexel::window {
namespace {

constexpr uint32_t kBtnLeft = 0x110;
constexpr uint32_t kBtnRight = 0x111;
constexpr uint32_t kBtnMiddle = 0x112;
constexpr int kDoubleClickMs = 400;
constexpr int32_t kMinLogicalWidth = 160;
constexpr int32_t kMinLogicalHeight = 100;
constexpr auto kFrameTimeout = std::chrono::milliseconds(250);

using Clock = std::chrono::steady_clock;

class WaylandPlatform;

struct Output {
    wl_output *output = nullptr;
    uint32_t name = 0;
    int32_t scale = 1;
};

uint32_t xdg_edge(uint32_t region) {
    switch (region) {
    case VX_HIT_TOP: return XDG_TOPLEVEL_RESIZE_EDGE_TOP;
    case VX_HIT_BOTTOM: return XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM;
    case VX_HIT_LEFT: return XDG_TOPLEVEL_RESIZE_EDGE_LEFT;
    case VX_HIT_RIGHT: return XDG_TOPLEVEL_RESIZE_EDGE_RIGHT;
    case VX_HIT_TOP_LEFT: return XDG_TOPLEVEL_RESIZE_EDGE_TOP_LEFT;
    case VX_HIT_TOP_RIGHT: return XDG_TOPLEVEL_RESIZE_EDGE_TOP_RIGHT;
    case VX_HIT_BOTTOM_LEFT: return XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_LEFT;
    case VX_HIT_BOTTOM_RIGHT: return XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_RIGHT;
    default: return XDG_TOPLEVEL_RESIZE_EDGE_NONE;
    }
}

uint32_t cursor_shape(uint32_t region) {
    switch (region) {
    case VX_HIT_TOP: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_N_RESIZE;
    case VX_HIT_BOTTOM: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_S_RESIZE;
    case VX_HIT_LEFT: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_W_RESIZE;
    case VX_HIT_RIGHT: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_E_RESIZE;
    case VX_HIT_TOP_LEFT: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NW_RESIZE;
    case VX_HIT_TOP_RIGHT: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NE_RESIZE;
    case VX_HIT_BOTTOM_LEFT: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SW_RESIZE;
    case VX_HIT_BOTTOM_RIGHT: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SE_RESIZE;
    default: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;
    }
}

bool is_edge(uint32_t region) { return region >= VX_HIT_LEFT && region <= VX_HIT_BOTTOM_RIGHT; }

class WaylandWindow final : public NativeWindow {
  public:
    WaylandWindow(vx_window *w, WaylandPlatform &p) : window_(w), platform_(p) {}
    ~WaylandWindow() override;

    vx_result create(const vx_window_desc &desc);

    void set_title(const std::string &title) override { xdg_toplevel_set_title(toplevel_, title.c_str()); }
    void apply_chrome() override;
    void show() override {}
    void minimize() override { xdg_toplevel_set_minimized(toplevel_); }
    void maximize() override { xdg_toplevel_set_maximized(toplevel_); }
    void restore() override { xdg_toplevel_unset_maximized(toplevel_); }
    void describe_surface(vx_surface_desc &surface) const override;
    void before_paint() override;
    bool paint_throttled() const override {
        return frame_callback_ != nullptr && Clock::now() - frame_requested_ < kFrameTimeout;
    }
    bool frame_pending() const { return frame_callback_ != nullptr; }
    Clock::time_point frame_requested() const { return frame_requested_; }

    wl_surface *surface() const { return surface_; }
    vx_window *window() const { return window_; }

    // Listener entry points.
    void on_toplevel_configure(int32_t width, int32_t height, wl_array *states);
    void on_surface_configure(uint32_t serial);
    void on_close() { post_close_request(window_); }
    void on_frame_done() {
        if (frame_callback_ != nullptr) {
            wl_callback_destroy(frame_callback_);
            frame_callback_ = nullptr;
        }
    }
    void on_enter_output(wl_output *output);
    void on_leave_output(wl_output *output);
    void on_preferred_scale(uint32_t scale120);
    void on_preferred_buffer_scale(int32_t factor) {
        preferred_buffer_scale_ = std::max(1, factor);
        update_integer_scale();
    }
    void on_decoration_mode(uint32_t mode) {
        system_frame_ = mode == ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE &&
                        (window_->flags & VX_WINDOW_BORDERLESS) != 0U;
    }
    bool has_system_frame() const override { return system_frame_; }
    void outputs_changed() { update_integer_scale(); }

    // Owned windows (xdg_toplevel.set_parent) and drag and drop (the
    // protocol lives in the platform's wl_data_device).
    void apply_owner() override;
    vx_result set_drop_target(uint32_t formats) override;
    vx_result start_drag(const DragPayload &payload, uint32_t actions) override;
    void cancel_drag() override;
    void drop_action_changed() override;
    xdg_toplevel *toplevel() const { return toplevel_; }

    // Text input (zwp_text_input_v3): state kept here, protocol in the platform.
    void set_text_input(bool enabled, const vx_rect &caret) override;
    bool text_input_wanted() const { return text_input_; }
    const vx_rect &caret() const { return caret_; }

    // Pointer handling (called by the platform).
    void pointer_motion(double x, double y, bool buttons_down);
    void pointer_button(uint32_t serial, uint32_t button, bool pressed);
    void pointer_leave();
    float logical_x = 0.0f;
    float logical_y = 0.0f;

  private:
    void apply_scale(float scale);
    void update_integer_scale();
    void start_move_or_resize(uint32_t region, uint32_t serial);

    vx_window *window_;
    WaylandPlatform &platform_;
    wl_surface *surface_ = nullptr;
    xdg_surface *xdg_surface_ = nullptr;
    xdg_toplevel *toplevel_ = nullptr;
    zxdg_toplevel_decoration_v1 *decoration_ = nullptr;
    wp_fractional_scale_v1 *fractional_ = nullptr;
    wp_viewport *viewport_ = nullptr;
    wl_callback *frame_callback_ = nullptr;
    Clock::time_point frame_requested_{};

    bool configured_ = false;
    int32_t pending_width_ = 0;
    int32_t pending_height_ = 0;
    bool pending_maximized_ = false;
    bool pending_activated_ = false;
    int32_t logical_width_ = 0;
    int32_t logical_height_ = 0;

    std::vector<wl_output *> entered_;
    uint32_t preferred_scale120_ = 0;
    int32_t preferred_buffer_scale_ = 0; // 0: compositor sent none
    bool system_frame_ = false;
    int32_t buffer_scale_ = 1;
    int32_t applied_buffer_scale_ = 1;
    int32_t viewport_w_ = 0;
    int32_t viewport_h_ = 0;
    int32_t opaque_w_ = 0;
    int32_t opaque_h_ = 0;

    uint32_t pressed_button_region_ = VX_HIT_CLIENT;
    Clock::time_point last_press_{};
    uint32_t last_press_button_ = 99;
    float last_press_x_ = 0.0f;
    float last_press_y_ = 0.0f;

    bool text_input_ = false;
    vx_rect caret_{0.0f, 0.0f, 0.0f, 0.0f};
};

#ifdef VEXEL_HAVE_XKBCOMMON
template <typename T, void (*Unref)(T *)> struct XkbUnref {
    void operator()(T *p) const { Unref(p); }
};
using XkbContext = std::unique_ptr<xkb_context, XkbUnref<xkb_context, xkb_context_unref>>;
using XkbKeymap = std::unique_ptr<xkb_keymap, XkbUnref<xkb_keymap, xkb_keymap_unref>>;
using XkbState = std::unique_ptr<xkb_state, XkbUnref<xkb_state, xkb_state_unref>>;
using XkbComposeTable =
    std::unique_ptr<xkb_compose_table, XkbUnref<xkb_compose_table, xkb_compose_table_unref>>;
using XkbComposeState =
    std::unique_ptr<xkb_compose_state, XkbUnref<xkb_compose_state, xkb_compose_state_unref>>;
#endif

// evdev codes of modifier and lock keys, which never auto-repeat.
bool is_modifier_key(uint32_t key) {
    switch (key) {
    case 29: case 42: case 54: case 56: case 58: case 69: case 70:
    case 97: case 100: case 125: case 126: return true;
    default: return false;
    }
}

class WaylandPlatform final : public Platform {
  public:
    ~WaylandPlatform() override;

    bool init();
    const char *name() const override { return "wayland"; }
    vx_result create_window(vx_window &window, const vx_window_desc &desc) override;
    void pump() override;
    void wait(uint32_t timeout_ms) override;
    bool set_clipboard(vx_window &window, const std::string &utf8) override;
    bool get_clipboard(vx_window &window, std::string &out_utf8) override;
    void wake() override {
        const uint64_t one = 1;
        ssize_t n = write(wake_fd_, &one, sizeof(one));
        (void)n;
    }

    void forget(WaylandWindow *w) {
        windows_.erase(std::remove(windows_.begin(), windows_.end(), w), windows_.end());
        if (pointer_focus_ == w) {
            pointer_focus_ = nullptr;
        }
        if (keyboard_focus_ == w) {
            keyboard_focus_ = nullptr;
            stop_repeat();
        }
        if (text_input_focus_ == w) {
            text_input_focus_ = nullptr;
            sync_text_input();
        }
        if (dnd_window_ == w) {
            dnd_window_ = nullptr;
        }
    }
    WaylandWindow *find(wl_surface *surface) const {
        for (WaylandWindow *w : windows_) {
            if (w->surface() == surface) {
                return w;
            }
        }
        return nullptr;
    }
    void outputs_changed() {
        for (WaylandWindow *w : windows_) {
            w->outputs_changed();
        }
    }
    Output *find_output(wl_output *o) const {
        for (const auto &out : outputs_) {
            if (out->output == o) {
                return out.get();
            }
        }
        return nullptr;
    }
    void set_cursor(uint32_t shape) {
        if (cursor_device_ != nullptr && shape != cursor_shape_) {
            cursor_shape_ = shape;
            wp_cursor_shape_device_v1_set_shape(cursor_device_, pointer_enter_serial_, shape);
        }
    }

    // Registry / seat / input listener entry points.
    void on_global(wl_registry *registry, uint32_t name, const char *interface, uint32_t version);
    void on_global_remove(uint32_t name);
    void on_seat_capabilities(uint32_t caps);
    void on_pointer_enter(uint32_t serial, wl_surface *surface, wl_fixed_t x, wl_fixed_t y);
    void on_pointer_leave(wl_surface *surface);
    void on_pointer_motion(wl_fixed_t x, wl_fixed_t y);
    void on_pointer_button(uint32_t serial, uint32_t button, uint32_t state);
    void on_pointer_axis(uint32_t axis, wl_fixed_t value);
    void on_keyboard_enter(wl_surface *surface);
    void on_keyboard_leave(wl_surface *surface);
    void on_keymap(uint32_t format, int fd, uint32_t size);
    void on_key(uint32_t key, uint32_t state);
    void on_modifiers(uint32_t depressed, uint32_t latched, uint32_t locked, uint32_t group);
    void on_repeat_info(int32_t rate, int32_t delay) {
        repeat_rate_ = std::max(0, rate);
        repeat_delay_ = std::max(0, delay);
    }

    // zwp_text_input_v3 entry points.
    void create_text_input();
    void sync_text_input();
    void on_text_input_enter(wl_surface *surface);
    void on_text_input_leave();
    void on_preedit(const char *text, int32_t begin) {
        pending_preedit_ = text != nullptr ? text : "";
        pending_preedit_cursor_ = begin;
    }
    void on_commit_string(const char *text) { pending_commit_ = text != nullptr ? text : ""; }
    void on_text_input_done();

    wl_display *display = nullptr;
    wl_compositor *compositor = nullptr;
    xdg_wm_base *wm_base = nullptr;
    wl_seat *seat = nullptr;
    zxdg_decoration_manager_v1 *decoration_manager = nullptr;
    wp_fractional_scale_manager_v1 *fractional_manager = nullptr;
    wp_viewporter *viewporter = nullptr;
    wp_cursor_shape_manager_v1 *cursor_manager = nullptr;
    zwp_text_input_manager_v3 *text_input_manager = nullptr;
    wl_data_device_manager *data_device_manager = nullptr;
    uint32_t modifiers = 0;
    uint32_t input_serial = 0; // latest key or button press (clipboard)

    // wl_data_device entry points (clipboard).
    void create_data_device();
    void on_data_offer(wl_data_offer *offer);
    void on_offer_mime(wl_data_offer *offer, const char *mime);
    void on_selection(wl_data_offer *offer);
    void drop_offer(wl_data_offer *offer);
    void on_source_send(wl_data_source *source, const char *mime, int fd);
    void on_source_cancelled(wl_data_source *source);

    // Drag and drop (wl_data_device v3).
    void on_offer_source_actions(wl_data_offer *offer, uint32_t actions);
    void on_dnd_enter(uint32_t serial, wl_surface *surface, wl_fixed_t x, wl_fixed_t y, wl_data_offer *offer);
    void on_dnd_motion(wl_fixed_t x, wl_fixed_t y);
    void on_dnd_leave();
    void on_dnd_drop();
    void on_source_dnd_finished(wl_data_source *source);
    void on_source_action(wl_data_source *source, uint32_t action);
    void answer_dnd(WaylandWindow *w);
    vx_result start_drag(WaylandWindow &w, const DragPayload &payload, uint32_t actions);
    void cancel_drag();
    uint32_t button_serial = 0; // latest pointer button press (drag source)

  private:
    void read_socket(int timeout_ms);
    void post_key(uint32_t key, bool pressed, bool repeat);
    void post_key_text(uint32_t key);
    void start_repeat(uint32_t key);
    void stop_repeat();
    void on_repeat_timer();
    void clear_preedit();

    wl_registry *registry_ = nullptr;
    wl_pointer *pointer_ = nullptr;
    wl_keyboard *keyboard_ = nullptr;
    wp_cursor_shape_device_v1 *cursor_device_ = nullptr;
    uint32_t pointer_enter_serial_ = 0;
    uint32_t cursor_shape_ = 0;
    uint32_t buttons_down_ = 0;
    int wake_fd_ = -1;
    std::vector<std::unique_ptr<Output>> outputs_;
    std::vector<WaylandWindow *> windows_;
    WaylandWindow *pointer_focus_ = nullptr;
    WaylandWindow *keyboard_focus_ = nullptr;

    // Key repeat is client side on Wayland: a timerfd armed only while a
    // repeating key is held, so an idle process has no timer at all.
    int repeat_fd_ = -1;
    int32_t repeat_rate_ = 25;
    int32_t repeat_delay_ = 600;
    uint32_t repeat_key_ = 0;
    bool repeating_ = false;

#ifdef VEXEL_HAVE_XKBCOMMON
    XkbContext xkb_context_;
    XkbKeymap xkb_keymap_;
    XkbState xkb_state_;
    XkbComposeTable compose_table_;
    XkbComposeState compose_state_;
#endif

    wl_data_device *data_device_ = nullptr;
    struct Offer {
        wl_data_offer *offer = nullptr;
        std::vector<std::string> mimes;
        uint32_t source_actions = 0;
    };
    std::vector<Offer> offers_;               // announced, not yet destroyed
    wl_data_offer *selection_offer_ = nullptr; // the clipboard of another client
    wl_data_source *clip_source_ = nullptr;   // our clipboard, while we own it
    std::string clip_text_;

    // The drag over one of our surfaces (target side).
    wl_data_offer *dnd_offer_ = nullptr;
    WaylandWindow *dnd_window_ = nullptr;
    uint32_t dnd_serial_ = 0;
    uint32_t dnd_formats_ = 0;
    vx_point dnd_pos_{0.0f, 0.0f};
    // The drag this process started (source side).
    wl_data_source *drag_source_ = nullptr;
    DragPayload drag_payload_;
    uint32_t drag_action_ = 0; // the compositor's latest choice
    bool receive(wl_data_offer *offer, const char *mime, std::string &out);
    const Offer *find_offer(wl_data_offer *offer) const;

    zwp_text_input_v3 *text_input_ = nullptr;
    WaylandWindow *text_input_focus_ = nullptr; // surface the text input entered
    bool text_input_enabled_ = false;           // enable sent and committed
    vx_rect sent_caret_{0.0f, 0.0f, -1.0f, -1.0f};
    std::string pending_preedit_;
    int32_t pending_preedit_cursor_ = -1;
    std::string pending_commit_;
    bool preedit_shown_ = false;
};

// ---- listeners --------------------------------------------------------------

void noop() {}

const xdg_wm_base_listener kWmBaseListener = {
    .ping = [](void *, xdg_wm_base *base, uint32_t serial) { xdg_wm_base_pong(base, serial); },
};

const xdg_surface_listener kXdgSurfaceListener = {
    .configure = [](void *data, xdg_surface *, uint32_t serial) {
        static_cast<WaylandWindow *>(data)->on_surface_configure(serial);
    },
};

const xdg_toplevel_listener kToplevelListener = {
    .configure = [](void *data, xdg_toplevel *, int32_t w, int32_t h, wl_array *states) {
        static_cast<WaylandWindow *>(data)->on_toplevel_configure(w, h, states);
    },
    .close = [](void *data, xdg_toplevel *) { static_cast<WaylandWindow *>(data)->on_close(); },
    .configure_bounds = [](void *, xdg_toplevel *, int32_t, int32_t) { noop(); },
    .wm_capabilities = [](void *, xdg_toplevel *, wl_array *) { noop(); },
};

const wl_callback_listener kFrameListener = {
    .done = [](void *data, wl_callback *, uint32_t) {
        static_cast<WaylandWindow *>(data)->on_frame_done();
    },
};

const wl_surface_listener kSurfaceListener = {
    .enter = [](void *data, wl_surface *, wl_output *o) {
        static_cast<WaylandWindow *>(data)->on_enter_output(o);
    },
    .leave = [](void *data, wl_surface *, wl_output *o) {
        static_cast<WaylandWindow *>(data)->on_leave_output(o);
    },
#ifdef WL_SURFACE_PREFERRED_BUFFER_SCALE_SINCE_VERSION
    .preferred_buffer_scale = [](void *data, wl_surface *, int32_t factor) {
        static_cast<WaylandWindow *>(data)->on_preferred_buffer_scale(factor);
    },
    .preferred_buffer_transform = [](void *, wl_surface *, uint32_t) { noop(); },
#endif
};

const zxdg_toplevel_decoration_v1_listener kDecorationListener = {
    .configure = [](void *data, zxdg_toplevel_decoration_v1 *, uint32_t mode) {
        static_cast<WaylandWindow *>(data)->on_decoration_mode(mode);
    },
};

const wp_fractional_scale_v1_listener kFractionalListener = {
    .preferred_scale = [](void *data, wp_fractional_scale_v1 *, uint32_t scale) {
        static_cast<WaylandWindow *>(data)->on_preferred_scale(scale);
    },
};

const wl_output_listener kOutputListener = {
    .geometry = [](void *, wl_output *, int32_t, int32_t, int32_t, int32_t, int32_t, const char *,
                   const char *, int32_t) { noop(); },
    .mode = [](void *, wl_output *, uint32_t, int32_t, int32_t, int32_t) { noop(); },
    .done = [](void *data, wl_output *) { static_cast<WaylandPlatform *>(data)->outputs_changed(); },
    .scale = [](void *data, wl_output *o, int32_t factor) {
        if (Output *out = static_cast<WaylandPlatform *>(data)->find_output(o)) {
            out->scale = std::max(1, factor);
        }
    },
#ifdef WL_OUTPUT_NAME_SINCE_VERSION
    .name = [](void *, wl_output *, const char *) { noop(); },
    .description = [](void *, wl_output *, const char *) { noop(); },
#endif
};

const wl_pointer_listener kPointerListener = {
    .enter = [](void *data, wl_pointer *, uint32_t serial, wl_surface *s, wl_fixed_t x,
                wl_fixed_t y) { static_cast<WaylandPlatform *>(data)->on_pointer_enter(serial, s, x, y); },
    .leave = [](void *data, wl_pointer *, uint32_t, wl_surface *s) {
        static_cast<WaylandPlatform *>(data)->on_pointer_leave(s);
    },
    .motion = [](void *data, wl_pointer *, uint32_t, wl_fixed_t x, wl_fixed_t y) {
        static_cast<WaylandPlatform *>(data)->on_pointer_motion(x, y);
    },
    .button = [](void *data, wl_pointer *, uint32_t serial, uint32_t, uint32_t button,
                 uint32_t state) {
        static_cast<WaylandPlatform *>(data)->input_serial = serial;
        if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
            static_cast<WaylandPlatform *>(data)->button_serial = serial;
        }
        static_cast<WaylandPlatform *>(data)->on_pointer_button(serial, button, state);
    },
    .axis = [](void *data, wl_pointer *, uint32_t, uint32_t axis, wl_fixed_t value) {
        static_cast<WaylandPlatform *>(data)->on_pointer_axis(axis, value);
    },
    .frame = [](void *, wl_pointer *) { noop(); },
    .axis_source = [](void *, wl_pointer *, uint32_t) { noop(); },
    .axis_stop = [](void *, wl_pointer *, uint32_t, uint32_t) { noop(); },
    .axis_discrete = [](void *, wl_pointer *, uint32_t, int32_t) { noop(); },
#ifdef WL_POINTER_AXIS_VALUE120_SINCE_VERSION
    .axis_value120 = [](void *, wl_pointer *, uint32_t, int32_t) { noop(); },
#endif
#ifdef WL_POINTER_AXIS_RELATIVE_DIRECTION_SINCE_VERSION
    .axis_relative_direction = [](void *, wl_pointer *, uint32_t, uint32_t) { noop(); },
#endif
};

const wl_keyboard_listener kKeyboardListener = {
    .keymap = [](void *data, wl_keyboard *, uint32_t format, int32_t fd, uint32_t size) {
        static_cast<WaylandPlatform *>(data)->on_keymap(format, fd, size);
    },
    .enter = [](void *data, wl_keyboard *, uint32_t serial, wl_surface *s, wl_array *) {
        static_cast<WaylandPlatform *>(data)->input_serial = serial;
        static_cast<WaylandPlatform *>(data)->on_keyboard_enter(s);
    },
    .leave = [](void *data, wl_keyboard *, uint32_t, wl_surface *s) {
        static_cast<WaylandPlatform *>(data)->on_keyboard_leave(s);
    },
    .key = [](void *data, wl_keyboard *, uint32_t serial, uint32_t, uint32_t key, uint32_t state) {
        static_cast<WaylandPlatform *>(data)->input_serial = serial;
        static_cast<WaylandPlatform *>(data)->on_key(key, state);
    },
    .modifiers = [](void *data, wl_keyboard *, uint32_t, uint32_t depressed, uint32_t latched,
                    uint32_t locked, uint32_t group) {
        static_cast<WaylandPlatform *>(data)->on_modifiers(depressed, latched, locked, group);
    },
    .repeat_info = [](void *data, wl_keyboard *, int32_t rate, int32_t delay) {
        static_cast<WaylandPlatform *>(data)->on_repeat_info(rate, delay);
    },
};

const zwp_text_input_v3_listener kTextInputListener = {
    .enter = [](void *data, zwp_text_input_v3 *, wl_surface *s) {
        static_cast<WaylandPlatform *>(data)->on_text_input_enter(s);
    },
    .leave = [](void *data, zwp_text_input_v3 *, wl_surface *) {
        static_cast<WaylandPlatform *>(data)->on_text_input_leave();
    },
    .preedit_string = [](void *data, zwp_text_input_v3 *, const char *text, int32_t begin, int32_t) {
        static_cast<WaylandPlatform *>(data)->on_preedit(text, begin);
    },
    .commit_string = [](void *data, zwp_text_input_v3 *, const char *text) {
        static_cast<WaylandPlatform *>(data)->on_commit_string(text);
    },
    // No surrounding text is sent, so there is nothing for the IME to delete.
    .delete_surrounding_text = [](void *, zwp_text_input_v3 *, uint32_t, uint32_t) { noop(); },
    .done = [](void *data, zwp_text_input_v3 *, uint32_t) {
        static_cast<WaylandPlatform *>(data)->on_text_input_done();
    },
};

const wl_data_offer_listener kDataOfferListener = {
    .offer = [](void *data, wl_data_offer *offer, const char *mime) {
        static_cast<WaylandPlatform *>(data)->on_offer_mime(offer, mime);
    },
    .source_actions = [](void *data, wl_data_offer *offer, uint32_t actions) {
        static_cast<WaylandPlatform *>(data)->on_offer_source_actions(offer, actions);
    },
    .action = [](void *, wl_data_offer *, uint32_t) { noop(); },
};

const wl_data_device_listener kDataDeviceListener = {
    .data_offer = [](void *data, wl_data_device *, wl_data_offer *offer) {
        static_cast<WaylandPlatform *>(data)->on_data_offer(offer);
    },
    .enter = [](void *data, wl_data_device *, uint32_t serial, wl_surface *s, wl_fixed_t x, wl_fixed_t y,
                wl_data_offer *offer) { static_cast<WaylandPlatform *>(data)->on_dnd_enter(serial, s, x, y, offer); },
    .leave = [](void *data, wl_data_device *) { static_cast<WaylandPlatform *>(data)->on_dnd_leave(); },
    .motion = [](void *data, wl_data_device *, uint32_t, wl_fixed_t x, wl_fixed_t y) {
        static_cast<WaylandPlatform *>(data)->on_dnd_motion(x, y);
    },
    .drop = [](void *data, wl_data_device *) { static_cast<WaylandPlatform *>(data)->on_dnd_drop(); },
    .selection = [](void *data, wl_data_device *, wl_data_offer *offer) {
        static_cast<WaylandPlatform *>(data)->on_selection(offer);
    },
};

const wl_data_source_listener kDataSourceListener = {
    .target = [](void *, wl_data_source *, const char *) { noop(); },
    .send = [](void *data, wl_data_source *source, const char *mime, int32_t fd) {
        static_cast<WaylandPlatform *>(data)->on_source_send(source, mime, fd);
    },
    .cancelled = [](void *data, wl_data_source *source) {
        static_cast<WaylandPlatform *>(data)->on_source_cancelled(source);
    },
    .dnd_drop_performed = [](void *, wl_data_source *) { noop(); },
    .dnd_finished = [](void *data, wl_data_source *source) {
        static_cast<WaylandPlatform *>(data)->on_source_dnd_finished(source);
    },
    .action = [](void *data, wl_data_source *source, uint32_t action) {
        static_cast<WaylandPlatform *>(data)->on_source_action(source, action);
    },
};

const wl_seat_listener kSeatListener = {
    .capabilities = [](void *data, wl_seat *, uint32_t caps) {
        static_cast<WaylandPlatform *>(data)->on_seat_capabilities(caps);
    },
    .name = [](void *, wl_seat *, const char *) { noop(); },
};

const wl_registry_listener kRegistryListener = {
    .global = [](void *data, wl_registry *r, uint32_t name, const char *iface, uint32_t version) {
        static_cast<WaylandPlatform *>(data)->on_global(r, name, iface, version);
    },
    .global_remove = [](void *data, wl_registry *, uint32_t name) {
        static_cast<WaylandPlatform *>(data)->on_global_remove(name);
    },
};

// ---- WaylandWindow ----------------------------------------------------------

WaylandWindow::~WaylandWindow() {
    platform_.forget(this);
    if (frame_callback_ != nullptr) {
        wl_callback_destroy(frame_callback_);
    }
    if (viewport_ != nullptr) {
        wp_viewport_destroy(viewport_);
    }
    if (fractional_ != nullptr) {
        wp_fractional_scale_v1_destroy(fractional_);
    }
    if (decoration_ != nullptr) {
        zxdg_toplevel_decoration_v1_destroy(decoration_);
    }
    if (toplevel_ != nullptr) {
        xdg_toplevel_destroy(toplevel_);
    }
    if (xdg_surface_ != nullptr) {
        xdg_surface_destroy(xdg_surface_);
    }
    if (surface_ != nullptr) {
        wl_surface_destroy(surface_);
    }
    wl_display_flush(platform_.display);
}

vx_result WaylandWindow::create(const vx_window_desc &desc) {
    logical_width_ = desc.width;
    logical_height_ = desc.height;
    window_->dpi_scale = 1.0f;
    window_->pixel_width = desc.width;
    window_->pixel_height = desc.height;

    surface_ = wl_compositor_create_surface(platform_.compositor);
    if (surface_ == nullptr) {
        return VX_ERROR_PLATFORM;
    }
    wl_surface_add_listener(surface_, &kSurfaceListener, this);
    xdg_surface_ = xdg_wm_base_get_xdg_surface(platform_.wm_base, surface_);
    xdg_surface_add_listener(xdg_surface_, &kXdgSurfaceListener, this);
    toplevel_ = xdg_surface_get_toplevel(xdg_surface_);
    xdg_toplevel_add_listener(toplevel_, &kToplevelListener, this);
    xdg_toplevel_set_title(toplevel_, window_->title.c_str());
    xdg_toplevel_set_app_id(toplevel_, "dev.vexelui.app");
    if ((window_->flags & VX_WINDOW_RESIZABLE) != 0U) {
        xdg_toplevel_set_min_size(toplevel_, kMinLogicalWidth, kMinLogicalHeight);
    } else {
        xdg_toplevel_set_min_size(toplevel_, desc.width, desc.height);
        xdg_toplevel_set_max_size(toplevel_, desc.width, desc.height);
    }
    if (platform_.decoration_manager != nullptr) {
        decoration_ =
            zxdg_decoration_manager_v1_get_toplevel_decoration(platform_.decoration_manager, toplevel_);
        zxdg_toplevel_decoration_v1_add_listener(decoration_, &kDecorationListener, this);
    }
    apply_chrome();
    if (window_->owner != nullptr) {
        apply_owner();
    }
    if (platform_.fractional_manager != nullptr && platform_.viewporter != nullptr) {
        fractional_ = wp_fractional_scale_manager_v1_get_fractional_scale(platform_.fractional_manager,
                                                                          surface_);
        wp_fractional_scale_v1_add_listener(fractional_, &kFractionalListener, this);
        viewport_ = wp_viewporter_get_viewport(platform_.viewporter, surface_);
    }
    wl_surface_commit(surface_);
    // The first buffer may only be attached after the initial configure.
    for (int i = 0; i < 16 && !configured_; ++i) {
        if (wl_display_roundtrip(platform_.display) < 0) {
            return VX_ERROR_PLATFORM;
        }
    }
    return configured_ ? VX_OK : VX_ERROR_PLATFORM;
}

void WaylandWindow::apply_chrome() {
    if (decoration_ != nullptr) {
        const bool borderless = (window_->flags & VX_WINDOW_BORDERLESS) != 0U;
        zxdg_toplevel_decoration_v1_set_mode(decoration_,
                                             borderless ? ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE
                                                        : ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    }
}

void WaylandWindow::describe_surface(vx_surface_desc &surface) const {
    surface.kind = VX_SURFACE_WAYLAND;
    surface.native_display = platform_.display;
    surface.native_window = surface_;
}

void WaylandWindow::on_toplevel_configure(int32_t width, int32_t height, wl_array *states) {
    pending_width_ = width;
    pending_height_ = height;
    pending_maximized_ = false;
    pending_activated_ = false;
    const auto *begin = static_cast<const uint32_t *>(states->data);
    const size_t count = states->size / sizeof(uint32_t);
    for (size_t i = 0; i < count; ++i) {
        if (begin[i] == XDG_TOPLEVEL_STATE_MAXIMIZED) {
            pending_maximized_ = true;
        } else if (begin[i] == XDG_TOPLEVEL_STATE_ACTIVATED) {
            pending_activated_ = true;
        }
    }
}

void WaylandWindow::on_surface_configure(uint32_t serial) {
    xdg_surface_ack_configure(xdg_surface_, serial);
    configured_ = true;
    if (pending_width_ > 0 && pending_height_ > 0) {
        logical_width_ = pending_width_;
        logical_height_ = pending_height_;
    }
    post_window_state(window_, pending_maximized_, false);
    post_focus(window_, pending_activated_);
    const float scale = window_->dpi_scale;
    post_resize(window_, to_physical(logical_width_, scale), to_physical(logical_height_, scale));
}

void WaylandWindow::apply_scale(float scale) {
    if (std::fabs(scale - window_->dpi_scale) < 1e-4f) {
        return;
    }
    post_scale(window_, scale, to_physical(logical_width_, scale), to_physical(logical_height_, scale));
}

void WaylandWindow::on_preferred_scale(uint32_t scale120) {
    preferred_scale120_ = scale120;
    apply_scale(static_cast<float>(scale120) / 120.0f);
}

void WaylandWindow::update_integer_scale() {
    if (fractional_ != nullptr) {
        return; // fractional scale is authoritative
    }
    int32_t scale = 1;
    if (preferred_buffer_scale_ > 0) {
        scale = preferred_buffer_scale_; // the compositor's choice (v6)
    } else {
        for (wl_output *o : entered_) {
            if (const Output *out = platform_.find_output(o)) {
                scale = std::max(scale, out->scale);
            }
        }
    }
    buffer_scale_ = scale;
    apply_scale(static_cast<float>(scale));
}

void WaylandWindow::on_enter_output(wl_output *output) {
    entered_.push_back(output);
    update_integer_scale();
}

void WaylandWindow::on_leave_output(wl_output *output) {
    entered_.erase(std::remove(entered_.begin(), entered_.end(), output), entered_.end());
    update_integer_scale();
}

void WaylandWindow::before_paint() {
    // Double-buffered surface state; applied by the canvas' commit together
    // with the buffer rendered for this paint.
    if (viewport_ != nullptr) {
        if (viewport_w_ != logical_width_ || viewport_h_ != logical_height_) {
            viewport_w_ = logical_width_;
            viewport_h_ = logical_height_;
            wp_viewport_set_destination(viewport_, logical_width_, logical_height_);
        }
    } else if (applied_buffer_scale_ != buffer_scale_) {
        applied_buffer_scale_ = buffer_scale_;
        wl_surface_set_buffer_scale(surface_, buffer_scale_);
    }
    const bool opaque = (window_->flags & (VX_WINDOW_TRANSPARENT | VX_WINDOW_ROUNDED)) == 0U;
    if (opaque && (opaque_w_ != logical_width_ || opaque_h_ != logical_height_)) {
        opaque_w_ = logical_width_;
        opaque_h_ = logical_height_;
        wl_region *region = wl_compositor_create_region(platform_.compositor);
        wl_region_add(region, 0, 0, logical_width_, logical_height_);
        wl_surface_set_opaque_region(surface_, region);
        wl_region_destroy(region);
    }
    if (frame_callback_ == nullptr) {
        frame_callback_ = wl_surface_frame(surface_);
        wl_callback_add_listener(frame_callback_, &kFrameListener, this);
    }
    frame_requested_ = Clock::now();
}

void WaylandWindow::start_move_or_resize(uint32_t region, uint32_t serial) {
    if (platform_.seat == nullptr) {
        return;
    }
    if (region == VX_HIT_CAPTION) {
        xdg_toplevel_move(toplevel_, platform_.seat, serial);
    } else {
        xdg_toplevel_resize(toplevel_, platform_.seat, serial, xdg_edge(region));
    }
}

void WaylandWindow::pointer_motion(double x, double y, bool buttons_down) {
    logical_x = static_cast<float>(x);
    logical_y = static_cast<float>(y);
    const vx_point p{logical_x, logical_y};
    if (!buttons_down) {
        platform_.set_cursor(cursor_shape(hit_test(window_, p)));
    }
    vx_event ev = make_event(window_, VX_EVENT_MOUSE_MOVE);
    ev.data.mouse.position = p;
    ev.data.mouse.modifiers = platform_.modifiers;
    post_event(window_, ev);
}

void WaylandWindow::pointer_leave() { post_event(window_, make_event(window_, VX_EVENT_MOUSE_LEAVE)); }

void WaylandWindow::pointer_button(uint32_t serial, uint32_t code, bool pressed) {
    uint32_t button = VX_MOUSE_LEFT;
    if (code == kBtnRight) {
        button = VX_MOUSE_RIGHT;
    } else if (code == kBtnMiddle) {
        button = VX_MOUSE_MIDDLE;
    } else if (code != kBtnLeft) {
        return; // side buttons are not part of the Phase 1 event model
    }
    const vx_point p{logical_x, logical_y};
    const uint32_t region = hit_test(window_, p);
    uint32_t clicks = 0;
    if (pressed) {
        const auto t = Clock::now();
        const bool dbl = button == last_press_button_ &&
                         t - last_press_ < std::chrono::milliseconds(kDoubleClickMs) &&
                         std::fabs(p.x - last_press_x_) <= 4.0f && std::fabs(p.y - last_press_y_) <= 4.0f;
        clicks = dbl ? 2U : 1U;
        last_press_ = dbl ? Clock::time_point{} : t;
        last_press_button_ = button;
        last_press_x_ = p.x;
        last_press_y_ = p.y;
        if (region == VX_HIT_CAPTION) {
            if (button == VX_MOUSE_LEFT) {
                if (dbl && (window_->flags & VX_WINDOW_RESIZABLE) != 0U) {
                    window_->maximized ? restore() : maximize();
                } else {
                    start_move_or_resize(region, serial);
                }
            } else if (button == VX_MOUSE_RIGHT && platform_.seat != nullptr) {
                xdg_toplevel_show_window_menu(toplevel_, platform_.seat, serial,
                                              static_cast<int32_t>(p.x), static_cast<int32_t>(p.y));
            }
            return; // non-client press
        }
        if (is_edge(region) && button == VX_MOUSE_LEFT) {
            start_move_or_resize(region, serial);
            return;
        }
        if (region >= VX_HIT_MINIMIZE && button == VX_MOUSE_LEFT) {
            pressed_button_region_ = region;
        }
    } else if (button == VX_MOUSE_LEFT) {
        const uint32_t pressed_region = pressed_button_region_;
        pressed_button_region_ = VX_HIT_CLIENT;
        if (pressed_region >= VX_HIT_MINIMIZE && pressed_region == region) {
            if (region == VX_HIT_MINIMIZE) {
                minimize();
            } else if (region == VX_HIT_MAXIMIZE) {
                window_->maximized ? restore() : maximize();
            } else {
                post_close_request(window_);
            }
        }
    }
    vx_event ev = make_event(window_, VX_EVENT_MOUSE_BUTTON);
    ev.data.mouse.position = p;
    ev.data.mouse.button = button;
    ev.data.mouse.pressed = pressed;
    ev.data.mouse.clicks = clicks;
    ev.data.mouse.modifiers = platform_.modifiers;
    post_event(window_, ev);
}

void WaylandWindow::set_text_input(bool enabled, const vx_rect &caret) {
    text_input_ = enabled;
    caret_ = caret;
    platform_.sync_text_input();
}

// ---- WaylandPlatform --------------------------------------------------------

WaylandPlatform::~WaylandPlatform() {
    if (text_input_ != nullptr) {
        zwp_text_input_v3_destroy(text_input_);
    }
    if (text_input_manager != nullptr) {
        zwp_text_input_manager_v3_destroy(text_input_manager);
    }
    if (repeat_fd_ >= 0) {
        close(repeat_fd_);
    }
    if (cursor_device_ != nullptr) {
        wp_cursor_shape_device_v1_destroy(cursor_device_);
    }
    if (pointer_ != nullptr) {
        wl_pointer_destroy(pointer_);
    }
    if (keyboard_ != nullptr) {
        wl_keyboard_destroy(keyboard_);
    }
    for (const auto &out : outputs_) {
        wl_output_destroy(out->output);
    }
    if (cursor_manager != nullptr) {
        wp_cursor_shape_manager_v1_destroy(cursor_manager);
    }
    if (viewporter != nullptr) {
        wp_viewporter_destroy(viewporter);
    }
    if (fractional_manager != nullptr) {
        wp_fractional_scale_manager_v1_destroy(fractional_manager);
    }
    if (decoration_manager != nullptr) {
        zxdg_decoration_manager_v1_destroy(decoration_manager);
    }
    if (clip_source_ != nullptr) {
        wl_data_source_destroy(clip_source_);
    }
    if (drag_source_ != nullptr) {
        wl_data_source_destroy(drag_source_);
    }
    for (Offer &o : offers_) {
        wl_data_offer_destroy(o.offer);
    }
    if (data_device_ != nullptr) {
        wl_data_device_release(data_device_);
    }
    if (data_device_manager != nullptr) {
        wl_data_device_manager_destroy(data_device_manager);
    }
    if (seat != nullptr) {
        wl_seat_destroy(seat);
    }
    if (wm_base != nullptr) {
        xdg_wm_base_destroy(wm_base);
    }
    if (compositor != nullptr) {
        wl_compositor_destroy(compositor);
    }
    if (registry_ != nullptr) {
        wl_registry_destroy(registry_);
    }
    if (display != nullptr) {
        wl_display_disconnect(display);
    }
    if (wake_fd_ >= 0) {
        close(wake_fd_);
    }
}

bool WaylandPlatform::init() {
    display = wl_display_connect(nullptr);
    if (display == nullptr) {
        return false;
    }
    wake_fd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wake_fd_ < 0) {
        return false;
    }
    repeat_fd_ = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (repeat_fd_ < 0) {
        return false;
    }
#ifdef VEXEL_HAVE_XKBCOMMON
    xkb_context_.reset(xkb_context_new(XKB_CONTEXT_NO_FLAGS));
#endif
    registry_ = wl_display_get_registry(display);
    wl_registry_add_listener(registry_, &kRegistryListener, this);
    if (wl_display_roundtrip(display) < 0 || wl_display_roundtrip(display) < 0) {
        return false;
    }
    create_text_input();
    create_data_device();
    // xdg-shell is the minimum; everything else degrades gracefully.
    return compositor != nullptr && wm_base != nullptr;
}

void WaylandPlatform::on_global(wl_registry *registry, uint32_t name, const char *interface,
                                uint32_t version) {
    auto bind = [&](const wl_interface *iface, uint32_t max_version) {
        return wl_registry_bind(registry, name, iface, std::min(version, max_version));
    };
    if (std::strcmp(interface, wl_compositor_interface.name) == 0) {
#ifdef WL_SURFACE_PREFERRED_BUFFER_SCALE_SINCE_VERSION
        compositor = static_cast<wl_compositor *>(bind(&wl_compositor_interface, 6));
#else
        compositor = static_cast<wl_compositor *>(bind(&wl_compositor_interface, 4));
#endif
    } else if (std::strcmp(interface, xdg_wm_base_interface.name) == 0) {
        wm_base = static_cast<xdg_wm_base *>(bind(&xdg_wm_base_interface, 2));
        xdg_wm_base_add_listener(wm_base, &kWmBaseListener, this);
    } else if (std::strcmp(interface, wl_seat_interface.name) == 0 && seat == nullptr) {
        seat = static_cast<wl_seat *>(bind(&wl_seat_interface, 5));
        wl_seat_add_listener(seat, &kSeatListener, this);
    } else if (std::strcmp(interface, wl_output_interface.name) == 0) {
        auto out = std::make_unique<Output>();
        out->name = name;
        out->output = static_cast<wl_output *>(bind(&wl_output_interface, 2));
        wl_output_add_listener(out->output, &kOutputListener, this);
        outputs_.push_back(std::move(out));
    } else if (std::strcmp(interface, zxdg_decoration_manager_v1_interface.name) == 0) {
        decoration_manager = static_cast<zxdg_decoration_manager_v1 *>(
            bind(&zxdg_decoration_manager_v1_interface, 1));
    } else if (std::strcmp(interface, wp_fractional_scale_manager_v1_interface.name) == 0) {
        fractional_manager = static_cast<wp_fractional_scale_manager_v1 *>(
            bind(&wp_fractional_scale_manager_v1_interface, 1));
    } else if (std::strcmp(interface, wp_viewporter_interface.name) == 0) {
        viewporter = static_cast<wp_viewporter *>(bind(&wp_viewporter_interface, 1));
    } else if (std::strcmp(interface, wp_cursor_shape_manager_v1_interface.name) == 0) {
        cursor_manager = static_cast<wp_cursor_shape_manager_v1 *>(
            bind(&wp_cursor_shape_manager_v1_interface, 1));
    } else if (std::strcmp(interface, wl_data_device_manager_interface.name) == 0 &&
               data_device_manager == nullptr) {
        data_device_manager = static_cast<wl_data_device_manager *>(bind(&wl_data_device_manager_interface, 3));
    } else if (std::strcmp(interface, zwp_text_input_manager_v3_interface.name) == 0 &&
               text_input_manager == nullptr) {
        text_input_manager = static_cast<zwp_text_input_manager_v3 *>(
            bind(&zwp_text_input_manager_v3_interface, 1));
    }
}

// ---- clipboard (wl_data_device) ---------------------------------------------

void WaylandPlatform::create_data_device() {
    if (data_device_manager != nullptr && seat != nullptr && data_device_ == nullptr) {
        data_device_ = wl_data_device_manager_get_data_device(data_device_manager, seat);
        wl_data_device_add_listener(data_device_, &kDataDeviceListener, this);
    }
}

void WaylandPlatform::on_data_offer(wl_data_offer *offer) {
    try {
        offers_.push_back(Offer{offer, {}});
    } catch (const std::bad_alloc &) {
        wl_data_offer_destroy(offer);
        return;
    }
    wl_data_offer_add_listener(offer, &kDataOfferListener, this);
}

void WaylandPlatform::on_offer_mime(wl_data_offer *offer, const char *mime) {
    for (Offer &o : offers_) {
        if (o.offer == offer && mime != nullptr) {
            try {
                o.mimes.emplace_back(mime);
            } catch (const std::bad_alloc &) {
            }
        }
    }
}

void WaylandPlatform::drop_offer(wl_data_offer *offer) {
    auto it = std::find_if(offers_.begin(), offers_.end(), [offer](const Offer &o) { return o.offer == offer; });
    if (it != offers_.end()) {
        offers_.erase(it);
    }
    if (selection_offer_ == offer) {
        selection_offer_ = nullptr;
    }
    wl_data_offer_destroy(offer);
}

void WaylandPlatform::on_selection(wl_data_offer *offer) {
    if (selection_offer_ != nullptr && selection_offer_ != offer) {
        drop_offer(selection_offer_);
    }
    selection_offer_ = offer;
}

void WaylandPlatform::on_source_send(wl_data_source *source, const char *mime, int fd) {
    const std::string *text = nullptr;
    std::string uris;
    if (source == clip_source_) {
        text = &clip_text_; // every offered type is UTF-8 text
    } else if (source == drag_source_ && mime != nullptr) {
        if (std::strcmp(mime, "text/uri-list") == 0) {
            try {
                uris = uri_list_from_paths(drag_payload_.files);
            } catch (const std::bad_alloc &) {
            }
            text = &uris;
        } else {
            text = &drag_payload_.text;
        }
    }
    if (text != nullptr) {
        // The reader is another client: give it at most 500 ms.
        size_t done = 0;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
        while (done < text->size()) {
            const ssize_t n = write(fd, text->data() + done, text->size() - done);
            if (n > 0) {
                done += static_cast<size_t>(n);
                continue;
            }
            if (n < 0 && errno == EINTR) {
                continue;
            }
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  deadline - std::chrono::steady_clock::now())
                                  .count();
            pollfd p{fd, POLLOUT, 0};
            if (n == 0 || left <= 0 || (errno != EAGAIN && errno != EWOULDBLOCK) ||
                poll(&p, 1, static_cast<int>(left)) <= 0) {
                break;
            }
        }
    }
    close(fd);
}

void WaylandPlatform::on_source_cancelled(wl_data_source *source) {
    if (source == drag_source_) {
        // Refused, cancelled, or replaced: the drag ended without a drop.
        drag_source_ = nullptr;
        drag_payload_ = DragPayload{};
        wl_data_source_destroy(source);
        finish_self_drag(VX_DRAG_ACTION_NONE);
        return;
    }
    if (source == clip_source_) {
        clip_source_ = nullptr;
        clip_text_.clear();
        clip_text_.shrink_to_fit();
    }
    wl_data_source_destroy(source);
}

bool WaylandPlatform::set_clipboard(vx_window &window, const std::string &utf8) {
    (void)window;
    create_data_device();
    if (data_device_ == nullptr) {
        return false;
    }
    wl_data_source *source = wl_data_device_manager_create_data_source(data_device_manager);
    if (source == nullptr) {
        return false;
    }
    wl_data_source_add_listener(source, &kDataSourceListener, this);
    for (const char *mime : {"text/plain;charset=utf-8", "UTF8_STRING", "text/plain", "TEXT", "STRING"}) {
        wl_data_source_offer(source, mime);
    }
    if (clip_source_ != nullptr) {
        wl_data_source_destroy(clip_source_);
    }
    clip_source_ = source;
    clip_text_ = utf8;
    wl_data_device_set_selection(data_device_, source, input_serial);
    wl_display_flush(display);
    return true;
}

bool WaylandPlatform::get_clipboard(vx_window &window, std::string &out) {
    (void)window;
    out.clear();
    if (data_device_ == nullptr) {
        return false;
    }
    if (clip_source_ != nullptr) {
        out = clip_text_; // ours: reading it through the compositor would wait on ourselves
        return true;
    }
    if (selection_offer_ == nullptr) {
        return true; // empty clipboard
    }
    const char *mime = nullptr;
    for (const Offer &o : offers_) {
        if (o.offer != selection_offer_) {
            continue;
        }
        for (const char *want : {"text/plain;charset=utf-8", "UTF8_STRING", "text/plain", "TEXT", "STRING"}) {
            for (const std::string &m : o.mimes) {
                if (mime == nullptr && m == want) {
                    mime = want;
                }
            }
        }
    }
    if (mime == nullptr) {
        return true; // no text in it
    }
    return receive(selection_offer_, mime, out);
}

void WaylandPlatform::on_global_remove(uint32_t name) {
    auto it = std::find_if(outputs_.begin(), outputs_.end(),
                           [name](const std::unique_ptr<Output> &o) { return o->name == name; });
    if (it == outputs_.end()) {
        return;
    }
    wl_output *gone = (*it)->output;
    for (WaylandWindow *w : windows_) {
        w->on_leave_output(gone);
    }
    wl_output_destroy(gone);
    outputs_.erase(it);
}

void WaylandPlatform::on_seat_capabilities(uint32_t caps) {
    const bool has_pointer = (caps & WL_SEAT_CAPABILITY_POINTER) != 0U;
    const bool has_keyboard = (caps & WL_SEAT_CAPABILITY_KEYBOARD) != 0U;
    if (has_pointer && pointer_ == nullptr) {
        pointer_ = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(pointer_, &kPointerListener, this);
        if (cursor_manager != nullptr) {
            cursor_device_ = wp_cursor_shape_manager_v1_get_pointer(cursor_manager, pointer_);
        }
    } else if (!has_pointer && pointer_ != nullptr) {
        if (cursor_device_ != nullptr) {
            wp_cursor_shape_device_v1_destroy(cursor_device_);
            cursor_device_ = nullptr;
        }
        wl_pointer_destroy(pointer_);
        pointer_ = nullptr;
    }
    if (has_keyboard && keyboard_ == nullptr) {
        keyboard_ = wl_seat_get_keyboard(seat);
        wl_keyboard_add_listener(keyboard_, &kKeyboardListener, this);
    } else if (!has_keyboard && keyboard_ != nullptr) {
        wl_keyboard_destroy(keyboard_);
        keyboard_ = nullptr;
    }
}

void WaylandPlatform::on_pointer_enter(uint32_t serial, wl_surface *surface, wl_fixed_t x,
                                       wl_fixed_t y) {
    pointer_enter_serial_ = serial;
    cursor_shape_ = 0; // force the shape to be set for this enter serial
    pointer_focus_ = find(surface);
    if (pointer_focus_ != nullptr) {
        pointer_focus_->pointer_motion(wl_fixed_to_double(x), wl_fixed_to_double(y), false);
    }
}

void WaylandPlatform::on_pointer_leave(wl_surface *surface) {
    if (WaylandWindow *w = find(surface)) {
        w->pointer_leave();
    }
    pointer_focus_ = nullptr;
    buttons_down_ = 0;
}

void WaylandPlatform::on_pointer_motion(wl_fixed_t x, wl_fixed_t y) {
    if (pointer_focus_ != nullptr) {
        pointer_focus_->pointer_motion(wl_fixed_to_double(x), wl_fixed_to_double(y), buttons_down_ != 0);
    }
}

void WaylandPlatform::on_pointer_button(uint32_t serial, uint32_t button, uint32_t state) {
    const bool pressed = state == WL_POINTER_BUTTON_STATE_PRESSED;
    if (pressed) {
        ++buttons_down_;
    } else if (buttons_down_ > 0) {
        --buttons_down_;
    }
    if (pointer_focus_ != nullptr) {
        pointer_focus_->pointer_button(serial, button, pressed);
    }
}

void WaylandPlatform::on_pointer_axis(uint32_t axis, wl_fixed_t value) {
    if (pointer_focus_ == nullptr) {
        return;
    }
    // ~10 surface units per wheel notch on common compositors.
    const float notches = static_cast<float>(wl_fixed_to_double(value)) / 10.0f;
    vx_event ev = make_event(pointer_focus_->window(), VX_EVENT_MOUSE_WHEEL);
    if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL) {
        ev.data.wheel.delta_y = -notches;
    } else {
        ev.data.wheel.delta_x = notches;
    }
    ev.data.wheel.modifiers = modifiers;
    post_event(pointer_focus_->window(), ev);
}

void WaylandPlatform::on_keyboard_enter(wl_surface *surface) { keyboard_focus_ = find(surface); }

void WaylandPlatform::on_keyboard_leave(wl_surface *) {
    keyboard_focus_ = nullptr;
    stop_repeat();
#ifdef VEXEL_HAVE_XKBCOMMON
    if (compose_state_) {
        xkb_compose_state_reset(compose_state_.get());
    }
#endif
}

void WaylandPlatform::on_keymap(uint32_t format, int fd, uint32_t size) {
#ifdef VEXEL_HAVE_XKBCOMMON
    if (format == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 && xkb_context_ && size > 0) {
        void *map = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
        if (map != MAP_FAILED) {
            const char *text = static_cast<const char *>(map);
            XkbKeymap keymap(xkb_keymap_new_from_buffer(xkb_context_.get(), text, strnlen(text, size),
                                                        XKB_KEYMAP_FORMAT_TEXT_V1,
                                                        XKB_KEYMAP_COMPILE_NO_FLAGS));
            munmap(map, size);
            if (keymap) {
                XkbState state(xkb_state_new(keymap.get()));
                if (state) {
                    xkb_keymap_ = std::move(keymap);
                    xkb_state_ = std::move(state);
                }
            }
        }
        if (!compose_table_) {
            // Compose sequences and dead keys follow the user's locale; the
            // C locale has no table, so fall back to en_US like Xlib does.
            const char *locale = nullptr;
            for (const char *var : {"LC_ALL", "LC_CTYPE", "LANG"}) {
                const char *v = std::getenv(var);
                if (v != nullptr && *v != '\0') {
                    locale = v;
                    break;
                }
            }
            for (const char *candidate : {locale, "en_US.UTF-8"}) {
                if (candidate != nullptr && !compose_table_) {
                    compose_table_.reset(xkb_compose_table_new_from_locale(
                        xkb_context_.get(), candidate, XKB_COMPOSE_COMPILE_NO_FLAGS));
                }
            }
            if (compose_table_) {
                compose_state_.reset(
                    xkb_compose_state_new(compose_table_.get(), XKB_COMPOSE_STATE_NO_FLAGS));
            }
        }
    }
#else
    (void)format;
    (void)size;
#endif
    close(fd);
}

void WaylandPlatform::post_key(uint32_t key, bool pressed, bool repeat) {
    vx_event ev = make_event(keyboard_focus_->window(), VX_EVENT_KEY);
    ev.data.key.keycode = key_from_evdev(key);
    ev.data.key.scancode = key;
    ev.data.key.pressed = pressed;
    ev.data.key.repeat = repeat;
    ev.data.key.modifiers = modifiers;
    post_event(keyboard_focus_->window(), ev);
}

void WaylandPlatform::post_key_text(uint32_t key) {
#ifdef VEXEL_HAVE_XKBCOMMON
    if (!xkb_state_ || (modifiers & (VX_MOD_CTRL | VX_MOD_ALT | VX_MOD_SUPER)) != 0U) {
        return; // shortcuts are not text (same as WM_CHAR vs WM_SYSCHAR)
    }
    const xkb_keycode_t code = key + 8; // evdev -> xkb
    const xkb_keysym_t sym = xkb_state_key_get_one_sym(xkb_state_.get(), code);
    char utf8[64] = {};
    int n = 0;
    xkb_compose_state *compose = compose_state_.get();
    if (compose != nullptr && sym != XKB_KEY_NoSymbol &&
        xkb_compose_state_feed(compose, sym) == XKB_COMPOSE_FEED_ACCEPTED) {
        switch (xkb_compose_state_get_status(compose)) {
        case XKB_COMPOSE_COMPOSING:
            return; // dead key or Multi_key sequence in progress
        case XKB_COMPOSE_COMPOSED:
            n = xkb_compose_state_get_utf8(compose, utf8, sizeof(utf8));
            xkb_compose_state_reset(compose);
            break;
        case XKB_COMPOSE_CANCELLED:
            xkb_compose_state_reset(compose);
            return;
        case XKB_COMPOSE_NOTHING:
            n = xkb_state_key_get_utf8(xkb_state_.get(), code, utf8, sizeof(utf8));
            break;
        }
    } else {
        n = xkb_state_key_get_utf8(xkb_state_.get(), code, utf8, sizeof(utf8));
    }
    if (n > 0) {
        post_text(keyboard_focus_->window(), utf8,
                  std::min(static_cast<size_t>(n), sizeof(utf8) - 1));
    }
#else
    (void)key;
#endif
}

void WaylandPlatform::on_key(uint32_t key, uint32_t state) {
    if (keyboard_focus_ == nullptr) {
        return;
    }
    const bool pressed = state == WL_KEYBOARD_KEY_STATE_PRESSED;
    post_key(key, pressed, false);
    if (pressed) {
        post_key_text(key);
        start_repeat(key);
    } else if (key == repeat_key_) {
        stop_repeat();
    }
}

void WaylandPlatform::start_repeat(uint32_t key) {
    bool repeats = !is_modifier_key(key);
#ifdef VEXEL_HAVE_XKBCOMMON
    if (xkb_keymap_) {
        repeats = xkb_keymap_key_repeats(xkb_keymap_.get(), key + 8) != 0;
    }
#endif
    if (!repeats || repeat_rate_ <= 0) {
        stop_repeat();
        return;
    }
    const auto ns = [](int64_t ns_total) {
        return timespec{static_cast<time_t>(ns_total / 1000000000), static_cast<long>(ns_total % 1000000000)};
    };
    itimerspec spec{};
    spec.it_value = ns(std::max<int64_t>(1, repeat_delay_) * 1000000);
    spec.it_interval = ns(1000000000 / repeat_rate_);
    repeat_key_ = key;
    repeating_ = timerfd_settime(repeat_fd_, 0, &spec, nullptr) == 0;
}

void WaylandPlatform::stop_repeat() {
    if (repeating_) {
        itimerspec off{};
        timerfd_settime(repeat_fd_, 0, &off, nullptr);
        repeating_ = false;
    }
    repeat_key_ = 0;
}

void WaylandPlatform::on_repeat_timer() {
    uint64_t expirations = 0;
    ssize_t n = read(repeat_fd_, &expirations, sizeof(expirations));
    if (n != static_cast<ssize_t>(sizeof(expirations)) || !repeating_ || keyboard_focus_ == nullptr) {
        return;
    }
    // A stalled loop catches up with a few repeats, not a burst.
    for (uint64_t i = 0; i < std::min<uint64_t>(expirations, 4); ++i) {
        post_key(repeat_key_, true, true);
        post_key_text(repeat_key_);
    }
}

// ---- text-input-v3 ----------------------------------------------------------

void WaylandPlatform::create_text_input() {
    if (text_input_ == nullptr && text_input_manager != nullptr && seat != nullptr) {
        text_input_ = zwp_text_input_manager_v3_get_text_input(text_input_manager, seat);
        zwp_text_input_v3_add_listener(text_input_, &kTextInputListener, this);
    }
}

void WaylandPlatform::clear_preedit() {
    if (preedit_shown_ && text_input_focus_ != nullptr) {
        post_composition(text_input_focus_->window(), std::string(), -1);
    }
    preedit_shown_ = false;
}

// Enable the IME only while the window it entered has asked for text input,
// and keep the caret rectangle current (in surface-local logical units).
void WaylandPlatform::sync_text_input() {
    if (text_input_ == nullptr) {
        return;
    }
    const bool want = text_input_focus_ != nullptr && text_input_focus_->text_input_wanted();
    if (!want) {
        if (text_input_enabled_) {
            clear_preedit();
            zwp_text_input_v3_disable(text_input_);
            zwp_text_input_v3_commit(text_input_);
            text_input_enabled_ = false;
        }
        return;
    }
    const vx_rect &c = text_input_focus_->caret();
    const bool moved = std::memcmp(&c, &sent_caret_, sizeof(c)) != 0;
    if (text_input_enabled_ && !moved) {
        return;
    }
    if (!text_input_enabled_) {
        zwp_text_input_v3_enable(text_input_);
        zwp_text_input_v3_set_content_type(text_input_, ZWP_TEXT_INPUT_V3_CONTENT_HINT_NONE,
                                           ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_NORMAL);
        text_input_enabled_ = true;
    }
    auto px = [](float v) { return static_cast<int32_t>(std::clamp(std::lround(v), -1000000L, 1000000L)); };
    zwp_text_input_v3_set_cursor_rectangle(text_input_, px(c.x), px(c.y), std::max(1, px(c.width)),
                                           std::max(1, px(c.height)));
    zwp_text_input_v3_commit(text_input_);
    sent_caret_ = c;
}

void WaylandPlatform::on_text_input_enter(wl_surface *surface) {
    text_input_focus_ = find(surface);
    text_input_enabled_ = false; // a new enter starts disabled
    sent_caret_ = vx_rect{0.0f, 0.0f, -1.0f, -1.0f};
    sync_text_input();
}

void WaylandPlatform::on_text_input_leave() {
    clear_preedit();
    if (text_input_enabled_) {
        zwp_text_input_v3_disable(text_input_);
        zwp_text_input_v3_commit(text_input_);
        text_input_enabled_ = false;
    }
    text_input_focus_ = nullptr;
    pending_preedit_.clear();
    pending_commit_.clear();
}

// Apply one atomic IME update: commit text, then the new preedit (an update
// without preedit_string ends the composition).
void WaylandPlatform::on_text_input_done() {
    std::string commit = std::move(pending_commit_);
    std::string preedit = std::move(pending_preedit_);
    const int32_t cursor = pending_preedit_cursor_;
    pending_commit_.clear();
    pending_preedit_.clear();
    pending_preedit_cursor_ = -1;
    if (text_input_focus_ == nullptr || !text_input_enabled_) {
        return;
    }
    vx_window *w = text_input_focus_->window();
    if (!commit.empty()) {
        if (preedit_shown_) {
            post_composition(w, std::string(), -1);
            preedit_shown_ = false;
        }
        post_text(w, commit.data(), commit.size());
    }
    if (!preedit.empty()) {
        post_composition(w, preedit, cursor < 0 ? -1 : cursor);
        preedit_shown_ = true;
    } else {
        clear_preedit();
    }
}

void WaylandPlatform::on_modifiers(uint32_t depressed, uint32_t latched, uint32_t locked,
                                   uint32_t group) {
#ifdef VEXEL_HAVE_XKBCOMMON
    if (xkb_state_) {
        xkb_state_update_mask(xkb_state_.get(), depressed, latched, locked, 0, 0, group);
    }
#else
    (void)locked;
    (void)group;
#endif
    // Standard xkb modifier indices (Shift, Lock, Control, Mod1, ..., Mod4).
    const uint32_t mask = depressed | latched;
    modifiers = 0;
    if ((mask & (1U << 0U)) != 0U) {
        modifiers |= VX_MOD_SHIFT;
    }
    if ((mask & (1U << 2U)) != 0U) {
        modifiers |= VX_MOD_CTRL;
    }
    if ((mask & (1U << 3U)) != 0U) {
        modifiers |= VX_MOD_ALT;
    }
    if ((mask & (1U << 6U)) != 0U) {
        modifiers |= VX_MOD_SUPER;
    }
}

vx_result WaylandPlatform::create_window(vx_window &window, const vx_window_desc &desc) {
    auto native = std::make_unique<WaylandWindow>(&window, *this);
    WaylandWindow *raw = native.get();
    try {
        windows_.push_back(raw);
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    window.native = std::move(native);
    const vx_result r = raw->create(desc);
    if (r != VX_OK) {
        window.native.reset(); // also forgets it
    }
    return r;
}

// Read one MIME type of an offer (500 ms at most: the writer is another client).
bool WaylandPlatform::receive(wl_data_offer *offer, const char *mime, std::string &out) {
    out.clear();
    int fds[2] = {-1, -1};
    if (pipe2(fds, O_CLOEXEC | O_NONBLOCK) != 0) {
        return false;
    }
    wl_data_offer_receive(offer, mime, fds[1]);
    close(fds[1]);
    wl_display_flush(display);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
    char chunk[4096];
    bool ok = true;
    for (;;) {
        const ssize_t n = read(fds[0], chunk, sizeof(chunk));
        if (n > 0) {
            try {
                out.append(chunk, static_cast<size_t>(n));
            } catch (const std::bad_alloc &) {
                ok = false;
                break;
            }
            continue;
        }
        if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
            break;
        }
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                              deadline - std::chrono::steady_clock::now())
                              .count();
        pollfd p{fds[0], POLLIN, 0};
        if (left <= 0 || poll(&p, 1, static_cast<int>(left)) <= 0) {
            break;
        }
    }
    close(fds[0]);
    return ok;
}

// ---- drag and drop (wl_data_device v3) --------------------------------------

namespace {

constexpr const char *kTextMimes[] = {"text/plain;charset=utf-8", "UTF8_STRING", "text/plain"};

uint32_t wl_actions_from(uint32_t vx_actions) {
    uint32_t out = 0;
    if ((vx_actions & VX_DRAG_ACTION_COPY) != 0U) {
        out |= WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
    }
    if ((vx_actions & VX_DRAG_ACTION_MOVE) != 0U) {
        out |= WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE;
    }
    return out; // Wayland has no link action
}

uint32_t vx_actions_from(uint32_t wl_actions) {
    uint32_t out = 0;
    if ((wl_actions & WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY) != 0U) {
        out |= VX_DRAG_ACTION_COPY;
    }
    if ((wl_actions & WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE) != 0U) {
        out |= VX_DRAG_ACTION_MOVE;
    }
    return out;
}

} // namespace

const WaylandPlatform::Offer *WaylandPlatform::find_offer(wl_data_offer *offer) const {
    for (const Offer &o : offers_) {
        if (o.offer == offer) {
            return &o;
        }
    }
    return nullptr;
}

void WaylandPlatform::on_offer_source_actions(wl_data_offer *offer, uint32_t actions) {
    for (Offer &o : offers_) {
        if (o.offer == offer) {
            o.source_actions = actions;
        }
    }
}

// Tell the compositor what the window under the drag would do with it.
void WaylandPlatform::answer_dnd(WaylandWindow *w) {
    if (dnd_offer_ == nullptr || w == nullptr || w != dnd_window_) {
        return;
    }
    const uint32_t action = effective_drop_action(*w->window());
    const char *mime = nullptr;
    if (action != VX_DRAG_ACTION_NONE) {
        if (const Offer *o = find_offer(dnd_offer_)) {
            for (const std::string &m : o->mimes) {
                if (mime == nullptr && (m == "text/uri-list" || m == kTextMimes[0] || m == kTextMimes[1] ||
                                        m == kTextMimes[2])) {
                    mime = m.c_str();
                }
            }
        }
    }
    wl_data_offer_accept(dnd_offer_, dnd_serial_, mime);
    if (wl_data_offer_get_version(dnd_offer_) >= WL_DATA_OFFER_SET_ACTIONS_SINCE_VERSION) {
        const uint32_t wl_action = mime != nullptr ? wl_actions_from(action) : 0U;
        wl_data_offer_set_actions(dnd_offer_, wl_action, wl_action);
    }
    wl_display_flush(display);
}

void WaylandPlatform::on_dnd_enter(uint32_t serial, wl_surface *surface, wl_fixed_t x, wl_fixed_t y,
                                   wl_data_offer *offer) {
    if (dnd_offer_ != nullptr && dnd_offer_ != offer) {
        on_dnd_leave();
    }
    dnd_window_ = find(surface);
    dnd_serial_ = serial;
    dnd_offer_ = offer;
    dnd_formats_ = 0;
    uint32_t allowed = VX_DRAG_ACTION_COPY;
    if (const Offer *o = offer != nullptr ? find_offer(offer) : nullptr) {
        for (const std::string &m : o->mimes) {
            if (m == "text/uri-list") {
                dnd_formats_ |= VX_DRAG_FORMAT_FILES;
            } else if (m == kTextMimes[0] || m == kTextMimes[1] || m == kTextMimes[2]) {
                dnd_formats_ |= VX_DRAG_FORMAT_TEXT;
            }
        }
        if (o->source_actions != 0U) {
            allowed = vx_actions_from(o->source_actions);
        }
    }
    if (dnd_window_ == nullptr || offer == nullptr || allowed == 0U) {
        if (offer != nullptr) {
            wl_data_offer_accept(offer, serial, nullptr);
        }
        return;
    }
    dnd_pos_ = vx_point{static_cast<float>(wl_fixed_to_double(x)), static_cast<float>(wl_fixed_to_double(y))};
    post_drag(dnd_window_->window(), VX_EVENT_DRAG_ENTER, dnd_pos_, dnd_formats_, allowed, modifiers);
    answer_dnd(dnd_window_);
}

void WaylandPlatform::on_dnd_motion(wl_fixed_t x, wl_fixed_t y) {
    if (dnd_window_ == nullptr || dnd_offer_ == nullptr) {
        return;
    }
    dnd_pos_ = vx_point{static_cast<float>(wl_fixed_to_double(x)), static_cast<float>(wl_fixed_to_double(y))};
    vx_window *w = dnd_window_->window();
    post_drag(w, VX_EVENT_DRAG_OVER, dnd_pos_, dnd_formats_, w->drag_allowed, modifiers);
    answer_dnd(dnd_window_);
}

void WaylandPlatform::on_dnd_leave() {
    if (dnd_window_ != nullptr) {
        vx_window *w = dnd_window_->window();
        post_drag(w, VX_EVENT_DRAG_LEAVE, dnd_pos_, dnd_formats_, w->drag_allowed, modifiers);
    }
    if (dnd_offer_ != nullptr) {
        drop_offer(dnd_offer_);
    }
    dnd_offer_ = nullptr;
    dnd_window_ = nullptr;
}

void WaylandPlatform::on_dnd_drop() {
    wl_data_offer *offer = dnd_offer_;
    WaylandWindow *target = dnd_window_;
    dnd_offer_ = nullptr;
    dnd_window_ = nullptr;
    if (offer == nullptr) {
        return;
    }
    if (target == nullptr) {
        drop_offer(offer);
        return;
    }
    vx_window *w = target->window();
    const uint32_t action = effective_drop_action(*w);
    DragPayload data;
    if (action != VX_DRAG_ACTION_NONE) {
        if (drag_source_ != nullptr && self_drag().active) {
            // Our own drag: reading it through the compositor would wait on
            // ourselves (the source is served by this thread).
            try {
                data = drag_payload_;
            } catch (const std::bad_alloc &) {
            }
        } else if (const Offer *o = find_offer(offer)) {
            std::vector<std::string> mimes = o->mimes; // receive() may not touch offers_, but be safe
            for (const std::string &m : mimes) {
                if ((dnd_formats_ & w->drop_formats & VX_DRAG_FORMAT_FILES) != 0U && m == "text/uri-list" &&
                    data.files.empty()) {
                    std::string list;
                    if (receive(offer, m.c_str(), list)) {
                        data.files = paths_from_uri_list(list);
                    }
                }
            }
            if ((dnd_formats_ & w->drop_formats & VX_DRAG_FORMAT_TEXT) != 0U) {
                for (const char *want : kTextMimes) {
                    if (data.has_text) {
                        break;
                    }
                    for (const std::string &m : mimes) {
                        if (m == want && !data.has_text) {
                            data.has_text = receive(offer, want, data.text);
                        }
                    }
                }
            }
        }
    }
    const uint32_t allowed = w->drag_allowed;
    const uint32_t done = post_drop(w, dnd_pos_, std::move(data), allowed, modifiers);
    if (done != VX_DRAG_ACTION_NONE && wl_data_offer_get_version(offer) >= WL_DATA_OFFER_FINISH_SINCE_VERSION) {
        wl_data_offer_set_actions(offer, wl_actions_from(done), wl_actions_from(done));
        wl_data_offer_finish(offer);
    }
    drop_offer(offer);
    wl_display_flush(display);
}

void WaylandPlatform::on_source_action(wl_data_source *source, uint32_t action) {
    if (source == drag_source_) {
        drag_action_ = vx_actions_from(action);
    }
}

void WaylandPlatform::on_source_dnd_finished(wl_data_source *source) {
    if (source != drag_source_) {
        return;
    }
    const uint32_t action = drag_action_ != 0U ? drag_action_ : static_cast<uint32_t>(VX_DRAG_ACTION_COPY);
    drag_source_ = nullptr;
    drag_payload_ = DragPayload{};
    wl_data_source_destroy(source);
    finish_self_drag(action);
}

vx_result WaylandPlatform::start_drag(WaylandWindow &w, const DragPayload &payload, uint32_t actions) {
    create_data_device();
    if (data_device_ == nullptr) {
        return VX_ERROR_UNSUPPORTED;
    }
    if (drag_source_ != nullptr || button_serial == 0 || buttons_down_ == 0) {
        return VX_ERROR_INVALID_STATE; // a drag needs the button that is still held
    }
    const uint32_t wl_actions = wl_actions_from(actions);
    if (wl_actions == 0U) {
        return VX_ERROR_UNSUPPORTED;
    }
    try {
        drag_payload_ = payload;
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    wl_data_source *source = wl_data_device_manager_create_data_source(data_device_manager);
    if (source == nullptr) {
        drag_payload_ = DragPayload{};
        return VX_ERROR_PLATFORM;
    }
    wl_data_source_add_listener(source, &kDataSourceListener, this);
    if (!payload.files.empty()) {
        wl_data_source_offer(source, "text/uri-list");
    }
    if (payload.has_text) {
        for (const char *mime : kTextMimes) {
            wl_data_source_offer(source, mime);
        }
    }
    if (wl_data_source_get_version(source) >= WL_DATA_SOURCE_SET_ACTIONS_SINCE_VERSION) {
        wl_data_source_set_actions(source, wl_actions);
    }
    drag_source_ = source;
    drag_action_ = 0;
    wl_data_device_start_drag(data_device_, source, w.surface(), nullptr, button_serial);
    wl_display_flush(display);
    return VX_OK;
}

void WaylandPlatform::cancel_drag() {
    if (drag_source_ != nullptr) {
        wl_data_source_destroy(drag_source_); // ends the drag for the compositor
        drag_source_ = nullptr;
        drag_payload_ = DragPayload{};
        wl_display_flush(display);
        finish_self_drag(VX_DRAG_ACTION_NONE);
    }
}

// ---- WaylandWindow: owner and drag and drop ---------------------------------

void WaylandWindow::apply_owner() {
    xdg_toplevel *parent = nullptr;
    if (window_->owner != nullptr && window_->owner->native) {
        parent = static_cast<WaylandWindow *>(window_->owner->native.get())->toplevel();
    }
    xdg_toplevel_set_parent(toplevel_, parent);
    wl_display_flush(platform_.display);
}

vx_result WaylandWindow::set_drop_target(uint32_t formats) {
    (void)formats; // every surface receives wl_data_device events; post_drag() filters
    return VX_OK;
}

vx_result WaylandWindow::start_drag(const DragPayload &payload, uint32_t actions) {
    return platform_.start_drag(*this, payload, actions);
}

void WaylandWindow::cancel_drag() { platform_.cancel_drag(); }

void WaylandWindow::drop_action_changed() { platform_.answer_dnd(this); }

void WaylandPlatform::read_socket(int timeout_ms) {
    while (wl_display_prepare_read(display) != 0) {
        wl_display_dispatch_pending(display);
    }
    wl_display_flush(display);
    bool pending = false;
    {
        std::lock_guard<std::mutex> lock(EventLoop::instance().mutex);
        pending = has_pending_locked();
    }
    pollfd fds[3] = {{wl_display_get_fd(display), POLLIN, 0},
                     {wake_fd_, POLLIN, 0},
                     {repeat_fd_, POLLIN, 0}};
    int r = 0;
    do {
        r = poll(fds, 3, pending ? 0 : timeout_ms);
    } while (r < 0 && errno == EINTR);
    if (r > 0 && (fds[0].revents & POLLIN) != 0) {
        wl_display_read_events(display);
    } else {
        wl_display_cancel_read(display);
    }
    if ((fds[1].revents & POLLIN) != 0) {
        uint64_t value = 0;
        ssize_t n = read(wake_fd_, &value, sizeof(value));
        (void)n;
    }
    if ((fds[2].revents & POLLIN) != 0) {
        on_repeat_timer();
    }
}

void WaylandPlatform::pump() {
    read_socket(0);
    wl_display_dispatch_pending(display);
    wl_display_flush(display);
}

void WaylandPlatform::wait(uint32_t timeout_ms) {
    int timeout = timeout_ms == VX_WAIT_FOREVER
                      ? -1
                      : static_cast<int>(std::min<uint32_t>(timeout_ms, 0x7FFFFFFFU));
    // Damage held back by a frame callback must not wait forever if the
    // compositor never sends it (e.g. the app skipped a commit).
    {
        std::lock_guard<std::mutex> lock(EventLoop::instance().mutex);
        for (WaylandWindow *w : windows_) {
            if (w->window()->has_damage && w->frame_pending()) {
                const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                                      w->frame_requested() + kFrameTimeout - Clock::now())
                                      .count();
                const int ms = static_cast<int>(std::max<int64_t>(0, left)) + 1;
                timeout = timeout < 0 ? ms : std::min(timeout, ms);
            }
        }
    }
    read_socket(timeout);
}

} // namespace

std::unique_ptr<Platform> create_wayland_platform() {
    auto platform = std::make_unique<WaylandPlatform>();
    if (!platform->init()) {
        return nullptr;
    }
    return platform;
}

} // namespace vexel::window

#else // !VEXEL_HAVE_WAYLAND

namespace vexel::window {
std::unique_ptr<Platform> create_wayland_platform() { return nullptr; }
} // namespace vexel::window

#endif
