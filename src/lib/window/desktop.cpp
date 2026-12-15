// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The VexelUI Authors
//
// vexel-window desktop integration, platform-independent part: argument
// checks, the C handles, and the hop back to the UI thread for every result
// (dialogs, tray events, notification events). See vexel/desktop.h.

#include "desktop_impl.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <new>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

using vexel::window::desktop::DialogOutcome;
using vexel::window::desktop::IconData;
using vexel::window::desktop::TrayImpl;
using vexel::window::desktop::TrayItem;

struct vx_tray {
    uint64_t serial = 0;
    vx_tray_fn callback = nullptr;
    void *userdata = nullptr;
    std::atomic<uint32_t> status{VX_TRAY_STATUS_PENDING};
    std::vector<TrayItem> menu;
    std::unique_ptr<TrayImpl> impl;
};

namespace vexel::window {

// ---- the UI-thread queue -------------------------------------------------------

namespace {

struct UiQueue {
    std::mutex mutex;
    std::deque<std::function<void()>> items;
    bool posted = false;
};

UiQueue &ui_queue() {
    static UiQueue q;
    return q;
}

void drain_ui_queue(void *) {
    UiQueue &q = ui_queue();
    std::deque<std::function<void()>> now;
    {
        std::lock_guard<std::mutex> lock(q.mutex);
        now.swap(q.items);
        q.posted = false;
    }
    for (auto &fn : now) {
        fn();
    }
}

} // namespace

void post_ui(std::function<void()> fn) {
    UiQueue &q = ui_queue();
    bool post = false;
    {
        std::lock_guard<std::mutex> lock(q.mutex);
        try {
            q.items.push_back(std::move(fn));
        } catch (const std::bad_alloc &) {
            return;
        }
        if (!q.posted) {
            q.posted = true;
            post = true;
        }
    }
    if (post && !post_task(drain_ui_queue, nullptr)) {
        std::lock_guard<std::mutex> lock(q.mutex);
        q.posted = false;
    }
}

namespace desktop {

namespace {

AppInfo &app_info_storage() {
    static AppInfo info;
    return info;
}

std::string safe_id(const std::string &name) {
    std::string out;
    for (const char c : name) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' ||
                        c == '-' || c == '_';
        out.push_back(ok ? c : '_');
    }
    return out.empty() ? std::string("app") : out;
}

// ---- dialogs ----------------------------------------------------------------

struct PendingDialog {
    vx_dialog_fn callback = nullptr;
    void *userdata = nullptr;
    vx_window *parent = nullptr;
};

std::map<uint64_t, PendingDialog> &pending_dialogs() { // UI thread
    static std::map<uint64_t, PendingDialog> m;
    return m;
}
uint64_t next_dialog = 1;

bool window_alive(vx_window *w) {
    EventLoop &loop = EventLoop::instance();
    std::lock_guard<std::mutex> lock(loop.mutex);
    return is_registered_locked(w);
}

void finish_dialog(uint64_t id, DialogOutcome outcome) {
    auto &map = pending_dialogs();
    auto it = map.find(id);
    if (it == map.end()) {
        return;
    }
    const PendingDialog d = it->second;
    map.erase(it);
    if (d.parent != nullptr && window_alive(d.parent)) {
        platform_dialog_parent(d.parent, false);
    }
    add_keep_alive(-1);
    std::vector<const char *> paths;
    for (const std::string &p : outcome.paths) {
        paths.push_back(p.c_str());
    }
    vx_dialog_result result{};
    result.struct_size = sizeof(result);
    result.status = outcome.status;
    result.path_count = static_cast<uint32_t>(paths.size());
    result.paths = paths.empty() ? nullptr : paths.data();
    result.filter_index = outcome.filter_index;
    result.button = outcome.button;
    result.backend = outcome.backend.c_str();
    d.callback(&result, d.userdata);
}

// Registers the callback and returns the DialogDone that brings the outcome
// back to the UI thread.
DialogDone register_dialog(vx_dialog_fn callback, void *userdata, vx_window *parent, uint64_t &out_id) {
    const uint64_t id = next_dialog++;
    pending_dialogs()[id] = PendingDialog{callback, userdata, parent};
    add_keep_alive(1); // the answer must be delivered even with no window
    out_id = id;
    if (parent != nullptr) {
        platform_dialog_parent(parent, true);
    }
    return [id](DialogOutcome outcome) {
        post_ui([id, outcome = std::move(outcome)]() mutable { finish_dialog(id, std::move(outcome)); });
    };
}

void unregister_dialog(uint64_t id) {
    auto &map = pending_dialogs();
    auto it = map.find(id);
    if (it == map.end()) {
        return;
    }
    if (it->second.parent != nullptr) {
        platform_dialog_parent(it->second.parent, false);
    }
    map.erase(it);
    add_keep_alive(-1);
}

std::string parent_handle(vx_window *parent) {
    if (parent == nullptr) {
        return std::string();
    }
    vx_surface_desc s{};
    s.struct_size = sizeof(s);
    if (vx_window_get_surface(parent, &s) != VX_OK) {
        return std::string();
    }
    if (s.kind == VX_SURFACE_X11) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "x11:%lx",
                      static_cast<unsigned long>(reinterpret_cast<uintptr_t>(s.native_window)));
        return buf;
    }
    return std::string(); // Wayland: no exported handle (the portal then centers the dialog)
}

