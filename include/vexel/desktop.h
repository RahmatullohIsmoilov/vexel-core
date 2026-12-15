/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 The VexelUI Authors
 *
 * vexel/desktop.h -- Layer 1 desktop integration (part of vexel-window):
 * native file, folder and message-box dialogs, the system tray icon with
 * its menu, and OS notifications.
 *
 *                 Windows                       Linux (X11 and Wayland)
 *   files/folder  IFileOpenDialog/SaveDialog    XDG Desktop Portal FileChooser,
 *                                               else kdialog / zenity
 *   message box   TaskDialogIndirect            kdialog / zenity
 *                 (MessageBoxW fallback)        (the portal has no message box)
 *   tray icon     Shell_NotifyIconW             StatusNotifierItem + dbusmenu
 *   notification  Windows toast (WinRT)         org.freedesktop.Notifications
 *
 * Nothing here links GTK, Qt or libdbus: Linux speaks the D-Bus wire
 * protocol itself on one helper thread that is started on first use and
 * sleeps in poll() while nothing happens (no timers: 0 wakeups when idle).
 * Where no native service exists the call reports VX_ERROR_UNSUPPORTED
 * (as the callback's status for dialogs, whose services are discovered
 * asynchronously); Framework mode (vexel/ui.h) then shows its own dialogs,
 * drawn with VexelUI widgets.
 *
 * Every callback runs on the UI thread, from vx_poll_events() /
 * vx_wait_events(), never from inside the call that registered it. Call
 * the functions here on the UI thread.
 *
 * Environment: VEXEL_DIALOG_BACKEND=portal|kdialog|zenity|none picks one
 * Linux dialog service (none: every dialog reports VX_ERROR_UNSUPPORTED,
 * which tests the Framework fallback).
 */
#ifndef VEXEL_DESKTOP_H
#define VEXEL_DESKTOP_H

#include "vexel/base.h"
#include "vexel/window.h"

/* ========================================================================= */
/* Application identity                                                      */
/* ========================================================================= */

VX_EXTERN_C_BEGIN

/*
 * Who the app is, for the desktop: `app_id` is a stable reverse-DNS id
 * ("org.example.Notes", letters, digits, '.', '-' and '_'), `display_name`
 * what people read ("Notes"). Windows uses the id as the
 * AppUserModelID of the process and of its toasts (registered under
 * HKCU\Software\Classes\AppUserModelId with the display name, so toasts
 * work without a Start menu shortcut); Linux uses the id as the tray
 * item's Id and the notifications' "desktop-entry" hint, and the display
 * name as their app_name. Call it before the
 * first tray icon or notification. Without it, the id is
 * "VexelUI.<executable name>" and the name the executable name.
 */
VX_WINDOW_API vx_result vx_desktop_set_app_info(const char *app_id, const char *display_name);

VX_EXTERN_C_END

/* ========================================================================= */
/* Dialogs                                                                   */
/* ========================================================================= */

enum vx_file_dialog_kind {
    VX_FILE_DIALOG_OPEN = 0,  /* choose existing files */
    VX_FILE_DIALOG_SAVE = 1,  /* choose a file name to write (asks before
                                 replacing an existing file) */
    VX_FILE_DIALOG_FOLDER = 2 /* choose a folder */
};

enum vx_file_dialog_flags {
    VX_FILE_DIALOG_MULTIPLE = 1U << 0 /* OPEN: allow several files */
};

/* A filter of the file type list, e.g. {"Images", "*.png;*.jpg"}. */
typedef struct vx_file_filter {
    const char *name;     /* UTF-8 */
    const char *patterns; /* ';'-separated glob patterns: "*.png;*.jpg" */
} vx_file_filter;

