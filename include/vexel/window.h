/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 The VexelUI Authors
 *
 * vexel/window.h -- Layer 1 windowing and event loop (vexel-window).
 *
 * Library mode: the caller owns the loop.
 *
 *     while (vx_poll_events()) {
 *         ... update, then block until something happens:
 *         vx_wait_events(animating ? ms_to_next_frame : VX_WAIT_FOREVER);
 *     }
 *
 * Backends (chosen when the first window is created):
 *   Windows : Win32 with DWM chrome (rounded corners, shadow, Aero Snap),
 *             custom WM_NCHITTEST and per-monitor DPI v2 (WM_DPICHANGED).
 *   Linux   : Wayland (xdg-shell, client-side decorations, fractional scale)
 *             when WAYLAND_DISPLAY is usable, otherwise X11 (borderless via
 *             _MOTIF_WM_HINTS, moves/resizes via _NET_WM_MOVERESIZE).
 *   Any     : headless (no OS window), used when no display is available.
 * The environment variable VEXEL_WINDOW_BACKEND=win32|wayland|x11|headless
 * forces a backend (tests use "headless").
 *
 * Threading: create, destroy and the event loop functions must be called from
 * one thread (the UI thread). Functions marked "Thread-safe" may be called
 * from any thread.
 */
#ifndef VEXEL_WINDOW_H
#define VEXEL_WINDOW_H

#include "vexel/base.h"

#if defined(VX_STATIC)
#  define VX_WINDOW_API
#elif defined(VX_BUILDING_WINDOW)
#  define VX_WINDOW_API VX_DLL_EXPORT
#else
#  define VX_WINDOW_API VX_DLL_IMPORT
#endif

/* Opaque window handle. */
typedef struct vx_window vx_window;

/* Pass to vx_wait_events() to block until an event arrives. */
#define VX_WAIT_FOREVER UINT32_MAX

/* Bit flags for vx_window_desc.flags. */
enum vx_window_flags {
    VX_WINDOW_BORDERLESS = 1U << 0,  /* No OS title bar; custom chrome. */
    VX_WINDOW_RESIZABLE = 1U << 1,   /* 8-way edge resize handles. */
    VX_WINDOW_HIDDEN = 1U << 2,      /* Create without showing. */
    VX_WINDOW_TRANSPARENT = 1U << 3, /* Per-pixel alpha; Windows 11 adds an
                                        acrylic backdrop behind it. */
    VX_WINDOW_ROUNDED = 1U << 4,     /* Rounded corners where supported. */
    VX_WINDOW_SHADOW = 1U << 5       /* Compositor drop shadow. */
};

/* Window chrome presets (title bar, caption buttons, theme tokens).
 * Phase 1 records the preset and applies the platform frame (borderless,
 * DWM corners/shadow, hit testing). PHASE 0 PLACEHOLDER: drawing a preset's
 * title bar and caption buttons is the Layer 2 chrome presets' job
 * (Phase 3); until then the app draws them (see hello_window). */
enum vx_chrome_preset {
    VX_CHROME_NATIVE = 0, /* OS decorations. */
    VX_CHROME_NONE = 1,   /* Borderless, caller draws everything. */
    VX_CHROME_MACOS = 2,  /* Traffic lights, top-left. */
    VX_CHROME_WIN11 = 3,  /* Caption buttons, top-right, Mica-style. */
    VX_CHROME_LINUX = 4   /* GNOME/KDE-style header bar. */
};

typedef struct vx_window_desc {
    uint32_t struct_size; /* sizeof(vx_window_desc) */
    const char *title;    /* UTF-8, may be NULL */
    int32_t width;        /* logical pixels, > 0 */
    int32_t height;       /* logical pixels, > 0 */
    uint32_t flags;       /* enum vx_window_flags */
    uint32_t chrome;      /* enum vx_chrome_preset */
    /* Phase 5. Optional owner (NULL = an ordinary top-level window). An
     * owned window (tool window, dialog, pop-out) stays above its owner,
     * has no taskbar entry of its own and is minimized and restored with it:
     * Win32 owner window (GWLP_HWNDPARENT), X11 WM_TRANSIENT_FOR, Wayland
     * xdg_toplevel.set_parent. Destroying the owner does not destroy owned
     * windows: they become top-level. Callers built against the Phase 4
     * header pass the smaller struct_size and get no owner. */
    vx_window *owner;
} vx_window_desc;

