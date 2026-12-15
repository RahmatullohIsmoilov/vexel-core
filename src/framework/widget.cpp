// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The VexelUI Authors
//
// vexel-ui (Layer 2): the widget base class and the widget C API.
//
// Every widget owns a vexel-layout node; in-flow children's nodes hang
// under their parent's content node, so one vx_layout_compute() solves a
// whole window (scroll view contents and overlays are separate roots).
// Every widget also owns a vexel-a11y node under its parent's node, so the
// accessibility tree mirrors the widget tree automatically.

#include <ui_internal.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <initializer_list>
#include <new>

using vexel::ui::App;
using vexel::ui::UiWindow;
using vexel::ui::contains;
using vexel::ui::inset;
using vexel::ui::intersect;

vx_widget::vx_widget(uint32_t k, UiWindow *w) : kind(k), window(w) {}

vx_widget::~vx_widget() {
    unbind_all();
    // Children first: each detaches and destroys its own layout node, so
    // ours has no children left when it is destroyed below.
    while (!children.empty()) {
        children.pop_back();
    }
    if (window != nullptr) {
        window->app.widget_gone(this);
        window->widget_destroyed(this);
        if (a11y != nullptr) {
            window->unregister_node(a11y);
            vx_a11y_node_remove(a11y);
            a11y = nullptr;
        }
    }
    if (node != nullptr) {
        if (vx_layout_node *p = vx_layout_node_parent(node)) {
            vx_layout_node_remove_child(p, node);
        }
        if (window == nullptr || window->root_node.get() != node) {
            vx_layout_node_destroy(node);
        }
        node = nullptr;
    }
}

namespace vexel::ui {

vx_size measure_widget(vx_layout_node *node, vx_size available, void *userdata) {
    (void)node;
    auto *w = static_cast<vx_widget *>(userdata);
    return w->measure(available);
}

} // namespace vexel::ui

bool vx_widget::can_focus() const { return focusable() && is_enabled_in_tree() && is_shown_in_tree(); }

bool vx_widget::is_shown_in_tree() const {
    for (const vx_widget *w = this; w != nullptr; w = w->parent) {
        if (!w->shown) {
            return false;
        }
        if (w->overlay) {
            return w->is_open();
        }
    }
    return true;
}

bool vx_widget::is_enabled_in_tree() const {
    for (const vx_widget *w = this; w != nullptr; w = w->parent) {
        if (!w->enabled) {
            return false;
        }
    }
    return true;
}

bool vx_widget::has_focus() const { return window != nullptr && window->focus == this; }

App &vx_widget::app() const { return window->app; }
const vexel::ui::Theme &vx_widget::theme() const { return window->theme; }
vx_text_context *vx_widget::text_context() const { return window->app.text; }

vx_font *vx_widget::font(float scale_size, uint32_t weight) const {
    return window->app.font(window->font_family(), window->theme.font_size * scale_size, weight);
}

float vx_widget::control_height() const { return std::round(window->theme.font_size * 2.3f); }

void vx_widget::invalidate() {
    if (placed && window != nullptr) {
        window->damage(inset(visible, -4.0f, -4.0f)); // focus rings draw just outside
    }
}

void vx_widget::invalidate(const vx_rect &r) {
    if (window != nullptr) {
        window->damage(intersect(r, inset(visible, -4.0f, -4.0f)));
    }
}

void vx_widget::relayout() {
    if (node != nullptr) {
        vx_layout_node_mark_dirty(node);
    }
    if (window != nullptr) {
        window->request_layout();
    }
    invalidate();
}

void vx_widget::emit(uint32_t signal) {
    const std::vector<vexel::ui::Connection> copy = connections;
    for (const vexel::ui::Connection &c : copy) {
        if (c.signal == signal && c.fn != nullptr) {
            c.fn(this, signal, c.userdata);
        }
    }
}

void vx_widget::notify_value_binding() {
    if (vx_signal *s = bindings[VX_WIDGET_PROP_VALUE]) {
        vx_signal_set_number(s, get_value());
    }
}

void vx_widget::notify_text_binding() {
    if (vx_signal *s = bindings[VX_WIDGET_PROP_TEXT]) {
        if (s->kind == VX_SIGNAL_TEXT) {
            vx_signal_set_text(s, text.c_str());
        }
    }
}

void vx_widget::text_changed(bool from_user) {
    (void)from_user;
    relayout();
    update_a11y();
}

