// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The VexelUI Authors
//
// Phase 5, Layer 1 on the headless backend (links only vexel-window):
// owned windows, vx_loop_post / vx_loop_retain, drag and drop between the
// process's windows (vx_window_start_drag + vx_window_simulate_drop), drops
// from "outside" with text and files, the app's answer, refusals, and the
// argument checks of vexel/desktop.h. On Linux it also runs the dialog,
// tray and notification paths with no session bus and
// VEXEL_DIALOG_BACKEND=none (every service missing: VX_ERROR_UNSUPPORTED or
// a FAILED notification, never a hang).

#include "vx_test.hpp"

#include <vexel/desktop.h>
#include <vexel/window.h>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

struct Recorder {
    std::vector<vx_event> events;
    uint32_t answer = VX_DRAG_ACTION_NONE; // set on DRAG_ENTER / OVER
    std::string dropped_text;
    std::vector<std::string> dropped_files;
};

bool record(const vx_event *ev, void *userdata) {
    auto *r = static_cast<Recorder *>(userdata);
    r->events.push_back(*ev);
    if (ev->type == VX_EVENT_DRAG_ENTER || ev->type == VX_EVENT_DRAG_OVER) {
        vx_window_set_drop_action(ev->window, r->answer);
    }
    if (ev->type == VX_EVENT_DROP) {
        char buf[256];
        vx_drag_get_text(ev->window, buf, sizeof(buf));
        r->dropped_text = buf;
        r->dropped_files.clear();
        for (uint32_t i = 0; i < vx_drag_get_file_count(ev->window); ++i) {
            vx_drag_get_file(ev->window, i, buf, sizeof(buf));
            r->dropped_files.emplace_back(buf);
        }
    }
    return true;
}

size_t count(const Recorder &r, uint32_t type) {
    size_t n = 0;
    for (const vx_event &e : r.events) {
        n += e.type == type ? 1U : 0U;
    }
    return n;
}

const vx_event *last(const Recorder &r, uint32_t type) {
    for (auto it = r.events.rbegin(); it != r.events.rend(); ++it) {
        if (it->type == type) {
            return &*it;
        }
    }
    return nullptr;
}

vx_window *make_window(const char *title, vx_window *owner = nullptr) {
    vx_window_desc d{};
    d.struct_size = sizeof(d);
    d.title = title;
    d.width = 320;
    d.height = 240;
    d.owner = owner;
    vx_window *w = nullptr;
    VX_CHECK_EQ(vx_window_create(&d, &w), VX_OK);
    return w;
}

void pump() {
    for (int i = 0; i < 4; ++i) {
        vx_poll_events();
    }
}

// ---- owned windows ------------------------------------------------------------

void test_owner() {
    vx_window *main = make_window("main");
    vx_window *tool = make_window("tool", main);
    VX_CHECK(vx_window_get_owner(tool) == main);
    VX_CHECK(vx_window_get_owner(main) == nullptr);
    VX_CHECK_EQ(vx_window_set_owner(main, tool), VX_ERROR_INVALID_ARGUMENT); // a cycle
    VX_CHECK_EQ(vx_window_set_owner(tool, tool), VX_ERROR_INVALID_ARGUMENT);
    VX_CHECK_EQ(vx_window_set_owner(tool, nullptr), VX_OK);
    VX_CHECK(vx_window_get_owner(tool) == nullptr);
    VX_CHECK_EQ(vx_window_set_owner(tool, main), VX_OK);

    // A Phase 4 caller (smaller struct_size) gets no owner and still works.
    vx_window_desc old{};
    old.struct_size = static_cast<uint32_t>(offsetof(vx_window_desc, owner));
    old.width = 100;
    old.height = 100;
    vx_window *legacy = nullptr;
    VX_CHECK_EQ(vx_window_create(&old, &legacy), VX_OK);
    VX_CHECK(vx_window_get_owner(legacy) == nullptr);

    // Destroying the owner makes owned windows top-level.
    vx_window_destroy(main);
    VX_CHECK(vx_window_get_owner(tool) == nullptr);
    vx_window_destroy(tool);
    vx_window_destroy(legacy);
    pump();
}

