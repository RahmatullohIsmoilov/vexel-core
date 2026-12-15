// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The VexelUI Authors
//
// Phase 5 native drag and drop on Wayland (wl_data_device v3), under the
// headless sway that tests/native/wayland_session.sh starts. A wlr virtual
// pointer gives the seat real pointer input; swaymsg places the windows.
//
//   1. Between two windows of this process (A -> B): copy, move, refused.
//   2. Out of the app: A -> a window of another process (this binary run
//      with --peer), which reads the data through the wl_data_offer pipe.
//   3. Into the app: the peer starts a drag on its window and drops on B;
//      this process reads the peer's data through the pipe.
//   4. Owned windows (xdg_toplevel.set_parent) open, re-own and close.
//
// Exits 77 without a Wayland display, sway IPC or the virtual pointer.

#include <vexel/render.h>
#include <vexel/window.h>

#include <wayland-client.h>

#include "wlr-virtual-pointer-unstable-v1-client-protocol.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <poll.h>
#include <signal.h>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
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

std::string env(const char *name) {
    const char *v = std::getenv(name); // NOLINT(concurrency-mt-unsafe): read at start-up
    return v != nullptr ? v : "";
}

std::string run(const std::string &cmd) {
    std::string out;
    FILE *p = popen(cmd.c_str(), "r");
    if (p == nullptr) {
        return out;
    }
    char buf[4096];
    size_t n = 0;
    while ((n = fread(buf, 1, sizeof(buf), p)) > 0) {
        out.append(buf, n);
    }
    pclose(p);
    return out;
}

// ---- windows and their events ------------------------------------------------------

struct Recorder {
    std::vector<vx_event> events;
    uint32_t answer = VX_DRAG_ACTION_COPY;
    std::string text;
    std::vector<std::string> files;
    bool pressed = false;
    std::function<void(const vx_event &)> also;
    vx_canvas *canvas = nullptr; // windows map once they show a frame
    vx_color color{0.2f, 0.4f, 0.8f, 1.0f};
};