/* Results of hit testing used to implement custom chrome (WM_NCHITTEST on
 * Windows; emulated with compositor move/resize requests on Linux). */
enum vx_hit_region {
    VX_HIT_CLIENT = 0,
    VX_HIT_CAPTION = 1, /* Drag region; double-click toggles maximize. */
    VX_HIT_LEFT = 2,
    VX_HIT_RIGHT = 3,
    VX_HIT_TOP = 4,
    VX_HIT_BOTTOM = 5,
    VX_HIT_TOP_LEFT = 6,
    VX_HIT_TOP_RIGHT = 7,
    VX_HIT_BOTTOM_LEFT = 8,
    VX_HIT_BOTTOM_RIGHT = 9,
    /* Caption buttons. The backend performs the action on click (minimize,
     * maximize/restore, close request); the app only draws them. On
     * Windows 11, VX_HIT_MAXIMIZE also opens the snap layouts flyout. Mouse
     * moves over these regions are still delivered for hover effects. */
    VX_HIT_MINIMIZE = 10,
    VX_HIT_MAXIMIZE = 11,
    VX_HIT_CLOSE = 12
};

enum vx_event_type {
    VX_EVENT_NONE = 0,
    VX_EVENT_CLOSE_REQUESTED = 1,
    VX_EVENT_RESIZE = 2,
    VX_EVENT_PAINT = 3,
    VX_EVENT_DPI_CHANGED = 4,
    VX_EVENT_FOCUS = 5,
    VX_EVENT_MOUSE_MOVE = 6,
    VX_EVENT_MOUSE_BUTTON = 7,
    VX_EVENT_MOUSE_WHEEL = 8,
    VX_EVENT_KEY = 9,
    /* Committed text: typed characters, dead-key/compose results and IME
     * commits (IMM32 on Windows, XIM servers such as IBus and Fcitx on X11,
     * text-input-v3 on Wayland). Long commits arrive as several events,
     * split at UTF-8 code point boundaries. */
    VX_EVENT_TEXT_INPUT = 10,
    VX_EVENT_MOUSE_LEAVE = 11,  /* Pointer left the window. No data. */
    VX_EVENT_WINDOW_STATE = 12, /* Maximized / minimized changed. */
    /* The IME composition (preedit) string changed. Read it with
     * vx_window_get_ime_composition(); an empty string means composition
     * ended (committed text, if any, arrives as VX_EVENT_TEXT_INPUT). Only
     * sent while text input is enabled (vx_window_set_text_input_enabled). */
    VX_EVENT_IME_COMPOSITION = 13,
    /* The window's place on screen changed: it moved, was resized, or its
     * frame changed (window manager decorations). data.move holds the new
     * client-area origin; read the rest with vx_window_get_screen_bounds().
     * Coalesced (one per dispatch, carrying the latest position). Currently
     * sent on X11 only: on Windows, call vx_window_get_screen_bounds()
     * when you need the position (UI Automation does not need it), and
     * Wayland does not tell clients where they are. */
    VX_EVENT_MOVE = 14,
    /* Drag and drop (Phase 5), only for windows that are drop targets
     * (vx_window_set_drop_target). data.drag holds the pointer position,
     * the formats the dragged data offers and the actions its source
     * allows. Answer each ENTER / OVER with vx_window_set_drop_action():
     * the OS shows that answer to the user (cursor, source feedback). The
     * dragged data itself can be read (vx_drag_get_text,
     * vx_drag_get_file) once VX_EVENT_DROP arrives. */
    VX_EVENT_DRAG_ENTER = 15,
    VX_EVENT_DRAG_OVER = 16,  /* the pointer moved or the modifiers changed */
    VX_EVENT_DRAG_LEAVE = 17, /* left the window or was cancelled; no data */
    VX_EVENT_DROP = 18,       /* dropped: data.drag.action is the action */
    /* A drag this window started (vx_window_start_drag) ended.
     * data.drag.action is what the target did (VX_DRAG_ACTION_MOVE: delete
     * the source data), or VX_DRAG_ACTION_NONE when it was cancelled or
     * refused. */
    VX_EVENT_DRAG_FINISHED = 19
};

/* What dragged data contains (bit flags). */
enum vx_drag_format {
    VX_DRAG_FORMAT_TEXT = 1U << 0,  /* UTF-8 text (text/plain;charset=utf-8,
                                       UTF8_STRING, CF_UNICODETEXT) */
    VX_DRAG_FORMAT_FILES = 1U << 1  /* local file paths (text/uri-list,
                                       CF_HDROP) */
};

