// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The VexelUI Authors
//
// Phase 5, Layer 2 (vexel-ui) on the headless backend, public headers only:
//
//   - several windows per app, owned windows, window bookkeeping;
//   - vx_widget_reparent across windows (state, connections, focus and the
//     accessibility subtree move with the widget);
//   - pop-out windows: vx_widget_pop_out / vx_widget_dock / the close
//     button docks, ON_DOCK both ways;
//   - widget drag and drop with the pointer (inside a window, and out of it
//     as an OS drag that another window of the app takes), the drop-target
//     highlight, and the keyboard alternative (Ctrl+Shift+D, Tab, Enter,
//     Escape);
//   - drops from the OS (files) routed to the widget under the pointer;
//   - the built-in dialogs (VEXEL_DIALOG_BACKEND=builtin) driven by keys,
//     with the parent window blocked meanwhile;
//   - vx_app_run returning when the last window closes, and not when told
//     not to.

#include "vx_test.hpp"

#include <vexel/vexel.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

// ---- helpers -------------------------------------------------------------------------

vx_event make(uint32_t type) {
    vx_event e{};
    e.struct_size = sizeof(e);
    e.type = type;
    return e;
}

void update_all(vx_app *app) {
    vx_poll_events();
    for (size_t i = 0; i < vx_app_window_count(app); ++i) {
        vx_ui_window_update(vx_app_window_at(app, i));
    }
}

void key(vx_ui_window *w, uint32_t keycode, uint32_t mods = 0) {
    vx_event e = make(VX_EVENT_KEY);
    e.data.key.keycode = keycode;
    e.data.key.pressed = true;
    e.data.key.modifiers = mods;
    vx_ui_window_dispatch_event(w, &e);
    e.data.key.pressed = false;
    vx_ui_window_dispatch_event(w, &e);
    vx_ui_window_update(w);
}

void type_text(vx_ui_window *w, const char *s) {
    vx_event e = make(VX_EVENT_TEXT_INPUT);
    std::snprintf(e.data.text.utf8, sizeof(e.data.text.utf8), "%s", s);
    vx_ui_window_dispatch_event(w, &e);
    vx_ui_window_update(w);
}

vx_point center(vx_widget *widget) {
    vx_rect f{};
    vx_widget_get_frame(widget, &f);
    return vx_point{f.x + f.width * 0.5f, f.y + f.height * 0.5f};
}

void mouse_move(vx_ui_window *w, vx_point p) {
    vx_event m = make(VX_EVENT_MOUSE_MOVE);
    m.data.mouse.position = p;
    vx_ui_window_dispatch_event(w, &m);
}

void mouse_button(vx_ui_window *w, vx_point p, bool pressed) {
    vx_event b = make(VX_EVENT_MOUSE_BUTTON);
    b.data.mouse.position = p;
    b.data.mouse.button = VX_MOUSE_LEFT;
    b.data.mouse.pressed = pressed;
    b.data.mouse.clicks = 1;
    vx_ui_window_dispatch_event(w, &b);
}

void click(vx_ui_window *w, vx_point p) {
    mouse_move(w, p);
    mouse_button(w, p, true);
    mouse_button(w, p, false);
    vx_ui_window_update(w);
}

vx_widget *create(vx_widget *parent, uint32_t kind, const char *text = nullptr) {
    vx_widget *w = nullptr;
    VX_CHECK_EQ(vx_widget_create(parent, kind, &w), VX_OK);
    if (w != nullptr && text != nullptr) {
        vx_widget_set_text(w, text);
    }
    return w;
}

vx_ui_window *make_window(vx_app *app, const char *title) {
    vx_ui_window_desc wd{};
    wd.struct_size = sizeof(wd);
    wd.title = title;
    wd.width = 480;
    wd.height = 360;
    wd.chrome = VX_CHROME_APP_DEFAULT;
    vx_ui_window *w = nullptr;
    VX_CHECK_EQ(vx_ui_window_create(app, &wd, &w), VX_OK);
    return w;
}

vx_app *make_app() {
    vx_app_desc ad{};
    ad.struct_size = sizeof(ad);
    ad.name = "test_desktop_ui";
    ad.chrome = VX_CHROME_WIN11;
    vx_app *app = nullptr;
    VX_CHECK_EQ(vx_app_create(&ad, &app), VX_OK);
    return app;
}

struct Signals {
    int activate = 0;
    int dock = 0;
};

void on_signal(vx_widget *, uint32_t signal, void *userdata) {
    auto *s = static_cast<Signals *>(userdata);
    if (signal == VX_WIDGET_ON_ACTIVATE) {
        ++s->activate;
    } else if (signal == VX_WIDGET_ON_DOCK) {
        ++s->dock;
    }
}

