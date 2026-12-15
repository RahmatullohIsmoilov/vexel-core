// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The VexelUI Authors
//
// Phase 5, Linux: the D-Bus and helper-process paths of vexel/desktop.h end
// to end, on a private session bus (run under `dbus-run-session --`).
//
//   1. The bus has no desktop services: a tray icon reports UNAVAILABLE, a
//      notification FAILED, and with no helper on PATH every dialog reports
//      VX_ERROR_UNSUPPORTED (the portal is missing too).
//   2. A fake `zenity` on PATH answers file dialogs and message boxes
//      (the GTK-free fallback, driven through its command line).
//   3. tests/tools/mock_desktop starts the portal, the StatusNotifierWatcher
//      (acting as tray host) and the notification server: the waiting tray
//      icon turns VISIBLE, the host's Activate and menu click arrive, and
//      notifications, portal file dialogs and cancellations come back.
//
// Exits 77 (skipped) when there is no session bus.

#include "vx_test.hpp"

#include <vexel/desktop.h>
#include <vexel/window.h>

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

#ifndef VEXEL_MOCK_DESKTOP
#error "VEXEL_MOCK_DESKTOP must name the mock_desktop executable"
#endif

namespace {

struct DialogResult {
    bool called = false;
    vx_result status = VX_OK;
    std::string backend;
    std::vector<std::string> paths;
    uint32_t filter_index = 0;
    uint32_t button = 0;
};

void on_dialog(const vx_dialog_result *r, void *userdata) {
    auto *out = static_cast<DialogResult *>(userdata);
    out->called = true;
    out->status = r->status;
    out->backend = r->backend != nullptr ? r->backend : "";
    out->paths.clear();
    for (uint32_t i = 0; i < r->path_count; ++i) {
        out->paths.emplace_back(r->paths[i]);
    }
    out->filter_index = r->filter_index;
    out->button = r->button;
}

struct TrayLog {
    std::vector<vx_tray_event> events;
};

void on_tray(const vx_tray_event *ev, void *userdata) {
    static_cast<TrayLog *>(userdata)->events.push_back(*ev);
}

size_t tray_count(const TrayLog &log, uint32_t type) {
    size_t n = 0;
    for (const vx_tray_event &e : log.events) {
        n += e.type == type ? 1U : 0U;
    }
    return n;
}

struct NotificationLog {
    std::vector<vx_notification_event> events;
};

void on_notification(const vx_notification_event *ev, void *userdata) {
    static_cast<NotificationLog *>(userdata)->events.push_back(*ev);
}

// Pump the loop until `done()` or about 5 s.
template <typename F> bool pump_until(F done) {
    for (int i = 0; i < 500; ++i) {
        if (done()) {
            return true;
        }
        vx_wait_events(10);
    }
    return done();
}

DialogResult run_file_dialog(const vx_file_dialog_desc &d) {
    DialogResult r;
    VX_CHECK_EQ(vx_file_dialog_show(&d, on_dialog, &r), VX_OK);
    VX_CHECK(!r.called);
    VX_CHECK(pump_until([&] { return r.called; }));
    return r;
}

DialogResult run_message_box(const vx_message_box_desc &d) {
    DialogResult r;
    VX_CHECK_EQ(vx_message_box_show(&d, on_dialog, &r), VX_OK);
    VX_CHECK(pump_until([&] { return r.called; }));
    return r;
}

vx_file_dialog_desc file_desc(uint32_t kind, const char *title) {
    vx_file_dialog_desc d{};
    d.struct_size = sizeof(d);
    d.kind = kind;
    d.title = title;
    return d;
}

vx_message_box_desc message_desc(uint32_t buttons, const char *message) {
    vx_message_box_desc d{};
    d.struct_size = sizeof(d);
    d.title = "Question";
    d.message = message;
    d.buttons = buttons;
    return d;
}

uint8_t g_icon[16 * 16 * 4];

const vx_tray_menu_item kMenu[] = {
    {1, 0, "&Open", 0},
    {2, 0, nullptr, VX_TRAY_ITEM_SEPARATOR},
    {3, 0, "Mock Click", 0},
    {4, 0, "More", 0},
    {5, 4, "Disabled", VX_TRAY_ITEM_DISABLED},
    {6, 4, "Checked", VX_TRAY_ITEM_CHECKABLE | VX_TRAY_ITEM_CHECKED},
};

vx_tray *make_tray(TrayLog *log, const char *tooltip) {
    for (size_t i = 0; i < sizeof(g_icon); i += 4) {
        g_icon[i] = 0x30;
        g_icon[i + 1] = 0x80;
        g_icon[i + 2] = 0xF0;
        g_icon[i + 3] = 0xFF;
    }
    vx_tray_desc td{};
    td.struct_size = sizeof(td);
    td.tooltip = tooltip;
    td.icon = vx_icon_image{16, 16, 16 * 4, g_icon};
    td.callback = on_tray;
    td.userdata = log;
    vx_tray *tray = nullptr;
    VX_CHECK_EQ(vx_tray_create(&td, &tray), VX_OK);
    VX_CHECK(tray != nullptr);
    if (tray != nullptr) {
        VX_CHECK_EQ(vx_tray_set_menu(tray, kMenu, sizeof(kMenu) / sizeof(kMenu[0])), VX_OK);
    }
    return tray;
}

uint32_t notify(NotificationLog *log, const char *title, const char *const *actions = nullptr,
                uint32_t action_count = 0) {
    vx_notification_desc nd{};
    nd.struct_size = sizeof(nd);
    nd.title = title;
    nd.body = "Body text";
    nd.icon = vx_icon_image{16, 16, 16 * 4, g_icon};
    nd.actions = actions;
    nd.action_count = action_count;
    nd.urgency = VX_NOTIFICATION_NORMAL;
    nd.callback = on_notification;
    nd.userdata = log;
    uint32_t id = 0;
    VX_CHECK_EQ(vx_notification_show(&nd, &id), VX_OK);
    VX_CHECK(id != 0);
    return id;
}

bool write_file(const std::string &path, const std::string &text, mode_t mode) {
    FILE *f = std::fopen(path.c_str(), "w");
    if (f == nullptr) {
        return false;
    }
    std::fputs(text.c_str(), f);
    std::fclose(f);
    return chmod(path.c_str(), mode) == 0;
}

std::string read_file(const std::string &path) {
    std::string out;
    FILE *f = std::fopen(path.c_str(), "r");
    if (f == nullptr) {
        return out;
    }
    char buf[512];
    size_t n = 0;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) {
        out.append(buf, n);
    }
    std::fclose(f);
    return out;
}

