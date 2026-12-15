// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The VexelUI Authors
//
// Private to vexel-window: the platform side of vexel/desktop.h.
//
// desktop.cpp checks arguments, owns the C handles and brings every result
// back to the UI thread. desktop_win32.cpp and desktop_linux.cpp implement
// the functions below; their callbacks may run on any thread.

#pragma once

#include "vexel/desktop.h"
#include "window_impl.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace vexel::window::desktop {

struct AppInfo {
    std::string id;           // reverse-DNS id
    std::string display_name; // what people read
};
// Filled with defaults on first use. UI thread.
const AppInfo &app_info();

struct FileDialogRequest {
    uint32_t kind = VX_FILE_DIALOG_OPEN;
    uint32_t flags = 0;
    vx_window *parent = nullptr;
    std::string parent_handle; // portal "x11:<hex>" (Linux), filled on the UI thread
    std::string title;
    std::string accept_label;
    std::string folder;
    std::string file_name;
    std::vector<std::pair<std::string, std::string>> filters; // name, "*.a;*.b"
    uint32_t filter_index = 0;
};

struct MessageBoxRequest {
    vx_window *parent = nullptr;
    std::string parent_handle;
    std::string title;
    std::string message;
    std::string detail;
    uint32_t icon = VX_MESSAGE_INFO;
    uint32_t buttons = VX_MESSAGE_BUTTONS_OK;
    uint32_t default_button = VX_MESSAGE_BUTTON_NONE;
};

struct DialogOutcome {
    vx_result status = VX_ERROR_UNKNOWN;
    std::vector<std::string> paths;
    uint32_t filter_index = UINT32_MAX;
    uint32_t button = VX_MESSAGE_BUTTON_NONE;
    std::string backend = "none";
};

// Called exactly once, from any thread.
using DialogDone = std::function<void(DialogOutcome)>;

// Start a dialog; `done` reports the outcome. An error return means `done`
// will not be called.
vx_result platform_file_dialog(FileDialogRequest request, DialogDone done);
vx_result platform_message_box(MessageBoxRequest request, DialogDone done);
// Called on the UI thread before a dialog shows / after it is answered (the
// Windows backend disables and re-enables the parent).
void platform_dialog_parent(vx_window *parent, bool dialog_open);

// ---- tray ------------------------------------------------------------------

struct IconData {
    int32_t width = 0;
    int32_t height = 0;
    std::vector<uint8_t> rgba; // straight alpha, tightly packed
};

struct TrayItem {
    uint32_t id = 0;
    uint32_t parent_id = 0;
    std::string label;
    uint32_t flags = 0;
};

// Events from the platform tray, any thread: delivered to the tray with
// this serial on the UI thread if it still exists.
void tray_emit(uint64_t tray_serial, uint32_t type, uint32_t item_id, int32_t x, int32_t y);
void tray_set_status(uint64_t tray_serial, uint32_t status);

class TrayImpl {
  public:
    TrayImpl() = default;
    TrayImpl(const TrayImpl &) = delete;
    TrayImpl &operator=(const TrayImpl &) = delete;
    virtual ~TrayImpl() = default;
    virtual vx_result set_icon(const IconData &icon) = 0;
    virtual vx_result set_tooltip(const std::string &tooltip) = 0;
    virtual vx_result set_menu(const std::vector<TrayItem> &items) = 0;
    virtual vx_result set_item_flags(uint32_t id, uint32_t flags) = 0;
    virtual vx_result simulate(uint32_t type, uint32_t item_id) = 0;
};

// nullptr with *out_result set on failure.
std::unique_ptr<TrayImpl> platform_tray_create(uint64_t serial, const IconData &icon, const std::string &tooltip,
                                               vx_result *out_result);

// ---- notifications -------------------------------------------------------------

struct NotificationRequest {
    uint32_t id = 0; // ours
    std::string title;
    std::string body;
    IconData icon; // empty = none
    std::vector<std::string> actions;
    uint32_t urgency = VX_NOTIFICATION_NORMAL;
};

// Events, any thread (delivered to the callback on the UI thread; DISMISSED
// and FAILED end the notification).
void notification_emit(uint32_t id, uint32_t type, uint32_t action_index);

vx_result platform_notification_show(const NotificationRequest &request);
vx_result platform_notification_close(uint32_t id);

// Labels with "&" access keys: "&Open" -> "Open" (Windows keeps them).
std::string strip_access_keys(const std::string &label);
// The executable's file name without directory or extension.
std::string executable_name();

} // namespace vexel::window::desktop