/* Drag-and-drop actions (bit flags where a set is meant). */
enum vx_drag_action {
    VX_DRAG_ACTION_NONE = 0,
    VX_DRAG_ACTION_COPY = 1U << 0,
    VX_DRAG_ACTION_MOVE = 1U << 1,
    VX_DRAG_ACTION_LINK = 1U << 2
};

enum vx_modifier_flags {
    VX_MOD_SHIFT = 1U << 0,
    VX_MOD_CTRL = 1U << 1,
    VX_MOD_ALT = 1U << 2,
    VX_MOD_SUPER = 1U << 3
};

enum vx_mouse_button {
    VX_MOUSE_LEFT = 0,
    VX_MOUSE_RIGHT = 1,
    VX_MOUSE_MIDDLE = 2
};

/*
 * Physical key codes (vx_event_key.keycode). Values are USB HID usage IDs
 * (keyboard page 0x07), named after the US layout key at that position, so
 * they are the same on every platform and independent of the active layout.
 * Layout-aware text arrives separately as VX_EVENT_TEXT_INPUT.
 */
enum vx_key {
    VX_KEY_UNKNOWN = 0,
    VX_KEY_A = 4, VX_KEY_B = 5, VX_KEY_C = 6, VX_KEY_D = 7, VX_KEY_E = 8,
    VX_KEY_F = 9, VX_KEY_G = 10, VX_KEY_H = 11, VX_KEY_I = 12, VX_KEY_J = 13,
    VX_KEY_K = 14, VX_KEY_L = 15, VX_KEY_M = 16, VX_KEY_N = 17, VX_KEY_O = 18,
    VX_KEY_P = 19, VX_KEY_Q = 20, VX_KEY_R = 21, VX_KEY_S = 22, VX_KEY_T = 23,
    VX_KEY_U = 24, VX_KEY_V = 25, VX_KEY_W = 26, VX_KEY_X = 27, VX_KEY_Y = 28,
    VX_KEY_Z = 29,
    VX_KEY_1 = 30, VX_KEY_2 = 31, VX_KEY_3 = 32, VX_KEY_4 = 33, VX_KEY_5 = 34,
    VX_KEY_6 = 35, VX_KEY_7 = 36, VX_KEY_8 = 37, VX_KEY_9 = 38, VX_KEY_0 = 39,
    VX_KEY_ENTER = 40,
    VX_KEY_ESCAPE = 41,
    VX_KEY_BACKSPACE = 42,
    VX_KEY_TAB = 43,
    VX_KEY_SPACE = 44,
    VX_KEY_MINUS = 45,
    VX_KEY_EQUAL = 46,
    VX_KEY_LEFT_BRACKET = 47,
    VX_KEY_RIGHT_BRACKET = 48,
    VX_KEY_BACKSLASH = 49,
    VX_KEY_SEMICOLON = 51,
    VX_KEY_APOSTROPHE = 52,
    VX_KEY_GRAVE = 53,
    VX_KEY_COMMA = 54,
    VX_KEY_PERIOD = 55,
    VX_KEY_SLASH = 56,
    VX_KEY_CAPS_LOCK = 57,
    VX_KEY_F1 = 58, VX_KEY_F2 = 59, VX_KEY_F3 = 60, VX_KEY_F4 = 61,
    VX_KEY_F5 = 62, VX_KEY_F6 = 63, VX_KEY_F7 = 64, VX_KEY_F8 = 65,
    VX_KEY_F9 = 66, VX_KEY_F10 = 67, VX_KEY_F11 = 68, VX_KEY_F12 = 69,
    VX_KEY_PRINT_SCREEN = 70,
    VX_KEY_SCROLL_LOCK = 71,
    VX_KEY_PAUSE = 72,
    VX_KEY_INSERT = 73,
    VX_KEY_HOME = 74,
    VX_KEY_PAGE_UP = 75,
    VX_KEY_DELETE = 76,
    VX_KEY_END = 77,
    VX_KEY_PAGE_DOWN = 78,
    VX_KEY_RIGHT = 79,
    VX_KEY_LEFT = 80,
    VX_KEY_DOWN = 81,
    VX_KEY_UP = 82,
    VX_KEY_NUM_LOCK = 83,
    VX_KEY_KP_DIVIDE = 84,
    VX_KEY_KP_MULTIPLY = 85,
    VX_KEY_KP_SUBTRACT = 86,
    VX_KEY_KP_ADD = 87,
    VX_KEY_KP_ENTER = 88,
    VX_KEY_KP_1 = 89, VX_KEY_KP_2 = 90, VX_KEY_KP_3 = 91, VX_KEY_KP_4 = 92,
    VX_KEY_KP_5 = 93, VX_KEY_KP_6 = 94, VX_KEY_KP_7 = 95, VX_KEY_KP_8 = 96,
    VX_KEY_KP_9 = 97, VX_KEY_KP_0 = 98,
    VX_KEY_KP_DECIMAL = 99,
    VX_KEY_LEFT_CTRL = 224,
    VX_KEY_LEFT_SHIFT = 225,
    VX_KEY_LEFT_ALT = 226,
    VX_KEY_LEFT_SUPER = 227,
    VX_KEY_RIGHT_CTRL = 228,
    VX_KEY_RIGHT_SHIFT = 229,
    VX_KEY_RIGHT_ALT = 230,
    VX_KEY_RIGHT_SUPER = 231
};