// ---- tray registry (UI thread) --------------------------------------------------

std::map<uint64_t, vx_tray *> &trays() {
    static std::map<uint64_t, vx_tray *> m;
    return m;
}
uint64_t next_tray = 1;

// ---- notifications (UI thread) -----------------------------------------------------

struct NotificationEntry {
    vx_notification_fn callback = nullptr;
    void *userdata = nullptr;
};
std::map<uint32_t, NotificationEntry> &notifications() {
    static std::map<uint32_t, NotificationEntry> m;
    return m;
}
uint32_t next_notification = 1;

bool copy_icon(const vx_icon_image &in, IconData &out, bool required) {
    if (in.pixels == nullptr) {
        return !required;
    }
    if (in.width <= 0 || in.height <= 0 || in.width > 1024 || in.height > 1024 || in.stride < in.width * 4) {
        return false;
    }
    out.width = in.width;
    out.height = in.height;
    out.rgba.resize(static_cast<size_t>(in.width) * static_cast<size_t>(in.height) * 4U);
    for (int32_t y = 0; y < in.height; ++y) {
        std::memcpy(out.rgba.data() + static_cast<size_t>(y) * static_cast<size_t>(in.width) * 4U,
                    in.pixels + static_cast<size_t>(y) * static_cast<size_t>(in.stride),
                    static_cast<size_t>(in.width) * 4U);
    }
    return true;
}

std::string str(const char *s) { return s != nullptr ? std::string(s) : std::string(); }

} // namespace

const AppInfo &app_info() {
    AppInfo &info = app_info_storage();
    if (info.id.empty()) {
        const std::string exe = executable_name();
        info.id = "VexelUI." + safe_id(exe);
        if (info.display_name.empty()) {
            info.display_name = exe.empty() ? std::string("VexelUI") : exe;
        }
    }
    return info;
}

std::string strip_access_keys(const std::string &label) {
    std::string out;
    for (size_t i = 0; i < label.size(); ++i) {
        if (label[i] == '&') {
            if (i + 1 < label.size() && label[i + 1] == '&') {
                out.push_back('&');
                ++i;
            }
            continue;
        }
        out.push_back(label[i]);
    }
    return out;
}

std::string executable_name() {
    std::string path;
#if defined(_WIN32)
    wchar_t buf[MAX_PATH];
    const DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        path = utf16_to_utf8(reinterpret_cast<const char16_t *>(buf), n);
    }
#else
    char buf[4096];
    const ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n > 0) {
        path.assign(buf, static_cast<size_t>(n));
    }
#endif
    const size_t slash = path.find_last_of("/\\");
    std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
    const size_t dot = name.rfind('.');
    if (dot != std::string::npos && dot > 0) {
        name.erase(dot);
    }
    return name;
}

void tray_emit(uint64_t serial, uint32_t type, uint32_t item_id, int32_t x, int32_t y) {
    post_ui([serial, type, item_id, x, y] {
        auto it = trays().find(serial);
        if (it == trays().end()) {
            return; // destroyed meanwhile
        }
        vx_tray *tray = it->second;
        if (type == VX_TRAY_EVENT_MENU_ITEM) {
            auto item = std::find_if(tray->menu.begin(), tray->menu.end(),
                                     [item_id](const TrayItem &i) { return i.id == item_id; });
            if (item == tray->menu.end() || (item->flags & (VX_TRAY_ITEM_DISABLED | VX_TRAY_ITEM_SEPARATOR)) != 0U) {
                return; // stale menu (the host showed an older one)
            }
        }
        if (tray->callback != nullptr) {
            vx_tray_event ev{};
            ev.struct_size = sizeof(ev);
            ev.type = type;
            ev.tray = tray;
            ev.item_id = item_id;
            ev.x = x;
            ev.y = y;
            tray->callback(&ev, tray->userdata);
        }
    });
}