typedef struct vx_file_dialog_desc {
    uint32_t struct_size;  /* sizeof(vx_file_dialog_desc) */
    uint32_t kind;         /* enum vx_file_dialog_kind */
    uint32_t flags;        /* enum vx_file_dialog_flags */
    vx_window *parent;     /* optional: the dialog is modal to this window */
    const char *title;     /* UTF-8, NULL = the system's */
    const char *accept_label; /* text of the accept button, NULL = system's */
    const char *folder;    /* UTF-8 initial folder, NULL = system default */
    const char *file_name; /* SAVE: suggested file name */
    const vx_file_filter *filters; /* may be NULL */
    uint32_t filter_count;
    uint32_t filter_index; /* filter selected first */
} vx_file_dialog_desc;

enum vx_message_icon {
    VX_MESSAGE_INFO = 0,
    VX_MESSAGE_WARNING = 1,
    VX_MESSAGE_ERROR = 2,
    VX_MESSAGE_QUESTION = 3
};

/* Button sets of a message box. */
enum vx_message_buttons {
    VX_MESSAGE_BUTTONS_OK = 0,
    VX_MESSAGE_BUTTONS_OK_CANCEL = 1,
    VX_MESSAGE_BUTTONS_YES_NO = 2,
    VX_MESSAGE_BUTTONS_YES_NO_CANCEL = 3
};

/* The button that closed a message box (vx_dialog_result.button). */
enum vx_message_button {
    VX_MESSAGE_BUTTON_NONE = 0,
    VX_MESSAGE_BUTTON_OK = 1,
    VX_MESSAGE_BUTTON_CANCEL = 2,
    VX_MESSAGE_BUTTON_YES = 3,
    VX_MESSAGE_BUTTON_NO = 4
};

typedef struct vx_message_box_desc {
    uint32_t struct_size; /* sizeof(vx_message_box_desc) */
    vx_window *parent;    /* optional: modal to this window */
    const char *title;    /* UTF-8 window title */
    const char *message;  /* UTF-8 main text */
    const char *detail;   /* UTF-8 secondary text, may be NULL */
    uint32_t icon;        /* enum vx_message_icon */
    uint32_t buttons;     /* enum vx_message_buttons */
    uint32_t default_button; /* enum vx_message_button, NONE = the first */
} vx_message_box_desc;

/* The outcome of a dialog. Pointers are valid during the callback only. */
typedef struct vx_dialog_result {
    uint32_t struct_size;  /* sizeof(vx_dialog_result) */
    /* VX_OK: chosen. VX_ERROR_CANCELLED: dismissed (a message box closed
     * with Escape or its close button reports CANCEL, or NO when it has no
     * Cancel button, with VX_OK). VX_ERROR_UNSUPPORTED: no dialog service
     * on this desktop. Anything else: the service failed. */
    vx_result status;
    uint32_t path_count;   /* file dialogs: chosen paths */
    const char *const *paths; /* UTF-8 absolute paths */
    uint32_t filter_index; /* file dialogs: filter in effect, or UINT32_MAX */
    uint32_t button;       /* message boxes: enum vx_message_button */
    const char *backend;   /* who showed it: "ifiledialog", "taskdialog",
                              "messagebox" (Windows), "portal", "kdialog",
                              "zenity" (Linux), or "none" */
} vx_dialog_result;

typedef void (*vx_dialog_fn)(const vx_dialog_result *result, void *userdata);

VX_EXTERN_C_BEGIN

/*
 * Show a file, save or folder dialog. Returns at once; `callback` runs
 * exactly once on the UI thread with the outcome (if this returns VX_OK;
 * never if it returns an error). The parent window, if any, takes no
 * input meanwhile (Windows disables it; portals and helpers are modal to
 * it), but keeps painting: the dialog runs on its own thread (Windows)
 * or in another process (Linux).
 */
VX_WINDOW_API vx_result vx_file_dialog_show(const vx_file_dialog_desc *desc, vx_dialog_fn callback,
                                            void *userdata);