typedef struct vx_event_resize {
    int32_t width;        /* logical */
    int32_t height;       /* logical */
    int32_t pixel_width;  /* physical */
    int32_t pixel_height; /* physical */
} vx_event_resize;

typedef struct vx_event_paint {
    vx_irect damage; /* physical pixels; union of invalidated rects */
} vx_event_paint;

typedef struct vx_event_dpi {
    float scale; /* new physical / logical ratio, e.g. 1.0, 1.25, 1.5, 2.0 */
} vx_event_dpi;

typedef struct vx_event_focus {
    bool focused;
} vx_event_focus;

typedef struct vx_event_mouse {
    vx_point position; /* logical, client-relative */
    uint32_t button;   /* enum vx_mouse_button (button events only) */
    bool pressed;      /* button events only */
    uint32_t modifiers; /* enum vx_modifier_flags */
    uint32_t clicks;   /* 1 = single, 2 = double click (button presses) */
} vx_event_mouse;

typedef struct vx_event_wheel {
    float delta_x; /* notches; positive = right */
    float delta_y; /* notches; positive = away from the user (scroll up) */
    uint32_t modifiers;
} vx_event_wheel;

typedef struct vx_event_key {
    uint32_t keycode;  /* enum vx_key (physical position) */
    uint32_t scancode; /* raw platform scancode */
    bool pressed;
    bool repeat;
    uint32_t modifiers;
} vx_event_key;

typedef struct vx_event_text {
    char utf8[16]; /* NUL-terminated committed text fragment */
} vx_event_text;

typedef struct vx_event_ime {
    uint32_t length; /* bytes of the composition string when it was sent */
    int32_t cursor;  /* caret as a byte offset in it, -1 if hidden */
} vx_event_ime;

typedef struct vx_event_window_state {
    bool maximized;
    bool minimized;
} vx_event_window_state;

typedef struct vx_event_move {
    int32_t x; /* client-area origin on screen, physical pixels */
    int32_t y;
} vx_event_move;

typedef struct vx_event_drag {
    vx_point position;  /* logical, client-relative (not for LEAVE/FINISHED) */
    uint32_t formats;   /* enum vx_drag_format the data offers */
    uint32_t actions;   /* enum vx_drag_action set the source allows */
    uint32_t action;    /* DROP / FINISHED: the action performed */
    uint32_t modifiers; /* enum vx_modifier_flags, where the OS reports them */
    bool from_self;     /* the drag was started by this process */
} vx_event_drag;

typedef struct vx_event {
    uint32_t struct_size; /* sizeof(vx_event) */
    uint32_t type;        /* enum vx_event_type */
    vx_window *window;
    union {
        vx_event_resize resize;
        vx_event_paint paint;
        vx_event_dpi dpi;
        vx_event_focus focus;
        vx_event_mouse mouse;
        vx_event_wheel wheel;
        vx_event_key key;
        vx_event_text text;
        vx_event_window_state state;
        vx_event_ime ime;
        vx_event_move move;
        vx_event_drag drag;
    } data;
} vx_event;

/* Event handler. Return value is reserved; return true if handled. */
typedef bool (*vx_event_fn)(const vx_event *event, void *userdata);

/*
 * Custom chrome hit test, called with a logical client-space point. Return an
 * enum vx_hit_region. Called on the UI thread, possibly from inside the OS
 * window procedure: it must not create or destroy windows. Call
 * vx_window_default_hit_test() to fall back to resize edges + drag regions.
 */
