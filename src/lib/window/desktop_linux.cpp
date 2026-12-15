// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The VexelUI Authors
//
// vexel-window desktop integration on Linux (X11 and Wayland alike: none of
// it depends on the display server).
//
//   File dialogs   org.freedesktop.portal.FileChooser (OpenFile / SaveFile,
//                  `directory` for folders) on the session bus; the answer
//                  is the Request object's Response signal. Without a portal
//                  (no xdg-desktop-portal, or no FileChooser backend), the
//                  desktop's dialog helper runs as a separate process:
//                  kdialog on KDE, else zenity, else kdialog.
//   Message boxes  kdialog / zenity (the portal has no message box). With
//                  neither, VX_ERROR_UNSUPPORTED: Framework mode then draws
//                  its own.
//   Tray icon      org.kde.StatusNotifierItem + com.canonical.dbusmenu,
//                  registered with org.kde.StatusNotifierWatcher (and again
//                  whenever a watcher starts).
//   Notifications  org.freedesktop.Notifications (Notify, CloseNotification,
//                  ActionInvoked, NotificationClosed).
//
// All D-Bus traffic runs on the Bus thread (dbus.cpp); helper processes on a
// short-lived thread each. Results reach the UI thread through post_ui().

#include "desktop_impl.hpp"

#if defined(__linux__)

#include "dbus.hpp"

#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>

extern char **environ;

namespace vexel::window::desktop {

using dbus::Bus;
using dbus::Message;
using dbus::Value;
using dbus::Writer;

namespace {

// ---- dialog helper processes ------------------------------------------------------

bool executable_in_path(const std::string &name) {
    const std::string path = get_env("PATH");
    size_t start = 0;
    while (start <= path.size()) {
        size_t end = path.find(':', start);
        if (end == std::string::npos) {
            end = path.size();
        }
        std::string dir = path.substr(start, end - start);
        start = end + 1;
        if (dir.empty()) {
            dir = ".";
        }
        const std::string full = dir + "/" + name;
        if (access(full.c_str(), X_OK) == 0) {
            return true;
        }
    }
    return false;
}

// Children and their reader threads, so that process exit can end them.
struct Helpers {
    std::mutex mutex;
    std::set<pid_t> children;
    struct Worker {
        std::thread thread;
        std::shared_ptr<std::atomic<bool>> done;
    };
    std::list<Worker> workers;

    ~Helpers() {
        std::list<Worker> all;
        {
            std::lock_guard<std::mutex> lock(mutex);
            for (const pid_t pid : children) {
                kill(pid, SIGTERM);
            }
            all.swap(workers);
        }
        for (Worker &w : all) {
            if (w.thread.joinable()) {
                w.thread.join();
            }
        }
    }