/* Show a message box; like vx_file_dialog_show. */
VX_WINDOW_API vx_result vx_message_box_show(const vx_message_box_desc *desc, vx_dialog_fn callback,
                                            void *userdata);

/* Dialogs shown and not yet answered (tests, shutdown). */
VX_WINDOW_API uint32_t vx_dialog_pending_count(void);

VX_EXTERN_C_END

/* ========================================================================= */
/* System tray icon                                                          */
/* ========================================================================= */

typedef struct vx_tray vx_tray;

/* A tray icon image: straight-alpha RGBA8, top row first. Square images of
 * 16 to 256 pixels work everywhere; give the largest you have (Windows
 * scales it to the taskbar's size, Linux hosts pick a size). */
typedef struct vx_icon_image {
    int32_t width;
    int32_t height;
    int32_t stride;        /* bytes per row */
    const uint8_t *pixels; /* RGBA8 */
} vx_icon_image;

enum vx_tray_item_flags {
    VX_TRAY_ITEM_DISABLED = 1U << 0,
    VX_TRAY_ITEM_CHECKABLE = 1U << 1, /* shows a check mark when CHECKED */
    VX_TRAY_ITEM_CHECKED = 1U << 2,
    VX_TRAY_ITEM_SEPARATOR = 1U << 3  /* a line; label ignored */
};

/* One item of the tray icon's menu. Items with a parent_id form that
 * item's submenu; parents come before their children. "&Quit" makes Q the
 * access key ("&&" is a literal '&'). */
typedef struct vx_tray_menu_item {
    uint32_t id;        /* non-zero, unique in the menu */
    uint32_t parent_id; /* 0 = top level */
    const char *label;  /* UTF-8 */
    uint32_t flags;     /* enum vx_tray_item_flags */
} vx_tray_menu_item;

enum vx_tray_event_type {
    VX_TRAY_EVENT_ACTIVATE = 0,  /* primary click, or Enter/Space on the
                                    icon (keyboard) */
    VX_TRAY_EVENT_SECONDARY = 1, /* middle click (Linux), or a click with
                                    the secondary button where the host
                                    shows no menu */
    VX_TRAY_EVENT_MENU_ITEM = 2, /* a menu item was chosen: item_id */
    VX_TRAY_EVENT_STATUS = 3     /* vx_tray_get_status() changed */
};

enum vx_tray_status {
    VX_TRAY_STATUS_PENDING = 0,    /* registering with the host */
    VX_TRAY_STATUS_VISIBLE = 1,    /* shown in the tray */
    VX_TRAY_STATUS_UNAVAILABLE = 2 /* no tray host runs (e.g. GNOME without
                                      the AppIndicator extension); it is
                                      shown if one starts later */
};

typedef struct vx_tray_event {
    uint32_t struct_size; /* sizeof(vx_tray_event) */
    uint32_t type;        /* enum vx_tray_event_type */
    vx_tray *tray;
    uint32_t item_id;     /* MENU_ITEM */
    int32_t x;            /* screen position of the click, physical pixels, */
    int32_t y;            /* where the host reports it (else 0) */
} vx_tray_event;

typedef void (*vx_tray_fn)(const vx_tray_event *event, void *userdata);

typedef struct vx_tray_desc {
    uint32_t struct_size;     /* sizeof(vx_tray_desc) */
    const char *tooltip;      /* UTF-8; also the accessible name */
    vx_icon_image icon;       /* required */
    vx_tray_fn callback;      /* may be NULL */
    void *userdata;
} vx_tray_desc;

VX_EXTERN_C_BEGIN

/*
 * Add an icon to the system tray (Windows notification area; the
 * StatusNotifierItem host of KDE, GNOME with AppIndicator, Xfce, Cinnamon,
 * MATE, LXQt, sway's waybar...). A process may have several. While a tray
 * icon exists, vx_wait_events() keeps blocking and returning true even
 * when no window is open, so tray-only apps can run.
 */
