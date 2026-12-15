// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The VexelUI Authors
//
// Phase 5 native drag and drop on X11 (XDND v5), on a private Xvfb started
// by x11_session.sh (no window manager), with real pointer input (XTest):
//
//   1. Between two windows of this process: press in A, vx_window_start_drag,
//      move over B, release. B answers COPY, then MOVE, then refuses; Escape
//      cancels a drag in flight.
//   2. Into the app from another X client: this test plays a file manager
//      on its own connection (XdndEnter / Position / Drop, serving
//      text/uri-list and UTF8_STRING), and also leaves without dropping.
//   3. Out of the app to another X client: this test plays the drop target
//      (XdndAware window, XdndStatus, reads the selection, XdndFinished).
//
// Exits 77 when no X display can be opened.

#include <vexel/window.h>

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XTest.h>
#include <X11/keysym.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <thread>
#include <vector>

namespace {

int g_failures = 0;

void check(bool ok, const std::string &what) {
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what.c_str());
    std::fflush(stdout);
    if (!ok) {
        ++g_failures;
    }
}

// ---- the app's windows ----------------------------------------------------------

struct Recorder {
    std::vector<vx_event> events;
    uint32_t answer = VX_DRAG_ACTION_COPY;
    std::string text;
    std::vector<std::string> files;
    bool pressed = false;
};