bool on_event(const vx_event *ev, void *userdata) {
    auto *r = static_cast<Recorder *>(userdata);
    r->events.push_back(*ev);
    if (ev->type == VX_EVENT_RESIZE && r->canvas != nullptr) {
        vx_surface_desc surface{};
        surface.struct_size = sizeof(surface);
        vx_window_get_surface(ev->window, &surface);
        vx_canvas_resize(r->canvas, &surface);
    }
    if (ev->type == VX_EVENT_PAINT && r->canvas != nullptr &&
        vx_canvas_begin_frame(r->canvas, &ev->data.paint.damage) == VX_OK) {
        vx_canvas_clear(r->canvas, r->color);
        vx_canvas_end_frame(r->canvas);
    }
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
    if (r->also) {
        r->also(*ev);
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

vx_window *open_window(const char *title, Recorder *rec, vx_window *owner = nullptr) {
    vx_window_desc d{};
    d.struct_size = sizeof(d);
    d.title = title;
    d.width = 400;
    d.height = 300;
    d.owner = owner;
    vx_window *w = nullptr;
    if (vx_window_create(&d, &w) != VX_OK) {
        return nullptr;
    }
    vx_window_set_event_callback(w, on_event, rec);
    vx_canvas_desc cdesc{};
    cdesc.struct_size = sizeof(cdesc);
    cdesc.backend = VX_RENDER_BACKEND_AUTO;
    vx_window_get_surface(w, &cdesc.surface);
    if (vx_canvas_create(&cdesc, &rec->canvas) != VX_OK) {
        rec->canvas = nullptr;
    }
    return w;
}

void close_window(vx_window *w, Recorder &rec) {
    if (rec.canvas != nullptr) {
        vx_canvas_destroy(rec.canvas);
        rec.canvas = nullptr;
    }
    vx_window_destroy(w);
}

void paint(vx_window *w) {
    vx_window_invalidate_rect(w, nullptr);
}

// ---- the peer process (--peer) -------------------------------------------------------

// A second app: window "Peer", a drop target that reports what it gets on
// stdout; "drag" on stdin arms a drag from its next button press.
int peer_main() {
    Recorder rec;
    vx_window *w = open_window("Peer", &rec);
    if (w == nullptr) {
        return 1;
    }
    vx_window_set_drop_target(w, VX_DRAG_FORMAT_TEXT | VX_DRAG_FORMAT_FILES);
    bool armed = false;
    rec.also = [&](const vx_event &ev) {
        if (ev.type == VX_EVENT_DRAG_ENTER) {
            std::printf("enter formats=%u self=%d\n", ev.data.drag.formats, ev.data.drag.from_self ? 1 : 0);
        } else if (ev.type == VX_EVENT_DROP) {
            std::printf("drop action=%u text=%s files=%zu file0=%s\n", ev.data.drag.action, rec.text.c_str(),
                        rec.files.size(), rec.files.empty() ? "" : rec.files[0].c_str());
        } else if (ev.type == VX_EVENT_DRAG_FINISHED) {
            std::printf("finished action=%u\n", ev.data.drag.action);
        } else if (ev.type == VX_EVENT_MOUSE_BUTTON && ev.data.mouse.pressed && armed) {
            armed = false;
            static const char *files[] = {"/tmp/peer file.txt"};
            vx_drag_data data{};
            data.struct_size = sizeof(data);
            data.text = "from the peer";
            data.text_length = SIZE_MAX;
            data.files = files;
            data.file_count = 1;
            const vx_result r = vx_window_start_drag(ev.window, &data, VX_DRAG_ACTION_COPY | VX_DRAG_ACTION_MOVE);
            std::printf("drag started=%d\n", r == VX_OK ? 1 : 0);
        } else if (ev.type == VX_EVENT_PAINT) {
            std::printf("painted\n");
        }
        std::fflush(stdout);
    };
    paint(w);
    fcntl(STDIN_FILENO, F_SETFL, fcntl(STDIN_FILENO, F_GETFL) | O_NONBLOCK);
    std::string in;
    for (;;) {
        vx_wait_events(10);
        char buf[64];
        const ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
        if (n == 0) {
            break; // the test closed our stdin
        }
        if (n > 0) {
            in.append(buf, static_cast<size_t>(n));
            if (in.find("drag\n") != std::string::npos) {
                armed = true;
                in.clear();
            }
        }
    }
    close_window(w, rec);
    vx_poll_events();
    return 0;
}

struct Peer {
    pid_t pid = -1;
    int in = -1;
    int out = -1;
    std::string seen;

    bool start(const char *self) {
        int to_child[2];
        int from_child[2];
        if (pipe(to_child) != 0 || pipe(from_child) != 0) {
            return false;
        }
        pid = fork();
        if (pid == 0) {
            dup2(to_child[0], STDIN_FILENO);
            dup2(from_child[1], STDOUT_FILENO);
            close(to_child[0]);
            close(to_child[1]);
            close(from_child[0]);
            close(from_child[1]);
            execl(self, self, "--peer", static_cast<char *>(nullptr));
            _exit(127);
        }
        close(to_child[0]);
        close(from_child[1]);
        in = to_child[1];
        out = from_child[0];
        fcntl(out, F_SETFL, fcntl(out, F_GETFL) | O_NONBLOCK);
        return pid > 0;
    }
    bool printed(const std::string &text) {
        char buf[512];
        ssize_t n = 0;
        while ((n = read(out, buf, sizeof(buf))) > 0) {
            seen.append(buf, static_cast<size_t>(n));
        }
        return seen.find(text) != std::string::npos;
    }
    void say(const char *line) const {
        const ssize_t n = write(in, line, std::strlen(line));
        (void)n;
    }
    void stop() {
        if (in >= 0) {
            close(in);
            in = -1;
        }
        if (pid > 0) {
            int status = 0;
            for (int i = 0; i < 200 && waitpid(pid, &status, WNOHANG) != pid; ++i) {
                usleep(10000);
            }
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
            pid = -1;
        }
        if (out >= 0) {
            close(out);
            out = -1;
        }
    }
};

// ---- input: a wlr virtual pointer -----------------------------------------------------

class VirtualPointer {
  public:
    bool open() {
        display_ = wl_display_connect(nullptr);
        if (display_ == nullptr) {
            return false;
        }
        registry_ = wl_display_get_registry(display_);
        static const wl_registry_listener listener = {
            .global =
                [](void *data, wl_registry *r, uint32_t name, const char *iface, uint32_t) {
                    auto *self = static_cast<VirtualPointer *>(data);
                    if (std::strcmp(iface, zwlr_virtual_pointer_manager_v1_interface.name) == 0) {
                        self->manager_ = static_cast<zwlr_virtual_pointer_manager_v1 *>(
                            wl_registry_bind(r, name, &zwlr_virtual_pointer_manager_v1_interface, 1));
                    } else if (std::strcmp(iface, wl_seat_interface.name) == 0 && self->seat_ == nullptr) {
                        self->seat_ = static_cast<wl_seat *>(wl_registry_bind(r, name, &wl_seat_interface, 1));
                    }
                },
            .global_remove = [](void *, wl_registry *, uint32_t) {},
        };
        wl_registry_add_listener(registry_, &listener, this);
        wl_display_roundtrip(display_);
        if (manager_ == nullptr) {
            return false;
        }
        pointer_ = zwlr_virtual_pointer_manager_v1_create_virtual_pointer(manager_, seat_);
        wl_display_roundtrip(display_);
        return pointer_ != nullptr;
    }
    void button(bool down) {
        zwlr_virtual_pointer_v1_button(pointer_, now_ms(), 0x110 /* BTN_LEFT */,
                                       down ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED);
        zwlr_virtual_pointer_v1_frame(pointer_);
        wl_display_flush(display_);
    }
    void motion(int dx, int dy) {
        zwlr_virtual_pointer_v1_motion(pointer_, now_ms(), wl_fixed_from_int(dx), wl_fixed_from_int(dy));
        zwlr_virtual_pointer_v1_frame(pointer_);
        wl_display_flush(display_);
    }
    ~VirtualPointer() {
        if (pointer_ != nullptr) {
            zwlr_virtual_pointer_v1_destroy(pointer_);
        }
        if (manager_ != nullptr) {
            zwlr_virtual_pointer_manager_v1_destroy(manager_);
        }
        if (seat_ != nullptr) {
            wl_seat_destroy(seat_);
        }
        if (registry_ != nullptr) {
            wl_registry_destroy(registry_);
        }
        if (display_ != nullptr) {
            wl_display_disconnect(display_);
        }
    }

  private:
    static uint32_t now_ms() {
        return static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::steady_clock::now().time_since_epoch())
                                         .count());
    }
    wl_display *display_ = nullptr;
    wl_registry *registry_ = nullptr;
    wl_seat *seat_ = nullptr;
    zwlr_virtual_pointer_manager_v1 *manager_ = nullptr;
    zwlr_virtual_pointer_v1 *pointer_ = nullptr;
};