typedef uint32_t (*vx_hit_test_fn)(vx_window *window, vx_point point,
                                   void *userdata);

VX_EXTERN_C_BEGIN

/* Window lifecycle ------------------------------------------------------- */

VX_WINDOW_API vx_result vx_window_create(const vx_window_desc *desc,
                                         vx_window **out_window);
/* Destroy a canvas bound to this window before destroying the window. */
VX_WINDOW_API void vx_window_destroy(vx_window *window);

/* Name of the active backend: "win32", "wayland", "x11" or "headless".
 * Returns "none" before the first window is created. */
VX_WINDOW_API const char *vx_window_backend_name(void);

VX_WINDOW_API vx_result vx_window_set_event_callback(vx_window *window,
                                                     vx_event_fn callback,
                                                     void *userdata);
/* Replace the hit test (NULL restores the default). */
VX_WINDOW_API vx_result vx_window_set_hit_test_callback(vx_window *window,
                                                        vx_hit_test_fn callback,
                                                        void *userdata);

/*
 * Default hit test: for a resizable, non-maximized window, points within the
 * resize border of an edge map to the 8 resize regions; points inside any
 * drag region map to VX_HIT_CAPTION; everything else is VX_HIT_CLIENT.
 */
VX_WINDOW_API uint32_t vx_window_default_hit_test(const vx_window *window,
                                                  vx_point point);

/*
 * Replace the window's drag (caption) regions, in logical pixels. `count`
 * may be 0 to clear them. Copied. At most 64 regions (else
 * VX_ERROR_LIMIT_REACHED, regions unchanged).
 */
VX_WINDOW_API vx_result vx_window_set_drag_regions(vx_window *window,
                                                   const vx_rect *regions,
                                                   uint32_t count);

/* Width of the invisible resize band along each edge, in logical pixels.
 * 0 selects the platform default (Windows: SM_CXSIZEFRAME + padding;
 * Linux: 6). */
VX_WINDOW_API vx_result vx_window_set_resize_border(vx_window *window,
                                                    float logical_px);

VX_WINDOW_API vx_result vx_window_set_title(vx_window *window,
                                            const char *title_utf8);
VX_WINDOW_API vx_result vx_window_set_chrome(vx_window *window,
                                             uint32_t chrome);

/* Logical size (DPI-independent pixels). */
VX_WINDOW_API vx_result vx_window_get_size(const vx_window *window,
                                           int32_t *out_width,
                                           int32_t *out_height);
/* Physical size (device pixels of the drawable surface). */
VX_WINDOW_API vx_result vx_window_get_pixel_size(const vx_window *window,
                                                 int32_t *out_width,
                                                 int32_t *out_height);
/* Physical / logical ratio (1.0 at 96 DPI / 100%, 1.5 at 150%). Changes
 * when the window moves to a monitor with another scale
 * (VX_EVENT_DPI_CHANGED). */
VX_WINDOW_API float vx_window_get_dpi_scale(const vx_window *window);
VX_WINDOW_API vx_result vx_window_get_surface(const vx_window *window,
                                              vx_surface_desc *out_surface);

/*
 * Where the window is on screen, in physical pixels of the desktop (the X11
 * root window; the Windows virtual screen). `out_client` (optional) gets
 * the client area: its origin and the physical size. `out_frame` (optional)
 * gets the whole window including the frame the system draws around it
 * (X11 _NET_FRAME_EXTENTS; on Windows the DWM visible frame); it equals the
 * client area for a borderless window.
 *
 * Accessibility on Linux needs it: pass both to
 * vx_a11y_tree_set_window_bounds() (frame = outer, client = inner) after
 * attaching and on every VX_EVENT_MOVE (X11), so AT-SPI reports screen positions
 * (Orca's highlight, magnifier focus tracking). Windows UI Automation does
 * not need it.
 *
 * X11: kept up to date from window-system events only (no polling):
 * ConfigureNotify, ReparentNotify and frame-extent changes; reading it
 * makes no round trip to the server. Windows: computed from the HWND on
 * each call (GetClientRect/ClientToScreen, DWM extended frame bounds);
 * no VX_EVENT_MOVE is sent there. Call on the UI thread.
 *
 * Returns VX_ERROR_UNSUPPORTED, and zero rectangles, where the position is
 * unknown by design: on Wayland (the compositor hides window positions from
 * clients) and for headless windows. AT-SPI positions on Wayland therefore
 * stay window-relative, as in GTK 4.
 */