void vx_widget::on_hover(bool inside) {
    hovered = inside;
    invalidate();
}

void vx_widget::on_focus(bool focused) {
    (void)focused;
    invalidate();
    emit(VX_WIDGET_ON_FOCUS);
}

void vx_widget::paint(vexel::ui::Painter &p) { (void)p; }

vx_widget *vx_widget::hit_test(vx_point p) {
    if (!shown || !contains(visible, p)) {
        return nullptr;
    }
    for (auto it = children.rbegin(); it != children.rend(); ++it) {
        if ((*it)->overlay) {
            continue;
        }
        if (vx_widget *h = (*it)->hit_test(p)) {
            return h;
        }
    }
    return this;
}

void vx_widget::update_a11y() {
    if (a11y == nullptr) {
        return;
    }
    vx_a11y_node_set_label(a11y, a11y_label().c_str());
    uint32_t state = 0;
    if (focusable()) {
        state |= VX_A11Y_STATE_FOCUSABLE;
    }
    if (!is_enabled_in_tree()) {
        state |= VX_A11Y_STATE_DISABLED;
    }
    if (!is_shown_in_tree()) {
        state |= VX_A11Y_STATE_HIDDEN;
    }
    vx_a11y_node_set_state(a11y, state);
    if (placed) {
        vx_a11y_node_set_bounds(a11y, &frame);
    }
    if (window != nullptr) {
        window->a11y_dirty = true;
    }
}

bool vx_widget::on_a11y_action(const vexel::ui::A11yAction &action) {
    switch (action.action) {
    case VX_A11Y_ACTION_FOCUS:
        if (can_focus()) {
            window->set_focus(this, true);
            return true;
        }
        return false;
    case VX_A11Y_ACTION_CLICK:
        if (is_enabled_in_tree()) {
            activate();
            return true;
        }
        return false;
    case VX_A11Y_ACTION_SCROLL_INTO_VIEW:
        vx_widget_scroll_into_view(this);
        return true;
    case VX_A11Y_ACTION_SHOW_CONTEXT_MENU:
        if (context_menu != nullptr) {
            const vx_point at{frame.x + 4.0f, frame.y + frame.height};
            context_menu->open(&at);
            return true;
        }
        return false;
    default:
        return false;
    }
}

bool vx_widget::owns_a11y_node(vx_a11y_node_id id) const {
    return a11y != nullptr && vx_a11y_node_get_id(a11y) == id;
}

void vx_widget::apply_binding(uint32_t property) {
    vx_signal *s = bindings[property];
    if (s == nullptr) {
        return;
    }
    switch (property) {
    case VX_WIDGET_PROP_TEXT: {
        std::string t;
        if (s->kind == VX_SIGNAL_TEXT) {
            t = s->text;
        } else {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%g", s->number);
            t = buf;
        }
        if (t != text) {
            text = std::move(t);
            text_changed(false);
        }
        break;
    }
    case VX_WIDGET_PROP_VALUE:
        if (s->kind == VX_SIGNAL_NUMBER && has_value()) {
            set_value(s->number, false);
        }
        break;
    case VX_WIDGET_PROP_ENABLED:
        vx_widget_set_enabled(this, s->kind == VX_SIGNAL_NUMBER ? s->number != 0.0 : !s->text.empty());
        break;
    case VX_WIDGET_PROP_VISIBLE:
        vx_widget_set_visible(this, s->kind == VX_SIGNAL_NUMBER ? s->number != 0.0 : !s->text.empty());
        break;
    default:
        break;
    }
}

void vx_widget::unbind_all() {
    for (uint32_t p = 0; p < 4; ++p) {
        vexel::ui::signal_unbind(this, p);
    }
}

void vx_widget::apply_style_defaults() {
    vx_layout_style st{};
    vx_layout_style_init(&st);
    switch (kind) {
    case VX_WIDGET_COLUMN:
        st.direction = VX_FLEX_COLUMN;
        st.row_gap = 8.0f;
        st.align_items = VX_ALIGN_START;
        break;
    case VX_WIDGET_ROW:
        st.direction = VX_FLEX_ROW;
        st.column_gap = 8.0f;
        st.align_items = VX_ALIGN_CENTER;
        break;
    default:
        break;
    }
    default_style(st);
    vx_layout_node_set_style(node, &st);
}

// ---- C API ---------------------------------------------------------------------------