std::string g_sock;
VirtualPointer g_pointer;
int g_px = 0;
int g_py = 0;

void sway(const std::string &command) {
    run("swaymsg -s '" + g_sock + "' '" + command + "' >/dev/null 2>&1");
}

bool pump_until(const std::function<bool()> &done, int ms = 3000) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < end) {
        vx_wait_events(5);
        if (done()) {
            return true;
        }
    }
    return done();
}

void pump_for(int ms) {
    pump_until([] { return false; }, ms);
}

// Put the pointer at (x, y) in layout coordinates (no drag sees this jump).
void warp(int x, int y) {
    sway("seat - cursor set " + std::to_string(x) + " " + std::to_string(y));
    g_px = x;
    g_py = y;
    pump_for(40);
}

// Move in steps with real motion events.
void glide(int x, int y) {
    const int sx = g_px;
    const int sy = g_py;
    for (int i = 1; i <= 12; ++i) {
        const int nx = sx + (x - sx) * i / 12;
        const int ny = sy + (y - sy) * i / 12;
        g_pointer.motion(nx - g_px, ny - g_py);
        g_px = nx;
        g_py = ny;
        pump_for(20);
    }
}

constexpr int kAx = 200, kAy = 150;    // window centers in layout coordinates
constexpr int kBx = 700, kBy = 150;
constexpr int kPx = 1200, kPy = 150;