VX_WINDOW_API vx_result vx_window_get_screen_bounds(const vx_window *window,
                                                    vx_irect *out_client,
                                                    vx_irect *out_frame);

/* Window state ------------------------------------------------------------ */

VX_WINDOW_API vx_result vx_window_show(vx_window *window);
VX_WINDOW_API vx_result vx_window_minimize(vx_window *window);
VX_WINDOW_API vx_result vx_window_maximize(vx_window *window);
/* Restore from maximized, or from minimized (back to the state it had
 * before: a window minimized while maximized comes back maximized). */
VX_WINDOW_API vx_result vx_window_restore(vx_window *window);
VX_WINDOW_API bool vx_window_is_maximized(const vx_window *window);
VX_WINDOW_API bool vx_window_is_focused(const vx_window *window);

/*
 * True when the system blurs what is behind the window's translucent pixels:
 * a VX_WINDOW_TRANSPARENT window on Windows 11 22H2+ that got the acrylic
 * backdrop, with "Transparency effects" on in Settings. False on Windows 10,
 * with transparency effects off, and on Linux (no blur protocol in Phase 1):
 * translucent pixels then show the background unblurred, so draw a more
 * opaque fill. A change in Settings repaints the whole window, so read this
 * in the paint handler. Windows also shows a solid color instead of the
 * blur while the window is inactive; this stays true then.
 */
VX_WINDOW_API bool vx_window_has_blur_backdrop(const vx_window *window);

/*
 * One line describing the backdrop and why it was chosen, for logs: on
 * Windows the tier (system acrylic on build 22621+, accent blur on Windows 11
 * 21H2 and Windows 10 before 1803, accent acrylic on Windows 10 1803+, none)
 * with the Windows build. Writes at most `size` bytes including the
 * terminating NUL and returns the full length (snprintf rules).
 */
VX_WINDOW_API size_t vx_window_backdrop_description(const vx_window *window, char *buffer,
                                                    size_t size);

/*
 * True when the system draws a title bar and borders around a
 * VX_WINDOW_BORDERLESS window anyway: a Wayland compositor that answered the
 * client-side decoration request with server-side decorations (xdg-decoration
 * mode). Draw no caption chrome of your own then. False everywhere else,
 * including compositors without xdg-decoration (they expect client-side
 * decorations) and X11 (EWMH window managers honor _MOTIF_WM_HINTS).
 */
VX_WINDOW_API bool vx_window_has_system_frame(const vx_window *window);

/*
 * True when the user asked the system to always underline access keys
 * (mnemonics such as the F of "File"): Windows' "Underline access keys"
 * setting (SPI_GETKEYBOARDCUES). Otherwise toolkits show the underlines only
 * while Alt is held or a menu is used from the keyboard, as Windows and GTK
 * do. Read it when painting: it can change while the window is open. False
 * on X11, Wayland and the headless backend, and for a NULL window.
 */
VX_WINDOW_API bool vx_window_access_keys_always_underlined(const vx_window *window);

/*
 * Milliseconds since the OS created this process (Windows: to 0.1 ms;
 * Linux: to the scheduler clock tick, usually 10 ms), or a negative value
 * when unknown. For start-up traces: how much of an app's start-up happens
 * before main() and in each step after it.
 */
VX_WINDOW_API double vx_process_uptime_ms(void);

/*
 * Mark a logical-pixel rectangle as needing repaint (NULL = whole window).
 * Damage is coalesced and delivered as one VX_EVENT_PAINT. Nothing is
 * repainted unless something is invalidated, which keeps idle CPU at 0%.
 * Thread-safe.
 */
VX_WINDOW_API vx_result vx_window_invalidate_rect(vx_window *window,
                                                  const vx_rect *rect);

/* Ask the window to close: queues VX_EVENT_CLOSE_REQUESTED. Thread-safe. */
VX_WINDOW_API vx_result vx_window_request_close(vx_window *window);
VX_WINDOW_API bool vx_window_is_closed(const vx_window *window);

/* Event loop (caller-owned) ---------------------------------------------- */

/*
 * Dispatch all pending events without blocking. Returns false once no open
 * windows remain, so `while (vx_poll_events())` is a complete loop. On its
 * own such a loop spins; pair it with vx_wait_events() to sleep when idle.
 */
VX_WINDOW_API bool vx_poll_events(void);

/*
 * Block until at least one event is pending or `timeout_ms` passes, then
 * dispatch like vx_poll_events(). Use VX_WAIT_FOREVER for 0% idle CPU.
 */