// The mock services, a child process with pipes on stdin and stdout.
struct Mock {
    pid_t pid = -1;
    int in = -1;  // its stdin: closing it ends the mock
    int out = -1; // its stdout
    std::string seen;

    bool start() {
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
            execl(VEXEL_MOCK_DESKTOP, VEXEL_MOCK_DESKTOP, static_cast<char *>(nullptr));
            _exit(127);
        }
        close(to_child[0]);
        close(from_child[1]);
        in = to_child[1];
        out = from_child[0];
        fcntl(out, F_SETFL, fcntl(out, F_GETFL) | O_NONBLOCK);
        return pid > 0;
    }

    // Read what the mock printed so far.
    void drain() {
        char buf[512];
        ssize_t n = 0;
        while ((n = read(out, buf, sizeof(buf))) > 0) {
            seen.append(buf, static_cast<size_t>(n));
        }
    }

    bool printed(const std::string &line) {
        drain();
        return seen.find(line + "\n") != std::string::npos;
    }

    bool wait_ready() {
        for (int i = 0; i < 500; ++i) {
            if (printed("ready")) {
                return true;
            }
            pollfd p{out, POLLIN, 0};
            poll(&p, 1, 10);
        }
        return false;
    }

    void stop() {
        if (in >= 0) {
            close(in);
            in = -1;
        }
        if (pid > 0) {
            int status = 0;
            for (int i = 0; i < 200; ++i) {
                if (waitpid(pid, &status, WNOHANG) == pid) {
                    pid = -1;
                    break;
                }
                usleep(10000);
            }
            if (pid > 0) {
                kill(pid, SIGKILL);
                waitpid(pid, &status, 0);
                pid = -1;
            }
        }
        if (out >= 0) {
            drain();
            close(out);
            out = -1;
        }
    }
};