    void reap_finished() { // mutex held
        for (auto it = workers.begin(); it != workers.end();) {
            if (it->done->load()) {
                it->thread.join();
                it = workers.erase(it);
            } else {
                ++it;
            }
        }
    }
};

Helpers &helpers() {
    static Helpers h;
    return h;
}

// Run argv[0] (looked up in PATH) with stdout captured; `done(exit_code,
// stdout)` on the helper's thread. 127 = could not start.
void run_helper(std::vector<std::string> argv, std::function<void(int, std::string)> done) {
    auto finished = std::make_shared<std::atomic<bool>>(false);
    Helpers &h = helpers();
    std::lock_guard<std::mutex> lock(h.mutex);
    h.reap_finished();
    std::thread t([argv = std::move(argv), done = std::move(done), finished] {
        int out[2] = {-1, -1};
        if (pipe2(out, O_CLOEXEC) != 0) {
            done(127, std::string());
            finished->store(true);
            return;
        }
        posix_spawn_file_actions_t actions;
        posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_adddup2(&actions, out[1], STDOUT_FILENO);
        posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
        std::vector<char *> args;
        for (const std::string &a : argv) {
            args.push_back(const_cast<char *>(a.c_str()));
        }
        args.push_back(nullptr);
        pid_t pid = -1;
        const int spawned = posix_spawnp(&pid, args[0], &actions, nullptr, args.data(), environ);
        posix_spawn_file_actions_destroy(&actions);
        close(out[1]);
        if (spawned != 0) {
            close(out[0]);
            done(127, std::string());
            finished->store(true);
            return;
        }
        {
            std::lock_guard<std::mutex> l(helpers().mutex);
            helpers().children.insert(pid);
        }
        std::string text;
        char buf[4096];
        for (;;) {
            const ssize_t n = read(out[0], buf, sizeof(buf));
            if (n > 0) {
                text.append(buf, static_cast<size_t>(n));
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else {
                break;
            }
        }
        close(out[0]);
        int status = 0;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
        {
            std::lock_guard<std::mutex> l(helpers().mutex);
            helpers().children.erase(pid);
        }
        const int code = WIFEXITED(status) ? WEXITSTATUS(status) : 255;
        done(code, std::move(text));
        finished->store(true);
    });
    h.workers.push_back(Helpers::Worker{std::move(t), finished});
}

std::vector<std::string> split_lines(const std::string &text) {
    std::vector<std::string> lines;
    size_t start = 0;
    while (start < text.size()) {
        size_t end = text.find('\n', start);
        if (end == std::string::npos) {
            end = text.size();
        }
        std::string line = text.substr(start, end - start);
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (!line.empty()) {
            lines.push_back(line);
        }
        start = end + 1;
    }
    return lines;
}

std::string patterns_with_spaces(const std::string &patterns) {
    std::string out;
    for (const char c : patterns) {
        out.push_back(c == ';' ? ' ' : c);
    }
    return out;
}

unsigned long parent_xid(const std::string &handle) {
    if (handle.compare(0, 4, "x11:") != 0) {
        return 0;
    }
    return std::strtoul(handle.c_str() + 4, nullptr, 16);
}

std::string start_folder(const FileDialogRequest &r) {
    if (!r.folder.empty()) {
        return r.folder;
    }
    const std::string home = get_env("HOME");
    return home.empty() ? std::string("/") : home;
}

bool is_kde() {
    const std::string desktop = get_env("XDG_CURRENT_DESKTOP");
    return desktop.find("KDE") != std::string::npos;
}

// The dialog services to try, in order.
std::vector<std::string> dialog_services(bool message_box) {
    const std::string forced = get_env("VEXEL_DIALOG_BACKEND");
    std::vector<std::string> order;
    if (!forced.empty()) {
        order.push_back(forced);
        return order;
    }
    if (!message_box) {
        order.emplace_back("portal");
    }
    if (is_kde()) {
        order.emplace_back("kdialog");
        order.emplace_back("zenity");
    } else {
        order.emplace_back("zenity");
        order.emplace_back("kdialog");
    }
    return order;
}

DialogOutcome unsupported_outcome() {
    DialogOutcome o;
    o.status = VX_ERROR_UNSUPPORTED;
    o.backend = "none";
    return o;
}

// ---- file dialogs: helpers ----------------------------------------------------------

std::vector<std::string> kdialog_file_args(const FileDialogRequest &r) {
    std::vector<std::string> a;
    a.emplace_back("kdialog");
    if (const unsigned long xid = parent_xid(r.parent_handle); xid != 0) {
        a.emplace_back("--attach");
        a.push_back(std::to_string(xid));
    }
    if (!r.title.empty()) {
        a.emplace_back("--title");
        a.push_back(r.title);
    }
    std::string filter;
    // The selected filter first: kdialog starts with the first one.
    for (size_t k = 0; k < r.filters.size(); ++k) {
        const size_t i = (k + r.filter_index) % r.filters.size();
        if (!filter.empty()) {
            filter += "\n";
        }
        filter += r.filters[i].first + " (" + patterns_with_spaces(r.filters[i].second) + ")";
    }
    switch (r.kind) {
    case VX_FILE_DIALOG_SAVE:
        a.emplace_back("--getsavefilename");
        a.push_back(start_folder(r) + (r.file_name.empty() ? std::string() : "/" + r.file_name));
        a.push_back(filter);
        break;
    case VX_FILE_DIALOG_FOLDER:
        a.emplace_back("--getexistingdirectory");
        a.push_back(start_folder(r));
        break;
    default:
        a.emplace_back("--getopenfilename");
        a.push_back(start_folder(r));
        a.push_back(filter);
        if ((r.flags & VX_FILE_DIALOG_MULTIPLE) != 0U) {
            a.emplace_back("--multiple");
            a.emplace_back("--separate-output");
        }
        break;
    }
    return a;
}

std::vector<std::string> zenity_file_args(const FileDialogRequest &r) {
    std::vector<std::string> a;
    a.emplace_back("zenity");
    a.emplace_back("--file-selection");
    if (!r.title.empty()) {
        a.push_back("--title=" + r.title);
    }
    switch (r.kind) {
    case VX_FILE_DIALOG_SAVE:
        a.emplace_back("--save");
        a.push_back("--filename=" + start_folder(r) + "/" + r.file_name);
        break;
    case VX_FILE_DIALOG_FOLDER:
        a.emplace_back("--directory");
        a.push_back("--filename=" + start_folder(r) + "/");
        break;
    default:
        a.push_back("--filename=" + start_folder(r) + "/");
        if ((r.flags & VX_FILE_DIALOG_MULTIPLE) != 0U) {
            a.emplace_back("--multiple");
            a.emplace_back("--separator=\n");
        }
        break;
    }
    if (r.kind != VX_FILE_DIALOG_FOLDER) {
        for (size_t k = 0; k < r.filters.size(); ++k) {
            const size_t i = (k + r.filter_index) % r.filters.size();
            a.push_back("--file-filter=" + r.filters[i].first + " | " + patterns_with_spaces(r.filters[i].second));
        }
    }
    return a;
}

// ---- file dialogs: the portal -----------------------------------------------------

std::string portal_sender_path(const std::string &unique_name) {
    std::string s = unique_name.size() > 1 && unique_name[0] == ':' ? unique_name.substr(1) : unique_name;
    std::replace(s.begin(), s.end(), '.', '_');
    return s;
}

void write_filter(Writer &w, const std::string &name, const std::string &patterns) {
    w.begin_struct();
    w.str(name);
    const Writer::ArrayMark list = w.begin_array(8);
    size_t start = 0;
    while (start <= patterns.size()) {
        size_t end = patterns.find(';', start);
        if (end == std::string::npos) {
            end = patterns.size();
        }
        std::string p = patterns.substr(start, end - start);
        start = end + 1;
        while (!p.empty() && p.front() == ' ') {
            p.erase(p.begin());
        }
        while (!p.empty() && p.back() == ' ') {
            p.pop_back();
        }
        if (p.empty()) {
            continue;
        }
        w.begin_struct();
        w.u32(0); // glob pattern
        w.str(p);
    }
    w.end_array(list);
}

void dict_key(Writer &w, std::string_view key) {
    w.dict_entry_begin();
    w.str(key);
}

std::atomic<uint32_t> portal_tokens{0};

bool portal_missing(const Message &reply) {
    const std::string &e = reply.error_name;
    return e == "org.freedesktop.DBus.Error.ServiceUnknown" || e == "org.freedesktop.DBus.Error.NameHasNoOwner" ||
           e == "org.freedesktop.DBus.Error.UnknownMethod" || e == "org.freedesktop.DBus.Error.UnknownInterface" ||
           e == "org.freedesktop.DBus.Error.UnknownObject" || e == "org.freedesktop.DBus.Error.Disconnected" ||
           e == "org.freedesktop.portal.Error.NotAllowed";
}

// `unavailable()` when there is no portal file chooser.
void portal_file_dialog(const FileDialogRequest &r, DialogDone done, std::function<void()> unavailable) {
    Bus *bus = Bus::session();
    if (bus == nullptr) {
        unavailable();
        return;
    }
    bus->run([bus, r, done = std::move(done), unavailable = std::move(unavailable)]() mutable {
        const std::string token = "vexel" + std::to_string(++portal_tokens);
        const std::string handle =
            "/org/freedesktop/portal/desktop/request/" + portal_sender_path(bus->unique_name()) + "/" + token;
        auto state = std::make_shared<uint32_t>(0); // match id
        auto finished = std::make_shared<bool>(false);
        auto on_response = [bus, r, done, state, finished](const Message &sig) {
            if (*finished) {
                return;
            }
            *finished = true;
            bus->remove_match(*state);
            std::vector<Value> a;
            DialogOutcome o;
            o.backend = "portal";
            if (!sig.args(a) || a.size() < 2) {
                o.status = VX_ERROR_PLATFORM;
                done(std::move(o));
                return;
            }
            const uint32_t response = a[0].as_u32();
            if (response == 1) {
                o.status = VX_ERROR_CANCELLED;
                done(std::move(o));
                return;
            }
            if (response != 0) {
                o.status = VX_ERROR_PLATFORM;
                done(std::move(o));
                return;
            }
            if (const Value *uris = a[1].find("uris"); uris != nullptr && uris->type == 'a') {
                std::string list;
                for (const Value &u : uris->items) {
                    list += u.s + "\n";
                }
                o.paths = paths_from_uri_list(list);
            }
            if (const Value *cf = a[1].find("current_filter"); cf != nullptr && cf->type == '(' && !cf->items.empty()) {
                for (size_t i = 0; i < r.filters.size(); ++i) {
                    if (r.filters[i].first == cf->items[0].s) {
                        o.filter_index = static_cast<uint32_t>(i);
                    }
                }
            }
            o.status = o.paths.empty() ? VX_ERROR_CANCELLED : VX_OK;
            done(std::move(o));
        };
        *state = bus->add_match("", handle, "org.freedesktop.portal.Request", "Response", "", on_response);

        Message m = Message::call("org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
                                  "org.freedesktop.portal.FileChooser",
                                  r.kind == VX_FILE_DIALOG_SAVE ? "SaveFile" : "OpenFile");
        Writer w;
        w.str(r.parent_handle);
        std::string title = r.title;
        if (title.empty()) {
            title = r.kind == VX_FILE_DIALOG_SAVE     ? "Save File"
                    : r.kind == VX_FILE_DIALOG_FOLDER ? "Select Folder"
                                                      : "Open File";
        }
        w.str(title);
        const Writer::ArrayMark opts = w.begin_array(8);
        dict_key(w, "handle_token");
        w.variant_str(token);
        dict_key(w, "modal");
        w.variant_bool(true);
        if (!r.accept_label.empty()) {
            dict_key(w, "accept_label");
            w.variant_str(strip_access_keys(r.accept_label));
        }
        if (r.kind == VX_FILE_DIALOG_OPEN) {
            dict_key(w, "multiple");
            w.variant_bool((r.flags & VX_FILE_DIALOG_MULTIPLE) != 0U);
        }
        if (r.kind == VX_FILE_DIALOG_FOLDER) {
            dict_key(w, "directory");
            w.variant_bool(true);
        }
        if (!r.filters.empty() && r.kind != VX_FILE_DIALOG_FOLDER) {
            dict_key(w, "filters");
            w.variant("a(sa(us))");
            const Writer::ArrayMark fl = w.begin_array(8);
            for (const auto &f : r.filters) {
                write_filter(w, f.first, f.second);
            }
            w.end_array(fl);
            dict_key(w, "current_filter");
            w.variant("(sa(us))");
            write_filter(w, r.filters[r.filter_index].first, r.filters[r.filter_index].second);
        }
        if (r.kind == VX_FILE_DIALOG_SAVE && !r.file_name.empty()) {
            dict_key(w, "current_name");
            w.variant_str(r.file_name);
        }
        if (!r.folder.empty()) {
            dict_key(w, "current_folder");
            w.variant("ay");
            const Writer::ArrayMark bytes = w.begin_array(1);
            for (const char c : r.folder) {
                w.u8(static_cast<uint8_t>(c));
            }
            w.u8(0);
            w.end_array(bytes);
        }
        w.end_array(opts);
        m.signature = "ssa{sv}";
        m.body = std::move(w.bytes());
        bus->call(std::move(m),
                  [bus, state, finished, handle, on_response, unavailable = std::move(unavailable),
                   done](const Message &reply) mutable {
                      if (reply.is_error()) {
                          if (*finished) {
                              return;
                          }
                          *finished = true;
                          bus->remove_match(*state);
                          if (portal_missing(reply)) {
                              unavailable();
                          } else {
                              DialogOutcome o;
                              o.backend = "portal";
                              o.status = VX_ERROR_PLATFORM;
                              done(std::move(o));
                          }
                          return;
                      }
                      // Portals older than 0.9 return a handle of their own.
                      std::vector<Value> a;
                      if (reply.args(a) && !a.empty() && a[0].s != handle && !*finished) {
                          bus->remove_match(*state);
                          *state = bus->add_match("", a[0].s, "org.freedesktop.portal.Request", "Response", "",
                                                  on_response);
                      }
                  },
                  15000);
    });
}

// ---- file dialogs: the chain ----------------------------------------------------------

void file_dialog_with(std::shared_ptr<std::vector<std::string>> services, size_t index,
                      std::shared_ptr<FileDialogRequest> r, DialogDone done) {
    if (index >= services->size()) {
        done(unsupported_outcome());
        return;
    }
    const std::string service = services->at(index);
    auto next = [services, index, r, done]() { file_dialog_with(services, index + 1, r, done); };
    if (service == "portal") {
        portal_file_dialog(*r, done, next);
        return;
    }
    if ((service != "kdialog" && service != "zenity") || !executable_in_path(service)) {
        next();
        return;
    }
    std::vector<std::string> argv = service == "kdialog" ? kdialog_file_args(*r) : zenity_file_args(*r);
    run_helper(std::move(argv), [service, done, next](int code, std::string out) {
        if (code == 127) {
            next();
            return;
        }
        DialogOutcome o;
        o.backend = service;
        if (code == 0) {
            o.paths = split_lines(out);
            o.status = o.paths.empty() ? VX_ERROR_CANCELLED : VX_OK;
        } else if (code == 1) {
            o.status = VX_ERROR_CANCELLED;
        } else {
            o.status = VX_ERROR_PLATFORM;
        }
        done(std::move(o));
    });
}

// ---- message boxes ------------------------------------------------------------------------

void message_box_with(std::shared_ptr<std::vector<std::string>> services, size_t index,
                      std::shared_ptr<MessageBoxRequest> r, DialogDone done) {
    if (index >= services->size()) {
        done(unsupported_outcome());
        return;
    }
    const std::string service = services->at(index);
    auto next = [services, index, r, done]() { message_box_with(services, index + 1, r, done); };
    if ((service != "kdialog" && service != "zenity") || !executable_in_path(service)) {
        next();
        return;
    }
    const uint32_t buttons = r->buttons;
    std::string text = r->message;
    if (!r->detail.empty()) {
        text += "\n\n" + r->detail;
    }
    std::vector<std::string> a;
    a.push_back(service);
    if (service == "kdialog") {
        if (const unsigned long xid = parent_xid(r->parent_handle); xid != 0) {
            a.emplace_back("--attach");
            a.push_back(std::to_string(xid));
        }
        if (!r->title.empty()) {
            a.emplace_back("--title");
            a.push_back(r->title);
        }
        const bool warn = r->icon == VX_MESSAGE_WARNING || r->icon == VX_MESSAGE_ERROR;
        switch (buttons) {
        case VX_MESSAGE_BUTTONS_OK:
            a.emplace_back(r->icon == VX_MESSAGE_ERROR     ? "--error"
                           : r->icon == VX_MESSAGE_WARNING ? "--sorry"
                                                           : "--msgbox");
            a.push_back(text);
            break;
        case VX_MESSAGE_BUTTONS_OK_CANCEL:
            a.emplace_back(warn ? "--warningyesno" : "--yesno");
            a.push_back(text);
            a.emplace_back("--yes-label");
            a.emplace_back("OK");
            a.emplace_back("--no-label");
            a.emplace_back("Cancel");
            break;
        case VX_MESSAGE_BUTTONS_YES_NO:
            a.emplace_back(warn ? "--warningyesno" : "--yesno");
            a.push_back(text);
            break;
        default:
            a.emplace_back(warn ? "--warningyesnocancel" : "--yesnocancel");
            a.push_back(text);
            break;
        }
    } else {
        switch (buttons) {
        case VX_MESSAGE_BUTTONS_OK:
            a.emplace_back(r->icon == VX_MESSAGE_ERROR     ? "--error"
                           : r->icon == VX_MESSAGE_WARNING ? "--warning"
                                                           : "--info");
            break;
        case VX_MESSAGE_BUTTONS_OK_CANCEL:
            a.emplace_back("--question");
            a.emplace_back("--ok-label=OK");
            a.emplace_back("--cancel-label=Cancel");
            break;
        case VX_MESSAGE_BUTTONS_YES_NO:
            a.emplace_back("--question");
            a.emplace_back("--ok-label=Yes");
            a.emplace_back("--cancel-label=No");
            break;
        default:
            a.emplace_back("--question");
            a.emplace_back("--ok-label=Yes");
            a.emplace_back("--cancel-label=No");
            a.emplace_back("--extra-button=Cancel");
            break;
        }
        if (!r->title.empty()) {
            a.push_back("--title=" + r->title);
        }
        a.push_back("--text=" + text);
        a.emplace_back("--no-markup");
    }
    run_helper(std::move(a), [service, buttons, done, next](int code, std::string out) {
        if (code == 127) {
            next();
            return;
        }
        DialogOutcome o;
        o.backend = service;
        o.status = VX_OK;
        const std::vector<std::string> lines = split_lines(out);
        const bool extra_cancel = lines.size() == 1 && lines[0] == "Cancel";
        switch (buttons) {
        case VX_MESSAGE_BUTTONS_OK:
            o.button = VX_MESSAGE_BUTTON_OK;
            break;
        case VX_MESSAGE_BUTTONS_OK_CANCEL:
            o.button = code == 0 ? VX_MESSAGE_BUTTON_OK : VX_MESSAGE_BUTTON_CANCEL;
            break;
        case VX_MESSAGE_BUTTONS_YES_NO:
            o.button = code == 0 ? VX_MESSAGE_BUTTON_YES : VX_MESSAGE_BUTTON_NO;
            break;
        default:
            if (code == 0) {
                o.button = VX_MESSAGE_BUTTON_YES;
            } else if (service == "kdialog") {
                o.button = code == 1 ? VX_MESSAGE_BUTTON_NO : VX_MESSAGE_BUTTON_CANCEL;
            } else {
                // zenity: the extra button prints its label; closing the
                // window prints nothing (Escape = Cancel).
                o.button = extra_cancel || out.empty() ? VX_MESSAGE_BUTTON_CANCEL : VX_MESSAGE_BUTTON_NO;
                if (!extra_cancel && out.empty() && code == 1) {
                    // "No" also exits 1 with no output on zenity 3; zenity
                    // 4 prints nothing for Escape too. Prefer No, the
                    // button people press; Escape then also reads No.
                    o.button = VX_MESSAGE_BUTTON_NO;
                }
            }
            break;
        }
        if (code > 2 && code != 5) {
            o.status = VX_ERROR_PLATFORM;
            o.button = VX_MESSAGE_BUTTON_NONE;
        }
        done(std::move(o));
    });
}

// ---- tray: StatusNotifierItem + dbusmenu --------------------------------------------------

constexpr const char *kSniInterface = "org.kde.StatusNotifierItem";
constexpr const char *kMenuInterface = "com.canonical.dbusmenu";
constexpr const char *kWatcherName = "org.kde.StatusNotifierWatcher";

const char *kSniIntrospection =
    "<!DOCTYPE node PUBLIC \"-//freedesktop//DTD D-BUS Object Introspection 1.0//EN\" "
    "\"http://www.freedesktop.org/standards/dbus/1.0/introspect.dtd\">\n"
    "<node><interface name=\"org.kde.StatusNotifierItem\">"
    "<property name=\"Category\" type=\"s\" access=\"read\"/>"
    "<property name=\"Id\" type=\"s\" access=\"read\"/>"
    "<property name=\"Title\" type=\"s\" access=\"read\"/>"
    "<property name=\"Status\" type=\"s\" access=\"read\"/>"
    "<property name=\"WindowId\" type=\"i\" access=\"read\"/>"
    "<property name=\"IconThemePath\" type=\"s\" access=\"read\"/>"
    "<property name=\"ItemIsMenu\" type=\"b\" access=\"read\"/>"
    "<property name=\"Menu\" type=\"o\" access=\"read\"/>"
    "<property name=\"IconName\" type=\"s\" access=\"read\"/>"
    "<property name=\"IconPixmap\" type=\"a(iiay)\" access=\"read\"/>"
    "<property name=\"OverlayIconName\" type=\"s\" access=\"read\"/>"
    "<property name=\"OverlayIconPixmap\" type=\"a(iiay)\" access=\"read\"/>"
    "<property name=\"AttentionIconName\" type=\"s\" access=\"read\"/>"
    "<property name=\"AttentionIconPixmap\" type=\"a(iiay)\" access=\"read\"/>"
    "<property name=\"AttentionMovieName\" type=\"s\" access=\"read\"/>"
    "<property name=\"ToolTip\" type=\"(sa(iiay)ss)\" access=\"read\"/>"
    "<method name=\"ContextMenu\"><arg name=\"x\" type=\"i\" direction=\"in\"/>"
    "<arg name=\"y\" type=\"i\" direction=\"in\"/></method>"
    "<method name=\"Activate\"><arg name=\"x\" type=\"i\" direction=\"in\"/>"
    "<arg name=\"y\" type=\"i\" direction=\"in\"/></method>"
    "<method name=\"SecondaryActivate\"><arg name=\"x\" type=\"i\" direction=\"in\"/>"
    "<arg name=\"y\" type=\"i\" direction=\"in\"/></method>"
    "<method name=\"Scroll\"><arg name=\"delta\" type=\"i\" direction=\"in\"/>"
    "<arg name=\"orientation\" type=\"s\" direction=\"in\"/></method>"
    "<signal name=\"NewTitle\"/><signal name=\"NewIcon\"/><signal name=\"NewAttentionIcon\"/>"
    "<signal name=\"NewOverlayIcon\"/><signal name=\"NewToolTip\"/>"
    "<signal name=\"NewStatus\"><arg name=\"status\" type=\"s\"/></signal>"
    "</interface>"
    "<interface name=\"org.freedesktop.DBus.Properties\">"
    "<method name=\"Get\"><arg type=\"s\" direction=\"in\"/><arg type=\"s\" direction=\"in\"/>"
    "<arg type=\"v\" direction=\"out\"/></method>"
    "<method name=\"GetAll\"><arg type=\"s\" direction=\"in\"/><arg type=\"a{sv}\" direction=\"out\"/></method>"
    "</interface>"
    "<interface name=\"org.freedesktop.DBus.Introspectable\"><method name=\"Introspect\">"
    "<arg type=\"s\" direction=\"out\"/></method></interface></node>\n";

const char *kMenuIntrospection =
    "<!DOCTYPE node PUBLIC \"-//freedesktop//DTD D-BUS Object Introspection 1.0//EN\" "
    "\"http://www.freedesktop.org/standards/dbus/1.0/introspect.dtd\">\n"
    "<node><interface name=\"com.canonical.dbusmenu\">"
    "<property name=\"Version\" type=\"u\" access=\"read\"/>"
    "<property name=\"TextDirection\" type=\"s\" access=\"read\"/>"
    "<property name=\"Status\" type=\"s\" access=\"read\"/>"
    "<property name=\"IconThemePath\" type=\"as\" access=\"read\"/>"
    "<method name=\"GetLayout\"><arg type=\"i\" name=\"parentId\" direction=\"in\"/>"
    "<arg type=\"i\" name=\"recursionDepth\" direction=\"in\"/>"
    "<arg type=\"as\" name=\"propertyNames\" direction=\"in\"/>"
    "<arg type=\"u\" name=\"revision\" direction=\"out\"/>"
    "<arg type=\"(ia{sv}av)\" name=\"layout\" direction=\"out\"/></method>"
    "<method name=\"GetGroupProperties\"><arg type=\"ai\" name=\"ids\" direction=\"in\"/>"
    "<arg type=\"as\" name=\"propertyNames\" direction=\"in\"/>"
    "<arg type=\"a(ia{sv})\" name=\"properties\" direction=\"out\"/></method>"
    "<method name=\"GetProperty\"><arg type=\"i\" name=\"id\" direction=\"in\"/>"
    "<arg type=\"s\" name=\"name\" direction=\"in\"/><arg type=\"v\" name=\"value\" direction=\"out\"/></method>"
    "<method name=\"Event\"><arg type=\"i\" name=\"id\" direction=\"in\"/>"
    "<arg type=\"s\" name=\"eventId\" direction=\"in\"/><arg type=\"v\" name=\"data\" direction=\"in\"/>"
    "<arg type=\"u\" name=\"timestamp\" direction=\"in\"/></method>"
    "<method name=\"EventGroup\"><arg type=\"a(isvu)\" name=\"events\" direction=\"in\"/>"
    "<arg type=\"ai\" name=\"idErrors\" direction=\"out\"/></method>"
    "<method name=\"AboutToShow\"><arg type=\"i\" name=\"id\" direction=\"in\"/>"
    "<arg type=\"b\" name=\"needUpdate\" direction=\"out\"/></method>"
    "<method name=\"AboutToShowGroup\"><arg type=\"ai\" name=\"ids\" direction=\"in\"/>"
    "<arg type=\"ai\" name=\"updatesNeeded\" direction=\"out\"/>"
    "<arg type=\"ai\" name=\"idErrors\" direction=\"out\"/></method>"
    "<signal name=\"ItemsPropertiesUpdated\"><arg type=\"a(ia{sv})\" name=\"updatedProps\"/>"
    "<arg type=\"a(ias)\" name=\"removedProps\"/></signal>"
    "<signal name=\"LayoutUpdated\"><arg type=\"u\" name=\"revision\"/><arg type=\"i\" name=\"parent\"/></signal>"
    "<signal name=\"ItemActivationRequested\"><arg type=\"i\" name=\"id\"/><arg type=\"u\" name=\"timestamp\"/>"
    "</signal></interface>"
    "<interface name=\"org.freedesktop.DBus.Properties\">"
    "<method name=\"Get\"><arg type=\"s\" direction=\"in\"/><arg type=\"s\" direction=\"in\"/>"
    "<arg type=\"v\" direction=\"out\"/></method>"
    "<method name=\"GetAll\"><arg type=\"s\" direction=\"in\"/><arg type=\"a{sv}\" direction=\"out\"/></method>"
    "</interface>"
    "<interface name=\"org.freedesktop.DBus.Introspectable\"><method name=\"Introspect\">"
    "<arg type=\"s\" direction=\"out\"/></method></interface></node>\n";

// dbusmenu labels use '_' for access keys; "&File" -> "_File", "a_b" -> "a__b".
std::string dbusmenu_label(const std::string &label) {
    std::string out;
    for (size_t i = 0; i < label.size(); ++i) {
        const char c = label[i];
        if (c == '&') {
            if (i + 1 < label.size() && label[i + 1] == '&') {
                out.push_back('&');
                ++i;
            } else {
                out.push_back('_');
            }
        } else if (c == '_') {
            out += "__";
        } else {
            out.push_back(c);
        }
    }
    return out;
}

std::atomic<uint32_t> tray_instances{0};

// All of it lives on the bus thread.
struct SniState : std::enable_shared_from_this<SniState> {
    Bus *bus = nullptr;
    uint64_t serial = 0;
    uint32_t index = 0;
    std::string name;      // well-known name, owned when name_owned
    bool name_owned = false;
    std::string item_path; // StatusNotifierItem object
    std::string menu_path; // dbusmenu object
    IconData icon;
    std::string tooltip;
    std::vector<TrayItem> menu;
    uint32_t revision = 1;
    uint32_t watcher_match = 0;
    bool alive = true;

    void write_pixmaps(Writer &w) const {
        // a(iiay): ARGB32 in network byte order.
        const Writer::ArrayMark list = w.begin_array(8);
        if (!icon.rgba.empty()) {
            w.begin_struct();
            w.i32(icon.width);
            w.i32(icon.height);
            const Writer::ArrayMark bytes = w.begin_array(1);
            for (size_t i = 0; i + 3 < icon.rgba.size(); i += 4) {
                w.u8(icon.rgba[i + 3]);
                w.u8(icon.rgba[i + 0]);
                w.u8(icon.rgba[i + 1]);
                w.u8(icon.rgba[i + 2]);
            }
            w.end_array(bytes);
        }
        w.end_array(list);
    }

    std::string title() const { return tooltip.empty() ? app_info().display_name : tooltip; }

    // Writes the value of a property as a variant; false if unknown.
    bool write_sni_property(Writer &w, std::string_view prop) const {
        if (prop == "Category") {
            w.variant_str("ApplicationStatus");
        } else if (prop == "Id") {
            w.variant_str(app_info().id);
        } else if (prop == "Title") {
            w.variant_str(title());
        } else if (prop == "Status") {
            w.variant_str("Active");
        } else if (prop == "WindowId") {
            w.variant_i32(0);
        } else if (prop == "IconThemePath" || prop == "IconName" || prop == "OverlayIconName" ||
                   prop == "AttentionIconName" || prop == "AttentionMovieName") {
            w.variant_str("");
        } else if (prop == "ItemIsMenu") {
            w.variant_bool(false);
        } else if (prop == "Menu") {
            w.variant_path(menu.empty() ? std::string("/NO_DBUSMENU") : menu_path);
        } else if (prop == "IconPixmap") {
            w.variant("a(iiay)");
            write_pixmaps(w);
        } else if (prop == "OverlayIconPixmap" || prop == "AttentionIconPixmap") {
            w.variant("a(iiay)");
            const Writer::ArrayMark none = w.begin_array(8);
            w.end_array(none);
        } else if (prop == "ToolTip") {
            w.variant("(sa(iiay)ss)");
            w.begin_struct();
            w.str("");
            const Writer::ArrayMark none = w.begin_array(8);
            w.end_array(none);
            w.str(title());
            w.str("");
        } else {
            return false;
        }
        return true;
    }

    bool write_menu_property(Writer &w, std::string_view prop) const {
        if (prop == "Version") {
            w.variant_u32(3);
        } else if (prop == "TextDirection") {
            w.variant_str("ltr");
        } else if (prop == "Status") {
            w.variant_str("normal");
        } else if (prop == "IconThemePath") {
            w.variant("as");
            const Writer::ArrayMark none = w.begin_array(4);
            w.end_array(none);
        } else {
            return false;
        }
        return true;
    }

    const TrayItem *item(int32_t id) const {
        for (const TrayItem &i : menu) {
            if (static_cast<int32_t>(i.id) == id) {
                return &i;
            }
        }
        return nullptr;
    }

    bool has_children(uint32_t id) const {
        return std::any_of(menu.begin(), menu.end(), [id](const TrayItem &i) { return i.parent_id == id; });
    }

    // The properties item `id` has, in order.
    std::vector<const char *> item_property_names(int32_t id) const {
        if (id == 0) {
            return {"children-display"};
        }
        const TrayItem *i = item(id);
        if (i == nullptr) {
            return {};
        }
        if ((i->flags & VX_TRAY_ITEM_SEPARATOR) != 0U) {
            return {"type", "visible"};
        }
        std::vector<const char *> names = {"label", "enabled", "visible"};
        if ((i->flags & VX_TRAY_ITEM_CHECKABLE) != 0U) {
            names.push_back("toggle-type");
            names.push_back("toggle-state");
        }
        if (has_children(i->id)) {
            names.push_back("children-display");
        }
        return names;
    }

    // One item property as a variant; false if the item lacks it.
    bool write_item_property(Writer &w, int32_t id, std::string_view prop) const {
        const std::vector<const char *> names = item_property_names(id);
        if (std::none_of(names.begin(), names.end(), [prop](const char *n) { return prop == n; })) {
            return false;
        }
        const TrayItem *i = item(id);
        if (prop == "children-display") {
            w.variant_str("submenu");
        } else if (prop == "type") {
            w.variant_str("separator");
        } else if (prop == "visible") {
            w.variant_bool(true);
        } else if (prop == "label") {
            w.variant_str(dbusmenu_label(i->label));
        } else if (prop == "enabled") {
            w.variant_bool((i->flags & VX_TRAY_ITEM_DISABLED) == 0U);
        } else if (prop == "toggle-type") {
            w.variant_str("checkmark");
        } else if (prop == "toggle-state") {
            w.variant_i32((i->flags & VX_TRAY_ITEM_CHECKED) != 0U ? 1 : 0);
        } else {
            return false;
        }
        return true;
    }

    void write_item_props(Writer &w, int32_t id) const {
        const Writer::ArrayMark props = w.begin_array(8);
        for (const char *prop : item_property_names(id)) {
            dict_key(w, prop);
            write_item_property(w, id, prop);
        }
        w.end_array(props);
    }

    // (ia{sv}av)
    void write_layout(Writer &w, int32_t id, int32_t depth) const {
        w.begin_struct();
        w.i32(id);
        write_item_props(w, id);
        const Writer::ArrayMark children = w.begin_array(1);
        if (depth != 0) {
            for (const TrayItem &i : menu) {
                if (static_cast<int32_t>(i.parent_id) == id) {
                    w.variant("(ia{sv}av)");
                    write_layout(w, static_cast<int32_t>(i.id), depth < 0 ? -1 : depth - 1);
                }
            }
        }
        w.end_array(children);
    }

    void emit(const std::string &path, const char *iface, const char *member, const std::string &sig = "",
              std::string body = std::string()) {
        Message m = Message::signal(path, iface, member);
        m.signature = sig;
        m.body = std::move(body);
        bus->send(std::move(m));
    }

    bool on_properties(const Message &call, bool menu_object) {
        std::vector<Value> a;
        if (!call.args(a)) {
            return false;
        }
        if (call.member == "Get" && a.size() == 2) {
            Writer w;
            const bool known = menu_object ? write_menu_property(w, a[1].s) : write_sni_property(w, a[1].s);
            if (!known) {
                bus->reply_error(call, "org.freedesktop.DBus.Error.UnknownProperty", "unknown property");
                return true;
            }
            bus->reply(call, "v", std::move(w.bytes()));
            return true;
        }
        if (call.member == "GetAll") {
            Writer w;
            const Writer::ArrayMark all = w.begin_array(8);
            static const char *sni_props[] = {"Category",        "Id",           "Title",
                                              "Status",          "WindowId",     "IconThemePath",
                                              "ItemIsMenu",      "Menu",         "IconName",
                                              "IconPixmap",      "OverlayIconName", "OverlayIconPixmap",
                                              "AttentionIconName", "AttentionIconPixmap", "AttentionMovieName",
                                              "ToolTip"};
            static const char *menu_props[] = {"Version", "TextDirection", "Status", "IconThemePath"};
            if (menu_object) {
                for (const char *p : menu_props) {
                    dict_key(w, p);
                    write_menu_property(w, p);
                }
            } else {
                for (const char *p : sni_props) {
                    dict_key(w, p);
                    write_sni_property(w, p);
                }
            }
            w.end_array(all);
            bus->reply(call, "a{sv}", std::move(w.bytes()));
            return true;
        }
        if (call.member == "Set") {
            bus->reply_error(call, "org.freedesktop.DBus.Error.PropertyReadOnly", "read-only");
            return true;
        }
        return false;
    }

    bool on_item_call(const Message &call) {
        if (call.interface == "org.freedesktop.DBus.Properties") {
            return on_properties(call, false);
        }
        if (call.interface == "org.freedesktop.DBus.Introspectable" && call.member == "Introspect") {
            Writer w;
            w.str(kSniIntrospection);
            bus->reply(call, "s", std::move(w.bytes()));
            return true;
        }
        if (call.interface != kSniInterface && !call.interface.empty()) {
            return false;
        }
        std::vector<Value> a;
        call.args(a);
        const int32_t x = a.size() >= 2 ? a[0].as_i32() : 0;
        const int32_t y = a.size() >= 2 ? a[1].as_i32() : 0;
        if (call.member == "Activate") {
            tray_emit(serial, VX_TRAY_EVENT_ACTIVATE, 0, x, y);
        } else if (call.member == "SecondaryActivate") {
            tray_emit(serial, VX_TRAY_EVENT_SECONDARY, 0, x, y);
        } else if (call.member == "ContextMenu") {
            // Hosts show the dbusmenu themselves; this is only called when
            // there is none.
            tray_emit(serial, VX_TRAY_EVENT_SECONDARY, 0, x, y);
        } else if (call.member == "Scroll" || call.member == "ProvideXdgActivationToken") {
            // Nothing to do.
        } else {
            return false;
        }
        bus->reply(call, "", std::string());
        return true;
    }

    void menu_event(int32_t id, const std::string &event_id) {
        if (event_id != "clicked") {
            return;
        }
        const TrayItem *i = item(id);
        if (i != nullptr && (i->flags & (VX_TRAY_ITEM_DISABLED | VX_TRAY_ITEM_SEPARATOR)) == 0U &&
            !has_children(i->id)) {
            tray_emit(serial, VX_TRAY_EVENT_MENU_ITEM, i->id, 0, 0);
        }
    }

    bool on_menu_call(const Message &call) {
        if (call.interface == "org.freedesktop.DBus.Properties") {
            return on_properties(call, true);
        }
        if (call.interface == "org.freedesktop.DBus.Introspectable" && call.member == "Introspect") {
            Writer w;
            w.str(kMenuIntrospection);
            bus->reply(call, "s", std::move(w.bytes()));
            return true;
        }
        if (call.interface != kMenuInterface && !call.interface.empty()) {
            return false;
        }
        std::vector<Value> a;
        if (!call.args(a)) {
            return false;
        }
        if (call.member == "GetLayout" && a.size() >= 2) {
            const int32_t parent = a[0].as_i32();
            if (parent != 0 && item(parent) == nullptr) {
                bus->reply_error(call, "org.freedesktop.DBus.Error.InvalidArgs", "no such menu item");
                return true;
            }
            Writer w;
            w.u32(revision);
            write_layout(w, parent, a[1].as_i32());
            bus->reply(call, "u(ia{sv}av)", std::move(w.bytes()));
            return true;
        }
        if (call.member == "GetGroupProperties" && !a.empty()) {
            Writer w;
            const Writer::ArrayMark list = w.begin_array(8);
            for (const Value &id : a[0].items) {
                const int32_t i = id.as_i32();
                if (i != 0 && item(i) == nullptr) {
                    continue;
                }
                w.begin_struct();
                w.i32(i);
                write_item_props(w, i);
            }
            w.end_array(list);
            bus->reply(call, "a(ia{sv})", std::move(w.bytes()));
            return true;
        }
        if (call.member == "GetProperty" && a.size() >= 2) {
            Writer w;
            if (!write_item_property(w, a[0].as_i32(), a[1].s)) {
                bus->reply_error(call, "org.freedesktop.DBus.Error.InvalidArgs", "no such property");
                return true;
            }
            bus->reply(call, "v", std::move(w.bytes()));
            return true;
        }
        if (call.member == "Event" && a.size() >= 2) {
            menu_event(a[0].as_i32(), a[1].s);
            bus->reply(call, "", std::string());
            return true;
        }
        if (call.member == "EventGroup" && !a.empty()) {
            Writer w;
            const Writer::ArrayMark errors = w.begin_array(4);
            for (const Value &e : a[0].items) {
                if (e.items.size() >= 2) {
                    const int32_t id = e.items[0].as_i32();
                    if (item(id) == nullptr) {
                        w.i32(id);
                    } else {
                        menu_event(id, e.items[1].s);
                    }
                }
            }
            w.end_array(errors);
            bus->reply(call, "ai", std::move(w.bytes()));
            return true;
        }
        if (call.member == "AboutToShow") {
            Writer w;
            w.boolean(false);
            bus->reply(call, "b", std::move(w.bytes()));
            return true;
        }
        if (call.member == "AboutToShowGroup") {
            Writer w;
            const Writer::ArrayMark none = w.begin_array(4);
            w.end_array(none);
            const Writer::ArrayMark none2 = w.begin_array(4);
            w.end_array(none2);
            bus->reply(call, "aiai", std::move(w.bytes()));
            return true;
        }
        return false;
    }

    void register_with_watcher() {
        if (!alive) {
            return;
        }
        Message m = Message::call(kWatcherName, "/StatusNotifierWatcher", kWatcherName, "RegisterStatusNotifierItem");
        Writer w;
        // The first icon registers its well-known name (all hosts handle
        // that); further icons of the process register their object path,
        // which KDE, the GNOME AppIndicator extension and waybar accept.
        w.str(name_owned && item_path == "/StatusNotifierItem" ? name : item_path);
        m.signature = "s";
        m.body = std::move(w.bytes());
        std::weak_ptr<SniState> weak = shared_from_this();
        bus->call(std::move(m), [weak](const Message &reply) {
            auto self = weak.lock();
            if (!self || !self->alive) {
                return;
            }
            tray_set_status(self->serial, reply.is_error() ? VX_TRAY_STATUS_UNAVAILABLE : VX_TRAY_STATUS_VISIBLE);
        });
    }

    void start() {
        std::weak_ptr<SniState> weak = shared_from_this();
        bus->export_object(item_path, [weak](const Message &call) {
            auto self = weak.lock();
            return self && self->on_item_call(call);
        });
        bus->export_object(menu_path, [weak](const Message &call) {
            auto self = weak.lock();
            return self && self->on_menu_call(call);
        });
        // Register again whenever a watcher (re)starts; a watcher that goes
        // away hides the icon until the next one.
        watcher_match = bus->add_match("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                                       "NameOwnerChanged", kWatcherName, [weak](const Message &sig) {
                                           auto self = weak.lock();
                                           if (!self || !self->alive) {
                                               return;
                                           }
                                           std::vector<Value> a;
                                           if (!sig.args(a) || a.size() < 3) {
                                               return;
                                           }
                                           if (a[2].s.empty()) {
                                               tray_set_status(self->serial, VX_TRAY_STATUS_UNAVAILABLE);
                                           } else {
                                               self->register_with_watcher();
                                           }
                                       });
        if (item_path == "/StatusNotifierItem") {
            bus->request_name(name, [weak](bool owned) {
                auto self = weak.lock();
                if (!self || !self->alive) {
                    return;
                }
                self->name_owned = owned;
                self->register_with_watcher();
            });
        } else {
            register_with_watcher();
        }
    }

    void stop() {
        alive = false;
        bus->unexport_object(item_path);
        bus->unexport_object(menu_path);
        if (watcher_match != 0) {
            bus->remove_match(watcher_match);
        }
        if (name_owned) {
            bus->release_name(name);
        }
    }
};

class LinuxTray final : public TrayImpl {
  public:
    LinuxTray(Bus *bus, std::shared_ptr<SniState> state) : bus_(bus), state_(std::move(state)) {}
    ~LinuxTray() override {
        auto state = state_;
        bus_->run([state] { state->stop(); });
    }