bool in_a11y_tree(vx_ui_window *w, vx_widget *widget) {
    vx_a11y_node *node = vx_widget_a11y_node(widget);
    if (node == nullptr) {
        return false;
    }
    vx_a11y_node *top = node;
    while (vx_a11y_node_parent(top) != nullptr) {
        top = vx_a11y_node_parent(top);
    }
    return top == vx_a11y_tree_root(vx_ui_window_a11y_tree(w));
}

// ---- windows, reparenting, pop-outs -------------------------------------------------

void test_windows_and_reparent() {
    vx_app *app = make_app();
    vx_ui_window *w1 = make_window(app, "One");
    vx_ui_window *w2 = make_window(app, "Two");
    VX_CHECK_EQ(vx_app_window_count(app), 2U);
    VX_CHECK(vx_app_window_at(app, 0) == w1 && vx_app_window_at(app, 1) == w2);
    VX_CHECK(vx_app_window_at(app, 2) == nullptr);

    VX_CHECK_EQ(vx_ui_window_set_owner(w2, w1), VX_OK);
    VX_CHECK(vx_ui_window_get_owner(w2) == w1);
    VX_CHECK(vx_window_get_owner(vx_ui_window_native(w2)) == vx_ui_window_native(w1));
    VX_CHECK_EQ(vx_ui_window_set_owner(w1, w2), VX_ERROR_INVALID_ARGUMENT); // a cycle
    VX_CHECK_EQ(vx_ui_window_set_owner(w2, nullptr), VX_OK);
    VX_CHECK(vx_ui_window_get_owner(w2) == nullptr);

    vx_widget *panel = create(vx_ui_window_root(w1), VX_WIDGET_COLUMN);
    vx_widget_set_accessible_label(panel, "Inspector");
    vx_widget *button = create(panel, VX_WIDGET_BUTTON, "Apply");
    vx_widget *input = create(panel, VX_WIDGET_TEXT_INPUT, "kept");
    Signals sig;
    VX_CHECK_EQ(vx_widget_connect(button, VX_WIDGET_ON_ACTIVATE, on_signal, &sig, nullptr), VX_OK);
    update_all(app);
    VX_CHECK(vx_widget_window(panel) == w1);
    VX_CHECK(in_a11y_tree(w1, button));
    VX_CHECK_EQ(vx_widget_focus(input), VX_OK);
    const size_t nodes1 = vx_a11y_tree_node_count(vx_ui_window_a11y_tree(w1));

    // Invalid moves.
    VX_CHECK_EQ(vx_widget_reparent(panel, button, SIZE_MAX), VX_ERROR_INVALID_ARGUMENT); // into itself
    VX_CHECK_EQ(vx_widget_reparent(vx_ui_window_root(w1), vx_ui_window_root(w2), 0), VX_ERROR_INVALID_ARGUMENT);
    VX_CHECK_EQ(vx_widget_reparent(nullptr, panel, 0), VX_ERROR_INVALID_ARGUMENT);

    // Move the subtree to the other window.
    VX_CHECK_EQ(vx_widget_reparent(panel, vx_ui_window_root(w2), SIZE_MAX), VX_OK);
    update_all(app);
    VX_CHECK(vx_widget_window(panel) == w2 && vx_widget_window(button) == w2 && vx_widget_window(input) == w2);
    VX_CHECK(in_a11y_tree(w2, button) && in_a11y_tree(w2, input));
    VX_CHECK(!in_a11y_tree(w1, button));
    VX_CHECK(vx_a11y_tree_node_count(vx_ui_window_a11y_tree(w1)) + 3U == nodes1);
    char text[64] = {};
    vx_widget_get_text(input, text, sizeof(text));
    VX_CHECK_EQ(std::string(text), std::string("kept"));
    VX_CHECK(vx_ui_window_get_focus(w2) == input);  // focus followed
    VX_CHECK(vx_ui_window_get_focus(w1) != input);
    click(w2, center(button)); // the connection moved with it
    VX_CHECK_EQ(sig.activate, 1);
    click(w1, center(button)); // nothing there any more in w1
    VX_CHECK_EQ(sig.activate, 1);

    // And back, at index 0.
    vx_widget *first = create(vx_ui_window_root(w1), VX_WIDGET_LABEL, "first");
    VX_CHECK_EQ(vx_widget_reparent(panel, vx_ui_window_root(w1), 0), VX_OK);
    update_all(app);
    VX_CHECK(vx_widget_child_at(vx_ui_window_root(w1), 0) == panel);
    VX_CHECK(vx_widget_child_at(vx_ui_window_root(w1), 1) == first);
    VX_CHECK(in_a11y_tree(w1, button));

    // Closing a window leaves the other one running.
    vx_ui_window_destroy(w2);
    VX_CHECK_EQ(vx_app_window_count(app), 1U);
    vx_app_destroy(app);
}