// ---- loop tasks and retain --------------------------------------------------------

void test_loop() {
    std::vector<int> order;
    auto push = [](void *ud) { static_cast<std::vector<int> *>(ud)->push_back(static_cast<int>(
                                   static_cast<std::vector<int> *>(ud)->size())); };
    VX_CHECK_EQ(vx_loop_post(nullptr, nullptr), VX_ERROR_INVALID_ARGUMENT);
    std::thread worker([&] {
        for (int i = 0; i < 3; ++i) {
            vx_loop_post(push, &order);
        }
    });
    worker.join();
    // No window open: vx_wait_events still runs posted tasks while retained.
    vx_loop_retain();
    VX_CHECK(vx_wait_events(50));
    VX_CHECK_EQ(order.size(), 3U);
    VX_CHECK(order.size() == 3 && order[0] == 0 && order[2] == 2);
    // Retained: blocks (here for 20 ms) and keeps returning true.
    const auto t0 = std::chrono::steady_clock::now();
    VX_CHECK(vx_wait_events(20));
    VX_CHECK(std::chrono::steady_clock::now() - t0 >= std::chrono::milliseconds(15));
    vx_loop_release();
    VX_CHECK(!vx_wait_events(0)); // nothing keeps it alive any more
}

// ---- drag and drop ------------------------------------------------------------------