bool begin_drag(vx_window *a, Recorder &ra, const vx_drag_data &data, uint32_t actions) {
    warp(kAx, kAy);
    ra.pressed = false;
    g_pointer.button(true);
    if (!pump_until([&] { return ra.pressed; })) {
        g_pointer.button(false);
        return false;
    }
    return vx_window_start_drag(a, &data, actions) == VX_OK;
}

void test_between_windows(vx_window *a, Recorder &ra, Recorder &rb) {
    const char *files[] = {"/tmp/a b.txt"};
    vx_drag_data data{};
    data.struct_size = sizeof(data);
    data.text = "hello wayland";
    data.text_length = SIZE_MAX;
    data.files = files;
    data.file_count = 1;
    struct Case {
        const char *name;
        uint32_t answer;
    };
    for (const Case &c : {Case{"copy", VX_DRAG_ACTION_COPY}, Case{"move", VX_DRAG_ACTION_MOVE},
                          Case{"refused", VX_DRAG_ACTION_NONE}}) {
        ra.events.clear();
        rb.events.clear();
        rb.answer = c.answer;
        rb.text.clear();
        rb.files.clear();
        const bool started = begin_drag(a, ra, data, VX_DRAG_ACTION_COPY | VX_DRAG_ACTION_MOVE);
        check(started, std::string("A -> B (") + c.name + "): drag starts from the held button");
        if (!started) {
            continue;
        }
        glide(kBx, kBy);
        check(pump_until([&] { return count(rb, VX_EVENT_DRAG_OVER) > 0; }), "B sees DRAG_ENTER and DRAG_OVER");
        const vx_event *en = last(rb, VX_EVENT_DRAG_ENTER);
        check(en != nullptr && en->data.drag.from_self &&
                  en->data.drag.formats == (VX_DRAG_FORMAT_TEXT | VX_DRAG_FORMAT_FILES),
              "DRAG_ENTER: from this process, text and files");
        g_pointer.button(false);
        check(pump_until([&] { return count(ra, VX_EVENT_DRAG_FINISHED) == 1; }), "A gets DRAG_FINISHED");
        const vx_event *fin = last(ra, VX_EVENT_DRAG_FINISHED);
        check(fin != nullptr && fin->data.drag.action == c.answer,
              std::string("finished with B's answer: ") + c.name);
        if (c.answer != VX_DRAG_ACTION_NONE) {
            check(count(rb, VX_EVENT_DROP) == 1 && rb.text == "hello wayland" && rb.files.size() == 1 &&
                      rb.files[0] == "/tmp/a b.txt",
                  "B gets DROP with the text and files");
        } else {
            check(pump_until([&] { return count(rb, VX_EVENT_DRAG_LEAVE) >= 1; }) && count(rb, VX_EVENT_DROP) == 0,
                  "refused: no DROP, B gets DRAG_LEAVE");
        }
        pump_for(50);
    }
}

void test_to_peer(vx_window *a, Recorder &ra, Peer &peer) {
    const char *files[] = {"/tmp/out file.txt"};
    vx_drag_data data{};
    data.struct_size = sizeof(data);
    data.text = "to the peer";
    data.text_length = SIZE_MAX;
    data.files = files;
    data.file_count = 1;
    ra.events.clear();
    const bool started = begin_drag(a, ra, data, VX_DRAG_ACTION_COPY);
    check(started, "A -> peer process: drag starts");
    if (!started) {
        return;
    }
    glide(kPx, kPy);
    check(pump_until([&] { return peer.printed("enter formats=3 self=0"); }),
          "the peer sees DRAG_ENTER (not from itself, text and files)");
    g_pointer.button(false);
    check(pump_until([&] { return peer.printed("drop action=1 text=to the peer files=1 file0=/tmp/out file.txt"); }),
          "the peer read text and files through the wl_data_offer pipe");
    check(pump_until([&] { return count(ra, VX_EVENT_DRAG_FINISHED) == 1; }), "A gets DRAG_FINISHED");
    const vx_event *fin = last(ra, VX_EVENT_DRAG_FINISHED);
    check(fin != nullptr && fin->data.drag.action == VX_DRAG_ACTION_COPY, "finished with copy");
}

