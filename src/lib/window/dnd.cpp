// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The VexelUI Authors
//
// vexel-window drag and drop: the state every backend shares and the public
// C API. Backends translate their protocol (OLE, XDND, wl_data_device) into
// post_drag() / post_drop() calls and read the app's answer
// (vx_window_set_drop_action) back from the returned action.
//
// A drag started by this process (vx_window_start_drag) is remembered in
// SelfDrag so that drops on the process's own windows are marked
// `from_self` and the source learns the outcome (VX_EVENT_DRAG_FINISHED).
// Headless windows have no OS drag: their drags stay inside the process and
// are driven by vx_window_simulate_drop().

#include "window_impl.hpp"

#include <algorithm>
#include <cstring>
#include <new>

namespace vexel::window {

namespace {

bool known_window(const vx_window *w) {
    EventLoop &loop = EventLoop::instance();
    std::lock_guard<std::mutex> lock(loop.mutex);
    return is_registered_locked(w) && !w->closed;
}

void deliver(vx_window *w, const vx_event &ev) {
    EventLoop &loop = EventLoop::instance();
    post_event(w, ev);
    if (loop.modal_drag_depth > 0) {
        // Win32 DoDragDrop started by this process: the OS loop owns the
        // thread until the drag ends, so deliver now (the app's callback
        // runs nested inside vx_window_start_drag).
        dispatch_nested();
    }
}

int hex_value(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

size_t copy_out(const std::string &text, char *buffer, size_t size) {
    if (buffer != nullptr && size > 0) {
        size_t n = std::min(text.size(), size - 1U);
        while (n > 0 && n < text.size() && (static_cast<unsigned char>(text[n]) & 0xC0U) == 0x80U) {
            --n; // do not cut a code point
        }
        std::memcpy(buffer, text.data(), n);
        buffer[n] = '\0';
    }
    return text.size();
}

bool payload_from(const vx_drag_data *data, DragPayload &out) {
    out = DragPayload{};
    if (data == nullptr) {
        return true;
    }
    if (data->struct_size < sizeof(vx_drag_data)) {
        return false;
    }
    if (data->text != nullptr) {
        const size_t n = data->text_length == SIZE_MAX ? std::strlen(data->text) : data->text_length;
        out.text.assign(data->text, n);
        out.has_text = true;
    }
    if (data->file_count > 0) {
        if (data->files == nullptr) {
            return false;
        }
        for (uint32_t i = 0; i < data->file_count; ++i) {
            if (data->files[i] == nullptr || data->files[i][0] == '\0') {
                return false;
            }
            out.files.emplace_back(data->files[i]);
        }
    }
    return true;
}

} // namespace

SelfDrag &self_drag() {
    static SelfDrag drag;
    return drag;
}

void window_destroyed_dnd(vx_window *w) {
    SelfDrag &d = self_drag();
    if (d.active && d.source == w) {
        d = SelfDrag{};
    }
}

uint32_t effective_drop_action(const vx_window &w) {
    if (!w.drag_inside) {
        return VX_DRAG_ACTION_NONE;
    }
    const uint32_t allowed = w.drag_allowed != 0U ? w.drag_allowed : static_cast<uint32_t>(VX_DRAG_ACTION_COPY);
    return (w.drop_action & allowed) != 0U ? w.drop_action : static_cast<uint32_t>(VX_DRAG_ACTION_NONE);
}

uint32_t post_drag(vx_window *w, uint32_t type, vx_point logical, uint32_t formats, uint32_t allowed,
                   uint32_t modifiers) {
    if (w == nullptr || w->closed) {
        return VX_DRAG_ACTION_NONE;
    }
    const bool accepts = (formats & w->drop_formats) != 0U;
    if (type == VX_EVENT_DRAG_ENTER) {
        if (!accepts) {
            return VX_DRAG_ACTION_NONE;
        }
        w->drag_inside = true;
        w->drop_action = VX_DRAG_ACTION_NONE;
        w->drag_allowed = allowed;
    } else if (!w->drag_inside) {
        return VX_DRAG_ACTION_NONE;
    }
    vx_event ev = make_event(w, type);
    ev.data.drag.position = logical;
    ev.data.drag.formats = formats;
    ev.data.drag.actions = allowed;
    ev.data.drag.modifiers = modifiers;
    ev.data.drag.from_self = self_drag().active;
    if (type == VX_EVENT_DRAG_LEAVE) {
        w->drag_inside = false;
    }
    deliver(w, ev);
    return effective_drop_action(*w);
}

uint32_t post_drop(vx_window *w, vx_point logical, DragPayload &&data, uint32_t allowed, uint32_t modifiers) {
    if (w == nullptr || w->closed || !w->drag_inside) {
        return VX_DRAG_ACTION_NONE;
    }
    w->drag_allowed = allowed;
    const uint32_t action = effective_drop_action(*w);
    const uint32_t formats = data.formats();
    w->drop_data = std::move(data);
    w->drag_inside = false;
    if (action == VX_DRAG_ACTION_NONE) {
        // Refused: the app sees the drag leave instead.
        vx_event ev = make_event(w, VX_EVENT_DRAG_LEAVE);
        ev.data.drag.from_self = self_drag().active;
        deliver(w, ev);
        return action;
    }
    vx_event ev = make_event(w, VX_EVENT_DROP);
    ev.data.drag.position = logical;
    ev.data.drag.formats = formats;
    ev.data.drag.actions = allowed;
    ev.data.drag.action = action;
    ev.data.drag.modifiers = modifiers;
    ev.data.drag.from_self = self_drag().active;
    deliver(w, ev);
    return action;
}

void finish_self_drag(uint32_t action) {
    SelfDrag &d = self_drag();
    if (!d.active) {
        return;
    }
    vx_window *source = d.source;
    d = SelfDrag{};
    if (source != nullptr && known_window(source)) {
        vx_event ev = make_event(source, VX_EVENT_DRAG_FINISHED);
        ev.data.drag.action = action;
        ev.data.drag.from_self = true;
        post_event(source, ev);
        wake_platform();
    }
}

std::vector<std::string> paths_from_uri_list(const std::string &uri_list) {
    std::vector<std::string> paths;
    size_t start = 0;
    while (start < uri_list.size()) {
        size_t end = uri_list.find('\n', start);
        if (end == std::string::npos) {
            end = uri_list.size();
        }
        std::string line = uri_list.substr(start, end - start);
        start = end + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == '\0')) {
            line.pop_back();
        }
        if (line.empty() || line[0] == '#') {
            continue; // comments (RFC 2483)
        }
        // file:///path or file://localhost/path; other hosts and schemes are
        // not local files.
        std::string rest;
        if (line.compare(0, 8, "file:///") == 0) {
            rest = line.substr(7);
        } else if (line.compare(0, 17, "file://localhost/") == 0) {
            rest = line.substr(16);
        } else {
            continue;
        }
        std::string path;
        for (size_t i = 0; i < rest.size(); ++i) {
            if (rest[i] == '%' && i + 2 < rest.size() + 0 && hex_value(rest[i + 1]) >= 0 &&
                hex_value(rest[i + 2]) >= 0) {
                path.push_back(static_cast<char>(hex_value(rest[i + 1]) * 16 + hex_value(rest[i + 2])));
                i += 2;
            } else {
                path.push_back(rest[i]);
            }
        }
        if (!path.empty() && path.find('\0') == std::string::npos) {
            paths.push_back(std::move(path));
        }
    }
    return paths;
}