void test_drop_from_outside() {
    vx_window *w = make_window("target");
    Recorder rec;
    vx_window_set_event_callback(w, record, &rec);
    const char *files[] = {"/tmp/a b.txt", "/tmp/\xC3\xA9t\xC3\xA9.png"};
    vx_drag_data data{};
    data.struct_size = sizeof(data);
    data.text = "hello drop";
    data.text_length = SIZE_MAX;
    data.files = files;
    data.file_count = 2;

    // Not a drop target yet.
    VX_CHECK_EQ(vx_window_simulate_drop(w, VX_EVENT_DRAG_ENTER, vx_point{10, 10}, &data, VX_DRAG_ACTION_COPY),
                VX_ERROR_INVALID_STATE);
    VX_CHECK_EQ(vx_window_set_drop_target(w, 0x80), VX_ERROR_INVALID_ARGUMENT);
    VX_CHECK_EQ(vx_window_set_drop_target(w, VX_DRAG_FORMAT_FILES | VX_DRAG_FORMAT_TEXT), VX_OK);
    // DROP without ENTER first.
    VX_CHECK_EQ(vx_window_simulate_drop(w, VX_EVENT_DROP, vx_point{10, 10}, &data, VX_DRAG_ACTION_COPY),
                VX_ERROR_INVALID_STATE);

    rec.answer = VX_DRAG_ACTION_COPY;
    VX_CHECK_EQ(vx_window_simulate_drop(w, VX_EVENT_DRAG_ENTER, vx_point{10, 20}, &data,
                                        VX_DRAG_ACTION_COPY | VX_DRAG_ACTION_MOVE),
                VX_OK);
    pump();
    const vx_event *enter = last(rec, VX_EVENT_DRAG_ENTER);
    VX_CHECK(enter != nullptr);
    if (enter != nullptr) {
        VX_CHECK_EQ(enter->data.drag.formats, static_cast<uint32_t>(VX_DRAG_FORMAT_FILES | VX_DRAG_FORMAT_TEXT));
        VX_CHECK_EQ(enter->data.drag.actions, static_cast<uint32_t>(VX_DRAG_ACTION_COPY | VX_DRAG_ACTION_MOVE));
        VX_CHECK(enter->data.drag.position.y == 20.0f);
        VX_CHECK(!enter->data.drag.from_self);
    }
    VX_CHECK_EQ(vx_window_get_drop_action(w), static_cast<uint32_t>(VX_DRAG_ACTION_COPY));
    // An answer the source does not allow counts as a refusal.
    VX_CHECK_EQ(vx_window_set_drop_action(w, VX_DRAG_ACTION_LINK), VX_OK);
    VX_CHECK_EQ(vx_window_get_drop_action(w), static_cast<uint32_t>(VX_DRAG_ACTION_NONE));
    VX_CHECK_EQ(vx_window_set_drop_action(w, 3), VX_ERROR_INVALID_ARGUMENT);
    rec.answer = VX_DRAG_ACTION_MOVE;
    VX_CHECK_EQ(vx_window_simulate_drop(w, VX_EVENT_DRAG_OVER, vx_point{30, 40}, &data, 0), VX_OK);
    pump();
    VX_CHECK_EQ(vx_window_get_drop_action(w), static_cast<uint32_t>(VX_DRAG_ACTION_MOVE));
    VX_CHECK_EQ(vx_window_simulate_drop(w, VX_EVENT_DROP, vx_point{30, 40}, &data,
                                        VX_DRAG_ACTION_COPY | VX_DRAG_ACTION_MOVE),
                VX_OK);
    pump();
    const vx_event *drop = last(rec, VX_EVENT_DROP);
    VX_CHECK(drop != nullptr);
    if (drop != nullptr) {
        VX_CHECK_EQ(drop->data.drag.action, static_cast<uint32_t>(VX_DRAG_ACTION_MOVE));
    }
    VX_CHECK(rec.dropped_text == "hello drop");
    VX_CHECK_EQ(rec.dropped_files.size(), 2U);
    if (rec.dropped_files.size() == 2) {
        VX_CHECK(rec.dropped_files[0] == "/tmp/a b.txt");
        VX_CHECK(rec.dropped_files[1] == "/tmp/\xC3\xA9t\xC3\xA9.png");
    }
    // The data stays readable after the event; a short buffer is cut at a
    // code point and the full length returned.
    char small[4];
    VX_CHECK_EQ(vx_drag_get_text(w, small, sizeof(small)), 10U);
    VX_CHECK(std::strcmp(small, "hel") == 0);
    char path[8];
    VX_CHECK_EQ(vx_drag_get_file(w, 1, path, sizeof(path)), std::strlen(files[1]));
    VX_CHECK_EQ(vx_drag_get_file(w, 2, path, sizeof(path)), 0U);

    // Refused: the app sees DRAG_LEAVE instead of DROP.
    rec.events.clear();
    rec.answer = VX_DRAG_ACTION_NONE;
    vx_window_simulate_drop(w, VX_EVENT_DRAG_ENTER, vx_point{5, 5}, &data, VX_DRAG_ACTION_COPY);
    pump();
    vx_window_simulate_drop(w, VX_EVENT_DROP, vx_point{5, 5}, &data, VX_DRAG_ACTION_COPY);
    pump();
    VX_CHECK_EQ(count(rec, VX_EVENT_DROP), 0U);
    VX_CHECK_EQ(count(rec, VX_EVENT_DRAG_LEAVE), 1U);

    // Text-only target: files-only drags are not offered.
    vx_window_set_drop_target(w, VX_DRAG_FORMAT_TEXT);
    vx_drag_data only_files{};
    only_files.struct_size = sizeof(only_files);
    only_files.files = files;
    only_files.file_count = 1;
    VX_CHECK_EQ(vx_window_simulate_drop(w, VX_EVENT_DRAG_ENTER, vx_point{5, 5}, &only_files, VX_DRAG_ACTION_COPY),
                VX_ERROR_INVALID_STATE);
    vx_window_destroy(w);
    pump();
}