void test_pop_out() {
    vx_app *app = make_app();
    vx_ui_window *w = make_window(app, "Main");
    vx_widget *root = vx_ui_window_root(w);
    create(root, VX_WIDGET_LABEL, "above");
    vx_widget *panel = create(root, VX_WIDGET_COLUMN);
    vx_widget_set_accessible_label(panel, "Layers");
    vx_widget *button = create(panel, VX_WIDGET_BUTTON, "Add layer");
    create(root, VX_WIDGET_LABEL, "below");
    Signals sig;
    VX_CHECK_EQ(vx_widget_connect(panel, VX_WIDGET_ON_DOCK, on_signal, &sig, nullptr), VX_OK);
    VX_CHECK_EQ(vx_widget_connect(button, VX_WIDGET_ON_ACTIVATE, on_signal, &sig, nullptr), VX_OK);
    update_all(app);

    VX_CHECK_EQ(vx_widget_pop_out(root, nullptr, nullptr), VX_ERROR_INVALID_ARGUMENT); // a window root
    vx_ui_window *pw = nullptr;
    VX_CHECK_EQ(vx_widget_pop_out(panel, nullptr, &pw), VX_OK);
    VX_CHECK(pw != nullptr);
    update_all(app);
    VX_CHECK_EQ(sig.dock, 1);
    VX_CHECK_EQ(vx_app_window_count(app), 2U);
    VX_CHECK(vx_widget_popout_window(panel) == pw);
    VX_CHECK(vx_widget_window(button) == pw);
    VX_CHECK(vx_ui_window_get_owner(pw) == w);
    VX_CHECK(vx_widget_child_count(root) == 2U);
    VX_CHECK_EQ(vx_widget_pop_out(panel, nullptr, nullptr), VX_ERROR_INVALID_STATE); // already out
    click(pw, center(button));
    VX_CHECK_EQ(sig.activate, 1);

    // Dock: back between "above" and "below".
    VX_CHECK_EQ(vx_widget_dock(panel), VX_OK);
    update_all(app);
    VX_CHECK_EQ(sig.dock, 2);
    VX_CHECK(vx_widget_popout_window(panel) == nullptr);
    VX_CHECK(vx_widget_window(panel) == w);
    VX_CHECK(vx_widget_child_at(root, 1) == panel);
    VX_CHECK_EQ(vx_app_window_count(app), 1U);
    VX_CHECK_EQ(vx_widget_dock(panel), VX_ERROR_INVALID_STATE);

    // A titled pop-out closed with its close button docks too.
    vx_ui_window_desc d{};
    d.struct_size = sizeof(d);
    d.title = "Layers (popped out)";
    d.width = 300;
    d.height = 200;
    d.chrome = VX_CHROME_APP_DEFAULT;
    VX_CHECK_EQ(vx_widget_pop_out(panel, &d, &pw), VX_OK);
    update_all(app);
    VX_CHECK_EQ(vx_app_window_count(app), 2U);
    vx_event close = make(VX_EVENT_CLOSE_REQUESTED);
    vx_ui_window_dispatch_event(pw, &close);
    update_all(app);
    VX_CHECK_EQ(sig.dock, 4);
    VX_CHECK(vx_widget_popout_window(panel) == nullptr);
    VX_CHECK(vx_widget_window(button) == w);
    VX_CHECK(vx_widget_child_at(root, 1) == panel);

    // Destroying a popped-out widget closes its window.
    VX_CHECK_EQ(vx_widget_pop_out(panel, nullptr, &pw), VX_OK);
    update_all(app);
    vx_widget_destroy(panel);
    update_all(app);
    VX_CHECK_EQ(vx_app_window_count(app), 1U);
    vx_app_destroy(app);
}

// ---- drag and drop ---------------------------------------------------------------------

struct SourceLog {
    int provided = 0;
    int finished = 0;
    uint32_t last_action = 99;
};

bool provide(vx_widget *, vx_drag_data *data, uint32_t *actions, void *userdata) {
    ++static_cast<SourceLog *>(userdata)->provided;
    data->text = "dragged text";
    data->text_length = SIZE_MAX;
    *actions = VX_DRAG_ACTION_COPY | VX_DRAG_ACTION_MOVE;
    return true;
}