    vx_result set_icon(const IconData &icon) override {
        auto state = state_;
        bus_->run([state, icon] {
            state->icon = icon;
            state->emit(state->item_path, kSniInterface, "NewIcon");
        });
        return VX_OK;
    }

    vx_result set_tooltip(const std::string &tooltip) override {
        auto state = state_;
        bus_->run([state, tooltip] {
            state->tooltip = tooltip;
            state->emit(state->item_path, kSniInterface, "NewToolTip");
            state->emit(state->item_path, kSniInterface, "NewTitle");
        });
        return VX_OK;
    }

    vx_result set_menu(const std::vector<TrayItem> &items) override {
        auto state = state_;
        bus_->run([state, items] {
            const bool had_menu = !state->menu.empty();
            state->menu = items;
            ++state->revision;
            Writer w;
            w.u32(state->revision);
            w.i32(0);
            state->emit(state->menu_path, kMenuInterface, "LayoutUpdated", "ui", std::move(w.bytes()));
            if (had_menu != !items.empty()) {
                // The Menu property changed between a path and /NO_DBUSMENU.
                Writer changed;
                changed.str(kSniInterface);
                const Writer::ArrayMark props = changed.begin_array(8);
                dict_key(changed, "Menu");
                state->write_sni_property(changed, "Menu");
                changed.end_array(props);
                const Writer::ArrayMark invalid = changed.begin_array(4);
                changed.end_array(invalid);
                state->emit(state->item_path, "org.freedesktop.DBus.Properties", "PropertiesChanged", "sa{sv}as",
                            std::move(changed.bytes()));
            }
        });
        return VX_OK;
    }