void test_drag_between_windows() {
    vx_window *src = make_window("source");
    vx_window *dst = make_window("target");
    Recorder rs;
    Recorder rd;
    vx_window_set_event_callback(src, record, &rs);
    vx_window_set_event_callback(dst, record, &rd);
    vx_window_set_drop_target(dst, VX_DRAG_FORMAT_TEXT);

    vx_drag_data bad{};
    bad.struct_size = sizeof(bad);
    VX_CHECK_EQ(vx_window_start_drag(src, &bad, VX_DRAG_ACTION_COPY), VX_ERROR_INVALID_ARGUMENT); // empty
    vx_drag_data data{};
    data.struct_size = sizeof(data);
    data.text = "moved text";
    data.text_length = 5; // "moved"
    VX_CHECK_EQ(vx_window_start_drag(src, &data, 0), VX_ERROR_INVALID_ARGUMENT);
    VX_CHECK_EQ(vx_window_start_drag(src, &data, VX_DRAG_ACTION_MOVE | VX_DRAG_ACTION_COPY), VX_OK);
    VX_CHECK_EQ(vx_window_start_drag(src, &data, VX_DRAG_ACTION_COPY), VX_ERROR_INVALID_STATE); // one at a time

    rd.answer = VX_DRAG_ACTION_MOVE;
    // data NULL: the running drag's payload.
    VX_CHECK_EQ(vx_window_simulate_drop(dst, VX_EVENT_DRAG_ENTER, vx_point{50, 50}, nullptr, 0), VX_OK);
    pump();
    const vx_event *enter = last(rd, VX_EVENT_DRAG_ENTER);
    VX_CHECK(enter != nullptr && enter->data.drag.from_self);
    VX_CHECK(enter != nullptr &&
             enter->data.drag.actions == static_cast<uint32_t>(VX_DRAG_ACTION_MOVE | VX_DRAG_ACTION_COPY));
    VX_CHECK_EQ(vx_window_simulate_drop(dst, VX_EVENT_DROP, vx_point{50, 50}, nullptr, 0), VX_OK);
    pump();
    VX_CHECK(rd.dropped_text == "moved");
    const vx_event *fin = last(rs, VX_EVENT_DRAG_FINISHED);
    VX_CHECK(fin != nullptr);
    if (fin != nullptr) {
        VX_CHECK_EQ(fin->data.drag.action, static_cast<uint32_t>(VX_DRAG_ACTION_MOVE));
    }
    // The drag is over: a new one may start.
    VX_CHECK_EQ(vx_window_start_drag(src, &data, VX_DRAG_ACTION_COPY), VX_OK);
    // Destroying the source abandons it.
    vx_window_destroy(src);
    VX_CHECK_EQ(vx_window_start_drag(dst, &data, VX_DRAG_ACTION_COPY), VX_OK);
    vx_window_destroy(dst);
    pump();
}

// ---- desktop.h argument checks ------------------------------------------------------

struct DialogResult {
    bool called = false;
    vx_result status = VX_OK;
    std::string backend;
};

void on_dialog(const vx_dialog_result *r, void *userdata) {
    auto *out = static_cast<DialogResult *>(userdata);
    out->called = true;
    out->status = r->status;
    out->backend = r->backend != nullptr ? r->backend : "";
}

struct NotificationLog {
    std::vector<vx_notification_event> events;
};

void on_notification(const vx_notification_event *ev, void *userdata) {
    static_cast<NotificationLog *>(userdata)->events.push_back(*ev);
}

void wait_until(const bool &flag) {
    for (int i = 0; i < 200 && !flag; ++i) {
        vx_wait_events(10);
    }
}