VX_WINDOW_API bool vx_wait_events(uint32_t timeout_ms);

/* Wake a thread blocked in vx_wait_events(). Thread-safe. */
VX_WINDOW_API void vx_wake_event_loop(void);

/* Number of windows that are created and not yet closed. */
VX_WINDOW_API uint32_t vx_window_open_count(void);

/* Text input / IME --------------------------------------------------------
 *
 * Typed text (VX_EVENT_TEXT_INPUT) is always delivered. Input methods that
 * compose text (Chinese, Japanese, Korean, ...) and dead keys / compose
 * sequences are guaranteed only while text input is enabled, which an app
 * does while an editable field has focus (keys then reach the IME first, as
 * in any native text field). Call these on the thread that runs the event
 * loop. */
VX_WINDOW_API vx_result vx_window_set_text_input_enabled(vx_window *window,
                                                         bool enabled);
VX_WINDOW_API bool vx_window_is_text_input_enabled(const vx_window *window);
/* Where the caret (or the composition) is, in logical client coordinates,
 * so the IME places its candidate window next to it. */
VX_WINDOW_API vx_result vx_window_set_text_input_rect(vx_window *window,
                                                      const vx_rect *caret);
/* Current composition string (UTF-8). Copies up to buffer_size - 1 bytes
 * (cut at a code point boundary) plus a NUL, and returns the full length in
 * bytes. `out_cursor` (optional) receives the caret byte offset, -1 if
 * hidden. Empty when no composition is in progress. */
VX_WINDOW_API size_t vx_window_get_ime_composition(const vx_window *window,
                                                   char *buffer,
                                                   size_t buffer_size,
                                                   int32_t *out_cursor);

/* Clipboard (plain UTF-8 text) ----------------------------------------------
 *
 * The system clipboard: Win32 CF_UNICODETEXT; X11 the CLIPBOARD selection
 * (UTF8_STRING, served from the event loop while this process owns it);
 * Wayland wl_data_device (text/plain;charset=utf-8). Headless windows use a
 * clipboard private to the process. `window` names the window the copy or
 * paste belongs to (X11 and Wayland tie selections to a window and the
 * latest input); call on the UI thread, normally while handling a key or
 * mouse event. X11 and Wayland reads from another application wait at
 * most 500 ms for it to answer. */

/* Replace the clipboard contents (copied). `length` in bytes. */
VX_WINDOW_API vx_result vx_clipboard_set_text(vx_window *window,
                                              const char *utf8,
                                              size_t length);
/* Copy the clipboard text into `buffer` (NUL-terminated, cut at a code
 * point boundary) and return its full length in bytes, snprintf style.
 * Returns 0 when the clipboard holds no text. */
VX_WINDOW_API size_t vx_clipboard_get_text(vx_window *window, char *buffer,
                                           size_t buffer_size);

/* Owned windows (Phase 5) -------------------------------------------------- */

/* Make `window` owned by `owner` (see vx_window_desc.owner), or a
 * top-level window again with NULL. A window cannot own itself or one of
 * its owners (VX_ERROR_INVALID_ARGUMENT). UI thread. */
VX_WINDOW_API vx_result vx_window_set_owner(vx_window *window, vx_window *owner);
VX_WINDOW_API vx_window *vx_window_get_owner(const vx_window *window);

/* Run on the UI thread (Phase 5) ----------------------------------------- */

typedef void (*vx_loop_task_fn)(void *userdata);

/*
 * Run `task(userdata)` once on the thread that runs the event loop, during
 * the next vx_poll_events() / vx_wait_events(), and wake that thread.
 * Thread-safe: the way for worker threads to hand results to the UI.
 * Tasks run in the order they were posted. Tasks still queued when the
 * process exits are dropped without being run.
 */
VX_WINDOW_API vx_result vx_loop_post(vx_loop_task_fn task, void *userdata);

/*
 * Keep vx_wait_events() blocking and returning true while no window is
 * open (an app that lives in the tray, or between two windows). Counted:
 * each retain needs one release. Tray icons and pending dialogs retain the
 * loop on their own. Thread-safe.
 */
VX_WINDOW_API void vx_loop_retain(void);
VX_WINDOW_API void vx_loop_release(void);

/* Drag and drop (Phase 5) --------------------------------------------------
 *
 * Into the app: make a window a drop target for some formats; the OS then
 * sends VX_EVENT_DRAG_ENTER / OVER / LEAVE / DROP events while something
 * that offers one of them is dragged over it (files from a file manager,
 * text from an editor, or data dragged out of one of this app's own
 * windows). Win32: OLE IDropTarget (RegisterDragDrop); X11: XDND version 5;
 * Wayland: wl_data_device. Out of the app: vx_window_start_drag().
 * Everything here runs on the UI thread. */