// ---- 1. a bus without services ------------------------------------------------

void test_no_services(vx_tray **tray, TrayLog *tray_log, const std::string &empty_dir) {
    setenv("PATH", empty_dir.c_str(), 1);

    *tray = make_tray(tray_log, "Waiting tray");
    VX_CHECK(vx_tray_count() == 1U);
    VX_CHECK(pump_until([&] { return vx_tray_get_status(*tray) == VX_TRAY_STATUS_UNAVAILABLE; }));
    VX_CHECK(tray_count(*tray_log, VX_TRAY_EVENT_STATUS) >= 1U);
    // No host: simulated clicks still reach the item's real D-Bus object.
    VX_CHECK_EQ(vx_tray_simulate(*tray, VX_TRAY_EVENT_MENU_ITEM, 1), VX_OK);
    VX_CHECK(pump_until([&] { return tray_count(*tray_log, VX_TRAY_EVENT_MENU_ITEM) == 1U; }));
    VX_CHECK(!tray_log->events.empty() && tray_log->events.back().item_id == 1U);
    VX_CHECK_EQ(vx_tray_simulate(*tray, VX_TRAY_EVENT_MENU_ITEM, 5), VX_ERROR_INVALID_STATE); // disabled
    VX_CHECK_EQ(vx_tray_simulate(*tray, VX_TRAY_EVENT_MENU_ITEM, 99), VX_ERROR_NOT_FOUND);

    NotificationLog nlog;
    const uint32_t id = notify(&nlog, "nobody listens");
    VX_CHECK(pump_until([&] { return !nlog.events.empty(); }));
    VX_CHECK(!nlog.events.empty() && nlog.events[0].type == VX_NOTIFICATION_EVENT_FAILED && nlog.events[0].id == id);

    // No portal and no helper: unsupported, so Framework mode shows its own.
    DialogResult r = run_file_dialog(file_desc(VX_FILE_DIALOG_OPEN, "Open"));
    VX_CHECK_EQ(r.status, VX_ERROR_UNSUPPORTED);
    VX_CHECK_EQ(r.backend, std::string("none"));
    r = run_message_box(message_desc(VX_MESSAGE_BUTTONS_OK, "Hello"));
    VX_CHECK_EQ(r.status, VX_ERROR_UNSUPPORTED);
    VX_CHECK_EQ(vx_dialog_pending_count(), 0U);
}

// ---- 2. the zenity fallback ---------------------------------------------------------