bool on_event(const vx_event *ev, void *userdata) {
    auto *r = static_cast<Recorder *>(userdata);
    r->events.push_back(*ev);
    if (ev->type == VX_EVENT_DRAG_ENTER || ev->type == VX_EVENT_DRAG_OVER) {
        vx_window_set_drop_action(ev->window, r->answer);
    }
    if (ev->type == VX_EVENT_MOUSE_BUTTON && ev->data.mouse.pressed) {
        r->pressed = true;
    }
    if (ev->type == VX_EVENT_DROP) {
        char buf[512];
        vx_drag_get_text(ev->window, buf, sizeof(buf));
        r->text = buf;
        r->files.clear();
        for (uint32_t i = 0; i < vx_drag_get_file_count(ev->window); ++i) {
            vx_drag_get_file(ev->window, i, buf, sizeof(buf));
            r->files.emplace_back(buf);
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

struct AppWindow {
    vx_window *window = nullptr;
    Window xid = 0;
    Recorder rec;
};

bool open_window(AppWindow &w, const char *title) {
    vx_window_desc d{};
    d.struct_size = sizeof(d);
    d.title = title;
    d.width = 400;
    d.height = 300;
    if (vx_window_create(&d, &w.window) != VX_OK) {
        return false;
    }
    vx_window_set_event_callback(w.window, on_event, &w.rec);
    vx_surface_desc s{};
    s.struct_size = sizeof(s);
    vx_window_get_surface(w.window, &s);
    w.xid = static_cast<Window>(reinterpret_cast<uintptr_t>(s.native_window));
    return s.kind == VX_SURFACE_X11 && w.xid != 0;
}

// ---- the other X client: driver, foreign source and foreign target ------------------

struct Foreign {
    Display *d = nullptr;
    Atom aware = 0, enter = 0, position = 0, status = 0, leave = 0, drop = 0, finished = 0, selection = 0,
         copy = 0, move = 0, uri_list = 0, utf8 = 0, text_utf8 = 0, targets = 0, prop = 0;
    // Source side.
    Window source = 0;
    bool got_status = false;
    bool accepted = false;
    Atom status_action = 0;
    bool got_finished = false;
    bool finished_ok = false;
    Atom finished_action = 0;
    int requests_served = 0;
    // Target side.
    Window target = 0;
    Window drag_source = 0;
    bool target_entered = false;
    std::vector<Atom> offered;
    int positions = 0;
    bool target_dropped = false;
    bool target_left = false;
    std::string got_uris;
    std::string got_text;
    int conversions_pending = 0;

    bool open(const char *display_name) {
        d = XOpenDisplay(display_name);
        if (d == nullptr) {
            return false;
        }
        aware = XInternAtom(d, "XdndAware", False);
        enter = XInternAtom(d, "XdndEnter", False);
        position = XInternAtom(d, "XdndPosition", False);
        status = XInternAtom(d, "XdndStatus", False);
        leave = XInternAtom(d, "XdndLeave", False);
        drop = XInternAtom(d, "XdndDrop", False);
        finished = XInternAtom(d, "XdndFinished", False);
        selection = XInternAtom(d, "XdndSelection", False);
        copy = XInternAtom(d, "XdndActionCopy", False);
        move = XInternAtom(d, "XdndActionMove", False);
        uri_list = XInternAtom(d, "text/uri-list", False);
        utf8 = XInternAtom(d, "UTF8_STRING", False);
        text_utf8 = XInternAtom(d, "text/plain;charset=utf-8", False);
        targets = XInternAtom(d, "TARGETS", False);
        prop = XInternAtom(d, "VEXEL_TEST_DND", False);
        source = XCreateSimpleWindow(d, DefaultRootWindow(d), 0, 0, 1, 1, 0, 0, 0);
        // The foreign drop target: an override-redirect window at (1200, 0).
        XSetWindowAttributes a{};
        a.override_redirect = True;
        a.background_pixel = 0x404040;
        target = XCreateWindow(d, DefaultRootWindow(d), 1200, 0, 300, 300, 0, CopyFromParent, InputOutput,
                               CopyFromParent, CWOverrideRedirect | CWBackPixel, &a);
        const long version = 5;
        XChangeProperty(d, target, aware, XA_ATOM, 32, PropModeReplace, reinterpret_cast<const unsigned char *>(&version),
                        1);
        XMapRaised(d, target);
        XSync(d, False);
        return true;
    }

    void send(Window to, Atom type, long l0, long l1, long l2, long l3, long l4) {
        XEvent e{};
        e.xclient.type = ClientMessage;
        e.xclient.display = d;
        e.xclient.window = to;
        e.xclient.message_type = type;
        e.xclient.format = 32;
        e.xclient.data.l[0] = l0;
        e.xclient.data.l[1] = l1;
        e.xclient.data.l[2] = l2;
        e.xclient.data.l[3] = l3;
        e.xclient.data.l[4] = l4;
        XSendEvent(d, to, False, NoEventMask, &e);
        XFlush(d);
    }

    void serve(const XSelectionRequestEvent &req) {
        XEvent reply{};
        reply.xselection.type = SelectionNotify;
        reply.xselection.display = d;
        reply.xselection.requestor = req.requestor;
        reply.xselection.selection = req.selection;
        reply.xselection.target = req.target;
        reply.xselection.time = req.time;
        reply.xselection.property = req.property != None ? req.property : req.target;
        if (req.target == uri_list) {
            const std::string uris = "file:///tmp/ext%20file.txt\r\nfile:///tmp/second.txt\r\n";
            XChangeProperty(d, req.requestor, reply.xselection.property, uri_list, 8, PropModeReplace,
                            reinterpret_cast<const unsigned char *>(uris.data()), static_cast<int>(uris.size()));
        } else if (req.target == utf8 || req.target == text_utf8 || req.target == XA_STRING) {
            const std::string text = "from outside \xC3\xA9";
            XChangeProperty(d, req.requestor, reply.xselection.property, req.target, 8, PropModeReplace,
                            reinterpret_cast<const unsigned char *>(text.data()), static_cast<int>(text.size()));
        } else if (req.target == targets) {
            const Atom list[] = {targets, uri_list, utf8, text_utf8};
            XChangeProperty(d, req.requestor, reply.xselection.property, XA_ATOM, 32, PropModeReplace,
                            reinterpret_cast<const unsigned char *>(list), 4);
        } else {
            reply.xselection.property = None;
        }
        ++requests_served;
        XSendEvent(d, req.requestor, False, NoEventMask, &reply);
        XFlush(d);
    }

    std::string read_prop() {
        Atom type = 0;
        int format = 0;
        unsigned long n = 0;
        unsigned long after = 0;
        unsigned char *data = nullptr;
        std::string out;
        if (XGetWindowProperty(d, target, prop, 0, 65536, True, AnyPropertyType, &type, &format, &n, &after, &data) ==
                Success &&
            data != nullptr) {
            out.assign(reinterpret_cast<const char *>(data), n);
            XFree(data);
        }
        return out;
    }

    void handle(XEvent &ev) {
        if (ev.type == SelectionRequest) {
            serve(ev.xselectionrequest);
            return;
        }
        if (ev.type == SelectionNotify && ev.xselection.requestor == target) {
            if (ev.xselection.target == uri_list) {
                got_uris = read_prop();
            } else {
                got_text = read_prop();
            }
            if (--conversions_pending == 0) {
                send(drag_source, finished, static_cast<long>(target), 1, static_cast<long>(copy), 0, 0);
            }
            return;
        }
        if (ev.type != ClientMessage) {
            return;
        }
        const XClientMessageEvent &cm = ev.xclient;
        if (cm.window == source) {
            if (cm.message_type == status) {
                got_status = true;
                accepted = (cm.data.l[1] & 1L) != 0;
                status_action = static_cast<Atom>(cm.data.l[4]);
            } else if (cm.message_type == finished) {
                got_finished = true;
                finished_ok = (cm.data.l[1] & 1L) != 0;
                finished_action = static_cast<Atom>(cm.data.l[2]);
            }
            return;
        }
        if (cm.window != target) {
            return;
        }
        if (cm.message_type == enter) {
            target_entered = true;
            drag_source = static_cast<Window>(cm.data.l[0]);
            offered.clear();
            for (int i = 2; i < 5; ++i) {
                if (cm.data.l[i] != 0) {
                    offered.push_back(static_cast<Atom>(cm.data.l[i]));
                }
            }
        } else if (cm.message_type == position) {
            ++positions;
            send(drag_source, status, static_cast<long>(target), 1, 0, 0, static_cast<long>(copy));
        } else if (cm.message_type == leave) {
            target_left = true;
        } else if (cm.message_type == drop) {
            target_dropped = true;
            const Time t = static_cast<Time>(cm.data.l[2]);
            conversions_pending = 2;
            XConvertSelection(d, selection, uri_list, prop, target, t);
            XSync(d, False);
            // One conversion at a time: the second starts when the first ends.
            pending_text_time = t;
        }
    }
    Time pending_text_time = 0;

    void pump_once() {
        while (XPending(d) > 0) {
            XEvent ev;
            XNextEvent(d, &ev);
            const int before = conversions_pending;
            handle(ev);
            if (before == 2 && conversions_pending == 1) {
                XConvertSelection(d, selection, utf8, prop, target, pending_text_time);
                XFlush(d);
            }
        }
    }

    // Pointer and keys (XTest).
    void move_to(int x, int y) {
        XTestFakeMotionEvent(d, DefaultScreen(d), x, y, CurrentTime);
        XFlush(d);
    }
    void button(bool down) {
        XTestFakeButtonEvent(d, 1, down ? True : False, CurrentTime);
        XFlush(d);
    }
    void key(KeySym sym) {
        const KeyCode code = XKeysymToKeycode(d, sym);
        XTestFakeKeyEvent(d, code, True, CurrentTime);
        XTestFakeKeyEvent(d, code, False, CurrentTime);
        XFlush(d);
    }
};

Foreign g_x;

// Pump the app and the foreign client until `done` or `ms`.
bool pump_until(const std::function<bool()> &done, int ms = 3000) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < end) {
        vx_poll_events();
        g_x.pump_once();
        if (done()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return done();
}

void pump_for(int ms) {
    pump_until([] { return false; }, ms);
}

// Glide the pointer in steps (each one a motion event the drag sees).
void glide(int x0, int y0, int x1, int y1) {
    for (int i = 1; i <= 10; ++i) {
        g_x.move_to(x0 + (x1 - x0) * i / 10, y0 + (y1 - y0) * i / 10);
        pump_for(15);
    }
}

constexpr int kAx = 200, kAy = 150;  // A's center (A at 0,0)
constexpr int kBx = 800, kBy = 150;  // B's center (B at 600,0)
constexpr int kEx = 1350, kEy = 150; // the foreign target's center

// Press in A and start a drag there.
bool begin_drag(AppWindow &a, const vx_drag_data &data, uint32_t actions) {
    a.rec.pressed = false;
    g_x.move_to(kAx, kAy);
    pump_for(30);
    g_x.button(true);
    if (!pump_until([&] { return a.rec.pressed; })) {
        g_x.button(false);
        return false;
    }
    return vx_window_start_drag(a.window, &data, actions) == VX_OK;
}

// ---- 1. between two windows of the app ----------------------------------------------

void test_between_windows(AppWindow &a, AppWindow &b) {
    const char *files[] = {"/tmp/a b.txt", "/tmp/\xC3\xA9t\xC3\xA9.png"};
    vx_drag_data data{};
    data.struct_size = sizeof(data);
    data.text = "hello x11";
    data.text_length = SIZE_MAX;
    data.files = files;
    data.file_count = 2;

    struct Case {
        const char *name;
        uint32_t answer;
        uint32_t expect;
    };
    const Case cases[] = {{"copy", VX_DRAG_ACTION_COPY, VX_DRAG_ACTION_COPY},
                          {"move", VX_DRAG_ACTION_MOVE, VX_DRAG_ACTION_MOVE},
                          {"refused", VX_DRAG_ACTION_NONE, VX_DRAG_ACTION_NONE}};
    for (const Case &c : cases) {
        a.rec.events.clear();
        b.rec.events.clear();
        b.rec.answer = c.answer;
        b.rec.text.clear();
        b.rec.files.clear();
        const bool started = begin_drag(a, data, VX_DRAG_ACTION_COPY | VX_DRAG_ACTION_MOVE);
        check(started, std::string("A -> B (") + c.name + "): drag starts from a held button");
        if (!started) {
            continue;
        }
        check(vx_window_start_drag(a.window, &data, VX_DRAG_ACTION_COPY) == VX_ERROR_INVALID_STATE,
              "a second drag while one runs is refused");
        glide(kAx, kAy, kBx, kBy);
        check(pump_until([&] { return count(b.rec, VX_EVENT_DRAG_OVER) > 0; }), "B sees DRAG_ENTER and DRAG_OVER");
        const vx_event *en = last(b.rec, VX_EVENT_DRAG_ENTER);
        check(en != nullptr && en->data.drag.from_self &&
                  en->data.drag.formats == (VX_DRAG_FORMAT_TEXT | VX_DRAG_FORMAT_FILES) &&
                  en->data.drag.actions == (VX_DRAG_ACTION_COPY | VX_DRAG_ACTION_MOVE),
              "DRAG_ENTER: from this process, text and files, copy and move allowed");
        const vx_event *ov = last(b.rec, VX_EVENT_DRAG_OVER);
        check(ov != nullptr && ov->data.drag.position.x > 150.0f && ov->data.drag.position.x < 250.0f,
              "DRAG_OVER position is B-relative");
        g_x.button(false);
        check(pump_until([&] { return count(a.rec, VX_EVENT_DRAG_FINISHED) == 1; }), "A gets DRAG_FINISHED");
        const vx_event *fin = last(a.rec, VX_EVENT_DRAG_FINISHED);
        check(fin != nullptr && fin->data.drag.action == c.expect, std::string("finished with the answer: ") + c.name);
        if (c.expect != VX_DRAG_ACTION_NONE) {
            const vx_event *dr = last(b.rec, VX_EVENT_DROP);
            check(dr != nullptr && dr->data.drag.action == c.expect, "B gets DROP with that action");
            check(b.rec.text == "hello x11", "dropped text read through XdndSelection");
            check(b.rec.files.size() == 2 && b.rec.files[0] == "/tmp/a b.txt" &&
                      b.rec.files[1] == "/tmp/\xC3\xA9t\xC3\xA9.png",
                  "dropped files round-trip text/uri-list (spaces, UTF-8)");
        } else {
            check(pump_until([&] { return count(b.rec, VX_EVENT_DRAG_LEAVE) >= 1; }) && count(b.rec, VX_EVENT_DROP) == 0,
                  "refused: no DROP, B gets DRAG_LEAVE");
        }
        pump_for(50);
    }

    // Escape cancels a drag in flight.
    a.rec.events.clear();
    b.rec.events.clear();
    b.rec.answer = VX_DRAG_ACTION_COPY;
    if (begin_drag(a, data, VX_DRAG_ACTION_COPY)) {
        glide(kAx, kAy, kBx, kBy);
        pump_until([&] { return count(b.rec, VX_EVENT_DRAG_OVER) > 0; });
        g_x.key(XK_Escape);
        check(pump_until([&] { return count(a.rec, VX_EVENT_DRAG_FINISHED) == 1; }), "Escape ends the drag");
        const vx_event *fin = last(a.rec, VX_EVENT_DRAG_FINISHED);
        check(fin != nullptr && fin->data.drag.action == VX_DRAG_ACTION_NONE, "Escape: finished with NONE");
        check(pump_until([&] { return count(b.rec, VX_EVENT_DRAG_LEAVE) >= 1; }) && count(b.rec, VX_EVENT_DROP) == 0,
              "Escape: B gets DRAG_LEAVE and no DROP");
        g_x.button(false);
        pump_for(50);
        check(count(b.rec, VX_EVENT_DROP) == 0, "releasing after Escape drops nothing");
    } else {
        check(false, "Escape: drag starts");
    }
}

// ---- 2. into the app from another client -------------------------------------------

void test_from_outside(AppWindow &b) {
    b.rec.events.clear();
    b.rec.answer = VX_DRAG_ACTION_COPY;
    g_x.move_to(kBx, kBy);
    pump_for(30);
    XSetSelectionOwner(g_x.d, g_x.selection, g_x.source, CurrentTime);
    const long flags = 5L << 24;
    g_x.got_status = false;
    g_x.got_finished = false;
    g_x.send(b.xid, g_x.enter, static_cast<long>(g_x.source), flags, static_cast<long>(g_x.uri_list),
             static_cast<long>(g_x.utf8), static_cast<long>(g_x.text_utf8));
    g_x.send(b.xid, g_x.position, static_cast<long>(g_x.source), 0, (static_cast<long>(kBx) << 16) | kBy, CurrentTime,
             static_cast<long>(g_x.copy));
    check(pump_until([] { return g_x.got_status; }), "foreign source: B answers XdndStatus");
    check(g_x.accepted && g_x.status_action == g_x.copy, "XdndStatus accepts with XdndActionCopy");
    const vx_event *en = last(b.rec, VX_EVENT_DRAG_ENTER);
    check(en != nullptr && !en->data.drag.from_self &&
              en->data.drag.formats == (VX_DRAG_FORMAT_TEXT | VX_DRAG_FORMAT_FILES),
          "DRAG_ENTER: not from this process, text and files");
    g_x.send(b.xid, g_x.drop, static_cast<long>(g_x.source), 0, CurrentTime, 0, 0);
    check(pump_until([] { return g_x.got_finished; }), "B answers XdndFinished");
    check(g_x.finished_ok && g_x.finished_action == g_x.copy, "XdndFinished: success, copy");
    check(g_x.requests_served >= 1, "B read the data through XdndSelection");
    const vx_event *dr = last(b.rec, VX_EVENT_DROP);
    check(dr != nullptr && !dr->data.drag.from_self && dr->data.drag.action == VX_DRAG_ACTION_COPY,
          "B gets DROP (copy)");
    check(b.rec.files.size() == 2 && b.rec.files[0] == "/tmp/ext file.txt" && b.rec.files[1] == "/tmp/second.txt",
          "files decoded from the foreign text/uri-list");
    check(b.rec.text == "from outside \xC3\xA9", "text read as UTF-8");

    // Enter and leave without dropping.
    b.rec.events.clear();
    g_x.got_status = false;
    g_x.send(b.xid, g_x.enter, static_cast<long>(g_x.source), flags, static_cast<long>(g_x.utf8), 0, 0);
    g_x.send(b.xid, g_x.position, static_cast<long>(g_x.source), 0, (static_cast<long>(kBx) << 16) | kBy, CurrentTime,
             static_cast<long>(g_x.copy));
    pump_until([] { return g_x.got_status; });
    g_x.send(b.xid, g_x.leave, static_cast<long>(g_x.source), 0, 0, 0, 0);
    check(pump_until([&] { return count(b.rec, VX_EVENT_DRAG_LEAVE) == 1; }), "XdndLeave: B gets DRAG_LEAVE");
    check(count(b.rec, VX_EVENT_DROP) == 0, "XdndLeave: no DROP");

    // B accepts only files: a text-only drag is not offered to it.
    vx_window_set_drop_target(b.window, VX_DRAG_FORMAT_FILES);
    b.rec.events.clear();
    g_x.got_status = false;
    g_x.send(b.xid, g_x.enter, static_cast<long>(g_x.source), flags, static_cast<long>(g_x.utf8), 0, 0);
    g_x.send(b.xid, g_x.position, static_cast<long>(g_x.source), 0, (static_cast<long>(kBx) << 16) | kBy, CurrentTime,
             static_cast<long>(g_x.copy));
    pump_until([] { return g_x.got_status; });
    check(g_x.got_status && !g_x.accepted, "a files-only target refuses text in XdndStatus");
    check(count(b.rec, VX_EVENT_DRAG_ENTER) == 0, "and the app sees no DRAG_ENTER for it");
    g_x.send(b.xid, g_x.leave, static_cast<long>(g_x.source), 0, 0, 0, 0);
    pump_for(30);
    vx_window_set_drop_target(b.window, VX_DRAG_FORMAT_TEXT | VX_DRAG_FORMAT_FILES);
}

// ---- 3. out of the app to another client -----------------------------------------------

void test_to_outside(AppWindow &a) {
    const char *files[] = {"/tmp/out file.txt"};
    vx_drag_data data{};
    data.struct_size = sizeof(data);
    data.text = "to outside";
    data.text_length = SIZE_MAX;
    data.files = files;
    data.file_count = 1;
    a.rec.events.clear();
    g_x.target_entered = false;
    g_x.target_dropped = false;
    g_x.positions = 0;
    const bool started = begin_drag(a, data, VX_DRAG_ACTION_COPY);
    check(started, "A -> foreign window: drag starts");
    if (!started) {
        return;
    }
    glide(kAx, kAy, kEx, kEy);
    check(pump_until([] { return g_x.target_entered && g_x.positions > 0; }),
          "the foreign window gets XdndEnter and XdndPosition");
    bool offers_uri = false;
    bool offers_text = false;
    for (const Atom t : g_x.offered) {
        offers_uri = offers_uri || t == g_x.uri_list;
        offers_text = offers_text || t == g_x.utf8;
    }
    check(offers_uri && offers_text, "XdndEnter offers text/uri-list and UTF8_STRING");
    g_x.button(false);
    check(pump_until([] { return g_x.target_dropped; }), "release sends XdndDrop");
    check(pump_until([&] { return count(a.rec, VX_EVENT_DRAG_FINISHED) == 1; }),
          "A gets DRAG_FINISHED after XdndFinished");
    const vx_event *fin = last(a.rec, VX_EVENT_DRAG_FINISHED);
    check(fin != nullptr && fin->data.drag.action == VX_DRAG_ACTION_COPY, "finished with copy");
    check(g_x.got_uris == "file:///tmp/out%20file.txt\r\n", "the foreign target read text/uri-list: " + g_x.got_uris);
    check(g_x.got_text == "to outside", "and UTF8_STRING: " + g_x.got_text);
}

// ---- owned windows: WM_TRANSIENT_FOR -------------------------------------------------

Window transient_for(Window w) {
    XSync(g_x.d, False);
    Window owner = 0;
    return XGetTransientForHint(g_x.d, w, &owner) != 0 ? owner : 0;
}

void test_owner(AppWindow &a) {
    AppWindow tool;
    vx_window_desc d{};
    d.struct_size = sizeof(d);
    d.title = "Tool";
    d.width = 200;
    d.height = 100;
    d.owner = a.window;
    check(vx_window_create(&d, &tool.window) == VX_OK, "owned window created");
    vx_surface_desc s{};
    s.struct_size = sizeof(s);
    vx_window_get_surface(tool.window, &s);
    tool.xid = static_cast<Window>(reinterpret_cast<uintptr_t>(s.native_window));
    pump_for(50);
    check(transient_for(tool.xid) == a.xid, "owner sets WM_TRANSIENT_FOR");
    vx_window_set_owner(tool.window, nullptr);
    pump_for(20);
    check(transient_for(tool.xid) == 0, "clearing the owner removes WM_TRANSIENT_FOR");
    vx_window_set_owner(tool.window, a.window);
    pump_for(20);
    check(transient_for(tool.xid) == a.xid, "set again");
    vx_window_destroy(tool.window);
    pump_for(20);
}

} // namespace

int main() {
    Display *probe = XOpenDisplay(nullptr);
    if (probe == nullptr) {
        std::puts("SKIP  no X display");
        return 77;
    }
    XCloseDisplay(probe);
    AppWindow a;
    AppWindow b;
    if (!open_window(a, "Source A") || !open_window(b, "Target B") || !g_x.open(nullptr)) {
        std::puts("FAIL  could not open the X11 windows");
        return 1;
    }
    // No window manager: the windows go exactly where asked.
    XMoveWindow(g_x.d, a.xid, 0, 0);
    XMoveWindow(g_x.d, b.xid, 600, 0);
    XSync(g_x.d, False);
    check(vx_window_set_drop_target(b.window, VX_DRAG_FORMAT_TEXT | VX_DRAG_FORMAT_FILES) == VX_OK,
          "B is a drop target for text and files");
    pump_for(300);

    test_between_windows(a, b);
    test_from_outside(b);
    test_to_outside(a);
    test_owner(a);

    vx_window_destroy(a.window);
    vx_window_destroy(b.window);
    for (int i = 0; i < 4; ++i) {
        vx_poll_events();
    }
    XCloseDisplay(g_x.d);
    std::printf("%d check(s) failed\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