VX_WINDOW_API vx_result vx_tray_create(const vx_tray_desc *desc, vx_tray **out_tray);
VX_WINDOW_API void vx_tray_destroy(vx_tray *tray);
VX_WINDOW_API vx_result vx_tray_set_icon(vx_tray *tray, const vx_icon_image *icon);
VX_WINDOW_API vx_result vx_tray_set_tooltip(vx_tray *tray, const char *tooltip_utf8);
/* Replace the menu (copied). count 0 removes it: then a secondary click is
 * VX_TRAY_EVENT_SECONDARY. */
VX_WINDOW_API vx_result vx_tray_set_menu(vx_tray *tray, const vx_tray_menu_item *items, uint32_t count);
/* Change one item's flags (check marks, enabled state) without rebuilding. */
VX_WINDOW_API vx_result vx_tray_set_item_flags(vx_tray *tray, uint32_t item_id, uint32_t flags);
VX_WINDOW_API uint32_t vx_tray_get_status(const vx_tray *tray);
/* Number of live tray icons. */
VX_WINDOW_API uint32_t vx_tray_count(void);

/*
 * Tests and automation: act as the tray host would. `type` ACTIVATE or
 * SECONDARY clicks the icon; MENU_ITEM chooses `item_id` from its menu (it
 * must exist and be enabled). On Linux this goes through the real D-Bus
 * objects (StatusNotifierItem.Activate, com.canonical.dbusmenu Event), on
 * Windows through the icon's real window messages.
 */
VX_WINDOW_API vx_result vx_tray_simulate(vx_tray *tray, uint32_t type, uint32_t item_id);

VX_EXTERN_C_END

/* ========================================================================= */
/* Notifications                                                             */
/* ========================================================================= */

enum vx_notification_urgency {
    VX_NOTIFICATION_LOW = 0,
    VX_NOTIFICATION_NORMAL = 1,
    VX_NOTIFICATION_CRITICAL = 2 /* stays until dismissed where supported */
};

enum vx_notification_event_type {
    VX_NOTIFICATION_EVENT_ACTIVATED = 0, /* the notification was clicked */
    VX_NOTIFICATION_EVENT_ACTION = 1,    /* a button: action_index */
    VX_NOTIFICATION_EVENT_DISMISSED = 2, /* closed by the user, timed out or
                                            vx_notification_close */
    VX_NOTIFICATION_EVENT_FAILED = 3     /* the OS refused to show it
                                            (notifications turned off) */
};

typedef struct vx_notification_event {
    uint32_t struct_size; /* sizeof(vx_notification_event) */
    uint32_t type;        /* enum vx_notification_event_type */
    uint32_t id;          /* from vx_notification_show */
    uint32_t action_index;
} vx_notification_event;

typedef void (*vx_notification_fn)(const vx_notification_event *event, void *userdata);

typedef struct vx_notification_desc {
    uint32_t struct_size;     /* sizeof(vx_notification_desc) */
    const char *title;        /* UTF-8, required */
    const char *body;         /* UTF-8, may be NULL */
    vx_icon_image icon;       /* optional (pixels NULL = the app's) */
    const char *const *actions; /* button labels, at most 3, may be NULL */
    uint32_t action_count;
    uint32_t urgency;         /* enum vx_notification_urgency */
    vx_notification_fn callback; /* may be NULL */
    void *userdata;
} vx_notification_desc;

VX_EXTERN_C_BEGIN

/*
 * Show an OS notification. `out_id` (optional) receives a non-zero id for
 * vx_notification_close and the events. Delivery is asynchronous: when the
 * desktop has no notification service the callback gets
 * VX_NOTIFICATION_EVENT_FAILED.
 */
VX_WINDOW_API vx_result vx_notification_show(const vx_notification_desc *desc, uint32_t *out_id);
VX_WINDOW_API vx_result vx_notification_close(uint32_t id);

VX_EXTERN_C_END

#endif /* VEXEL_DESKTOP_H */