void test_zenity(const std::string &dir) {
    const std::string log = dir + "/zenity.log";
    // Logs its arguments; answers like zenity would.
    const std::string script = "#!/bin/sh\n"
                               "printf '%s\\n' \"$@\" >> '" +
                               log +
                               "'\n"
                               "printf '%s\\n' '--' >> '" +
                               log +
                               "'\n"
                               "for a in \"$@\"; do\n"
                               "  case \"$a\" in\n"
                               "    --title=cancel) exit 1 ;;\n"
                               "    --multiple) printf '/tmp/one.txt\\n/tmp/two words.txt\\n'; exit 0 ;;\n"
                               "    --question) q=1 ;;\n"
                               "    --text=no) exit 1 ;;\n"
                               "    --text=extra) printf 'Cancel\\n'; exit 1 ;;\n"
                               "  esac\n"
                               "done\n"
                               "[ -n \"$q\" ] && exit 0\n"
                               "case \"$*\" in *--file-selection*) printf '/tmp/zenity-picked.txt\\n' ;; esac\n"
                               "exit 0\n";
    VX_CHECK(write_file(dir + "/zenity", script, 0755));
    setenv("VEXEL_DIALOG_BACKEND", "zenity", 1);

    vx_file_filter filters[] = {{"Text", "*.txt"}, {"Images", "*.png;*.jpg"}};
    vx_file_dialog_desc d = file_desc(VX_FILE_DIALOG_OPEN, "Pick");
    d.filters = filters;
    d.filter_count = 2;
    d.folder = "/tmp";
    DialogResult r = run_file_dialog(d);
    VX_CHECK_EQ(r.status, VX_OK);
    VX_CHECK_EQ(r.backend, std::string("zenity"));
    VX_CHECK(r.paths.size() == 1 && r.paths[0] == "/tmp/zenity-picked.txt");
    const std::string args = read_file(log);
    VX_CHECK(args.find("--file-selection\n") != std::string::npos);
    VX_CHECK(args.find("--title=Pick\n") != std::string::npos);
    VX_CHECK(args.find("--file-filter=Images | *.png *.jpg\n") != std::string::npos);

    d.flags = VX_FILE_DIALOG_MULTIPLE;
    r = run_file_dialog(d);
    VX_CHECK(r.status == VX_OK && r.paths.size() == 2);
    VX_CHECK(r.paths.size() == 2 && r.paths[1] == "/tmp/two words.txt");

    r = run_file_dialog(file_desc(VX_FILE_DIALOG_FOLDER, "cancel"));
    VX_CHECK_EQ(r.status, VX_ERROR_CANCELLED);
    VX_CHECK(r.paths.empty());

    r = run_message_box(message_desc(VX_MESSAGE_BUTTONS_YES_NO, "yes"));
    VX_CHECK(r.status == VX_OK && r.button == VX_MESSAGE_BUTTON_YES);
    r = run_message_box(message_desc(VX_MESSAGE_BUTTONS_YES_NO, "no"));
    VX_CHECK(r.status == VX_OK && r.button == VX_MESSAGE_BUTTON_NO);
    r = run_message_box(message_desc(VX_MESSAGE_BUTTONS_OK_CANCEL, "no"));
    VX_CHECK(r.status == VX_OK && r.button == VX_MESSAGE_BUTTON_CANCEL);
    r = run_message_box(message_desc(VX_MESSAGE_BUTTONS_YES_NO_CANCEL, "extra"));
    VX_CHECK(r.status == VX_OK && r.button == VX_MESSAGE_BUTTON_CANCEL);
    r = run_message_box(message_desc(VX_MESSAGE_BUTTONS_OK, "info"));
    VX_CHECK(r.status == VX_OK && r.button == VX_MESSAGE_BUTTON_OK);
    VX_CHECK(read_file(log).find("--text=info\n") != std::string::npos);
    unsetenv("VEXEL_DIALOG_BACKEND");
}

// ---- 3. the mock desktop ---------------------------------------------------------------

