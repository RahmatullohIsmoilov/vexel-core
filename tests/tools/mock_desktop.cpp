// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The VexelUI Authors
//
// Test helper (Linux): fake desktop services on the session bus, so the
// D-Bus paths of vexel/desktop.h run end to end in CI without a desktop.
//
//   org.freedesktop.portal.Desktop    FileChooser.OpenFile / SaveFile: the
//                                     Request.Response signal on the
//                                     predicted handle. Title "cancel"
//                                     answers "cancelled".
//   org.kde.StatusNotifierWatcher     RegisterStatusNotifierItem, and then
//                                     acts as the tray host: reads the item's
//                                     Menu property, calls Activate(11, 22)
//                                     and clicks the dbusmenu item labeled
//                                     "Mock Click" (only for the first item).
//   org.freedesktop.Notifications     Notify: summary "click" is clicked,
//                                     "button" presses action a1, "expire"
//                                     times out; CloseNotification closes.
//
// It speaks the protocol with vexel-window's own D-Bus client (a private
// header; this helper links the static library). Prints "ready" once it
// owns all three names, and a line per call it served.

#include "dbus.hpp"

#include <cstdio>
#include <string>
#include <thread>
#include <unistd.h>

using namespace vexel::window::dbus;

namespace {

Bus *bus = nullptr;
int names_owned = 0;
uint32_t next_notification = 7;
bool host_clicked = false;

void log(const std::string &line) {
    std::printf("%s\n", line.c_str());
    std::fflush(stdout);
}

void dict_key(Writer &w, std::string_view key) {
    w.dict_entry_begin();
    w.str(key);
}

std::string sender_path(const std::string &unique) {
    std::string out;
    for (const char c : unique.substr(unique.empty() || unique[0] != ':' ? 0 : 1)) {
        out.push_back(c == '.' ? '_' : c);
    }
    return out;
}

// ---- portal ----------------------------------------------------------------

bool on_portal(const Message &call) {
    if (call.interface != "org.freedesktop.portal.FileChooser") {
        return false;
    }
    std::vector<Value> a;
    if (!call.args(a) || a.size() < 3) {
        bus->reply_error(call, "org.freedesktop.DBus.Error.InvalidArgs", "bad args");
        return true;
    }
    const std::string title = a[1].s;
    const Value *token = a[2].find("handle_token");
    const std::string handle = "/org/freedesktop/portal/desktop/request/" + sender_path(call.sender) + "/" +
                               (token != nullptr ? token->as_str() : std::string("t"));
    Writer r;
    r.path(handle);
    bus->reply(call, "o", std::move(r.bytes()));
    log("portal " + call.member + " " + title);

    Message sig = Message::signal(handle, "org.freedesktop.portal.Request", "Response");
    sig.destination = call.sender;
    Writer w;
    if (title == "cancel") {
        w.u32(1);
        const Writer::ArrayMark none = w.begin_array(8);
        w.end_array(none);
    } else {
        w.u32(0);
        const Writer::ArrayMark res = w.begin_array(8);
        dict_key(w, "uris");
        w.variant("as");
        const Writer::ArrayMark uris = w.begin_array(4);
        if (call.member == "SaveFile") {
            const Value *name = a[2].find("current_name");
            w.str("file:///tmp/" + (name != nullptr ? name->as_str() : std::string("unnamed")));
        } else {
            w.str("file:///tmp/vexel%20mock/picked.txt");
            const Value *multiple = a[2].find("multiple");
            if (multiple != nullptr && multiple->as_bool()) {
                w.str("file:///tmp/vexel%20mock/second%C3%A9.txt");
            }
        }
        w.end_array(uris);
        // Pick the second filter when there is one, to show the choice comes back.
        const Value *filters = a[2].find("filters");
        if (filters != nullptr && filters->type == 'a' && !filters->items.empty()) {
            const Value &f = filters->items[filters->items.size() > 1 ? 1 : 0];
            dict_key(w, "current_filter");
            w.variant("(sa(us))");
            w.begin_struct();
            w.str(f.items[0].s);
            const Writer::ArrayMark pats = w.begin_array(8);
            for (const Value &p : f.items[1].items) {
                w.begin_struct();
                w.u32(p.items[0].as_u32());
                w.str(p.items[1].s);
            }
            w.end_array(pats);
        }
        w.end_array(res);
    }
    sig.signature = "ua{sv}";
    sig.body = std::move(w.bytes());
    bus->send(std::move(sig));
    return true;
}

// ---- tray host ------------------------------------------------------------------

void click_menu(const std::string &owner, const std::string &menu_path) {
    Message m = Message::call(owner, menu_path, "com.canonical.dbusmenu", "GetLayout");
    Writer w;
    w.i32(0);
    w.i32(-1);
    const Writer::ArrayMark props = w.begin_array(4);
    w.end_array(props);
    m.signature = "iias";
    m.body = std::move(w.bytes());
    bus->call(std::move(m), [owner, menu_path](const Message &reply) {
        std::vector<Value> a;
        if (reply.is_error() || !reply.args(a) || a.size() < 2) {
            log("host GetLayout failed");
            return;
        }
        // (ia{sv}av): look for the item labeled "Mock Click".
        int32_t found = -1;
        std::vector<const Value *> stack{&a[1]};
        while (!stack.empty()) {
            const Value *node = stack.back();
            stack.pop_back();
            if (node->type != '(' || node->items.size() < 3) {
                continue;
            }
            const Value *label = node->items[1].find("label");
            if (label != nullptr && label->as_str() == "Mock Click") {
                found = node->items[0].as_i32();
            }
            for (const Value &c : node->items[2].items) {
                stack.push_back(&c.plain());
            }
        }
        log("host layout item " + std::to_string(found));
        if (found < 0) {
            return;
        }
        Message ev = Message::call(owner, menu_path, "com.canonical.dbusmenu", "Event");
        Writer w2;
        w2.i32(found);
        w2.str("clicked");
        w2.variant_i32(0);
        w2.u32(0);
        ev.signature = "isvu";
        ev.body = std::move(w2.bytes());
        bus->call(std::move(ev), [](const Message &) {});
    });
}

void act_as_host(const std::string &owner, const std::string &item_path) {
    Message act = Message::call(owner, item_path, "org.kde.StatusNotifierItem", "Activate");
    Writer w;
    w.i32(11);
    w.i32(22);
    act.signature = "ii";
    act.body = std::move(w.bytes());
    bus->call(std::move(act), [](const Message &r) { log(r.is_error() ? "host Activate failed" : "host Activate"); });

    Message get = Message::call(owner, item_path, "org.freedesktop.DBus.Properties", "Get");
    Writer g;
    g.str("org.kde.StatusNotifierItem");
    g.str("Menu");
    get.signature = "ss";
    get.body = std::move(g.bytes());
    bus->call(std::move(get), [owner](const Message &reply) {
        std::vector<Value> a;
        if (reply.is_error() || !reply.args(a) || a.empty()) {
            log("host Menu failed");
            return;
        }
        click_menu(owner, a[0].plain().s);
    });
}

bool on_watcher(const Message &call) {
    if (call.interface == "org.freedesktop.DBus.Properties" && call.member == "Get") {
        std::vector<Value> a;
        call.args(a);
        Writer w;
        if (a.size() >= 2 && a[1].s == "IsStatusNotifierHostRegistered") {
            w.variant_bool(true);
        } else if (a.size() >= 2 && a[1].s == "ProtocolVersion") {
            w.variant_i32(0);
        } else {
            w.variant("as");
            const Writer::ArrayMark m = w.begin_array(4);
            w.end_array(m);
        }
        bus->reply(call, "v", std::move(w.bytes()));
        return true;
    }
    if (call.member != "RegisterStatusNotifierItem") {
        return false;
    }
    std::vector<Value> a;
    call.args(a);
    const std::string service = a.empty() ? std::string() : a[0].s;
    bus->reply(call, "", std::string());
    log("watcher register " + service);
    Message sig = Message::signal("/StatusNotifierWatcher", "org.kde.StatusNotifierWatcher",
                                  "StatusNotifierItemRegistered");
    Writer w;
    w.str(service);
    sig.signature = "s";
    sig.body = std::move(w.bytes());
    bus->send(std::move(sig));
    if (!host_clicked) {
        host_clicked = true;
        const bool is_path = !service.empty() && service[0] == '/';
        act_as_host(is_path ? call.sender : service, is_path ? service : std::string("/StatusNotifierItem"));
    }
    return true;
}

// ---- notifications ------------------------------------------------------------------

void notification_signal(const std::string &to, const char *member, uint32_t id, const std::string &arg,
                         uint32_t reason) {
    Message sig = Message::signal("/org/freedesktop/Notifications", "org.freedesktop.Notifications", member);
    sig.destination = to;
    Writer w;
    w.u32(id);
    if (std::string(member) == "ActionInvoked") {
        w.str(arg);
        sig.signature = "us";
    } else {
        w.u32(reason);
        sig.signature = "uu";
    }
    sig.body = std::move(w.bytes());
    bus->send(std::move(sig));
}

bool on_notifications(const Message &call) {
    std::vector<Value> a;
    call.args(a);
    if (call.member == "GetCapabilities") {
        Writer w;
        const Writer::ArrayMark m = w.begin_array(4);
        w.str("body");
        w.str("actions");
        w.end_array(m);
        bus->reply(call, "as", std::move(w.bytes()));
        return true;
    }
    if (call.member == "GetServerInformation") {
        Writer w;
        w.str("mock");
        w.str("vexel");
        w.str("1");
        w.str("1.2");
        bus->reply(call, "ssss", std::move(w.bytes()));
        return true;
    }
    if (call.member == "CloseNotification" && !a.empty()) {
        bus->reply(call, "", std::string());
        log("notify close " + std::to_string(a[0].as_u32()));
        notification_signal(call.sender, "NotificationClosed", a[0].as_u32(), "", 3);
        return true;
    }
    if (call.member != "Notify" || a.size() < 8) {
        return false;
    }
    const uint32_t id = next_notification++;
    Writer w;
    w.u32(id);
    bus->reply(call, "u", std::move(w.bytes()));
    const std::string summary = a[3].s;
    const Value *entry = a[6].find("desktop-entry");
    log("notify " + std::to_string(id) + " " + a[0].s + " " + summary + " actions=" +
        std::to_string(a[5].items.size() / 2) + " entry=" + (entry != nullptr ? entry->as_str() : ""));
    if (summary == "click") {
        notification_signal(call.sender, "ActionInvoked", id, "default", 0);
        notification_signal(call.sender, "NotificationClosed", id, "", 2);
    } else if (summary == "button") {
        notification_signal(call.sender, "ActionInvoked", id, "a1", 0);
        notification_signal(call.sender, "NotificationClosed", id, "", 2);
    } else if (summary == "expire") {
        notification_signal(call.sender, "NotificationClosed", id, "", 1);
    }
    return true;
}

void own(const std::string &name) {
    bus->request_name(name, [name](bool ok) {
        if (!ok) {
            log("could not own " + name);
            return;
        }
        if (++names_owned == 3) {
            log("ready");
        }
    });
}

} // namespace

int main() {
    bus = Bus::session();
    if (bus == nullptr) {
        std::fprintf(stderr, "mock_desktop: no session bus\n");
        return 1;
    }
    bus->run([] {
        bus->export_object("/org/freedesktop/portal/desktop", on_portal);
        bus->export_object("/StatusNotifierWatcher", on_watcher);
        bus->export_object("/org/freedesktop/Notifications", on_notifications);
        own("org.freedesktop.portal.Desktop");
        own("org.kde.StatusNotifierWatcher");
        own("org.freedesktop.Notifications");
    });
    // Until the test closes our stdin (or kills us).
    char c = 0;
    while (read(STDIN_FILENO, &c, 1) > 0) {
    }
    return 0;
}