void finished(vx_widget *, uint32_t action, void *userdata) {
    auto *s = static_cast<SourceLog *>(userdata);
    ++s->finished;
    s->last_action = action;
}

struct TargetLog {
    uint32_t answer = VX_DRAG_ACTION_COPY;
    std::vector<uint32_t> types;
    std::string text;
    std::vector<std::string> files;
    bool from_keyboard = false;
    bool from_self = false;
    vx_widget *source = nullptr;
    int drops = 0;
};

uint32_t on_drop(vx_widget *, const vx_drop_event *ev, void *userdata) {
    auto *t = static_cast<TargetLog *>(userdata);
    t->types.push_back(ev->type);
    t->from_keyboard = ev->from_keyboard;
    t->from_self = ev->from_self;
    t->source = ev->source;
    if (ev->type == VX_EVENT_DROP) {
        ++t->drops;
        t->text = ev->text != nullptr ? ev->text : "";
        t->files.clear();
        for (uint32_t i = 0; i < ev->file_count; ++i) {
            t->files.emplace_back(ev->files[i]);
        }
    }
    return t->answer;
}

bool saw(const TargetLog &t, uint32_t type) {
    for (const uint32_t x : t.types) {
        if (x == type) {
            return true;
        }
    }
    return false;
}

void test_drag_and_drop() {
    vx_app *app = make_app();
    vx_ui_window *w1 = make_window(app, "Drag source");
    vx_ui_window *w2 = make_window(app, "Other window");
    vx_widget *r1 = vx_ui_window_root(w1);
    vx_widget *source = create(r1, VX_WIDGET_BUTTON, "Drag me");
    vx_widget *target = create(r1, VX_WIDGET_COLUMN);
    vx_widget_set_accessible_label(target, "Drop zone");
    create(target, VX_WIDGET_LABEL, "Drop here");
    vx_widget *files_only = create(r1, VX_WIDGET_COLUMN);
    vx_widget_set_accessible_label(files_only, "Files only");
    create(files_only, VX_WIDGET_LABEL, "Files here");
    vx_widget *target2 = create(vx_ui_window_root(w2), VX_WIDGET_COLUMN);
    vx_widget_set_accessible_label(target2, "Second drop zone");
    create(target2, VX_WIDGET_LABEL, "Or here");

    SourceLog slog;
    vx_drag_source_desc sd{};
    sd.struct_size = sizeof(sd);
    sd.provide = provide;
    sd.finished = finished;
    sd.userdata = &slog;
    VX_CHECK_EQ(vx_widget_set_drag_source(source, &sd), VX_OK);
    TargetLog t1;
    TargetLog t2;
    TargetLog tf;
    VX_CHECK_EQ(vx_widget_set_drop_target(target, VX_DRAG_FORMAT_TEXT, on_drop, &t1), VX_OK);
    VX_CHECK_EQ(vx_widget_set_drop_target(target2, VX_DRAG_FORMAT_TEXT, on_drop, &t2), VX_OK);
    VX_CHECK_EQ(vx_widget_set_drop_target(files_only, VX_DRAG_FORMAT_FILES, on_drop, &tf), VX_OK);
    Signals clicks;
    VX_CHECK_EQ(vx_widget_connect(source, VX_WIDGET_ON_ACTIVATE, on_signal, &clicks, nullptr), VX_OK);
    update_all(app);

    // 1. Pointer drag inside the window.
    const vx_point s = center(source);
    const vx_point t = center(target);
    mouse_move(w1, s);
    mouse_button(w1, s, true);
    mouse_move(w1, vx_point{s.x + 2.0f, s.y}); // under the 4 px threshold: no drag yet
    VX_CHECK(!vx_app_drag_active(app));
    mouse_move(w1, vx_point{s.x + 10.0f, s.y + 10.0f});
    VX_CHECK(vx_app_drag_active(app));
    VX_CHECK_EQ(slog.provided, 1);
    mouse_move(w1, t);
    mouse_move(w1, vx_point{t.x + 1.0f, t.y});
    vx_ui_window_update(w1);
    VX_CHECK(saw(t1, VX_EVENT_DRAG_ENTER) && saw(t1, VX_EVENT_DRAG_OVER));
    VX_CHECK(vx_ui_window_drop_highlight(w1) == target);
    mouse_move(w1, center(files_only)); // text over a files-only target: not offered
    VX_CHECK(saw(t1, VX_EVENT_DRAG_LEAVE));
    VX_CHECK(tf.types.empty());
    VX_CHECK(vx_ui_window_drop_highlight(w1) == nullptr);
    mouse_move(w1, t);
    mouse_button(w1, t, false);
    update_all(app);
    VX_CHECK_EQ(t1.drops, 1);
    VX_CHECK_EQ(t1.text, std::string("dragged text"));
    VX_CHECK(t1.from_self && !t1.from_keyboard && t1.source == source);
    VX_CHECK_EQ(slog.finished, 1);
    VX_CHECK_EQ(slog.last_action, static_cast<uint32_t>(VX_DRAG_ACTION_COPY));
    VX_CHECK(!vx_app_drag_active(app));
    VX_CHECK(vx_ui_window_drop_highlight(w1) == nullptr);
    VX_CHECK_EQ(clicks.activate, 0); // a press that became a drag is not a click

    // 2. Escape cancels a pointer drag.
    t1 = TargetLog{};
    mouse_move(w1, s);
    mouse_button(w1, s, true);
    mouse_move(w1, vx_point{s.x + 10.0f, s.y + 10.0f});
    mouse_move(w1, t);
    key(w1, VX_KEY_ESCAPE);
    VX_CHECK(!vx_app_drag_active(app));
    VX_CHECK_EQ(slog.last_action, static_cast<uint32_t>(VX_DRAG_ACTION_NONE));
    mouse_button(w1, t, false);
    update_all(app);
    VX_CHECK_EQ(t1.drops, 0);
    VX_CHECK(saw(t1, VX_EVENT_DRAG_LEAVE));

    // 3. Out of the window: the drag becomes an OS drag, and the other
    // window of the app takes it.
    t2 = TargetLog{};
    mouse_move(w1, s);
    mouse_button(w1, s, true);
    mouse_move(w1, vx_point{s.x + 10.0f, s.y + 10.0f});
    mouse_move(w1, vx_point{-5.0f, s.y});
    update_all(app);
    VX_CHECK(vx_app_drag_active(app));
    vx_window *native2 = vx_ui_window_native(w2);
    const vx_point t2p = center(target2);
    VX_CHECK_EQ(vx_window_simulate_drop(native2, VX_EVENT_DRAG_ENTER, t2p, nullptr, 0), VX_OK);
    update_all(app);
    VX_CHECK(saw(t2, VX_EVENT_DRAG_ENTER));
    VX_CHECK(vx_ui_window_drop_highlight(w2) == target2);
    VX_CHECK_EQ(vx_window_simulate_drop(native2, VX_EVENT_DROP, t2p, nullptr, 0), VX_OK);
    update_all(app);
    update_all(app);
    VX_CHECK_EQ(t2.drops, 1);
    VX_CHECK_EQ(t2.text, std::string("dragged text"));
    VX_CHECK(t2.from_self && t2.source == source);
    VX_CHECK_EQ(slog.finished, 3);
    VX_CHECK_EQ(slog.last_action, static_cast<uint32_t>(VX_DRAG_ACTION_COPY));
    mouse_button(w1, vx_point{-5.0f, s.y}, false);
    update_all(app);
    VX_CHECK(!vx_app_drag_active(app));

    // 4. Keyboard: Ctrl+Shift+D, Tab across windows, Enter.
    t1 = TargetLog{};
    t2 = TargetLog{};
    VX_CHECK_EQ(vx_widget_focus(source), VX_OK);
    key(w1, VX_KEY_D, VX_MOD_CTRL | VX_MOD_SHIFT);
    VX_CHECK(vx_app_drag_active(app));
    update_all(app);
    VX_CHECK(vx_ui_window_drop_highlight(w1) == target); // the first target that takes text
    VX_CHECK(saw(t1, VX_EVENT_DRAG_ENTER) && t1.from_keyboard);
    key(w1, VX_KEY_TAB);
    update_all(app);
    VX_CHECK(vx_ui_window_drop_highlight(w1) == nullptr);
    VX_CHECK(vx_ui_window_drop_highlight(w2) == target2); // next window's target
    VX_CHECK(saw(t1, VX_EVENT_DRAG_LEAVE));
    key(w1, VX_KEY_TAB, VX_MOD_SHIFT);
    update_all(app);
    VX_CHECK(vx_ui_window_drop_highlight(w1) == target);
    key(w1, VX_KEY_ENTER);
    update_all(app);
    VX_CHECK_EQ(t1.drops, 1);
    VX_CHECK(t1.from_keyboard && t1.text == "dragged text");
    VX_CHECK(!vx_app_drag_active(app));
    VX_CHECK_EQ(clicks.activate, 0); // Enter dropped; it did not press the button

    // Escape cancels a keyboard drag; a refusing target is skipped.
    t1 = TargetLog{};
    t1.answer = VX_DRAG_ACTION_NONE;
    VX_CHECK_EQ(vx_widget_start_keyboard_drag(source), VX_OK);
    update_all(app);
    VX_CHECK(vx_ui_window_drop_highlight(w1) == nullptr);
    VX_CHECK(vx_ui_window_drop_highlight(w2) == target2);
    key(w1, VX_KEY_ESCAPE);
    VX_CHECK(!vx_app_drag_active(app));
    VX_CHECK_EQ(slog.last_action, static_cast<uint32_t>(VX_DRAG_ACTION_NONE));
    VX_CHECK(vx_ui_window_drop_highlight(w2) == nullptr);
    VX_CHECK_EQ(vx_widget_start_keyboard_drag(target), VX_ERROR_INVALID_ARGUMENT); // not a source

    // 5. Files from the OS, routed to the widget under the pointer.
    tf = TargetLog{};
    t1 = TargetLog{};
    const char *paths[] = {"/home/user/photo one.png", "/home/user/notes.txt"};
    vx_drag_data os{};
    os.struct_size = sizeof(os);
    os.files = paths;
    os.file_count = 2;
    vx_window *native1 = vx_ui_window_native(w1);
    const vx_point fp = center(files_only);
    VX_CHECK_EQ(vx_window_simulate_drop(native1, VX_EVENT_DRAG_ENTER, fp, &os, VX_DRAG_ACTION_COPY), VX_OK);
    update_all(app);
    VX_CHECK(saw(tf, VX_EVENT_DRAG_ENTER) && !tf.from_self && tf.source == nullptr);
    VX_CHECK(vx_ui_window_drop_highlight(w1) == files_only);
    VX_CHECK_EQ(vx_window_simulate_drop(native1, VX_EVENT_DRAG_OVER, t, nullptr, VX_DRAG_ACTION_COPY), VX_OK);
    update_all(app);
    VX_CHECK(saw(tf, VX_EVENT_DRAG_LEAVE)); // the text-only zone does not take files
    VX_CHECK(t1.types.empty());
    VX_CHECK_EQ(vx_window_simulate_drop(native1, VX_EVENT_DRAG_OVER, fp, nullptr, VX_DRAG_ACTION_COPY), VX_OK);
    update_all(app);
    VX_CHECK_EQ(vx_window_simulate_drop(native1, VX_EVENT_DROP, fp, &os, VX_DRAG_ACTION_COPY), VX_OK);
    update_all(app);
    VX_CHECK_EQ(tf.drops, 1);
    VX_CHECK(tf.files.size() == 2 && tf.files[0] == paths[0] && tf.files[1] == paths[1]);
    VX_CHECK(vx_ui_window_drop_highlight(w1) == nullptr);

    // No longer a target: the window stops taking files.
    VX_CHECK_EQ(vx_widget_set_drop_target(files_only, 0, nullptr, nullptr), VX_OK);
    update_all(app);
    VX_CHECK(vx_window_simulate_drop(native1, VX_EVENT_DRAG_ENTER, fp, &os, VX_DRAG_ACTION_COPY) != VX_OK);

    // Destroying the source mid-drag: the payload was copied, so the drag
    // goes on; Escape still ends it and clears the highlight.
    VX_CHECK_EQ(vx_widget_start_keyboard_drag(source), VX_OK);
    vx_widget_destroy(source);
    update_all(app);
    VX_CHECK(vx_app_drag_active(app));
    key(w1, VX_KEY_ESCAPE);
    VX_CHECK(!vx_app_drag_active(app));
    VX_CHECK(vx_ui_window_drop_highlight(w1) == nullptr && vx_ui_window_drop_highlight(w2) == nullptr);
    vx_app_destroy(app);
}