void tray_set_status(uint64_t serial, uint32_t status) {
    post_ui([serial, status] {
        auto it = trays().find(serial);
        if (it == trays().end()) {
            return;
        }
        vx_tray *tray = it->second;
        if (tray->status.exchange(status) == status) {
            return;
        }
        if (tray->callback != nullptr) {
            vx_tray_event ev{};
            ev.struct_size = sizeof(ev);
            ev.type = VX_TRAY_EVENT_STATUS;
            ev.tray = tray;
            tray->callback(&ev, tray->userdata);
        }
    });
}

void notification_emit(uint32_t id, uint32_t type, uint32_t action_index) {
    post_ui([id, type, action_index] {
        auto it = notifications().find(id);
        if (it == notifications().end()) {
            return;
        }
        const NotificationEntry entry = it->second;
        if (type == VX_NOTIFICATION_EVENT_DISMISSED || type == VX_NOTIFICATION_EVENT_FAILED) {
            notifications().erase(it);
        }
        if (entry.callback != nullptr) {
            vx_notification_event ev{};
            ev.struct_size = sizeof(ev);
            ev.type = type;
            ev.id = id;
            ev.action_index = action_index;
            entry.callback(&ev, entry.userdata);
        }
    });
}

} // namespace desktop
} // namespace vexel::window

namespace dk = vexel::window::desktop;

