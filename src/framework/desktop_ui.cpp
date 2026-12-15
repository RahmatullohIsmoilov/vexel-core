// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The VexelUI Authors
//
// Layer 2 desktop integration: owned windows, moving widget subtrees
// between windows (pop-out windows), and widget drag and drop.
//
// Widget drags start inside VexelUI: while the pointer stays in the source
// window, targets under it get ENTER/OVER/LEAVE/DROP straight from here.
// When it leaves the window the drag is handed to the OS
// (vx_window_start_drag); from then on every window (ours included) sees it
// as an OS drag through VX_EVENT_DRAG_*, and the source learns the outcome
// from VX_EVENT_DRAG_FINISHED. On Windows the hand-off is modal (DoDragDrop):
// vexel-window dispatches our events nested inside it, so targets keep
// answering and windows keep painting.
//
// The keyboard alternative walks the accepting targets of every window in
// tree order (Tab / Shift+Tab), drops with Enter and cancels with Escape;
// the highlighted target gets the accessibility focus so screen readers
// announce it.

#include <ui_internal.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <new>
#include <unordered_map>
#include <unordered_set>

namespace vexel::ui {

namespace {

constexpr float kDragThreshold = 4.0f;
constexpr uint32_t kAllActions = VX_DRAG_ACTION_COPY | VX_DRAG_ACTION_MOVE | VX_DRAG_ACTION_LINK;

void collect(vx_widget *w, std::vector<vx_widget *> &out) {
    out.push_back(w);
    for (size_t i = 0; i < out.size(); ++i) {
        for (auto &c : out[i]->children) {
            out.push_back(c.get());
        }
    }
}

bool in_subtree(const vx_widget *root, const vx_widget *w) {
    for (; w != nullptr; w = w->parent) {
        if (w == root) {
            return true;
        }
    }
    return false;
}

// A single action out of `allowed`, or NONE.
uint32_t valid_answer(uint32_t answer, uint32_t allowed) {
    if (answer != VX_DRAG_ACTION_COPY && answer != VX_DRAG_ACTION_MOVE && answer != VX_DRAG_ACTION_LINK) {
        return VX_DRAG_ACTION_NONE;
    }
    return (answer & allowed) != 0U ? answer : static_cast<uint32_t>(VX_DRAG_ACTION_NONE);
}

vx_point center(const vx_rect &r) { return vx_point{r.x + r.width * 0.5f, r.y + r.height * 0.5f}; }

bool accepts(const vx_widget *w, uint32_t formats) {
    return w->drop_fn != nullptr && (w->drop_formats & formats) != 0U && w->is_enabled_in_tree() &&
           w->is_shown_in_tree();
}

// The drop target under `p` in `win` for `formats` (nearest ancestor).
vx_widget *target_at(UiWindow &win, vx_point p, uint32_t formats) {
    for (vx_widget *w = win.hit(p); w != nullptr; w = w->parent) {
        if (accepts(w, formats)) {
            return w;
        }
    }
    return nullptr;
}

struct Payload {
    const char *text = nullptr;
    std::vector<const char *> files;
};

uint32_t call_target(vx_widget *target, uint32_t type, vx_point pos, uint32_t formats, uint32_t actions,
                     uint32_t modifiers, bool keyboard, bool from_self, vx_widget *source, const Payload *payload) {
    vx_drop_event ev{};
    ev.struct_size = sizeof(ev);
    ev.type = type;
    ev.position = pos;
    ev.formats = formats;
    ev.actions = actions;
    ev.modifiers = modifiers;
    ev.from_keyboard = keyboard;
    ev.from_self = from_self;
    ev.source = source;
    if (payload != nullptr) {
        ev.text = payload->text;
        ev.files = payload->files.empty() ? nullptr : payload->files.data();
        ev.file_count = static_cast<uint32_t>(payload->files.size());
    }
    const uint32_t answer = target->drop_fn(target, &ev, target->drop_userdata);
    return type == VX_EVENT_DRAG_LEAVE ? static_cast<uint32_t>(VX_DRAG_ACTION_NONE) : valid_answer(answer, actions);
}

Payload payload_of(const App::WidgetDrag &d) {
    Payload p;
    p.text = d.has_text ? d.text.c_str() : nullptr;
    for (const std::string &f : d.files) {
        p.files.push_back(f.c_str());
    }
    return p;
}

// Asks the source for its data; false when it declines.
bool begin_drag(App &app, vx_widget *source, bool keyboard) {
    if (app.drag.active || source == nullptr || source->drag_source.provide == nullptr) {
        return false;
    }
    vx_drag_data data{};
    data.struct_size = sizeof(data);
    data.text_length = SIZE_MAX;
    uint32_t actions = VX_DRAG_ACTION_COPY;
    if (!source->drag_source.provide(source, &data, &actions, source->drag_source.userdata)) {
        return false;
    }
    App::WidgetDrag d;
    if (data.text != nullptr) {
        d.text.assign(data.text, data.text_length == SIZE_MAX ? std::strlen(data.text) : data.text_length);
        d.has_text = true;
        d.formats |= VX_DRAG_FORMAT_TEXT;
    }
    if (data.files != nullptr) {
        for (uint32_t i = 0; i < data.file_count; ++i) {
            if (data.files[i] != nullptr && data.files[i][0] != '\0') {
                d.files.emplace_back(data.files[i]);
            }
        }
        if (!d.files.empty()) {
            d.formats |= VX_DRAG_FORMAT_FILES;
        }
    }
    d.actions = actions & kAllActions;
    if (d.actions == 0U) {
        d.actions = VX_DRAG_ACTION_COPY;
    }
    if (d.formats == 0U) {
        return false;
    }
    d.active = true;
    d.keyboard = keyboard;
    d.source = source;
    d.source_window = source->window;
    app.drag = std::move(d);
    return true;
}

// Keyboard drags: make candidate `index` current (ENTER); false if it
// refuses.
bool enter_candidate(App &app, size_t index) {
    App::WidgetDrag &d = app.drag;
    vx_widget *t = d.candidates[index];
    const uint32_t answer = call_target(t, VX_EVENT_DRAG_ENTER, center(t->frame), d.formats, d.actions, 0, true,
                                        true, d.source, nullptr);
    if (!app.drag.active || app.drag.candidates.size() <= index || app.drag.candidates[index] != t) {
        return false; // the callback ended the drag or destroyed widgets
    }
    if (answer == VX_DRAG_ACTION_NONE) {
        call_target(t, VX_EVENT_DRAG_LEAVE, center(t->frame), d.formats, d.actions, 0, true, true, d.source, nullptr);
        return false;
    }
    d.current = index;
    d.target = t;
    d.answer = answer;
    t->window->set_drop_highlight(t);
    vx_widget_scroll_into_view(t);
    if (t->window->a11y_tree != nullptr && t->a11y != nullptr) {
        vx_a11y_tree_set_focus(t->window->a11y_tree, vx_a11y_node_get_id(t->a11y));
        t->window->a11y_dirty = true;
    }
    return true;
}

void leave_current(App &app) {
    App::WidgetDrag &d = app.drag;
    if (d.target != nullptr) {
        vx_widget *t = d.target;
        d.target = nullptr;
        d.answer = 0;
        t->window->set_drop_highlight(nullptr);
        call_target(t, VX_EVENT_DRAG_LEAVE, center(t->frame), d.formats, d.actions, 0, d.keyboard, true, d.source,
                    nullptr);
    }
}

// Move to the next accepting candidate; ends the drag when none accepts.
void cycle(App &app, bool backward) {
    const size_t n = app.drag.candidates.size();
    const size_t start = app.drag.current;
    leave_current(app);
    for (size_t step = 1; step <= n && app.drag.active; ++step) {
        const size_t i = backward ? (start + n - step % n) % n : (start + step) % n;
        if (i < app.drag.candidates.size() && enter_candidate(app, i)) {
            return;
        }
    }
    if (app.drag.active) {
        app.end_drag(VX_DRAG_ACTION_NONE);
    }
}

// Pointer drags inside the source window: the target under `p`.
void track_pointer(App &app, UiWindow &win, vx_point p, uint32_t modifiers) {
    App::WidgetDrag &d = app.drag;
    vx_widget *t = target_at(win, p, d.formats);
    if (t != d.target) {
        leave_current(app);
        if (!app.drag.active) {
            return;
        }
        if (t != nullptr) {
            d.target = t;
            d.answer = call_target(t, VX_EVENT_DRAG_ENTER, p, d.formats, d.actions, modifiers, false, true,
                                   d.source, nullptr);
        }
    } else if (t != nullptr) {
        d.answer = call_target(t, VX_EVENT_DRAG_OVER, p, d.formats, d.actions, modifiers, false, true, d.source,
                               nullptr);
    }
    if (app.drag.active) {
        win.set_drop_highlight(d.answer != VX_DRAG_ACTION_NONE ? d.target : nullptr);
    }
}

void drop_on_current(App &app, vx_point pos, uint32_t modifiers) {
    App::WidgetDrag &d = app.drag;
    vx_widget *t = d.target;
    uint32_t action = VX_DRAG_ACTION_NONE;
    if (t != nullptr && d.answer != VX_DRAG_ACTION_NONE) {
        t->window->set_drop_highlight(nullptr);
        d.target = nullptr;
        const Payload payload = payload_of(d);
        action = call_target(t, VX_EVENT_DROP, pos, d.formats, d.actions, modifiers, d.keyboard, true, d.source,
                             &payload);
    } else {
        leave_current(app);
    }
    if (app.drag.active) {
        app.end_drag(action);
    }
}

} // namespace

// ---- App ------------------------------------------------------------------------

void App::end_drag(uint32_t action) {
    if (!drag.active) {
        return;
    }
    WidgetDrag d = std::move(drag);
    drag = WidgetDrag{};
    if (d.target != nullptr) {
        d.target->window->set_drop_highlight(nullptr);
    }
    for (auto &w : windows) {
        if (!w->closed && w->drop_highlight != nullptr && d.keyboard) {
            w->set_drop_highlight(nullptr);
        }
        if (d.keyboard && !w->closed) {
            w->sync_a11y_focus(); // screen readers back on the focused widget
        }
    }
    if (d.source != nullptr && d.source->drag_source.finished != nullptr) {
        d.source->drag_source.finished(d.source, action, d.source->drag_source.userdata);
    }
}

void App::widget_gone(vx_widget *w) {
    for (size_t i = 0; i < popouts.size();) {
        PopOut &p = popouts[i];
        if (p.home_parent != nullptr && in_subtree(w, p.home_parent)) {
            p.home_parent = nullptr; // docks into the home window's root
        }
        if (p.widget == w) {
            UiWindow *win = p.window;
            popouts.erase(popouts.begin() + static_cast<std::ptrdiff_t>(i));
            // The widget died in its pop-out window: close that window too.
            if (win != nullptr && !win->closed && std::find(closing_popouts.begin(), closing_popouts.end(), win) ==
                                                      closing_popouts.end()) {
                win->destroy_resources();
                try {
                    closing_popouts.push_back(win);
                } catch (const std::bad_alloc &) {
                }
            }
            continue;
        }
        ++i;
    }
    forget_in_drag(w);
}

void App::forget_in_drag(vx_widget *w) {
    if (drag.active) {
        if (drag.source == w) {
            drag.source = nullptr; // the drag goes on; nobody hears the end
        }
        if (drag.target == w) {
            drag.target = nullptr;
            drag.answer = 0;
        }
        auto &c = drag.candidates;
        for (size_t i = 0; i < c.size();) {
            if (c[i] == w) {
                c.erase(c.begin() + static_cast<std::ptrdiff_t>(i));
                if (drag.current > i) {
                    --drag.current;
                }
            } else {
                ++i;
            }
        }
        if (drag.keyboard && c.empty()) {
            end_drag(VX_DRAG_ACTION_NONE);
        } else if (drag.current >= c.size()) {
            drag.current = 0;
        }
    }
}

void App::window_gone(UiWindow *w) {
    for (auto &other : windows) {
        if (other->owner == w) {
            other->owner = nullptr;
        }
    }
    popouts.erase(std::remove_if(popouts.begin(), popouts.end(), [w](const PopOut &p) { return p.window == w; }),
                  popouts.end());
    for (PopOut &p : popouts) {
        if (p.home_window == w) {
            p.home_window = nullptr;
            p.home_parent = nullptr;
        }
    }
    closing_popouts.erase(std::remove(closing_popouts.begin(), closing_popouts.end(), w), closing_popouts.end());
    if (drag.active && (drag.source_window == w || (drag.target != nullptr && drag.target->window == w))) {
        if (drag.source_window == w) {
            drag.source = nullptr;
            drag.source_window = nullptr;
            end_drag(VX_DRAG_ACTION_NONE);
        } else {
            drag.target = nullptr;
            drag.answer = 0;
        }
    }
}

void App::destroy_closed_popouts() {
    while (!closing_popouts.empty()) {
        UiWindow *w = closing_popouts.back();
        closing_popouts.pop_back();
        vx_ui_window_destroy(static_cast<vx_ui_window *>(w));
    }
}

// ---- UiWindow: drop targets and highlight ------------------------------------------

void UiWindow::set_drop_highlight(vx_widget *w) {
    if (w == drop_highlight) {
        return;
    }
    if (drop_highlight != nullptr && drop_highlight->placed) {
        damage(inset(drop_highlight->visible, -4.0f, -4.0f));
    }
    drop_highlight = w;
    if (w != nullptr && w->placed) {
        damage(inset(w->visible, -4.0f, -4.0f));
    }
    flush();
}

void UiWindow::paint_drop_highlight(Painter &p) {
    vx_widget *w = drop_highlight;
    if (w == nullptr || !w->placed || empty(w->visible) || !w->is_shown_in_tree()) {
        return;
    }
    // Accent outline plus a light tint: visible on every theme, and not
    // color alone (WCAG 1.4.1: the outline's shape carries it too).
    p.fill(w->visible, with_alpha(theme.accent, 0.10f));
    p.outline(inset(w->visible, -2.0f, -2.0f), theme.accent, 2.0f);
}

void UiWindow::update_drop_formats() {
    if (window == nullptr || closed || !root) {
        return;
    }
    uint32_t formats = 0;
    std::vector<vx_widget *> all;
    try {
        collect(root.get(), all);
    } catch (const std::bad_alloc &) {
        return;
    }
    for (vx_widget *w : all) {
        if (w->drop_fn != nullptr) {
            formats |= w->drop_formats;
        }
    }
    if (formats != native_drop_formats && vx_window_set_drop_target(window, formats) == VX_OK) {
        native_drop_formats = formats;
    }
}

// ---- UiWindow: pointer and keyboard drags ------------------------------------------

bool UiWindow::drag_mouse_button(const vx_event_mouse &m) {
    App::WidgetDrag &d = app.drag;
    if (d.active && d.keyboard && m.pressed) {
        leave_current(app);
        app.end_drag(VX_DRAG_ACTION_NONE); // a click ends a keyboard drag
        return false;
    }
    if (d.active && !d.keyboard && !d.os && d.source_window == this) {
        if (!m.pressed && m.button == VX_MOUSE_LEFT) {
            drop_on_current(app, m.position, m.modifiers);
        }
        return true;
    }
    if (m.button == VX_MOUSE_LEFT) {
        drag_press = nullptr;
        if (m.pressed && !d.active) {
            for (vx_widget *w = hit(m.position); w != nullptr; w = w->parent) {
                if (w->drag_source.provide != nullptr) {
                    if (w->is_enabled_in_tree()) {
                        drag_press = w;
                        drag_press_at = m.position;
                    }
                    break;
                }
            }
        }
    }
    return false;
}

bool UiWindow::drag_mouse_move(vx_point p) {
    App::WidgetDrag &d = app.drag;
    if (d.active && !d.keyboard && !d.os && d.source_window == this) {
        const bool outside = p.x < 0.0f || p.y < 0.0f || p.x >= width || p.y >= height;
        if (!outside) {
            track_pointer(app, *this, p, 0);
            return true;
        }
        // Leaving the window: hand the drag to the OS so other windows and
        // other apps can take it.
        leave_current(app);
        if (!app.drag.active) {
            return true;
        }
        std::vector<const char *> files;
        for (const std::string &f : d.files) {
            files.push_back(f.c_str());
        }
        vx_drag_data data{};
        data.struct_size = sizeof(data);
        data.text = d.has_text ? d.text.c_str() : nullptr;
        data.text_length = d.text.size();
        data.files = files.empty() ? nullptr : files.data();
        data.file_count = static_cast<uint32_t>(files.size());
        d.os = true;
        if (vx_window_start_drag(window, &data, d.actions) != VX_OK && app.drag.active) {
            app.drag.os = false; // no OS drag here (headless): stay internal
        }
        return true;
    }
    if (drag_press != nullptr && !d.active) {
        const float dx = p.x - drag_press_at.x;
        const float dy = p.y - drag_press_at.y;
        if (std::sqrt(dx * dx + dy * dy) < kDragThreshold) {
            return false;
        }
        vx_widget *source = drag_press;
        drag_press = nullptr;
        if (!begin_drag(app, source, false)) {
            return false;
        }
        // The press becomes a drag: the widget under it is not clicked.
        if (capture != nullptr) {
            capture->pressed = false;
            capture->invalidate();
            capture = nullptr;
        }
        source->pressed = false;
        source->invalidate();
        track_pointer(app, *this, p, 0);
        return true;
    }
    return false;
}

bool UiWindow::drag_key(const vx_event_key &k) {
    App::WidgetDrag &d = app.drag;
    if (d.active && d.keyboard) {
        if (!k.pressed) {
            return true;
        }
        switch (k.keycode) {
        case VX_KEY_ESCAPE:
            leave_current(app);
            app.end_drag(VX_DRAG_ACTION_NONE);
            break;
        case VX_KEY_TAB: cycle(app, (k.modifiers & VX_MOD_SHIFT) != 0U); break;
        case VX_KEY_ENTER:
        case VX_KEY_KP_ENTER:
        case VX_KEY_SPACE:
            if (d.target != nullptr) {
                drop_on_current(app, center(d.target->frame), k.modifiers);
            }
            break;
        default: break; // other keys do nothing while carrying
        }
        return true;
    }
    if (d.active && !d.keyboard && k.pressed && k.keycode == VX_KEY_ESCAPE) {
        leave_current(app);
        app.end_drag(VX_DRAG_ACTION_NONE);
        return true;
    }
    if (k.pressed && k.keycode == VX_KEY_D && (k.modifiers & kModMask) == (VX_MOD_CTRL | VX_MOD_SHIFT)) {
        for (vx_widget *w = focus; w != nullptr; w = w->parent) {
            if (w->drag_source.provide != nullptr) {
                return vx_widget_start_keyboard_drag(w) == VX_OK;
            }
        }
    }
    return false;
}

// ---- UiWindow: OS drags (VX_EVENT_DRAG_*) -------------------------------------------

bool UiWindow::handle_drag_event(const vx_event &ev) {
    const vx_event_drag &g = ev.data.drag;
    App::WidgetDrag &d = app.drag;
    vx_widget *source = g.from_self && d.active && d.os ? d.source : nullptr;
    switch (ev.type) {
    case VX_EVENT_DRAG_ENTER:
    case VX_EVENT_DRAG_OVER: {
        vx_widget *t = target_at(*this, g.position, g.formats);
        uint32_t answer = 0;
        if (t != os_drop_widget) {
            if (os_drop_widget != nullptr) {
                vx_widget *old = os_drop_widget;
                os_drop_widget = nullptr;
                call_target(old, VX_EVENT_DRAG_LEAVE, g.position, g.formats, g.actions, g.modifiers, false,
                            g.from_self, source, nullptr);
            }
            os_drop_widget = t;
            if (t != nullptr) {
                answer = call_target(t, VX_EVENT_DRAG_ENTER, g.position, g.formats, g.actions, g.modifiers, false,
                                     g.from_self, source, nullptr);
            }
        } else if (t != nullptr) {
            answer = call_target(t, VX_EVENT_DRAG_OVER, g.position, g.formats, g.actions, g.modifiers, false,
                                 g.from_self, source, nullptr);
        }
        os_drop_answer = answer;
        set_drop_highlight(answer != VX_DRAG_ACTION_NONE ? os_drop_widget : nullptr);
        vx_window_set_drop_action(window, answer);
        return true;
    }
    case VX_EVENT_DRAG_LEAVE:
        if (os_drop_widget != nullptr) {
            vx_widget *old = os_drop_widget;
            os_drop_widget = nullptr;
            call_target(old, VX_EVENT_DRAG_LEAVE, g.position, g.formats, g.actions, g.modifiers, false, g.from_self,
                        source, nullptr);
        }
        os_drop_answer = 0;
        set_drop_highlight(nullptr);
        return true;
    case VX_EVENT_DROP: {
        vx_widget *t = os_drop_widget != nullptr ? os_drop_widget : target_at(*this, g.position, g.formats);
        os_drop_widget = nullptr;
        os_drop_answer = 0;
        set_drop_highlight(nullptr);
        if (t == nullptr) {
            return true;
        }
        std::string text;
        Payload payload;
        if ((g.formats & VX_DRAG_FORMAT_TEXT) != 0U) {
            const size_t n = vx_drag_get_text(window, nullptr, 0);
            text.resize(n + 1U);
            vx_drag_get_text(window, text.data(), text.size());
            text.resize(n);
            payload.text = text.c_str();
        }
        std::vector<std::string> files(vx_drag_get_file_count(window));
        for (uint32_t i = 0; i < files.size(); ++i) {
            const size_t n = vx_drag_get_file(window, i, nullptr, 0);
            files[i].resize(n + 1U);
            vx_drag_get_file(window, i, files[i].data(), files[i].size());
            files[i].resize(n);
            payload.files.push_back(files[i].c_str());
        }
        call_target(t, VX_EVENT_DROP, g.position, g.formats, g.actions, g.modifiers, false, g.from_self, source,
                    &payload);
        return true;
    }
    case VX_EVENT_DRAG_FINISHED:
        if (d.active && d.os && d.source_window == this) {
            app.end_drag(g.action);
        }
        return true;
    default: return false;
    }
}

// ---- UiWindow: closing --------------------------------------------------------------

namespace {
vx_result dock(App &app, size_t index);
} // namespace

bool UiWindow::close_requested() {
    if (on_close) {
        const std::function<void()> fn = std::move(on_close);
        on_close = nullptr;
        fn();
    }
    // A pop-out window closing docks its widget; pop-outs of a window that
    // closes go home first.
    for (size_t i = 0; i < app.popouts.size();) {
        const App::PopOut &p = app.popouts[i];
        if (p.window == this || p.home_window == this) {
            const size_t before = app.popouts.size();
            dock(app, i);
            if (app.popouts.size() < before) {
                continue;
            }
        }
        ++i;
    }
    return true;
}

// ---- moving widgets ------------------------------------------------------------------

namespace {

vx_result reparent(vx_widget *w, vx_widget *np, size_t index) {
    if (w == nullptr || np == nullptr || w->parent == nullptr || w->overlay || np->overlay ||
        np->content_node() == nullptr || in_subtree(w, np)) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    UiWindow &ow = *w->window;
    UiWindow &nw = *np->window;
    if (&ow.app != &nw.app) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    if (nw.closed) {
        return VX_ERROR_INVALID_STATE;
    }
    std::vector<vx_widget *> sub;
    std::unordered_set<const vx_widget *> members;
    std::vector<std::pair<vx_a11y_node *, vx_widget *>> nodes;
    std::vector<vx_widget *> hooked;
    try {
        collect(w, sub);
        members.insert(sub.begin(), sub.end());
        for (const auto &[id, owner] : ow.node_owner) {
            if (members.count(owner) != 0U && ow.a11y_tree != nullptr) {
                if (vx_a11y_node *n = vx_a11y_tree_find(ow.a11y_tree, id)) {
                    nodes.emplace_back(n, owner);
                }
            }
        }
        for (vx_widget *h : ow.key_hooks) {
            if (members.count(h) != 0U) {
                hooked.push_back(h);
            }
        }
        np->children.reserve(np->children.size() + 1);
        nw.key_hooks.reserve(nw.key_hooks.size() + hooked.size());
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    // Popups opened from inside the subtree close; a drag from or onto it ends.
    for (vx_widget *x : sub) {
        if (x->is_open()) {
            x->close();
        }
    }
    App &app = ow.app;
    if (app.drag.active && (members.count(app.drag.source) != 0U || members.count(app.drag.target) != 0U)) {
        leave_current(app);
        app.end_drag(VX_DRAG_ACTION_NONE);
    }
    vx_widget *focused = members.count(ow.focus) != 0U ? ow.focus : nullptr;
    const bool focus_visible = ow.focus_visible;
    if (w->placed) {
        ow.damage(inset(w->visible, -4.0f, -4.0f));
    }
    for (vx_widget *x : sub) {
        ow.widget_destroyed(x); // focus, hover, capture, tooltips, hooks, highlight
    }
    for (const auto &[n, owner] : nodes) {
        ow.node_owner.erase(vx_a11y_node_get_id(n));
    }

    // Widget tree.
    vx_widget *old_parent = w->parent;
    auto it = std::find_if(old_parent->children.begin(), old_parent->children.end(),
                           [w](const std::unique_ptr<vx_widget> &c) { return c.get() == w; });
    std::unique_ptr<vx_widget> owned = std::move(*it);
    old_parent->children.erase(it);
    const size_t at = std::min(index, np->children.size());
    np->children.insert(np->children.begin() + static_cast<std::ptrdiff_t>(at), std::move(owned));
    w->parent = np;

    // Layout: after the in-flow siblings before it.
    if (vx_layout_node *lp = vx_layout_node_parent(w->node)) {
        vx_layout_node_remove_child(lp, w->node);
    }
    size_t layout_index = 0;
    for (size_t i = 0; i < at; ++i) {
        const vx_widget *c = np->children[i].get();
        if (!c->overlay && c->node != nullptr && vx_layout_node_parent(c->node) == np->content_node()) {
            ++layout_index;
        }
    }
    vx_layout_node *content = np->content_node();
    vx_layout_node_insert_child(content, w->node, std::min(layout_index, vx_layout_node_child_count(content)));

    for (vx_widget *x : sub) {
        x->window = &nw;
        x->placed = false;
    }

    // Accessibility: the subtree's nodes move to the new parent's node,
    // before the node of the next sibling that has one.
    vx_a11y_node *a11y_parent = nullptr;
    for (vx_widget *p = np; p != nullptr && a11y_parent == nullptr; p = p->parent) {
        a11y_parent = p->a11y;
    }
    if (a11y_parent == nullptr && nw.a11y_tree != nullptr) {
        a11y_parent = vx_a11y_tree_root(nw.a11y_tree);
    }
    if (a11y_parent != nullptr) {
        size_t a11y_index = SIZE_MAX;
        for (size_t i = at + 1; i < np->children.size() && a11y_index == SIZE_MAX; ++i) {
            vx_a11y_node *next = np->children[i]->a11y;
            if (next != nullptr && vx_a11y_node_parent(next) == a11y_parent) {
                for (size_t k = 0; k < vx_a11y_node_child_count(a11y_parent); ++k) {
                    if (vx_a11y_node_child_at(a11y_parent, k) == next) {
                        a11y_index = k;
                    }
                }
            }
        }
        for (vx_widget *x : sub) {
            if (x->a11y == nullptr) {
                continue;
            }
            bool covered = false; // an ancestor inside the subtree moves it
            for (vx_widget *p = x->parent; p != nullptr && p != np && !covered; p = p->parent) {
                covered = p->a11y != nullptr && members.count(p) != 0U;
            }
            if (!covered) {
                vx_a11y_node_move(x->a11y, a11y_parent, x == w ? a11y_index : SIZE_MAX);
            }
        }
    }
    for (const auto &[n, owner] : nodes) {
        nw.register_node(owner, n);
    }
    ow.a11y_dirty = true;
    nw.a11y_dirty = true;
    for (vx_widget *h : hooked) {
        nw.key_hooks.push_back(h);
    }

    // The new window's theme and fonts.
    for (vx_widget *x : sub) {
        x->on_theme_changed();
        if (x->node != nullptr) {
            vx_layout_node_mark_dirty(x->node);
        }
        x->update_a11y();
    }
    ow.request_layout();
    nw.request_layout();
    ow.update_drop_formats();
    if (&nw != &ow) {
        nw.update_drop_formats();
    }
    if (focused != nullptr && focused->can_focus()) {
        nw.set_focus(focused, focus_visible && &nw == &ow);
    }
    return VX_OK;
}

vx_result dock(App &app, size_t index) {
    App::PopOut p = app.popouts[index];
    UiWindow *home = p.home_window;
    if (home == nullptr || home->closed) {
        return VX_ERROR_INVALID_STATE; // nowhere to go: it stays out
    }
    vx_widget *parent = p.home_parent != nullptr ? p.home_parent : home->root.get();
    const vx_result r = reparent(p.widget, parent, p.home_index);
    if (r != VX_OK) {
        return r;
    }
    app.popouts.erase(app.popouts.begin() + static_cast<std::ptrdiff_t>(index));
    // Closed after the current event (the dock may come from a widget in it).
    if (p.window != nullptr && !p.window->closed) {
        p.window->destroy_resources();
    }
    if (p.window != nullptr &&
        std::find(app.closing_popouts.begin(), app.closing_popouts.end(), p.window) == app.closing_popouts.end()) {
        try {
            app.closing_popouts.push_back(p.window);
        } catch (const std::bad_alloc &) {
        }
    }
    p.widget->emit(VX_WIDGET_ON_DOCK);
    vx_wake_event_loop();
    return VX_OK;
}

size_t find_popout(const App &app, const vx_widget *w) {
    for (size_t i = 0; i < app.popouts.size(); ++i) {
        if (app.popouts[i].widget == w) {
            return i;
        }
    }
    return SIZE_MAX;
}

} // namespace

} // namespace vexel::ui

using vexel::ui::App;
using vexel::ui::UiWindow;

extern "C" {

// Open windows only: a closed window (its close button, a docked pop-out,
// an answered built-in dialog) is gone for the app even before vx_app_run
// frees it.
size_t vx_app_window_count(const vx_app *app) {
    if (app == nullptr) {
        return 0U;
    }
    size_t n = 0;
    for (const auto &w : app->windows) {
        n += w->closed ? 0U : 1U;
    }
    return n;
}

vx_ui_window *vx_app_window_at(const vx_app *app, size_t index) {
    if (app == nullptr) {
        return nullptr;
    }
    for (const auto &w : app->windows) {
        if (!w->closed) {
            if (index == 0) {
                return w.get();
            }
            --index;
        }
    }
    return nullptr;
}

vx_result vx_app_set_quit_on_last_window_closed(vx_app *app, bool quit) {
    if (app == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    app->quit_on_last_window = quit;
    if (!quit && !app->loop_retained) {
        vx_loop_retain();
        app->loop_retained = true;
    } else if (quit && app->loop_retained) {
        vx_loop_release();
        app->loop_retained = false;
    }
    return VX_OK;
}

vx_result vx_ui_window_set_owner(vx_ui_window *window, vx_ui_window *owner) {
    if (window == nullptr || window == owner || (owner != nullptr && &owner->app != &window->app)) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    for (const UiWindow *o = owner; o != nullptr; o = o->owner) {
        if (o == window) {
            return VX_ERROR_INVALID_ARGUMENT; // a cycle
        }
    }
    if (window->closed || (owner != nullptr && owner->closed)) {
        return VX_ERROR_INVALID_STATE;
    }
    const vx_result r = vx_window_set_owner(window->window, owner != nullptr ? owner->window : nullptr);
    if (r == VX_OK) {
        window->owner = owner;
    }
    return r;
}

vx_ui_window *vx_ui_window_get_owner(const vx_ui_window *window) {
    return window != nullptr ? static_cast<vx_ui_window *>(window->owner) : nullptr;
}

vx_result vx_widget_reparent(vx_widget *widget, vx_widget *new_parent, size_t index) {
    if (widget == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    if (vexel::ui::find_popout(widget->app(), widget) != SIZE_MAX) {
        return VX_ERROR_INVALID_STATE; // dock it first
    }
    return vexel::ui::reparent(widget, new_parent, index);
}

vx_result vx_widget_pop_out(vx_widget *widget, const vx_ui_window_desc *desc, vx_ui_window **out_window) {
    if (out_window != nullptr) {
        *out_window = nullptr;
    }
    if (widget == nullptr || widget->parent == nullptr || widget->overlay ||
        (desc != nullptr && desc->struct_size < sizeof(vx_ui_window_desc))) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    App &app = widget->app();
    if (vexel::ui::find_popout(app, widget) != SIZE_MAX || widget->window->closed) {
        return VX_ERROR_INVALID_STATE;
    }
    app.destroy_closed_popouts();
    UiWindow &home = *widget->window;
    std::string title;
    vx_ui_window_desc d{};
    if (desc != nullptr) {
        d = *desc;
        d.struct_size = sizeof(d);
    } else {
        try {
            title = widget->a11y_label().empty() ? app.name : widget->a11y_label();
        } catch (const std::bad_alloc &) {
            return VX_ERROR_OUT_OF_MEMORY;
        }
        d.struct_size = sizeof(d);
        d.title = title.c_str();
        const float chrome_h = home.titlebar_height();
        d.width = std::max(240, static_cast<int32_t>(std::ceil(widget->frame.width)) + 32);
        d.height = std::max(160, static_cast<int32_t>(std::ceil(widget->frame.height + chrome_h)) + 32);
        d.flags = VX_WINDOW_RESIZABLE;
        d.chrome = home.chrome;
    }
    App::PopOut record;
    record.widget = widget;
    record.home_window = &home;
    record.home_parent = widget->parent;
    for (size_t i = 0; i < widget->parent->children.size(); ++i) {
        if (widget->parent->children[i].get() == widget) {
            record.home_index = i;
        }
    }
    record.home_size = widget->frame;
    try {
        app.popouts.reserve(app.popouts.size() + 1);
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    vx_ui_window *pw = nullptr;
    vx_result r = vx_ui_window_create(static_cast<vx_app *>(&app), &d, &pw);
    if (r != VX_OK) {
        return r;
    }
    vx_ui_window_set_owner(pw, static_cast<vx_ui_window *>(&home));
    r = vexel::ui::reparent(widget, pw->root.get(), SIZE_MAX);
    if (r != VX_OK) {
        vx_ui_window_destroy(pw);
        return r;
    }
    record.window = pw;
    app.popouts.push_back(record);
    widget->emit(VX_WIDGET_ON_DOCK);
    if (out_window != nullptr) {
        *out_window = pw;
    }
    return VX_OK;
}

vx_result vx_widget_dock(vx_widget *widget) {
    if (widget == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    App &app = widget->app();
    const size_t i = vexel::ui::find_popout(app, widget);
    if (i == SIZE_MAX) {
        return VX_ERROR_INVALID_STATE;
    }
    return vexel::ui::dock(app, i);
}

vx_ui_window *vx_widget_popout_window(const vx_widget *widget) {
    if (widget == nullptr) {
        return nullptr;
    }
    const size_t i = vexel::ui::find_popout(widget->app(), widget);
    return i == SIZE_MAX ? nullptr : static_cast<vx_ui_window *>(widget->app().popouts[i].window);
}

vx_result vx_widget_set_drag_source(vx_widget *widget, const vx_drag_source_desc *desc) {
    if (widget == nullptr || (desc != nullptr && (desc->struct_size < sizeof(vx_drag_source_desc) ||
                                                  desc->provide == nullptr))) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    if (desc == nullptr) {
        widget->drag_source = vx_drag_source_desc{};
        if (widget->window->drag_press == widget) {
            widget->window->drag_press = nullptr;
        }
        return VX_OK;
    }
    widget->drag_source = *desc;
    widget->drag_source.struct_size = sizeof(vx_drag_source_desc);
    return VX_OK;
}

vx_result vx_widget_set_drop_target(vx_widget *widget, uint32_t formats, vx_drop_fn callback, void *userdata) {
    if (widget == nullptr || (formats & ~static_cast<uint32_t>(VX_DRAG_FORMAT_TEXT | VX_DRAG_FORMAT_FILES)) != 0U ||
        (formats != 0U && callback == nullptr)) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    widget->drop_formats = formats;
    widget->drop_fn = formats != 0U ? callback : nullptr;
    widget->drop_userdata = formats != 0U ? userdata : nullptr;
    UiWindow &win = *widget->window;
    if (formats == 0U) {
        if (win.drop_highlight == widget) {
            win.set_drop_highlight(nullptr);
        }
        if (win.os_drop_widget == widget) {
            win.os_drop_widget = nullptr;
        }
        widget->app().forget_in_drag(widget); // out of any drag's targets
    }
    win.update_drop_formats();
    return VX_OK;
}

vx_widget *vx_ui_window_drop_highlight(const vx_ui_window *window) {
    return window != nullptr ? window->drop_highlight : nullptr;
}

vx_result vx_widget_start_keyboard_drag(vx_widget *source) {
    if (source == nullptr || source->drag_source.provide == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    App &app = source->app();
    if (app.drag.active) {
        return VX_ERROR_INVALID_STATE;
    }
    if (!source->is_enabled_in_tree()) {
        return VX_ERROR_INVALID_STATE;
    }
    try {
        if (!vexel::ui::begin_drag(app, source, true)) {
            return VX_ERROR_INVALID_STATE;
        }
        // Targets of the source's window first, then the other windows.
        std::vector<UiWindow *> order{source->window};
        for (auto &w : app.windows) {
            if (w.get() != source->window) {
                order.push_back(w.get());
            }
        }
        for (UiWindow *w : order) {
            if (w->closed || !w->root) {
                continue;
            }
            // Tree order (depth first) reads like the focus ring.
            std::vector<vx_widget *> stack{w->root.get()};
            while (!stack.empty()) {
                vx_widget *x = stack.back();
                stack.pop_back();
                if (x != source && vexel::ui::accepts(x, app.drag.formats)) {
                    app.drag.candidates.push_back(x);
                }
                for (auto c = x->children.rbegin(); c != x->children.rend(); ++c) {
                    if (!(*c)->overlay) {
                        stack.push_back(c->get());
                    }
                }
            }
        }
    } catch (const std::bad_alloc &) {
        app.drag = App::WidgetDrag{};
        return VX_ERROR_OUT_OF_MEMORY;
    }
    for (size_t i = 0; i < app.drag.candidates.size(); ++i) {
        if (!app.drag.active) {
            break;
        }
        if (vexel::ui::enter_candidate(app, i)) {
            return VX_OK;
        }
    }
    if (app.drag.active) {
        app.end_drag(VX_DRAG_ACTION_NONE);
    }
    return VX_ERROR_NOT_FOUND; // no target accepts it
}

bool vx_app_drag_active(const vx_app *app) { return app != nullptr && app->drag.active; }

} // extern "C"