// ---- built-in dialogs -------------------------------------------------------------------

struct DialogResult {
    bool called = false;
    vx_result status = VX_OK;
    std::string backend;
    std::vector<std::string> paths;
    uint32_t button = 0;
};

void on_dialog(const vx_dialog_result *r, void *userdata) {
    auto *out = static_cast<DialogResult *>(userdata);
    out->called = true;
    out->status = r->status;
    out->backend = r->backend != nullptr ? r->backend : "";
    out->button = r->button;
    out->paths.clear();
    for (uint32_t i = 0; i < r->path_count; ++i) {
        out->paths.emplace_back(r->paths[i]);
    }
}

vx_ui_window *newest(vx_app *app) { return vx_app_window_at(app, vx_app_window_count(app) - 1U); }

void test_builtin_dialogs() {
#if defined(_WIN32)
    _putenv_s("VEXEL_DIALOG_BACKEND", "builtin");
#else
    setenv("VEXEL_DIALOG_BACKEND", "builtin", 1);
#endif
    namespace fs = std::filesystem;
    vx_app *app = make_app();
    vx_ui_window *w = make_window(app, "Editor");
    vx_widget *button = create(vx_ui_window_root(w), VX_WIDGET_BUTTON, "Behind");
    Signals behind;
    VX_CHECK_EQ(vx_widget_connect(button, VX_WIDGET_ON_ACTIVATE, on_signal, &behind, nullptr), VX_OK);
    update_all(app);

    // Message box: Enter takes the default (Yes), Escape cancels.
    vx_message_box_desc m{};
    m.struct_size = sizeof(m);
    m.title = "Save changes?";
    m.message = "Save changes to notes.txt?";
    m.buttons = VX_MESSAGE_BUTTONS_YES_NO_CANCEL;
    m.icon = VX_MESSAGE_QUESTION;
    DialogResult r;
    VX_CHECK_EQ(vx_ui_message_box(app, w, &m, on_dialog, &r), VX_OK);
    update_all(app);
    VX_CHECK_EQ(vx_app_window_count(app), 2U);
    vx_ui_window *box = newest(app);
    VX_CHECK(vx_ui_window_get_owner(box) == w);
    click(w, center(button)); // the parent is blocked
    VX_CHECK_EQ(behind.activate, 0);
    key(box, VX_KEY_ENTER);
    update_all(app);
    VX_CHECK(r.called && r.status == VX_OK && r.button == VX_MESSAGE_BUTTON_YES && r.backend == "builtin");
    VX_CHECK_EQ(vx_app_window_count(app), 1U);
    click(w, center(button)); // unblocked again
    VX_CHECK_EQ(behind.activate, 1);

    r = DialogResult{};
    m.default_button = VX_MESSAGE_BUTTON_NO;
    VX_CHECK_EQ(vx_ui_message_box(app, w, &m, on_dialog, &r), VX_OK);
    update_all(app);
    box = newest(app);
    key(box, VX_KEY_TAB); // No -> Cancel
    key(box, VX_KEY_ENTER);
    update_all(app);
    VX_CHECK(r.called && r.button == VX_MESSAGE_BUTTON_CANCEL);

    r = DialogResult{};
    m.buttons = VX_MESSAGE_BUTTONS_YES_NO;
    m.default_button = VX_MESSAGE_BUTTON_NONE;
    VX_CHECK_EQ(vx_ui_message_box(app, w, &m, on_dialog, &r), VX_OK);
    update_all(app);
    key(newest(app), VX_KEY_ESCAPE); // no Cancel button: Escape answers No
    update_all(app);
    VX_CHECK(r.called && r.status == VX_OK && r.button == VX_MESSAGE_BUTTON_NO);

    // File dialog: type a name and press Enter.
    std::error_code ec;
    const fs::path dir = fs::temp_directory_path(ec) / "vexel_ui_dialog_test";
    fs::create_directories(dir / "sub", ec);
    std::ofstream(dir / "a.txt") << "a";
    std::ofstream(dir / "b.txt") << "b";
    const std::string dir_s = dir.string();
    vx_file_dialog_desc fd{};
    fd.struct_size = sizeof(fd);
    fd.kind = VX_FILE_DIALOG_OPEN;
    fd.folder = dir_s.c_str();
    r = DialogResult{};
    VX_CHECK_EQ(vx_ui_file_dialog(app, w, &fd, on_dialog, &r), VX_OK);
    update_all(app);
    vx_ui_window *dlg = newest(app);
    VX_CHECK(dlg != w);
    type_text(dlg, "a.txt");
    key(dlg, VX_KEY_ENTER);
    update_all(app);
    VX_CHECK(r.called && r.status == VX_OK && r.backend == "builtin");
    VX_CHECK(r.paths.size() == 1 && fs::path(r.paths[0]) == (dir / "a.txt").lexically_normal());

    // Several files at once.
    r = DialogResult{};
    fd.flags = VX_FILE_DIALOG_MULTIPLE;
    VX_CHECK_EQ(vx_ui_file_dialog(app, w, &fd, on_dialog, &r), VX_OK);
    update_all(app);
    dlg = newest(app);
    type_text(dlg, "a.txt; b.txt");
    key(dlg, VX_KEY_ENTER);
    update_all(app);
    VX_CHECK(r.called && r.status == VX_OK && r.paths.size() == 2);

    // A missing file stays open with a message; Escape cancels.
    r = DialogResult{};
    fd.flags = 0;
    VX_CHECK_EQ(vx_ui_file_dialog(app, w, &fd, on_dialog, &r), VX_OK);
    update_all(app);
    dlg = newest(app);
    type_text(dlg, "missing.txt");
    key(dlg, VX_KEY_ENTER);
    update_all(app);
    VX_CHECK(!r.called);
    VX_CHECK_EQ(vx_app_window_count(app), 2U);
    key(dlg, VX_KEY_ESCAPE);
    update_all(app);
    VX_CHECK(r.called && r.status == VX_ERROR_CANCELLED && r.paths.empty());

    // Save over an existing file asks first; Enter takes the default (No).
    r = DialogResult{};
    fd.kind = VX_FILE_DIALOG_SAVE;
    fd.file_name = "a.txt";
    VX_CHECK_EQ(vx_ui_file_dialog(app, w, &fd, on_dialog, &r), VX_OK);
    update_all(app);
    dlg = newest(app);
    key(dlg, VX_KEY_ENTER);
    update_all(app);
    VX_CHECK_EQ(vx_app_window_count(app), 3U); // the "replace?" box
    key(newest(app), VX_KEY_ENTER);             // No
    update_all(app);
    VX_CHECK(!r.called);
    key(dlg, VX_KEY_ENTER);
    update_all(app);
    key(newest(app), VX_KEY_TAB, VX_MOD_SHIFT); // No -> Yes
    key(newest(app), VX_KEY_ENTER);
    update_all(app);
    VX_CHECK(r.called && r.status == VX_OK && r.paths.size() == 1);

    // Folder picker: Enter on the start folder chooses it.
    r = DialogResult{};
    fd.kind = VX_FILE_DIALOG_FOLDER;
    fd.file_name = nullptr;
    VX_CHECK_EQ(vx_ui_file_dialog(app, w, &fd, on_dialog, &r), VX_OK);
    update_all(app);
    dlg = newest(app);
    type_text(dlg, "sub");
    key(dlg, VX_KEY_ENTER);
    update_all(app);
    VX_CHECK(r.called && r.status == VX_OK && r.paths.size() == 1 &&
             fs::path(r.paths[0]) == (dir / "sub").lexically_normal());

    // Destroying the app dismisses open dialogs: each callback still runs once.
    r = DialogResult{};
    m.buttons = VX_MESSAGE_BUTTONS_OK_CANCEL;
    VX_CHECK_EQ(vx_ui_message_box(app, w, &m, on_dialog, &r), VX_OK);
    DialogResult rf;
    fd.kind = VX_FILE_DIALOG_OPEN;
    VX_CHECK_EQ(vx_ui_file_dialog(app, nullptr, &fd, on_dialog, &rf), VX_OK);
    update_all(app);
    vx_app_destroy(app);
    VX_CHECK(r.called && r.status == VX_OK && r.button == VX_MESSAGE_BUTTON_CANCEL);
    VX_CHECK(rf.called && rf.status == VX_ERROR_CANCELLED);
    fs::remove_all(dir, ec);
#if defined(_WIN32)
    _putenv_s("VEXEL_DIALOG_BACKEND", "");
#else
    unsetenv("VEXEL_DIALOG_BACKEND");
#endif
}