void test_with_services(vx_tray *tray, TrayLog *tray_log) {
    Mock mock;
    VX_CHECK(mock.start());
    VX_CHECK(mock.wait_ready());
    if (mock.pid <= 0) {
        mock.stop();
        return;
    }

    // The waiting tray icon registers as soon as the watcher appears, and
    // the mock host activates it and clicks "Mock Click".
    VX_CHECK(pump_until([&] { return vx_tray_get_status(tray) == VX_TRAY_STATUS_VISIBLE; }));
    VX_CHECK(pump_until([&] {
        return tray_count(*tray_log, VX_TRAY_EVENT_ACTIVATE) >= 1U && tray_count(*tray_log, VX_TRAY_EVENT_MENU_ITEM) >= 2U;
    }));
    for (const vx_tray_event &e : tray_log->events) {
        if (e.type == VX_TRAY_EVENT_ACTIVATE) {
            VX_CHECK(e.x == 11 && e.y == 22);
            VX_CHECK(e.tray == tray);
        }
    }
    VX_CHECK(!tray_log->events.empty() && tray_log->events.back().type == VX_TRAY_EVENT_MENU_ITEM &&
             tray_log->events.back().item_id == 3U);
    VX_CHECK(mock.printed("host layout item 3"));
    VX_CHECK(mock.printed("host Activate"));

    // A second icon registers by object path.
    TrayLog second_log;
    vx_tray *second = make_tray(&second_log, "Second tray");
    VX_CHECK(pump_until([&] { return vx_tray_get_status(second) == VX_TRAY_STATUS_VISIBLE; }));
    VX_CHECK_EQ(vx_tray_count(), 2U);
    VX_CHECK_EQ(vx_tray_set_tooltip(second, "Renamed"), VX_OK);
    const vx_icon_image icon{16, 16, 64, g_icon};
    VX_CHECK_EQ(vx_tray_set_icon(second, &icon), VX_OK);
    VX_CHECK_EQ(vx_tray_set_item_flags(second, 6, VX_TRAY_ITEM_CHECKABLE), VX_OK);
    VX_CHECK_EQ(vx_tray_set_item_flags(second, 42, 0), VX_ERROR_NOT_FOUND);
    VX_CHECK_EQ(vx_tray_simulate(second, VX_TRAY_EVENT_SECONDARY, 0), VX_OK);
    VX_CHECK_EQ(vx_tray_simulate(second, VX_TRAY_EVENT_MENU_ITEM, 6), VX_OK);
    VX_CHECK(pump_until([&] {
        return tray_count(second_log, VX_TRAY_EVENT_SECONDARY) == 1U && tray_count(second_log, VX_TRAY_EVENT_MENU_ITEM) == 1U;
    }));
    VX_CHECK(tray_count(*tray_log, VX_TRAY_EVENT_SECONDARY) == 0U); // went to the right icon
    vx_tray_destroy(second);
    VX_CHECK_EQ(vx_tray_count(), 1U);

    // Notifications.
    NotificationLog nlog;
    const uint32_t click = notify(&nlog, "click");
    VX_CHECK(pump_until([&] { return nlog.events.size() >= 2U; }));
    VX_CHECK(nlog.events.size() >= 2U && nlog.events[0].type == VX_NOTIFICATION_EVENT_ACTIVATED &&
             nlog.events[0].id == click && nlog.events[1].type == VX_NOTIFICATION_EVENT_DISMISSED);
    VX_CHECK(mock.printed("notify 7 D-Bus Test click actions=1 entry=dev.vexelui.DbusTest"));

    nlog.events.clear();
    const char *const buttons[] = {"Reply", "Archive"};
    const uint32_t button = notify(&nlog, "button", buttons, 2);
    VX_CHECK(pump_until([&] { return nlog.events.size() >= 2U; }));
    VX_CHECK(nlog.events.size() >= 2U && nlog.events[0].type == VX_NOTIFICATION_EVENT_ACTION &&
             nlog.events[0].action_index == 1U && nlog.events[0].id == button);
    VX_CHECK(mock.printed("notify 8 D-Bus Test button actions=3 entry=dev.vexelui.DbusTest"));

    nlog.events.clear();
    const uint32_t expire = notify(&nlog, "expire");
    VX_CHECK(pump_until([&] { return !nlog.events.empty(); }));
    VX_CHECK(nlog.events.size() == 1U && nlog.events[0].type == VX_NOTIFICATION_EVENT_DISMISSED &&
             nlog.events[0].id == expire);

    nlog.events.clear();
    const uint32_t closed = notify(&nlog, "stays");
    VX_CHECK(pump_until([&] { return mock.printed("notify 10 D-Bus Test stays actions=1 entry=dev.vexelui.DbusTest"); }));
    VX_CHECK(nlog.events.empty());
    VX_CHECK_EQ(vx_notification_close(closed), VX_OK);
    VX_CHECK(pump_until([&] { return !nlog.events.empty(); }));
    VX_CHECK(nlog.events.size() == 1U && nlog.events[0].type == VX_NOTIFICATION_EVENT_DISMISSED &&
             nlog.events[0].id == closed);
    VX_CHECK(mock.printed("notify close 10"));

    // Portal file dialogs.
    vx_file_filter filters[] = {{"Text", "*.txt"}, {"Images", "*.png;*.jpg"}};
    vx_file_dialog_desc d = file_desc(VX_FILE_DIALOG_OPEN, "Pick files");
    d.flags = VX_FILE_DIALOG_MULTIPLE;
    d.filters = filters;
    d.filter_count = 2;
    DialogResult r = run_file_dialog(d);
    VX_CHECK_EQ(r.status, VX_OK);
    VX_CHECK_EQ(r.backend, std::string("portal"));
    VX_CHECK(r.paths.size() == 2U);
    VX_CHECK(r.paths.size() == 2U && r.paths[0] == "/tmp/vexel mock/picked.txt" &&
             r.paths[1] == "/tmp/vexel mock/second\xC3\xA9.txt");
    VX_CHECK_EQ(r.filter_index, 1U);
    VX_CHECK(mock.printed("portal OpenFile Pick files"));

    r = run_file_dialog(file_desc(VX_FILE_DIALOG_OPEN, "cancel"));
    VX_CHECK_EQ(r.status, VX_ERROR_CANCELLED);
    VX_CHECK_EQ(r.backend, std::string("portal"));

    vx_file_dialog_desc save = file_desc(VX_FILE_DIALOG_SAVE, "Save as");
    save.file_name = "out.txt";
    r = run_file_dialog(save);
    VX_CHECK(r.status == VX_OK && r.paths.size() == 1U && r.paths[0] == "/tmp/out.txt");
    VX_CHECK(mock.printed("portal SaveFile Save as"));
    VX_CHECK_EQ(vx_dialog_pending_count(), 0U);

    // The watcher leaves: the icon waits again.
    mock.stop();
    if (vx_test::failures() != 0) {
        std::fprintf(stderr, "mock_desktop printed:\n%s", mock.seen.c_str());
    }
    VX_CHECK(pump_until([&] { return vx_tray_get_status(tray) == VX_TRAY_STATUS_UNAVAILABLE; }));
}

} // namespace