extern "C" {

vx_result vx_desktop_set_app_info(const char *app_id, const char *display_name) {
    if (app_id == nullptr || app_id[0] == '\0') {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    for (const char *c = app_id; *c != '\0'; ++c) {
        const bool ok = (*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') ||
                        *c == '.' || *c == '-' || *c == '_';
        if (!ok) {
            return VX_ERROR_INVALID_ARGUMENT;
        }
    }
    try {
        dk::AppInfo &info = dk::app_info_storage();
        info.id = app_id;
        info.display_name = display_name != nullptr && display_name[0] != '\0' ? display_name : app_id;
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    return VX_OK;
}

vx_result vx_file_dialog_show(const vx_file_dialog_desc *desc, vx_dialog_fn callback, void *userdata) {
    if (desc == nullptr || callback == nullptr || desc->struct_size < sizeof(vx_file_dialog_desc) ||
        desc->kind > VX_FILE_DIALOG_FOLDER || (desc->flags & ~static_cast<uint32_t>(VX_FILE_DIALOG_MULTIPLE)) != 0U ||
        (desc->filter_count > 0 && desc->filters == nullptr) || desc->filter_count > 64) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    if (desc->parent != nullptr && !dk::window_alive(desc->parent)) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    dk::FileDialogRequest req;
    try {
        req.kind = desc->kind;
        req.flags = desc->kind == VX_FILE_DIALOG_OPEN ? desc->flags : 0U;
        req.parent = desc->parent;
        req.parent_handle = dk::parent_handle(desc->parent);
        req.title = dk::str(desc->title);
        req.accept_label = dk::str(desc->accept_label);
        req.folder = dk::str(desc->folder);
        req.file_name = dk::str(desc->file_name);
        for (uint32_t i = 0; i < desc->filter_count; ++i) {
            const vx_file_filter &f = desc->filters[i];
            if (f.name == nullptr || f.patterns == nullptr || f.patterns[0] == '\0') {
                return VX_ERROR_INVALID_ARGUMENT;
            }
            req.filters.emplace_back(f.name, f.patterns);
        }
        req.filter_index = desc->filter_index < desc->filter_count ? desc->filter_index : 0U;
        vexel::window::ensure_platform();
        uint64_t id = 0;
        dk::DialogDone done = dk::register_dialog(callback, userdata, desc->parent, id);
        const vx_result r = dk::platform_file_dialog(std::move(req), std::move(done));
        if (VX_FAILED(r)) {
            dk::unregister_dialog(id);
        }
        return r;
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
}

vx_result vx_message_box_show(const vx_message_box_desc *desc, vx_dialog_fn callback, void *userdata) {
    if (desc == nullptr || callback == nullptr || desc->struct_size < sizeof(vx_message_box_desc) ||
        desc->icon > VX_MESSAGE_QUESTION || desc->buttons > VX_MESSAGE_BUTTONS_YES_NO_CANCEL ||
        desc->default_button > VX_MESSAGE_BUTTON_NO || desc->message == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    if (desc->parent != nullptr && !dk::window_alive(desc->parent)) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    dk::MessageBoxRequest req;
    try {
        req.parent = desc->parent;
        req.parent_handle = dk::parent_handle(desc->parent);
        req.title = dk::str(desc->title);
        req.message = desc->message;
        req.detail = dk::str(desc->detail);
        req.icon = desc->icon;
        req.buttons = desc->buttons;
        req.default_button = desc->default_button;
        vexel::window::ensure_platform();
        uint64_t id = 0;
        dk::DialogDone done = dk::register_dialog(callback, userdata, desc->parent, id);
        const vx_result r = dk::platform_message_box(std::move(req), std::move(done));
        if (VX_FAILED(r)) {
            dk::unregister_dialog(id);
        }
        return r;
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
}

uint32_t vx_dialog_pending_count(void) { return static_cast<uint32_t>(dk::pending_dialogs().size()); }

vx_result vx_tray_create(const vx_tray_desc *desc, vx_tray **out_tray) {
    if (out_tray == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    *out_tray = nullptr;
    if (desc == nullptr || desc->struct_size < sizeof(vx_tray_desc)) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    try {
        IconData icon;
        if (!dk::copy_icon(desc->icon, icon, true)) {
            return VX_ERROR_INVALID_ARGUMENT;
        }
        if (vexel::window::ensure_platform() == nullptr) {
            return VX_ERROR_UNSUPPORTED;
        }
        dk::app_info();
        std::unique_ptr<vx_tray> tray(new vx_tray());
        tray->serial = dk::next_tray++;
        tray->callback = desc->callback;
        tray->userdata = desc->userdata;
        vx_result r = VX_OK;
        tray->impl = dk::platform_tray_create(tray->serial, icon, dk::str(desc->tooltip), &r);
        if (!tray->impl) {
            return VX_FAILED(r) ? r : VX_ERROR_PLATFORM;
        }
        dk::trays()[tray->serial] = tray.get();
        vexel::window::add_keep_alive(1);
        *out_tray = tray.release();
        return VX_OK;
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
}

void vx_tray_destroy(vx_tray *tray) {
    if (tray == nullptr) {
        return;
    }
    std::unique_ptr<vx_tray> owner(tray);
    dk::trays().erase(tray->serial);
    owner->impl.reset();
    vexel::window::add_keep_alive(-1);
    vexel::window::wake_platform(); // a tray-only loop may have to end now
}

vx_result vx_tray_set_icon(vx_tray *tray, const vx_icon_image *icon) {
    if (tray == nullptr || icon == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    try {
        IconData data;
        if (!dk::copy_icon(*icon, data, true)) {
            return VX_ERROR_INVALID_ARGUMENT;
        }
        return tray->impl->set_icon(data);
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
}

vx_result vx_tray_set_tooltip(vx_tray *tray, const char *tooltip_utf8) {
    if (tray == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    try {
        return tray->impl->set_tooltip(dk::str(tooltip_utf8));
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
}

vx_result vx_tray_set_menu(vx_tray *tray, const vx_tray_menu_item *items, uint32_t count) {
    if (tray == nullptr || (count > 0 && items == nullptr) || count > 1024) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    try {
        std::vector<TrayItem> menu;
        constexpr uint32_t all = VX_TRAY_ITEM_DISABLED | VX_TRAY_ITEM_CHECKABLE | VX_TRAY_ITEM_CHECKED |
                                 VX_TRAY_ITEM_SEPARATOR;
        for (uint32_t i = 0; i < count; ++i) {
            const vx_tray_menu_item &it = items[i];
            if (it.id == 0 || (it.flags & ~all) != 0U ||
                ((it.flags & VX_TRAY_ITEM_SEPARATOR) == 0U && (it.label == nullptr))) {
                return VX_ERROR_INVALID_ARGUMENT;
            }
            const bool duplicate = std::any_of(menu.begin(), menu.end(), [&](const TrayItem &m) { return m.id == it.id; });
            const bool parent_ok = it.parent_id == 0 ||
                                   std::any_of(menu.begin(), menu.end(), [&](const TrayItem &m) {
                                       return m.id == it.parent_id && (m.flags & VX_TRAY_ITEM_SEPARATOR) == 0U;
                                   });
            if (duplicate || !parent_ok) {
                return VX_ERROR_INVALID_ARGUMENT;
            }
            menu.push_back(TrayItem{it.id, it.parent_id, dk::str(it.label), it.flags});
        }
        const vx_result r = tray->impl->set_menu(menu);
        if (r == VX_OK) {
            tray->menu = std::move(menu);
        }
        return r;
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
}

vx_result vx_tray_set_item_flags(vx_tray *tray, uint32_t item_id, uint32_t flags) {
    constexpr uint32_t all = VX_TRAY_ITEM_DISABLED | VX_TRAY_ITEM_CHECKABLE | VX_TRAY_ITEM_CHECKED |
                             VX_TRAY_ITEM_SEPARATOR;
    if (tray == nullptr || (flags & ~all) != 0U) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    auto it = std::find_if(tray->menu.begin(), tray->menu.end(), [item_id](const TrayItem &i) { return i.id == item_id; });
    if (it == tray->menu.end()) {
        return VX_ERROR_NOT_FOUND;
    }
    if (((it->flags ^ flags) & VX_TRAY_ITEM_SEPARATOR) != 0U) {
        return VX_ERROR_INVALID_ARGUMENT; // an item cannot turn into a separator
    }
    try {
        const vx_result r = tray->impl->set_item_flags(item_id, flags);
        if (r == VX_OK) {
            it->flags = flags;
        }
        return r;
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
}

uint32_t vx_tray_get_status(const vx_tray *tray) {
    return tray != nullptr ? tray->status.load() : static_cast<uint32_t>(VX_TRAY_STATUS_UNAVAILABLE);
}

uint32_t vx_tray_count(void) { return static_cast<uint32_t>(dk::trays().size()); }

vx_result vx_tray_simulate(vx_tray *tray, uint32_t type, uint32_t item_id) {
    if (tray == nullptr || type > VX_TRAY_EVENT_MENU_ITEM) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    if (type == VX_TRAY_EVENT_MENU_ITEM) {
        auto it = std::find_if(tray->menu.begin(), tray->menu.end(), [item_id](const TrayItem &i) { return i.id == item_id; });
        if (it == tray->menu.end()) {
            return VX_ERROR_NOT_FOUND;
        }
        if ((it->flags & (VX_TRAY_ITEM_DISABLED | VX_TRAY_ITEM_SEPARATOR)) != 0U) {
            return VX_ERROR_INVALID_STATE;
        }
    }
    try {
        return tray->impl->simulate(type, item_id);
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
}

vx_result vx_notification_show(const vx_notification_desc *desc, uint32_t *out_id) {
    if (out_id != nullptr) {
        *out_id = 0;
    }
    if (desc == nullptr || desc->struct_size < sizeof(vx_notification_desc) || desc->title == nullptr ||
        desc->action_count > 3 || (desc->action_count > 0 && desc->actions == nullptr) ||
        desc->urgency > VX_NOTIFICATION_CRITICAL) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    try {
        dk::NotificationRequest req;
        req.title = desc->title;
        req.body = dk::str(desc->body);
        if (!dk::copy_icon(desc->icon, req.icon, false)) {
            return VX_ERROR_INVALID_ARGUMENT;
        }
        for (uint32_t i = 0; i < desc->action_count; ++i) {
            if (desc->actions[i] == nullptr || desc->actions[i][0] == '\0') {
                return VX_ERROR_INVALID_ARGUMENT;
            }
            req.actions.emplace_back(desc->actions[i]);
        }
        req.urgency = desc->urgency;
        dk::app_info();
        vexel::window::ensure_platform();
        req.id = dk::next_notification++;
        if (dk::next_notification == 0) {
            dk::next_notification = 1;
        }
        dk::notifications()[req.id] = dk::NotificationEntry{desc->callback, desc->userdata};
        const vx_result r = dk::platform_notification_show(req);
        if (VX_FAILED(r)) {
            dk::notifications().erase(req.id);
            return r;
        }
        if (out_id != nullptr) {
            *out_id = req.id;
        }
        return VX_OK;
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
}

vx_result vx_notification_close(uint32_t id) {
    if (id == 0) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    if (dk::notifications().find(id) == dk::notifications().end()) {
        return VX_ERROR_NOT_FOUND;
    }
    try {
        return dk::platform_notification_close(id);
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
}

} // extern "C"