// ---- vx_app_run and the last window ----------------------------------------------------------

void close_all_later(void *userdata) {
    auto *app = static_cast<vx_app *>(userdata);
    while (vx_app_window_count(app) > 0) {
        vx_ui_window_destroy(vx_app_window_at(app, 0));
    }
}

void quit_later(void *userdata) { vx_app_quit(static_cast<vx_app *>(userdata), 0); }

void test_run_and_last_window() {
    vx_app *app = make_app();
    make_window(app, "A");
    make_window(app, "B");
    VX_CHECK_EQ(vx_loop_post(close_all_later, app), VX_OK);
    VX_CHECK_EQ(vx_app_run(app), 0); // returns: the last window closed
    VX_CHECK_EQ(vx_app_window_count(app), 0U);

    make_window(app, "C");
    VX_CHECK_EQ(vx_app_set_quit_on_last_window_closed(app, false), VX_OK);
    VX_CHECK_EQ(vx_loop_post(close_all_later, app), VX_OK);
    VX_CHECK_EQ(vx_loop_post(quit_later, app), VX_OK);
    VX_CHECK_EQ(vx_app_run(app), 0); // ran until vx_app_quit
    VX_CHECK_EQ(vx_app_window_count(app), 0U);
    vx_app_destroy(app);
}

} // namespace

int main() {
    test_windows_and_reparent();
    test_pop_out();
    test_drag_and_drop();
    test_builtin_dialogs();
    test_run_and_last_window();
    VX_TEST_MAIN_END();
}