namespace vexel::ui {

vx_result attach_widget(vx_widget *parent, std::unique_ptr<vx_widget> w, vx_widget **out) {
    UiWindow &win = *parent->window;
    vx_widget *raw = w.get();
    raw->parent = parent;
    if (vx_layout_node_create(&raw->node) != VX_OK) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    raw->apply_style_defaults();
    if (raw->measures()) {
        vx_layout_node_set_measure(raw->node, vexel::ui::measure_widget, raw);
    }
    if (!raw->overlay) {
        if (vx_layout_node_append_child(parent->content_node(), raw->node) != VX_OK) {
            return VX_ERROR_OUT_OF_MEMORY; // ~vx_widget destroys the node
        }
    }
    // Accessibility node under the nearest ancestor that has one.
    vx_a11y_node *parent_node = nullptr;
    for (vx_widget *p = parent; p != nullptr && parent_node == nullptr; p = p->parent) {
        parent_node = p->a11y;
    }
    if (parent_node == nullptr && win.a11y_tree != nullptr) {
        parent_node = vx_a11y_tree_root(win.a11y_tree);
    }
    if (parent_node != nullptr && vx_a11y_node_add_child(parent_node, raw->a11y_role(), &raw->a11y) == VX_OK) {
        win.register_node(raw, raw->a11y);
    }
    try {
        parent->children.push_back(std::move(w));
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    raw->on_theme_changed();
    raw->update_a11y();
    raw->relayout();
    if (out != nullptr) {
        *out = raw;
    }
    return VX_OK;
}

} // namespace vexel::ui

using vexel::ui::attach_widget;

namespace {

bool is_kind(const vx_widget *w, std::initializer_list<uint32_t> kinds) {
    return w != nullptr && std::find(kinds.begin(), kinds.end(), w->kind) != kinds.end();
}

bool opens(const vx_widget *w) {
    return is_kind(w, {VX_WIDGET_MODAL, VX_WIDGET_CONTEXT_MENU, VX_WIDGET_DROPDOWN, VX_WIDGET_MENU,
                       VX_WIDGET_DATE_PICKER, VX_WIDGET_COLOR_PICKER, VX_WIDGET_TOOLTIP});
}

} // namespace

extern "C" {

vx_result vx_widget_create(vx_widget *parent, uint32_t kind, vx_widget **out_widget) {
    if (out_widget != nullptr) {
        *out_widget = nullptr;
    }
    if (parent == nullptr || out_widget == nullptr || kind == VX_WIDGET_CUSTOM || kind > VX_WIDGET_COLOR_PICKER) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    std::unique_ptr<vx_widget> w;
    try {
        w = vexel::ui::make_widget(kind, parent->window);
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    if (!w) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    return attach_widget(parent, std::move(w), out_widget);
}

vx_result vx_widget_create_custom(vx_widget *parent, vx_widget_class_id class_id, vx_widget **out_widget) {
    if (out_widget != nullptr) {
        *out_widget = nullptr;
    }
    if (parent == nullptr || out_widget == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    vx_widget_class_vtable vt{};
    if (!vexel::ui::widget_class_vtable(class_id, vt)) {
        return VX_ERROR_NOT_FOUND;
    }
    std::unique_ptr<vx_widget> w;
    try {
        w = vexel::ui::make_custom_widget(vt, parent->window);
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    if (!w) {
        return VX_ERROR_UNKNOWN; // the class's create() failed
    }
    return attach_widget(parent, std::move(w), out_widget);
}

void vx_widget_destroy(vx_widget *widget) {
    if (widget == nullptr || widget->parent == nullptr) {
        return; // the root belongs to its window
    }
    vx_widget *parent = widget->parent;
    widget->invalidate();
    if (widget->is_open()) {
        widget->close();
    }
    auto it = std::find_if(parent->children.begin(), parent->children.end(),
                           [widget](const std::unique_ptr<vx_widget> &c) { return c.get() == widget; });
    if (it == parent->children.end()) {
        return;
    }
    std::unique_ptr<vx_widget> owned = std::move(*it);
    parent->children.erase(it);
    UiWindow *win = owned->window;
    owned.reset();
    win->request_layout();
}

uint32_t vx_widget_get_kind(const vx_widget *widget) { return widget != nullptr ? widget->kind : 0U; }

vx_ui_window *vx_widget_window(const vx_widget *widget) {
    return widget != nullptr ? static_cast<vx_ui_window *>(widget->window) : nullptr;
}

vx_widget *vx_widget_parent(const vx_widget *widget) { return widget != nullptr ? widget->parent : nullptr; }

size_t vx_widget_child_count(const vx_widget *widget) { return widget != nullptr ? widget->children.size() : 0U; }

vx_widget *vx_widget_child_at(const vx_widget *widget, size_t index) {
    return widget != nullptr && index < widget->children.size() ? widget->children[index].get() : nullptr;
}

void *vx_widget_custom_instance(const vx_widget *widget) { return vexel::ui::custom_instance(widget); }

vx_result vx_widget_set_text(vx_widget *widget, const char *text_utf8) {
    if (widget == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    const char *t = text_utf8 != nullptr ? text_utf8 : "";
    if (widget->text == t) {
        return VX_OK;
    }
    try {
        widget->text = t;
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    widget->text_changed(false);
    widget->notify_text_binding();
    return VX_OK;
}

size_t vx_widget_get_text(const vx_widget *widget, char *buffer, size_t buffer_size) {
    if (widget == nullptr) {
        return vexel::ui::copy_out(std::string(), buffer, buffer_size);
    }
    return vexel::ui::copy_out(widget->text, buffer, buffer_size);
}

vx_result vx_widget_set_placeholder(vx_widget *widget, const char *text_utf8) {
    if (widget == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    try {
        widget->placeholder = vexel::ui::utf8_copy(text_utf8);
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    if (widget->a11y != nullptr) {
        vx_a11y_node_set_description(widget->a11y, widget->placeholder.c_str());
    }
    widget->invalidate();
    return VX_OK;
}

vx_result vx_widget_set_value(vx_widget *widget, double value) {
    if (widget == nullptr || !std::isfinite(value)) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    if (!widget->has_value()) {
        return VX_ERROR_UNSUPPORTED;
    }
    widget->set_value(value, false);
    return VX_OK;
}

double vx_widget_get_value(const vx_widget *widget) { return widget != nullptr ? widget->get_value() : 0.0; }

vx_result vx_widget_set_range(vx_widget *widget, double min, double max, double step) {
    if (widget == nullptr || !std::isfinite(min) || !std::isfinite(max) || !std::isfinite(step) || min > max ||
        step < 0.0) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    if (!is_kind(widget, {VX_WIDGET_SLIDER, VX_WIDGET_SPIN_BOX, VX_WIDGET_PROGRESS_BAR})) {
        return VX_ERROR_UNSUPPORTED;
    }
    widget->set_range(min, max, step);
    return VX_OK;
}

vx_result vx_widget_add_item(vx_widget *widget, const char *text_utf8) {
    if (widget == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    if (widget->kind != VX_WIDGET_DROPDOWN && widget->kind != VX_WIDGET_RADIO_GROUP &&
        widget->kind != VX_WIDGET_CONTEXT_MENU) {
        return VX_ERROR_UNSUPPORTED;
    }
    try {
        widget->items.push_back(vexel::ui::utf8_copy(text_utf8));
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    widget->items_changed();
    return VX_OK;
}

vx_result vx_widget_clear_items(vx_widget *widget) {
    if (widget == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    widget->items.clear();
    widget->items_changed();
    return VX_OK;
}

size_t vx_widget_item_count(const vx_widget *widget) { return widget != nullptr ? widget->items.size() : 0U; }

vx_result vx_widget_set_enabled(vx_widget *widget, bool enabled) {
    if (widget == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    if (widget->enabled == enabled) {
        return VX_OK;
    }
    widget->enabled = enabled;
    if (!enabled && widget->window->focus != nullptr) {
        for (vx_widget *f = widget->window->focus; f != nullptr; f = f->parent) {
            if (f == widget) {
                widget->window->set_focus(nullptr, false);
                break;
            }
        }
    }
    widget->invalidate();
    // Children's disabled state changes too.
    std::vector<vx_widget *> stack{widget};
    while (!stack.empty()) {
        vx_widget *w = stack.back();
        stack.pop_back();
        w->update_a11y();
        for (auto &c : w->children) {
            stack.push_back(c.get());
        }
    }
    return VX_OK;
}

bool vx_widget_is_enabled(const vx_widget *widget) { return widget != nullptr && widget->enabled; }

vx_result vx_widget_set_visible(vx_widget *widget, bool visible) {
    if (widget == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    if (widget->shown == visible) {
        return VX_OK;
    }
    widget->invalidate();
    widget->shown = visible;
    vx_layout_style st{};
    vx_layout_node_get_style(widget->node, &st);
    st.display = visible ? (st.display == VX_DISPLAY_NONE ? static_cast<uint32_t>(VX_DISPLAY_FLEX) : st.display)
                         : static_cast<uint32_t>(VX_DISPLAY_NONE);
    vx_layout_node_set_style(widget->node, &st);
    if (!visible && widget->window->focus != nullptr) {
        for (vx_widget *f = widget->window->focus; f != nullptr; f = f->parent) {
            if (f == widget) {
                widget->window->set_focus(nullptr, false);
                break;
            }
        }
    }
    widget->relayout();
    std::vector<vx_widget *> stack{widget};
    while (!stack.empty()) {
        vx_widget *w = stack.back();
        stack.pop_back();
        w->update_a11y();
        for (auto &c : w->children) {
            stack.push_back(c.get());
        }
    }
    return VX_OK;
}

bool vx_widget_is_visible(const vx_widget *widget) { return widget != nullptr && widget->shown; }

vx_result vx_widget_set_style(vx_widget *widget, const vx_layout_style *style) {
    if (widget == nullptr || style == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    vx_layout_style st = *style;
    if (!widget->shown) {
        st.display = VX_DISPLAY_NONE;
    }
    const vx_result r = vx_layout_node_set_style(widget->node, &st);
    if (r == VX_OK) {
        widget->relayout();
    }
    return r;
}

vx_result vx_widget_get_style(const vx_widget *widget, vx_layout_style *out_style) {
    if (widget == nullptr || out_style == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    return vx_layout_node_get_style(widget->node, out_style);
}

vx_result vx_widget_set_size(vx_widget *widget, float width, float height) {
    if (widget == nullptr || !std::isfinite(width) || !std::isfinite(height)) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    vx_layout_style st{};
    vx_layout_node_get_style(widget->node, &st);
    st.width = width > 0.0f ? vx_dimension{width, VX_UNIT_POINTS} : vx_dimension{0.0f, VX_UNIT_AUTO};
    st.height = height > 0.0f ? vx_dimension{height, VX_UNIT_POINTS} : vx_dimension{0.0f, VX_UNIT_AUTO};
    return vx_widget_set_style(widget, &st);
}

vx_result vx_widget_get_frame(const vx_widget *widget, vx_rect *out_frame) {
    if (widget == nullptr || out_frame == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    *out_frame = widget->frame;
    return VX_OK;
}

vx_result vx_widget_set_accessible_label(vx_widget *widget, const char *label_utf8) {
    if (widget == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    try {
        widget->has_label_override = label_utf8 != nullptr;
        widget->a11y_label_override = vexel::ui::utf8_copy(label_utf8);
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    widget->update_a11y();
    return VX_OK;
}

vx_a11y_node *vx_widget_a11y_node(const vx_widget *widget) { return widget != nullptr ? widget->a11y : nullptr; }

vx_result vx_widget_invalidate(vx_widget *widget) {
    if (widget == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    widget->invalidate();
    widget->window->flush();
    return VX_OK;
}

vx_result vx_widget_invalidate_layout(vx_widget *widget) {
    if (widget == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    widget->relayout();
    widget->window->flush();
    return VX_OK;
}

vx_result vx_widget_focus(vx_widget *widget) {
    if (widget == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    if (!widget->can_focus()) {
        return VX_ERROR_INVALID_STATE;
    }
    widget->window->set_focus(widget, widget->window->focus_visible);
    return VX_OK;
}

bool vx_widget_has_focus(const vx_widget *widget) { return widget != nullptr && widget->has_focus(); }

vx_result vx_widget_open(vx_widget *widget, const vx_point *at) {
    if (widget == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    if (!opens(widget)) {
        return VX_ERROR_UNSUPPORTED;
    }
    const bool ok = widget->open(at);
    widget->window->flush();
    return ok ? VX_OK : VX_ERROR_INVALID_STATE;
}

vx_result vx_widget_close(vx_widget *widget) {
    if (widget == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    if (!opens(widget)) {
        return VX_ERROR_UNSUPPORTED;
    }
    widget->close();
    widget->window->flush();
    return VX_OK;
}

bool vx_widget_is_open(const vx_widget *widget) { return widget != nullptr && widget->is_open(); }

vx_result vx_widget_set_context_menu(vx_widget *widget, vx_widget *menu) {
    if (widget == nullptr || (menu != nullptr && !is_kind(menu, {VX_WIDGET_CONTEXT_MENU, VX_WIDGET_MENU}))) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    widget->context_menu = menu;
    if (widget->a11y != nullptr && menu != nullptr) {
        vx_a11y_node_add_action(widget->a11y, VX_A11Y_ACTION_SHOW_CONTEXT_MENU);
    }
    return VX_OK;
}

vx_result vx_widget_connect(vx_widget *widget, uint32_t signal, vx_widget_fn callback, void *userdata,
                            uint32_t *out_connection_id) {
    if (widget == nullptr || callback == nullptr || signal > VX_WIDGET_ON_DOCK) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    static uint32_t next_id = 1;
    try {
        const uint32_t id = next_id++;
        widget->connections.push_back(vexel::ui::Connection{id, signal, callback, userdata});
        if (out_connection_id != nullptr) {
            *out_connection_id = id;
        }
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    return VX_OK;
}

vx_result vx_widget_disconnect(vx_widget *widget, uint32_t connection_id) {
    if (widget == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    auto it = std::find_if(widget->connections.begin(), widget->connections.end(),
                           [connection_id](const vexel::ui::Connection &c) { return c.id == connection_id; });
    if (it == widget->connections.end()) {
        return VX_ERROR_NOT_FOUND;
    }
    widget->connections.erase(it);
    return VX_OK;
}

vx_result vx_widget_bind(vx_widget *widget, uint32_t property, vx_signal *signal) {
    if (widget == nullptr || property > VX_WIDGET_PROP_VISIBLE ||
        (signal != nullptr && signal->app != &widget->window->app)) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    if (signal != nullptr && property == VX_WIDGET_PROP_VALUE &&
        (signal->kind != VX_SIGNAL_NUMBER || !widget->has_value())) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    vexel::ui::signal_bind(widget, property, signal);
    return VX_OK;
}

vx_result vx_list_view_set_source(vx_widget *list, size_t row_count, vx_list_text_fn text_fn, void *userdata) {
    if (list == nullptr || list->kind != VX_WIDGET_LIST_VIEW || (row_count > 0 && text_fn == nullptr)) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    return vexel::ui::list_view_set_source(list, row_count, text_fn, userdata);
}

vx_result vx_list_view_scroll_to(vx_widget *list, size_t row) {
    if (list == nullptr || list->kind != VX_WIDGET_LIST_VIEW) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    return vexel::ui::list_view_scroll_to(list, row);
}

vx_result vx_widget_scroll_into_view(vx_widget *widget) {
    if (widget == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    widget->window->layout_now();
    const vx_rect target = widget->frame;
    for (vx_widget *p = widget->parent; p != nullptr; p = p->parent) {
        if (p->is_scroller()) {
            p->scroll_to_show(target);
            widget->window->layout_now();
        }
    }
    return VX_OK;
}

// ---- Phase 4 widget pack ------------------------------------------------------------------

vx_result vx_widget_set_tooltip(vx_widget *widget, const char *text_utf8) {
    if (widget == nullptr || widget->kind == VX_WIDGET_TOOLTIP) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    vx_widget *tip = nullptr;
    for (auto &c : widget->children) {
        if (c->kind == VX_WIDGET_TOOLTIP) {
            tip = c.get();
            break;
        }
    }
    if (text_utf8 == nullptr || text_utf8[0] == '\0') {
        if (tip != nullptr) {
            vx_widget_destroy(tip);
        }
        return VX_OK;
    }
    if (tip == nullptr) {
        if (const vx_result r = vx_widget_create(widget, VX_WIDGET_TOOLTIP, &tip); r != VX_OK) {
            return r;
        }
    }
    return vx_widget_set_text(tip, text_utf8);
}

vx_result vx_tab_view_add_page(vx_widget *tabs, const char *title_utf8, vx_widget **out_page) {
    if (out_page != nullptr) {
        *out_page = nullptr;
    }
    if (!is_kind(tabs, {VX_WIDGET_TAB_VIEW})) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    return vexel::ui::tab_view_add_page(tabs, title_utf8 != nullptr ? title_utf8 : "", out_page);
}

vx_result vx_tree_view_add_node(vx_widget *tree, uint32_t parent_id, const char *text_utf8, uint32_t *out_id) {
    if (out_id != nullptr) {
        *out_id = 0;
    }
    if (!is_kind(tree, {VX_WIDGET_TREE_VIEW})) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    return vexel::ui::tree_view_add_node(tree, parent_id, text_utf8 != nullptr ? text_utf8 : "", out_id);
}

vx_result vx_tree_view_remove_node(vx_widget *tree, uint32_t id) {
    return is_kind(tree, {VX_WIDGET_TREE_VIEW}) ? vexel::ui::tree_view_remove_node(tree, id)
                                                : VX_ERROR_INVALID_ARGUMENT;
}

vx_result vx_tree_view_clear(vx_widget *tree) {
    return is_kind(tree, {VX_WIDGET_TREE_VIEW}) ? vexel::ui::tree_view_clear(tree) : VX_ERROR_INVALID_ARGUMENT;
}

vx_result vx_tree_view_set_node_text(vx_widget *tree, uint32_t id, const char *text_utf8) {
    return is_kind(tree, {VX_WIDGET_TREE_VIEW})
               ? vexel::ui::tree_view_set_node_text(tree, id, text_utf8 != nullptr ? text_utf8 : "")
               : VX_ERROR_INVALID_ARGUMENT;
}

size_t vx_tree_view_get_node_text(const vx_widget *tree, uint32_t id, char *buffer, size_t buffer_size) {
    if (!is_kind(tree, {VX_WIDGET_TREE_VIEW})) {
        return vexel::ui::copy_out(std::string(), buffer, buffer_size);
    }
    return vexel::ui::tree_view_get_node_text(tree, id, buffer, buffer_size);
}

vx_result vx_tree_view_set_expanded(vx_widget *tree, uint32_t id, bool expanded) {
    return is_kind(tree, {VX_WIDGET_TREE_VIEW}) ? vexel::ui::tree_view_set_expanded(tree, id, expanded)
                                                : VX_ERROR_INVALID_ARGUMENT;
}

bool vx_tree_view_is_expanded(const vx_widget *tree, uint32_t id) {
    return is_kind(tree, {VX_WIDGET_TREE_VIEW}) && vexel::ui::tree_view_is_expanded(tree, id);
}

size_t vx_tree_view_node_count(const vx_widget *tree) {
    return is_kind(tree, {VX_WIDGET_TREE_VIEW}) ? vexel::ui::tree_view_node_count(tree) : 0U;
}

vx_result vx_tree_view_scroll_to(vx_widget *tree, uint32_t id) {
    return is_kind(tree, {VX_WIDGET_TREE_VIEW}) ? vexel::ui::tree_view_scroll_to(tree, id)
                                                : VX_ERROR_INVALID_ARGUMENT;
}

vx_result vx_menu_bar_add_menu(vx_widget *bar, const char *title_utf8, vx_widget **out_menu) {
    if (out_menu != nullptr) {
        *out_menu = nullptr;
    }
    if (!is_kind(bar, {VX_WIDGET_MENU_BAR})) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    return vexel::ui::menu_bar_add_menu(bar, title_utf8 != nullptr ? title_utf8 : "", out_menu);
}

vx_result vx_menu_add_item(vx_widget *menu, const char *text_utf8, uint32_t key, uint32_t modifiers, uint32_t flags,
                           uint32_t *out_index) {
    if (!is_kind(menu, {VX_WIDGET_MENU}) ||
        (flags & ~static_cast<uint32_t>(VX_MENU_ITEM_DISABLED | VX_MENU_ITEM_CHECKABLE | VX_MENU_ITEM_CHECKED)) !=
            0U) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    return vexel::ui::menu_add_item(menu, text_utf8 != nullptr ? text_utf8 : "", key, modifiers, flags, false,
                                    out_index);
}

vx_result vx_menu_add_separator(vx_widget *menu, uint32_t *out_index) {
    if (!is_kind(menu, {VX_WIDGET_MENU})) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    return vexel::ui::menu_add_item(menu, "", 0, 0, 0, true, out_index);
}

vx_result vx_menu_set_item_enabled(vx_widget *menu, uint32_t index, bool enabled) {
    return is_kind(menu, {VX_WIDGET_MENU}) ? vexel::ui::menu_set_item_flag(menu, index, VX_MENU_ITEM_DISABLED, !enabled)
                                           : VX_ERROR_INVALID_ARGUMENT;
}

vx_result vx_menu_set_item_checked(vx_widget *menu, uint32_t index, bool checked) {
    return is_kind(menu, {VX_WIDGET_MENU}) ? vexel::ui::menu_set_item_flag(menu, index, VX_MENU_ITEM_CHECKED, checked)
                                           : VX_ERROR_INVALID_ARGUMENT;
}

bool vx_menu_is_item_checked(const vx_widget *menu, uint32_t index) {
    return is_kind(menu, {VX_WIDGET_MENU}) && vexel::ui::menu_item_has_flag(menu, index, VX_MENU_ITEM_CHECKED);
}

vx_result vx_splitter_set_vertical(vx_widget *splitter, bool vertical) {
    return is_kind(splitter, {VX_WIDGET_SPLITTER}) ? vexel::ui::splitter_set_vertical(splitter, vertical)
                                                   : VX_ERROR_INVALID_ARGUMENT;
}

vx_result vx_image_set_pixels(vx_widget *image, int32_t width, int32_t height, int32_t stride, const void *pixels,
                              bool premultiplied) {
    if (!is_kind(image, {VX_WIDGET_IMAGE}) || width < 0 || height < 0 ||
        ((width > 0 && height > 0) && (pixels == nullptr || stride < width * 4)) || width > 16384 ||
        height > 16384) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    return vexel::ui::image_set_pixels(image, width, height, stride, pixels, premultiplied);
}

vx_result vx_image_set_fit(vx_widget *image, uint32_t fit) {
    if (!is_kind(image, {VX_WIDGET_IMAGE}) || fit > VX_IMAGE_FIT_NONE) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    return vexel::ui::image_set_fit(image, fit);
}

vx_result vx_table_add_column(vx_widget *table, const char *title_utf8, float width) {
    if (!is_kind(table, {VX_WIDGET_TABLE}) || !std::isfinite(width)) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    return vexel::ui::table_add_column(table, title_utf8 != nullptr ? title_utf8 : "", width);
}

size_t vx_table_column_count(const vx_widget *table) {
    return is_kind(table, {VX_WIDGET_TABLE}) ? vexel::ui::table_column_count(table) : 0U;
}

vx_result vx_table_set_source(vx_widget *table, size_t row_count, vx_table_text_fn text_fn, void *userdata) {
    if (!is_kind(table, {VX_WIDGET_TABLE}) || (row_count > 0 && text_fn == nullptr)) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    return vexel::ui::table_set_source(table, row_count, text_fn, userdata);
}

vx_result vx_table_scroll_to(vx_widget *table, size_t row) {
    return is_kind(table, {VX_WIDGET_TABLE}) ? vexel::ui::table_scroll_to(table, row) : VX_ERROR_INVALID_ARGUMENT;
}

size_t vx_table_current_column(const vx_widget *table) {
    return is_kind(table, {VX_WIDGET_TABLE}) ? vexel::ui::table_current_column(table) : 0U;
}

vx_result vx_date_picker_set_date(vx_widget *picker, int32_t year, uint32_t month, uint32_t day) {
    if (!is_kind(picker, {VX_WIDGET_DATE_PICKER}) || !vexel::ui::valid_date(year, month, day)) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    picker->set_value(static_cast<double>(vexel::ui::days_from_civil(year, month, day)), false);
    return VX_OK;
}

vx_result vx_date_picker_get_date(const vx_widget *picker, int32_t *out_year, uint32_t *out_month,
                                  uint32_t *out_day) {
    if (!is_kind(picker, {VX_WIDGET_DATE_PICKER}) || out_year == nullptr || out_month == nullptr ||
        out_day == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    vexel::ui::civil_from_days(static_cast<int64_t>(std::llround(picker->get_value())), *out_year, *out_month,
                               *out_day);
    return VX_OK;
}

vx_result vx_color_picker_set_color(vx_widget *picker, vx_color color) {
    if (!is_kind(picker, {VX_WIDGET_COLOR_PICKER}) || !std::isfinite(color.r) || !std::isfinite(color.g) ||
        !std::isfinite(color.b)) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    return vexel::ui::color_picker_set(picker, color);
}

vx_result vx_color_picker_get_color(const vx_widget *picker, vx_color *out_color) {
    if (!is_kind(picker, {VX_WIDGET_COLOR_PICKER}) || out_color == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    return vexel::ui::color_picker_get(picker, out_color);
}

} // extern "C"