int main() {
    const std::string bus = vx_test::test_env("DBUS_SESSION_BUS_ADDRESS");
    if (bus.empty()) {
        std::puts("skipped: no session bus (run under dbus-run-session)");
        return 77;
    }
    char tmpl[] = "/tmp/vexel-dbus-test-XXXXXX";
    const char *dir = mkdtemp(tmpl);
    VX_CHECK(dir != nullptr);
    if (dir == nullptr) {
        VX_TEST_MAIN_END();
    }
    const std::string empty_dir = dir;
    VX_CHECK_EQ(vx_desktop_set_app_info("dev.vexelui.DbusTest", "D-Bus Test"), VX_OK);

    // A window keeps the loop running; dialogs are modal to it.
    vx_window_desc wd{};
    wd.struct_size = sizeof(wd);
    wd.title = "D-Bus test";
    wd.width = 200;
    wd.height = 100;
    vx_window *window = nullptr;
    VX_CHECK_EQ(vx_window_create(&wd, &window), VX_OK);

    TrayLog tray_log;
    vx_tray *tray = nullptr;
    test_no_services(&tray, &tray_log, empty_dir);
    test_zenity(empty_dir);
    if (tray != nullptr) {
        test_with_services(tray, &tray_log);
        vx_tray_destroy(tray);
    }
    VX_CHECK_EQ(vx_tray_count(), 0U);
    vx_window_destroy(window);
    for (int i = 0; i < 4; ++i) {
        vx_poll_events();
    }
    std::remove((empty_dir + "/zenity").c_str());
    std::remove((empty_dir + "/zenity.log").c_str());
    rmdir(empty_dir.c_str());
    VX_TEST_MAIN_END();
}