/* `formats` (enum vx_drag_format) this window accepts; 0 stops being a
 * drop target. Win32 needs the UI thread in a single-threaded COM
 * apartment: OleInitialize is called on it the first time (it fails with
 * VX_ERROR_PLATFORM when the thread already joined the multithreaded
 * apartment). */
VX_WINDOW_API vx_result vx_window_set_drop_target(vx_window *window, uint32_t formats);

/* Answer the current drag: the action (one enum vx_drag_action, NONE =
 * refuse) a drop at the last reported position would perform. The OS
 * shows it in the cursor and to the drag source. Reset to NONE by each
 * VX_EVENT_DRAG_ENTER. An action the source does not allow counts as
 * NONE. */
VX_WINDOW_API vx_result vx_window_set_drop_action(vx_window *window, uint32_t action);
VX_WINDOW_API uint32_t vx_window_get_drop_action(const vx_window *window);

/* The data of the latest drop on `window`: valid from VX_EVENT_DROP until
 * the next drag enters the window. Text: copied into `buffer`
 * (NUL-terminated, cut at a code point) with its full length returned,
 * snprintf style; 0 when the drop had no text. Files: UTF-8 absolute
 * paths. */
VX_WINDOW_API size_t vx_drag_get_text(const vx_window *window, char *buffer, size_t buffer_size);
VX_WINDOW_API uint32_t vx_drag_get_file_count(const vx_window *window);
VX_WINDOW_API size_t vx_drag_get_file(const vx_window *window, uint32_t index, char *buffer,
                                      size_t buffer_size);

/* Data offered by a drag that starts in this process. Copied. */
typedef struct vx_drag_data {
    uint32_t struct_size;    /* sizeof(vx_drag_data) */
    const char *text;        /* UTF-8, may be NULL */
    size_t text_length;      /* bytes; SIZE_MAX = NUL-terminated */
    const char *const *files; /* UTF-8 absolute paths, may be NULL */
    uint32_t file_count;
} vx_drag_data;

/*
 * Start dragging `data` out of `window` (to another app, the desktop or
 * another window of this app), offering the `allowed_actions` set. Call it
 * while a mouse button is held, normally from a VX_EVENT_MOUSE_MOVE after
 * the pointer moved a few pixels from the press. The result arrives as
 * VX_EVENT_DRAG_FINISHED on `window`.
 *
 * Win32: DoDragDrop runs the OS's modal drag loop, so this returns once
 * the drag ended (VX_EVENT_DRAG_FINISHED is queued by then). Drag events
 * for this process's own windows are delivered during that loop (the
 * callbacks run nested inside this call). X11 and Wayland return at once
 * and the drag runs in the event loop. Headless windows drag only to
 * other windows of the process through vx_window_simulate_drop().
 * VX_ERROR_INVALID_STATE when a drag is already running.
 */
VX_WINDOW_API vx_result vx_window_start_drag(vx_window *window, const vx_drag_data *data,
                                             uint32_t allowed_actions);

/*
 * Tests and automation: deliver a drag event to `window` as if the OS had
 * sent it, on any backend. `type` is VX_EVENT_DRAG_ENTER, DRAG_OVER,
 * DRAG_LEAVE or DROP; `data` (ENTER and DROP) replaces the window's drag
 * data; `allowed_actions` is the simulated source's set. A DROP carries
 * the action last set with vx_window_set_drop_action(), or none (then
 * the app sees DRAG_LEAVE, as for a refused OS drop). With `data` NULL the
 * payload of this process's running drag (vx_window_start_drag) is used,
 * and a DROP ends that drag (VX_EVENT_DRAG_FINISHED to its source); with no
 * such drag, an OVER or LEAVE keeps the formats of the ENTER's data. The
 * event is queued like an OS event. VX_ERROR_INVALID_STATE when the window
 * is not a drop target for any format of the data, or for a DROP, OVER or
 * LEAVE without an ENTER first.
 */
VX_WINDOW_API vx_result vx_window_simulate_drop(vx_window *window, uint32_t type, vx_point position,
                                                const vx_drag_data *data, uint32_t allowed_actions);

VX_EXTERN_C_END

#endif /* VEXEL_WINDOW_H */