void test_from_peer(Recorder &rb, Peer &peer) {
    rb.events.clear();
    rb.answer = VX_DRAG_ACTION_COPY;
    rb.text.clear();
    rb.files.clear();
    peer.say("drag\n");
    pump_for(50);
    warp(kPx, kPy);
    g_pointer.button(true);
    check(pump_until([&] { return peer.printed("drag started=1"); }), "the peer starts a drag from its window");
    glide(kBx, kBy);
    check(pump_until([&] { return count(rb, VX_EVENT_DRAG_OVER) > 0; }), "B sees the peer's drag");
    const vx_event *en = last(rb, VX_EVENT_DRAG_ENTER);
    check(en != nullptr && !en->data.drag.from_self &&
              en->data.drag.formats == (VX_DRAG_FORMAT_TEXT | VX_DRAG_FORMAT_FILES) &&
              en->data.drag.actions == (VX_DRAG_ACTION_COPY | VX_DRAG_ACTION_MOVE),
          "DRAG_ENTER: from another process, text and files, copy and move");
    g_pointer.button(false);
    check(pump_until([&] { return count(rb, VX_EVENT_DROP) == 1; }), "B gets DROP");
    check(rb.text == "from the peer" && rb.files.size() == 1 && rb.files[0] == "/tmp/peer file.txt",
          "B read the peer's text and files through the pipe");
    check(pump_until([&] { return peer.printed("finished action=1"); }), "the peer's drag finishes with copy");
}

void test_owner(vx_window *a) {
    Recorder rt;
    vx_window *tool = open_window("Tool", &rt, a);
    check(tool != nullptr && vx_window_get_owner(tool) == a, "owned window (xdg_toplevel.set_parent)");
    if (tool == nullptr) {
        return;
    }
    paint(tool);
    pump_for(100);
    check(vx_window_set_owner(tool, nullptr) == VX_OK && vx_window_set_owner(tool, a) == VX_OK, "re-owned");
    pump_for(50);
    check(run("swaymsg -s '" + g_sock + "' -t get_tree").find("\"Tool\"") != std::string::npos,
          "sway shows the owned window");
    close_window(tool, rt);
    pump_for(50);
}

} // namespace

int main(int argc, char **argv) {
    if (argc > 1 && std::strcmp(argv[1], "--peer") == 0) {
        return peer_main();
    }
    g_sock = env("VEXEL_TEST_SWAYSOCK");
    if (env("WAYLAND_DISPLAY").empty() || g_sock.empty()) {
        std::puts("SKIP  needs the sway session of wayland_session.sh");
        return 77;
    }
    if (!g_pointer.open()) {
        std::puts("SKIP  no wlr virtual pointer");
        return 77;
    }
    Recorder ra;
    Recorder rb;
    vx_window *a = open_window("Source A", &ra);
    vx_window *b = open_window("Target B", &rb);
    if (a == nullptr || b == nullptr || std::strcmp(vx_window_backend_name(), "wayland") != 0) {
        std::puts("FAIL  could not open Wayland windows");
        return 1;
    }
    check(vx_window_set_drop_target(b, VX_DRAG_FORMAT_TEXT | VX_DRAG_FORMAT_FILES) == VX_OK, "B is a drop target");
    paint(a);
    paint(b);
    Peer peer;
    check(peer.start(argv[0]), "peer process started");
    pump_until([&] { return peer.printed("painted"); });
    pump_for(300);
    sway("[title=\"Source A\"] move absolute position 0 0");
    sway("[title=\"Target B\"] move absolute position 500 0");
    sway("[title=\"Peer\"] move absolute position 1000 0");
    pump_for(300);

    test_between_windows(a, ra, rb);
    test_to_peer(a, ra, peer);
    test_from_peer(rb, peer);
    test_owner(a);

    peer.stop();
    close_window(a, ra);
    close_window(b, rb);
    vx_poll_events();
    std::printf("%d check(s) failed\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