    vx_result set_item_flags(uint32_t id, uint32_t flags) override {
        auto state = state_;
        bus_->run([state, id, flags] {
            for (TrayItem &i : state->menu) {
                if (i.id == id) {
                    i.flags = flags;
                }
            }
            Writer w;
            const Writer::ArrayMark updated = w.begin_array(8);
            w.begin_struct();
            w.i32(static_cast<int32_t>(id));
            state->write_item_props(w, static_cast<int32_t>(id));
            w.end_array(updated);
            const Writer::ArrayMark removed = w.begin_array(8);
            w.end_array(removed);
            state->emit(state->menu_path, kMenuInterface, "ItemsPropertiesUpdated", "a(ia{sv})a(ias)",
                        std::move(w.bytes()));
        });
        return VX_OK;
    }

    vx_result simulate(uint32_t type, uint32_t item_id) override {
        // Call our own objects through the bus, exactly as a host does.
        auto state = state_;
        Bus *bus = bus_;
        bus_->run([bus, state, type, item_id] {
            Message m;
            Writer w;
            if (type == VX_TRAY_EVENT_MENU_ITEM) {
                m = Message::call(bus->unique_name(), state->menu_path, kMenuInterface, "Event");
                w.i32(static_cast<int32_t>(item_id));
                w.str("clicked");
                w.variant_i32(0);
                w.u32(0);
                m.signature = "isvu";
            } else {
                m = Message::call(bus->unique_name(), state->item_path, kSniInterface,
                                  type == VX_TRAY_EVENT_ACTIVATE ? "Activate" : "SecondaryActivate");
                w.i32(0);
                w.i32(0);
                m.signature = "ii";
            }
            m.body = std::move(w.bytes());
            bus->call(std::move(m), [](const Message &) {});
        });
        return VX_OK;
    }