void test_desktop_arguments() {
    VX_CHECK_EQ(vx_desktop_set_app_info(nullptr, nullptr), VX_ERROR_INVALID_ARGUMENT);
    VX_CHECK_EQ(vx_desktop_set_app_info("bad id!", "x"), VX_ERROR_INVALID_ARGUMENT);
    VX_CHECK_EQ(vx_desktop_set_app_info("dev.vexelui.DesktopTest", "Desktop Test"), VX_OK);

    vx_file_dialog_desc fd{};
    fd.struct_size = sizeof(fd);
    VX_CHECK_EQ(vx_file_dialog_show(&fd, nullptr, nullptr), VX_ERROR_INVALID_ARGUMENT);
    fd.kind = 7;
    DialogResult dr;
    VX_CHECK_EQ(vx_file_dialog_show(&fd, on_dialog, &dr), VX_ERROR_INVALID_ARGUMENT);
    fd.kind = VX_FILE_DIALOG_OPEN;
    fd.filter_count = 1; // filters NULL
    VX_CHECK_EQ(vx_file_dialog_show(&fd, on_dialog, &dr), VX_ERROR_INVALID_ARGUMENT);

    vx_message_box_desc md{};
    md.struct_size = sizeof(md);
    VX_CHECK_EQ(vx_message_box_show(&md, on_dialog, &dr), VX_ERROR_INVALID_ARGUMENT); // no message

    vx_tray_desc td{};
    td.struct_size = sizeof(td);
    vx_tray *tray = nullptr;
    VX_CHECK_EQ(vx_tray_create(&td, &tray), VX_ERROR_INVALID_ARGUMENT); // no icon
    VX_CHECK(tray == nullptr);
    VX_CHECK_EQ(vx_tray_count(), 0U);

    vx_notification_desc nd{};
    nd.struct_size = sizeof(nd);
    VX_CHECK_EQ(vx_notification_show(&nd, nullptr), VX_ERROR_INVALID_ARGUMENT); // no title
    const char *four[] = {"a", "b", "c", "d"};
    nd.title = "t";
    nd.actions = four;
    nd.action_count = 4;
    VX_CHECK_EQ(vx_notification_show(&nd, nullptr), VX_ERROR_INVALID_ARGUMENT); // at most 3
}

#if !defined(_WIN32)
// No session bus and no dialog service: everything reports, nothing hangs.
void test_no_services() {
    vx_window *keep = make_window("keep"); // the loop runs while results come
    vx_message_box_desc md{};
    md.struct_size = sizeof(md);
    md.message = "Hello";
    DialogResult mr;
    VX_CHECK_EQ(vx_message_box_show(&md, on_dialog, &mr), VX_OK);
    VX_CHECK(!mr.called); // never from inside the call
    VX_CHECK_EQ(vx_dialog_pending_count(), 1U);
    wait_until(mr.called);
    VX_CHECK(mr.called);
    VX_CHECK_EQ(mr.status, VX_ERROR_UNSUPPORTED);
    VX_CHECK_EQ(vx_dialog_pending_count(), 0U);

    vx_file_dialog_desc fd{};
    fd.struct_size = sizeof(fd);
    fd.kind = VX_FILE_DIALOG_SAVE;
    DialogResult fr;
    VX_CHECK_EQ(vx_file_dialog_show(&fd, on_dialog, &fr), VX_OK);
    wait_until(fr.called);
    VX_CHECK_EQ(fr.status, VX_ERROR_UNSUPPORTED);

    uint8_t px[16 * 16 * 4] = {};
    vx_tray_desc td{};
    td.struct_size = sizeof(td);
    td.icon = vx_icon_image{16, 16, 64, px};
    vx_tray *tray = nullptr;
    VX_CHECK_EQ(vx_tray_create(&td, &tray), VX_ERROR_UNSUPPORTED); // no bus, no tray host

    NotificationLog log;
    vx_notification_desc nd{};
    nd.struct_size = sizeof(nd);
    nd.title = "Hi";
    nd.callback = on_notification;
    nd.userdata = &log;
    uint32_t id = 0;
    VX_CHECK_EQ(vx_notification_show(&nd, &id), VX_OK);
    VX_CHECK(id != 0);
    for (int i = 0; i < 100 && log.events.empty(); ++i) {
        vx_wait_events(10);
    }
    VX_CHECK_EQ(log.events.size(), 1U);
    VX_CHECK(!log.events.empty() && log.events[0].type == VX_NOTIFICATION_EVENT_FAILED && log.events[0].id == id);
    vx_window_destroy(keep);
    pump();
}
#endif

} // namespace

int main() {
#if !defined(_WIN32)
    // A clean slate: no session bus, no dialog helper.
    unsetenv("DBUS_SESSION_BUS_ADDRESS");
    setenv("XDG_RUNTIME_DIR", "/nonexistent-vexel-test", 1);
    setenv("VEXEL_DIALOG_BACKEND", "none", 1);
#endif
    test_owner();
    test_loop();
    test_drop_from_outside();
    test_drag_between_windows();
    test_desktop_arguments();
#if !defined(_WIN32)
    test_no_services();
#endif
    VX_TEST_MAIN_END();
}