std::string file_uri(const std::string &path) {
    static const char *hex = "0123456789ABCDEF";
    std::string uri = "file://";
    for (const char ch : path) {
        const auto c = static_cast<unsigned char>(ch);
        const bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                           c == '/' || c == '-' || c == '_' || c == '.' || c == '~';
        if (plain) {
            uri.push_back(static_cast<char>(c));
        } else {
            uri.push_back('%');
            uri.push_back(hex[c >> 4U]);
            uri.push_back(hex[c & 0x0FU]);
        }
    }
    return uri;
}

std::string uri_list_from_paths(const std::vector<std::string> &paths) {
    std::string out;
    for (const std::string &p : paths) {
        out += file_uri(p);
        out += "\r\n";
    }
    return out;
}

} // namespace vexel::window

using vexel::window::DragPayload;

extern "C" {

vx_result vx_window_set_drop_target(vx_window *window, uint32_t formats) {
    if (window == nullptr || (formats & ~static_cast<uint32_t>(VX_DRAG_FORMAT_TEXT | VX_DRAG_FORMAT_FILES)) != 0U) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    if (window->closed) {
        return VX_ERROR_INVALID_STATE;
    }
    if (window->native) {
        const vx_result r = window->native->set_drop_target(formats);
        if (VX_FAILED(r)) {
            return r;
        }
    }
    window->drop_formats = formats;
    if (formats == 0U) {
        window->drag_inside = false;
    }
    return VX_OK;
}

vx_result vx_window_set_drop_action(vx_window *window, uint32_t action) {
    if (window == nullptr || (action != VX_DRAG_ACTION_NONE && action != VX_DRAG_ACTION_COPY &&
                              action != VX_DRAG_ACTION_MOVE && action != VX_DRAG_ACTION_LINK)) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    const bool changed = window->drop_action != action;
    window->drop_action = action;
    if (changed && window->drag_inside && window->native) {
        window->native->drop_action_changed();
    }
    return VX_OK;
}

uint32_t vx_window_get_drop_action(const vx_window *window) {
    return window != nullptr ? vexel::window::effective_drop_action(*window)
                             : static_cast<uint32_t>(VX_DRAG_ACTION_NONE);
}

size_t vx_drag_get_text(const vx_window *window, char *buffer, size_t buffer_size) {
    if (buffer != nullptr && buffer_size > 0) {
        buffer[0] = '\0';
    }
    if (window == nullptr || !window->drop_data.has_text) {
        return 0;
    }
    return vexel::window::copy_out(window->drop_data.text, buffer, buffer_size);
}

uint32_t vx_drag_get_file_count(const vx_window *window) {
    return window != nullptr ? static_cast<uint32_t>(window->drop_data.files.size()) : 0U;
}

size_t vx_drag_get_file(const vx_window *window, uint32_t index, char *buffer, size_t buffer_size) {
    if (buffer != nullptr && buffer_size > 0) {
        buffer[0] = '\0';
    }
    if (window == nullptr || index >= window->drop_data.files.size()) {
        return 0;
    }
    return vexel::window::copy_out(window->drop_data.files[index], buffer, buffer_size);
}

vx_result vx_window_start_drag(vx_window *window, const vx_drag_data *data, uint32_t allowed_actions) {
    constexpr uint32_t all = VX_DRAG_ACTION_COPY | VX_DRAG_ACTION_MOVE | VX_DRAG_ACTION_LINK;
    if (window == nullptr || data == nullptr || allowed_actions == 0U || (allowed_actions & ~all) != 0U) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    DragPayload payload;
    try {
        if (!vexel::window::payload_from(data, payload)) {
            return VX_ERROR_INVALID_ARGUMENT;
        }
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    if (payload.formats() == 0U) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    if (window->closed) {
        return VX_ERROR_INVALID_STATE;
    }
    vexel::window::SelfDrag &drag = vexel::window::self_drag();
    if (drag.active) {
        return VX_ERROR_INVALID_STATE;
    }
    try {
        drag.payload = payload;
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    drag.active = true;
    drag.source = window;
    drag.allowed = allowed_actions;
    vx_result r = VX_ERROR_UNSUPPORTED;
    if (window->native) {
        r = window->native->start_drag(payload, allowed_actions);
    }
    if (r == VX_ERROR_UNSUPPORTED) {
        // Headless: the drag stays in the process; vx_window_simulate_drop
        // moves it over this process's windows.
        return VX_OK;
    }
    if (VX_FAILED(r)) {
        drag = vexel::window::SelfDrag{};
    }
    return r;
}

vx_result vx_window_simulate_drop(vx_window *window, uint32_t type, vx_point position, const vx_drag_data *data,
                                  uint32_t allowed_actions) {
    if (window == nullptr || (type != VX_EVENT_DRAG_ENTER && type != VX_EVENT_DRAG_OVER &&
                              type != VX_EVENT_DRAG_LEAVE && type != VX_EVENT_DROP)) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    if (!vexel::window::known_window(window)) {
        return VX_ERROR_INVALID_STATE;
    }
    DragPayload payload;
    vexel::window::SelfDrag &self = vexel::window::self_drag();
    try {
        if (data != nullptr) {
            if (!vexel::window::payload_from(data, payload)) {
                return VX_ERROR_INVALID_ARGUMENT;
            }
        } else if (self.active) {
            payload = self.payload; // a drag this process started
        }
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    if (allowed_actions == 0U) {
        allowed_actions = self.active ? self.allowed : static_cast<uint32_t>(VX_DRAG_ACTION_COPY);
    }
    uint32_t formats = payload.formats();
    if (data != nullptr && type == VX_EVENT_DRAG_ENTER) {
        window->simulated_formats = formats;
    } else if (data == nullptr && !self.active && type != VX_EVENT_DRAG_ENTER) {
        formats = window->simulated_formats; // OVER / LEAVE of a simulated drag: the ENTER's data
    }
    if (type == VX_EVENT_DRAG_ENTER || type == VX_EVENT_DROP) {
        if ((formats & window->drop_formats) == 0U) {
            return VX_ERROR_INVALID_STATE;
        }
    }
    if ((type == VX_EVENT_DRAG_OVER || type == VX_EVENT_DRAG_LEAVE) && !window->drag_inside) {
        return VX_ERROR_INVALID_STATE;
    }
    if (type == VX_EVENT_DROP) {
        if (!window->drag_inside) {
            return VX_ERROR_INVALID_STATE; // simulate DRAG_ENTER (and let the app answer) first
        }
        const uint32_t action = vexel::window::post_drop(window, position, std::move(payload), allowed_actions, 0);
        if (self.active) {
            vexel::window::finish_self_drag(action);
        }
    } else {
        vexel::window::post_drag(window, type, position, formats, allowed_actions, 0);
    }
    vexel::window::wake_platform();
    return VX_OK;
}

} // extern "C"