  private:
    Bus *bus_;
    std::shared_ptr<SniState> state_;
};

// ---- notifications --------------------------------------------------------------------

// Bus thread only.
struct NotifyState {
    bool subscribed = false;
    std::map<uint32_t, uint32_t> ours_to_server;
    std::map<uint32_t, uint32_t> server_to_ours;
    std::set<uint32_t> close_requested; // before the server id was known
};

NotifyState &notify_state() {
    static NotifyState s;
    return s;
}

void close_on_server(Bus *bus, uint32_t server_id) {
    Message m = Message::call("org.freedesktop.Notifications", "/org/freedesktop/Notifications",
                              "org.freedesktop.Notifications", "CloseNotification");
    Writer w;
    w.u32(server_id);
    m.signature = "u";
    m.body = std::move(w.bytes());
    bus->call(std::move(m), [](const Message &) {});
}

void subscribe_notifications(Bus *bus) {
    NotifyState &st = notify_state();
    if (st.subscribed) {
        return;
    }
    st.subscribed = true;
    bus->add_match("org.freedesktop.Notifications", "/org/freedesktop/Notifications", "org.freedesktop.Notifications",
                   "ActionInvoked", "", [](const Message &sig) {
                       std::vector<Value> a;
                       if (!sig.args(a) || a.size() < 2) {
                           return;
                       }
                       NotifyState &s = notify_state();
                       auto it = s.server_to_ours.find(a[0].as_u32());
                       if (it == s.server_to_ours.end()) {
                           return;
                       }
                       const std::string &key = a[1].s;
                       if (key == "default") {
                           notification_emit(it->second, VX_NOTIFICATION_EVENT_ACTIVATED, 0);
                       } else if (key.size() == 2 && key[0] == 'a' && key[1] >= '0' && key[1] <= '2') {
                           notification_emit(it->second, VX_NOTIFICATION_EVENT_ACTION,
                                             static_cast<uint32_t>(key[1] - '0'));
                       }
                   });
    bus->add_match("org.freedesktop.Notifications", "/org/freedesktop/Notifications", "org.freedesktop.Notifications",
                   "NotificationClosed", "", [](const Message &sig) {
                       std::vector<Value> a;
                       if (!sig.args(a) || a.empty()) {
                           return;
                       }
                       NotifyState &s = notify_state();
                       auto it = s.server_to_ours.find(a[0].as_u32());
                       if (it == s.server_to_ours.end()) {
                           return;
                       }
                       const uint32_t ours = it->second;
                       s.ours_to_server.erase(ours);
                       s.server_to_ours.erase(it);
                       notification_emit(ours, VX_NOTIFICATION_EVENT_DISMISSED, 0);
                   });
}

} // namespace

// ---- platform entry points ----------------------------------------------------------

vx_result platform_file_dialog(FileDialogRequest request, DialogDone done) {
    auto services = std::make_shared<std::vector<std::string>>(dialog_services(false));
    file_dialog_with(services, 0, std::make_shared<FileDialogRequest>(std::move(request)), std::move(done));
    return VX_OK;
}

vx_result platform_message_box(MessageBoxRequest request, DialogDone done) {
    auto services = std::make_shared<std::vector<std::string>>(dialog_services(true));
    message_box_with(services, 0, std::make_shared<MessageBoxRequest>(std::move(request)), std::move(done));
    return VX_OK;
}

void platform_dialog_parent(vx_window *parent, bool dialog_open) {
    // Portals and helpers are modal to the parent themselves.
    (void)parent;
    (void)dialog_open;
}

std::unique_ptr<TrayImpl> platform_tray_create(uint64_t serial, const IconData &icon, const std::string &tooltip,
                                               vx_result *out_result) {
    Bus *bus = Bus::session();
    if (bus == nullptr) {
        *out_result = VX_ERROR_UNSUPPORTED; // no session bus: no tray hosts either
        return nullptr;
    }
    auto state = std::make_shared<SniState>();
    state->bus = bus;
    state->serial = serial;
    state->index = ++tray_instances;
    state->icon = icon;
    state->tooltip = tooltip;
    state->name = "org.kde.StatusNotifierItem-" + std::to_string(getpid()) + "-" + std::to_string(state->index);
    if (state->index == 1) {
        state->item_path = "/StatusNotifierItem";
        state->menu_path = "/MenuBar";
    } else {
        state->item_path = "/StatusNotifierItem_" + std::to_string(state->index);
        state->menu_path = "/MenuBar_" + std::to_string(state->index);
    }
    bus->run([state] { state->start(); });
    *out_result = VX_OK;
    return std::make_unique<LinuxTray>(bus, state);
}

vx_result platform_notification_show(const NotificationRequest &request) {
    Bus *bus = Bus::session();
    if (bus == nullptr) {
        notification_emit(request.id, VX_NOTIFICATION_EVENT_FAILED, 0);
        return VX_OK;
    }
    const AppInfo info = app_info();
    bus->run([bus, request, info] {
        subscribe_notifications(bus);
        Message m = Message::call("org.freedesktop.Notifications", "/org/freedesktop/Notifications",
                                  "org.freedesktop.Notifications", "Notify");
        Writer w;
        w.str(info.display_name);
        w.u32(0);  // replaces_id
        w.str(""); // app_icon
        w.str(request.title);
        w.str(request.body);
        const Writer::ArrayMark actions = w.begin_array(4);
        w.str("default");
        w.str(""); // clicking the notification
        for (size_t i = 0; i < request.actions.size(); ++i) {
            w.str("a" + std::to_string(i));
            w.str(strip_access_keys(request.actions[i]));
        }
        w.end_array(actions);
        const Writer::ArrayMark hints = w.begin_array(8);
        dict_key(w, "urgency");
        w.variant("y");
        w.u8(static_cast<uint8_t>(request.urgency));
        dict_key(w, "desktop-entry");
        w.variant_str(info.id);
        if (!request.icon.rgba.empty()) {
            dict_key(w, "image-data");
            w.variant("(iiibiiay)");
            w.begin_struct();
            w.i32(request.icon.width);
            w.i32(request.icon.height);
            w.i32(request.icon.width * 4);
            w.boolean(true);
            w.i32(8);
            w.i32(4);
            const Writer::ArrayMark bytes = w.begin_array(1);
            for (const uint8_t b : request.icon.rgba) {
                w.u8(b);
            }
            w.end_array(bytes);
        }
        w.end_array(hints);
        w.i32(request.urgency == VX_NOTIFICATION_CRITICAL ? 0 : -1); // 0 = never expires
        m.signature = "susssasa{sv}i";
        m.body = std::move(w.bytes());
        const uint32_t ours = request.id;
        bus->call(std::move(m), [bus, ours](const Message &reply) {
            std::vector<Value> a;
            if (reply.is_error() || !reply.args(a) || a.empty()) {
                notification_emit(ours, VX_NOTIFICATION_EVENT_FAILED, 0);
                return;
            }
            NotifyState &s = notify_state();
            const uint32_t server = a[0].as_u32();
            s.ours_to_server[ours] = server;
            s.server_to_ours[server] = ours;
            if (s.close_requested.erase(ours) > 0) {
                close_on_server(bus, server);
            }
        });
    });
    return VX_OK;
}

vx_result platform_notification_close(uint32_t id) {
    Bus *bus = Bus::session();
    if (bus == nullptr) {
        notification_emit(id, VX_NOTIFICATION_EVENT_DISMISSED, 0);
        return VX_OK;
    }
    bus->run([bus, id] {
        NotifyState &s = notify_state();
        auto it = s.ours_to_server.find(id);
        if (it == s.ours_to_server.end()) {
            s.close_requested.insert(id);
            return;
        }
        close_on_server(bus, it->second);
    });
    return VX_OK;
}

} // namespace vexel::window::desktop

#elif !defined(_WIN32)

// Neither Windows nor Linux: no desktop services.
namespace vexel::window::desktop {

vx_result platform_file_dialog(FileDialogRequest, DialogDone done) {
    DialogOutcome o;
    o.status = VX_ERROR_UNSUPPORTED;
    done(std::move(o));
    return VX_OK;
}

vx_result platform_message_box(MessageBoxRequest, DialogDone done) {
    DialogOutcome o;
    o.status = VX_ERROR_UNSUPPORTED;
    done(std::move(o));
    return VX_OK;
}

void platform_dialog_parent(vx_window *, bool) {}

std::unique_ptr<TrayImpl> platform_tray_create(uint64_t, const IconData &, const std::string &, vx_result *out) {
    *out = VX_ERROR_UNSUPPORTED;
    return nullptr;
}

vx_result platform_notification_show(const NotificationRequest &request) {
    notification_emit(request.id, VX_NOTIFICATION_EVENT_FAILED, 0);
    return VX_OK;
}

vx_result platform_notification_close(uint32_t id) {
    notification_emit(id, VX_NOTIFICATION_EVENT_DISMISSED, 0);
    return VX_OK;
}

} // namespace vexel::window::desktop

#endif
