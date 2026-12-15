// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The VexelUI Authors
//
// vexel-ui (Layer 2): framework windows.
//
// A vx_ui_window owns one vexel-window window, its canvas, its vexel-a11y
// tree and the widget tree. It draws the chrome preset (title bar and
// caption buttons) and answers the platform hit test for it, routes input
// to widgets (pointer capture, hover, keyboard focus ring, shortcuts,
// overlays), lays the tree out with vexel-layout, and turns every change
// into dirty rectangles: only damaged areas are repainted, and nothing at
// all happens while nothing changes.

#include <ui_internal.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <new>

namespace vexel::ui {

namespace {

bool event_handler(const vx_event *event, void *userdata) {
    return static_cast<UiWindow *>(userdata)->handle_event(*event);
}

uint32_t hit_test_handler(vx_window *window, vx_point p, void *userdata) {
    (void)window;
    return static_cast<UiWindow *>(userdata)->chrome_hit_test(p);
}

// May run on an AccessKit thread: queue it for the UI thread.
void a11y_action_handler(const vx_a11y_action_request *request, void *userdata) {
    auto *self = static_cast<UiWindow *>(userdata);
    A11yAction a;
    a.action = request->action;
    a.target = request->target;
    a.anchor = request->anchor;
    a.focus = request->focus;
    try {
        a.value = request->value_utf8 != nullptr ? request->value_utf8 : "";
        std::lock_guard<std::mutex> lock(self->a11y_mutex);
        self->a11y_queue.push_back(std::move(a));
    } catch (const std::bad_alloc &) {
        return;
    }
    vx_wake_event_loop();
}

bool is_drawn_preset(uint32_t chrome) {
    return chrome == VX_CHROME_MACOS || chrome == VX_CHROME_WIN11 || chrome == VX_CHROME_LINUX ||
           chrome == VX_CHROME_NONE;
}

vx_irect to_physical(const vx_rect &r, float scale, int32_t max_w, int32_t max_h) {
    const auto x0 = static_cast<int32_t>(std::floor(r.x * scale));
    const auto y0 = static_cast<int32_t>(std::floor(r.y * scale));
    const auto x1 = static_cast<int32_t>(std::ceil((r.x + r.width) * scale));
    const auto y1 = static_cast<int32_t>(std::ceil((r.y + r.height) * scale));
    const int32_t cx0 = std::clamp(x0, 0, max_w);
    const int32_t cy0 = std::clamp(y0, 0, max_h);
    const int32_t cx1 = std::clamp(x1, 0, max_w);
    const int32_t cy1 = std::clamp(y1, 0, max_h);
    return vx_irect{cx0, cy0, std::max(0, cx1 - cx0), std::max(0, cy1 - cy0)};
}

} // namespace

UiWindow::UiWindow(App &a) : app(a) {}

UiWindow::~UiWindow() {
    app.window_gone(this);
    cancel_tooltip_timer();
    tooltip_shown = nullptr;
    tooltip_pending = nullptr;
    overlays.clear();
    focus = nullptr;
    hover = nullptr;
    capture = nullptr;
    if (root) {
        root.reset(); // widgets first: they remove their layout and a11y nodes
    }
    root_node.reset();
    if (a11y_tree != nullptr) {
        vx_a11y_tree_destroy(a11y_tree);
        a11y_tree = nullptr;
    }
    if (canvas != nullptr) {
        vx_canvas_destroy(canvas);
        canvas = nullptr;
    }
    if (window != nullptr) {
        vx_window_destroy(window);
        window = nullptr;
    }
}

std::string UiWindow::font_family() const {
    return app.font_family.empty() ? std::string(preset_font_family(chrome)) : app.font_family;
}

void UiWindow::refresh_theme() {
    const char *builtin = builtin_theme_name(chrome, app.scheme);
    const std::string name = app.theme.empty() ? std::string(builtin) : app.theme;
    resolve_theme(name, builtin, theme);
    ++theme_generation;
    // Colors alone change nothing in the layout; a different font (size,
    // family chain resolving to another face) re-measures every widget.
    vx_font *const text_font = app.font(font_family(), theme.font_size, VX_FONT_WEIGHT_REGULAR);
    const bool fonts_changed = text_font != last_font_;
    last_font_ = text_font;
    if (root) {
        std::vector<vx_widget *> stack{root.get()};
        while (!stack.empty()) {
            vx_widget *w = stack.back();
            stack.pop_back();
            w->on_theme_changed();
            if (fonts_changed && w->node != nullptr) {
                vx_layout_node_mark_dirty(w->node);
            }
            for (auto &c : w->children) {
                stack.push_back(c.get());
            }
        }
    }
    layout_chrome();
    request_layout();
    damage(vx_rect{0.0f, 0.0f, width, height});
}

vx_result UiWindow::init(const vx_ui_window_desc &desc) {
    chrome = desc.chrome == VX_CHROME_APP_DEFAULT ? app.chrome : desc.chrome;
    if (chrome > VX_CHROME_LINUX) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    borderless = chrome != VX_CHROME_NATIVE;
    title = utf8_copy(desc.title);
    vx_window_desc wd{};
    wd.struct_size = sizeof(wd);
    wd.title = desc.title;
    wd.width = desc.width;
    wd.height = desc.height;
    wd.flags = (desc.flags & (VX_WINDOW_RESIZABLE | VX_WINDOW_TRANSPARENT)) | VX_WINDOW_HIDDEN;
    if (borderless) {
        wd.flags |= VX_WINDOW_BORDERLESS | VX_WINDOW_ROUNDED | VX_WINDOW_SHADOW;
    }
    wd.chrome = chrome;
    startup_mark("vx_ui_window_create");
    if (const vx_result r = vx_window_create(&wd, &window); r != VX_OK) {
        return r;
    }
    startup_mark("  window created");
    vx_window_set_event_callback(window, event_handler, this);
    if (borderless) {
        vx_window_set_hit_test_callback(window, hit_test_handler, this);
    }
    int32_t w = 0;
    int32_t h = 0;
    vx_window_get_size(window, &w, &h);
    width = static_cast<float>(w);
    height = static_cast<float>(h);
    scale = vx_window_get_dpi_scale(window);
    maximized = vx_window_is_maximized(window);

    if (const vx_result r = vx_a11y_tree_create(&a11y_tree); r != VX_OK) {
        return r;
    }
    vx_a11y_node *a11y_root = vx_a11y_tree_root(a11y_tree);
    vx_a11y_node_set_label(a11y_root, title.c_str());
    vx_a11y_tree_set_action_handler(a11y_tree, a11y_action_handler, this);
    static const char *const kCaptionLabels[3] = {"Minimize", "Maximize", "Close"};
    static const uint32_t kRegions[3] = {VX_HIT_MINIMIZE, VX_HIT_MAXIMIZE, VX_HIT_CLOSE};
    for (int i = 0; i < 3; ++i) {
        caption[i].region = kRegions[i];
        vx_a11y_node_add_child(a11y_root, VX_A11Y_ROLE_BUTTON, &caption[i].a11y);
        vx_a11y_node_set_label(caption[i].a11y, kCaptionLabels[i]);
        vx_a11y_node_add_action(caption[i].a11y, VX_A11Y_ACTION_CLICK);
    }
    startup_mark("  a11y tree created");

    refresh_theme();
    startup_mark("  theme and fonts");

    root = make_widget(VX_WIDGET_COLUMN, this);
    vx_layout_node *rn = nullptr;
    if (vx_layout_node_create(&rn) != VX_OK) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    root_node.reset(rn);
    root->node = rn;
    vx_layout_style st{};
    vx_layout_style_init(&st);
    st.direction = VX_FLEX_COLUMN;
    st.row_gap = 10.0f;
    st.align_items = VX_ALIGN_START;
    st.padding = vx_edges{16.0f, 16.0f, 16.0f, 16.0f};
    vx_layout_node_set_style(rn, &st);
    if (vx_a11y_node_add_child(a11y_root, VX_A11Y_ROLE_GROUP, &root->a11y) == VX_OK) {
        register_node(root.get(), root->a11y);
    }
    layout_chrome();
    request_layout();

    // A visible window is shown before its canvas is made: showing it takes
    // the OS 15-20 ms on Windows, the time the GPU device that vx_app_create
    // started on a thread (vx_render_prewarm) needs to be ready. Nothing is
    // drawn before the first paint event, which comes after the canvas.
    const bool visible = (desc.flags & VX_WINDOW_HIDDEN) == 0U;
    vx_result shown = VX_OK;
    if (visible) {
        shown = show_native();
    }

    vx_canvas_desc cd{};
    cd.struct_size = sizeof(cd);
    cd.backend = VX_RENDER_BACKEND_AUTO;
    cd.surface.struct_size = sizeof(cd.surface);
    vx_window_get_surface(window, &cd.surface);
    if (const vx_result r = vx_canvas_create(&cd, &canvas); r != VX_OK) {
        return r;
    }
    startup_mark("  canvas created");

    if (visible) {
        finish_show();
    }
    return shown;
}

vx_result UiWindow::show() {
    if (window == nullptr) {
        return VX_ERROR_INVALID_STATE;
    }
    const vx_result r = show_native();
    finish_show();
    return r;
}

vx_result UiWindow::show_native() {
    // UI Automation wants the provider before the window is first shown.
    vx_surface_desc surface{};
    surface.struct_size = sizeof(surface);
    vx_window_get_surface(window, &surface);
    const vx_result attached = vx_a11y_tree_attach(a11y_tree, &surface);
    (void)attached; // unsupported (headless, no AccessKit) is fine
    startup_mark("  a11y attached");
    const vx_result r = vx_window_show(window);
    startup_mark("  window shown");
    return r;
}

void UiWindow::finish_show() {
    update_a11y_window_bounds();
    vx_a11y_tree_set_window_focused(a11y_tree, vx_window_is_focused(window));
    damage(vx_rect{0.0f, 0.0f, width, height});
    flush();
    startup_mark("  first flush");
}

void UiWindow::destroy_resources() {
    closed = true;
    overlays.clear();
    capture = nullptr;
    if (a11y_tree != nullptr) {
        vx_a11y_tree_detach(a11y_tree);
    }
}

void UiWindow::release_native() {
    if (!closed) {
        return;
    }
    if (canvas != nullptr) {
        vx_canvas_destroy(canvas);
        canvas = nullptr;
    }
    if (window != nullptr) {
        vx_window_destroy(window);
        window = nullptr;
    }
}

// ---- damage and layout --------------------------------------------------------

void UiWindow::request_layout() { layout_dirty = true; }

void UiWindow::damage(const vx_rect &r) {
    const vx_rect clipped = intersect(r, vx_rect{0.0f, 0.0f, width, height});
    if (!empty(clipped)) {
        pending_damage = unite(pending_damage, clipped);
    }
}

void UiWindow::request_dim() {
    dim_pending = true;
}

void UiWindow::flush() {
    if (closed) {
        return;
    }
    if (layout_dirty) {
        layout_now();
    }
    if (dim_pending) {
        const vx_rect all{0.0f, 0.0f, width, height};
        vx_window_invalidate_rect(window, &all);
    }
    if (!empty(pending_damage)) {
        vx_window_invalidate_rect(window, &pending_damage);
        flushed_damage = unite(flushed_damage, pending_damage);
        pending_damage = vx_rect{0.0f, 0.0f, 0.0f, 0.0f};
    }
    publish_a11y();
    startup_mark("  a11y published");
}

vx_rect UiWindow::content_rect() const {
    const float t = titlebar_height();
    return vx_rect{0.0f, t, width, std::max(0.0f, height - t)};
}

void UiWindow::layout_now() {
    layout_dirty = false;
    if (!root) {
        return;
    }
    const uint64_t t0 = now_ns();
    startup_mark("layout");
    const vx_rect content = content_rect();
    vx_layout_compute(root_node.get(), vx_size{content.width, content.height});
    startup_mark("  measured");
    place(root.get(), vx_point{content.x, content.y}, content);
    for (vx_widget *o : overlays) {
        layout_overlay(o);
    }
    startup_mark("  placed");
    stats.last_layout_ms = static_cast<double>(now_ns() - t0) / 1.0e6;
    unpainted_layout_ms += stats.last_layout_ms; // counted in the next frame's time
}

void UiWindow::place(vx_widget *w, vx_point origin, const vx_rect &clip) {
    vx_rect f{0.0f, 0.0f, 0.0f, 0.0f};
    vx_layout_node_get_frame(w->node, &f);
    const vx_rect abs{origin.x + f.x, origin.y + f.y, f.width, f.height};
    const vx_rect vis = w->shown ? intersect(abs, clip) : vx_rect{0.0f, 0.0f, 0.0f, 0.0f};
    if (!w->placed || !same_rect(abs, w->frame) || !same_rect(vis, w->visible)) {
        if (w->placed) {
            damage(inset(w->visible, -4.0f, -4.0f));
        }
        w->frame = abs;
        w->visible = vis;
        w->placed = true;
        damage(inset(vis, -4.0f, -4.0f));
        if (w->a11y != nullptr) {
            vx_a11y_node_set_bounds(w->a11y, &abs);
            a11y_dirty = true;
        }
    }
    vx_point offset{0.0f, 0.0f};
    w->placed_self(offset);
    const vx_rect child_clip = w->clips_children() ? intersect(clip, abs) : clip;
    for (auto &c : w->children) {
        if (c->overlay) {
            continue;
        }
        place(c.get(), vx_point{abs.x + offset.x, abs.y + offset.y}, child_clip);
    }
}

void UiWindow::layout_overlay(vx_widget *o) {
    if (o->popup_in_self()) {
        return; // its popup is part of the widget itself
    }
    vx_point origin{0.0f, 0.0f};
    o->placed_self(origin); // overlays compute their own root and position
    const vx_rect abs = o->frame;
    for (auto &c : o->children) {
        place(c.get(), vx_point{abs.x, abs.y}, abs);
    }
}

// ---- painting -----------------------------------------------------------------

void UiWindow::paint(const vx_irect &device_damage) {
    if (canvas == nullptr || closed) {
        return;
    }
    startup_mark("paint");
    if (layout_dirty) {
        layout_now(); // timed into unpainted_layout_ms
    }
    const uint64_t t0 = now_ns();
    int32_t pw = 0;
    int32_t ph = 0;
    vx_window_get_pixel_size(window, &pw, &ph);
    // What changed under the overlays this frame (for a modal that just
    // opened, only this is repainted before it dims the rest in place).
    const vx_rect changed = unite(pending_damage, flushed_damage);
    const bool dim_only = dim_pending && overlays.size() == 1 && overlays.back()->kind == VX_WIDGET_MODAL &&
                          tooltip_shown == nullptr;
    if (dim_pending && !dim_only) {
        damage(vx_rect{0.0f, 0.0f, width, height}); // not just a modal: repaint all
    }
    dim_pending = false;
    // Damage found by the layout pass joins this frame.
    vx_irect d = device_damage;
    if (dim_only) {
        d = vx_irect{0, 0, pw, ph}; // the dim covers the whole window
    }
    if (!empty(pending_damage)) {
        const vx_irect extra = to_physical(pending_damage, scale, pw, ph);
        pending_damage = vx_rect{0.0f, 0.0f, 0.0f, 0.0f};
        if (extra.width > 0 && extra.height > 0) {
            const int32_t x0 = std::min(d.x, extra.x);
            const int32_t y0 = std::min(d.y, extra.y);
            const int32_t x1 = std::max(d.x + d.width, extra.x + extra.width);
            const int32_t y1 = std::max(d.y + d.height, extra.y + extra.height);
            d = d.width > 0 && d.height > 0 ? vx_irect{x0, y0, x1 - x0, y1 - y0} : extra;
        }
    }
    if (d.width <= 0 || d.height <= 0) {
        return;
    }
    const vx_rect logical{static_cast<float>(d.x) / scale, static_cast<float>(d.y) / scale,
                          static_cast<float>(d.width) / scale, static_cast<float>(d.height) / scale};
    if (vx_canvas_begin_frame(canvas, &d) != VX_OK) {
        return;
    }
    startup_mark("  frame begun");
    flushed_damage = vx_rect{0.0f, 0.0f, 0.0f, 0.0f};
    icons.build(scale, theme.titlebar_height >= 40.0f ? 8.0f : 10.0f);
    small_icons.build(scale, 12.0f);
    const vx_rect under = dim_only ? intersect(changed, logical) : logical;
    Painter p(canvas, scale, theme, icons, small_icons, under);
    if (!empty(under)) {
        if (dim_only) {
            p.push_clip(under);
        }
        vx_canvas_clear(canvas, theme.window_bg);
        const float t = titlebar_height();
        if (t > 0.0f && under.y < t) {
            paint_chrome(p);
        }
        const vx_rect content = content_rect();
        p.push_clip(content);
        paint_widget(root.get(), p);
        p.pop_clip();
        if (dim_only) {
            p.pop_clip();
        }
    }
    p.damage = logical; // overlays: the whole frame
    for (vx_widget *o : overlays) {
        o->paint_overlay(p);
        if (!o->popup_in_self()) {
            const vx_color saved = p.bg;
            p.bg = theme.surface;
            p.push_clip(o->frame);
            for (auto &c : o->children) {
                paint_widget(c.get(), p);
            }
            p.pop_clip();
            p.bg = saved;
        }
    }
    if (tooltip_shown != nullptr) {
        tooltip_shown->paint_overlay(p);
    }
    paint_drop_highlight(p);
    startup_mark("  widgets drawn");
    vx_canvas_end_frame(canvas);
    const uint64_t t1 = now_ns();
    stats.frames++;
    // A frame is the layout its input caused (often run before the paint
    // event, when the input was handled) plus the paint itself.
    stats.last_frame_ms = static_cast<double>(t1 - t0) / 1.0e6 + unpainted_layout_ms;
    unpainted_layout_ms = 0.0;
    stats.worst_frame_ms = std::max(stats.worst_frame_ms, stats.last_frame_ms);
    stats.last_present_ns = t1;
    stats.last_damage = d;
    stats.last_widgets_painted = p.widgets_painted;
    app.frame_presented();
}

void UiWindow::paint_widget(vx_widget *w, Painter &p) {
    if (!w->shown || !w->placed || w->overlay || empty(w->visible)) {
        return; // hidden, or scrolled out of its scroll view
    }
    // Focus rings draw up to 3 px outside the widget.
    if (empty(intersect(inset(w->visible, -4.0f, -4.0f), p.damage))) {
        return;
    }
    ++p.widgets_painted;
    w->paint(p);
    if (w->children.empty()) {
        return;
    }
    const bool clip = w->clips_children();
    if (clip) {
        p.push_clip(w->visible);
    }
    for (auto &c : w->children) {
        paint_widget(c.get(), p);
    }
    if (clip) {
        p.pop_clip();
    }
    w->paint_overlay(p); // scroll bars on top of the content
}

// ---- chrome presets -------------------------------------------------------------

float UiWindow::titlebar_height() const {
    if (chrome == VX_CHROME_NATIVE || chrome == VX_CHROME_NONE || window == nullptr ||
        vx_window_has_system_frame(window)) {
        return 0.0f;
    }
    return theme.titlebar_height;
}

void UiWindow::layout_chrome() {
    const float h = titlebar_height();
    for (int i = 0; i < 3; ++i) {
        vx_rect &r = caption[i].rect;
        switch (chrome) {
        case VX_CHROME_WIN11: // 46 x 32 rectangles at the top right: minimize, maximize, close
            r = vx_rect{width - 46.0f * static_cast<float>(3 - i), 0.0f, 46.0f, h};
            break;
        case VX_CHROME_LINUX: { // 24 px circles at the right of the header bar
            const float cx = width - 23.0f - 34.0f * static_cast<float>(2 - i);
            r = vx_rect{cx - 14.0f, h * 0.5f - 14.0f, 28.0f, 28.0f};
            break;
        }
        case VX_CHROME_MACOS: { // traffic lights at the top left: close, minimize, zoom
            static const int slot[3] = {1, 2, 0}; // minimize, maximize, close
            const float cx = 20.0f + 20.0f * static_cast<float>(slot[i]);
            r = vx_rect{cx - 8.0f, h * 0.5f - 8.0f, 16.0f, 16.0f};
            break;
        }
        default:
            r = vx_rect{0.0f, 0.0f, 0.0f, 0.0f};
            break;
        }
        if (caption[i].a11y != nullptr) {
            const bool shown = h > 0.0f;
            vx_a11y_node_set_bounds(caption[i].a11y, &r);
            vx_a11y_node_set_state(caption[i].a11y, shown ? 0U : static_cast<uint32_t>(VX_A11Y_STATE_HIDDEN));
            if (i == 1) {
                vx_a11y_node_set_label(caption[i].a11y, maximized ? "Restore" : "Maximize");
            }
        }
    }
    a11y_dirty = true;
}

uint32_t UiWindow::chrome_hit_test(vx_point p) {
    const uint32_t edge = vx_window_default_hit_test(window, p);
    if (edge != VX_HIT_CLIENT && edge != VX_HIT_CAPTION) {
        return edge; // resize borders win
    }
    const float h = titlebar_height();
    if (h <= 0.0f || p.y >= h) {
        return VX_HIT_CLIENT;
    }
    for (const CaptionButton &b : caption) {
        if (contains(b.rect, p)) {
            return b.region;
        }
    }
    return VX_HIT_CAPTION;
}

void UiWindow::paint_chrome(Painter &p) {
    const float h = titlebar_height();
    const vx_rect bar{0.0f, 0.0f, width, h};
    p.fill(bar, theme.titlebar_bg);
    const vx_color ink = active ? theme.titlebar_text : theme.titlebar_inactive;
    for (int i = 0; i < 3; ++i) {
        const vx_rect &r = caption[i].rect;
        const vx_point c{r.x + r.width * 0.5f, r.y + r.height * 0.5f};
        const Icon icon = i == 0 ? Icon::Minimize : i == 2 ? Icon::Close : maximized ? Icon::Restore : Icon::Maximize;
        const bool hot = caption_hover == i;
        if (chrome == VX_CHROME_WIN11) {
            if (hot) {
                p.fill(r, i == 2 ? theme.caption_close_hover : theme.caption_hover);
            }
            p.icon(icon, c, hot && i == 2 ? vx_color{1.0f, 1.0f, 1.0f, 1.0f} : ink);
        } else if (chrome == VX_CHROME_LINUX) {
            const vx_rect circle{c.x - 12.0f, c.y - 12.0f, 24.0f, 24.0f};
            p.round(circle, 12.0f, hot ? theme.control_hover : mix(theme.titlebar_bg, theme.control_pressed, 0.6f));
            p.icon(icon, c, ink);
        } else if (chrome == VX_CHROME_MACOS) {
            static const vx_color lights[3] = {{0.996f, 0.737f, 0.180f, 1.0f},  // minimize: yellow
                                               {0.157f, 0.784f, 0.251f, 1.0f},  // zoom: green
                                               {1.0f, 0.373f, 0.341f, 1.0f}};   // close: red
            const vx_rect circle{c.x - 6.0f, c.y - 6.0f, 12.0f, 12.0f};
            const bool lit = active || caption_hover >= 0;
            p.round(circle, 6.0f, lit ? lights[i] : theme.titlebar_inactive);
            if (caption_hover >= 0) {
                // Symbols appear on hover, as on macOS.
                const vx_color sym{0.3f, 0.1f, 0.05f, 0.75f};
                p.small_icons.draw(p.canvas, i == 2 ? Icon::Close : i == 0 ? Icon::Minimize : Icon::Maximize, c,
                                   p.scale, sym);
            }
        }
    }
    vx_font *f = app.font(font_family(), chrome == VX_CHROME_WIN11 ? 12.0f : theme.font_size,
                          chrome == VX_CHROME_WIN11 ? VX_FONT_WEIGHT_REGULAR : VX_FONT_WEIGHT_SEMIBOLD);
    title_text.update(app.text, f, title, -1.0f);
    const vx_size ts = title_text.size();
    float x = chrome == VX_CHROME_WIN11 ? 14.0f : (width - ts.width) * 0.5f;
    if (chrome == VX_CHROME_MACOS) {
        x = std::max(x, 80.0f);
    }
    float right = width;
    if (chrome == VX_CHROME_WIN11 || chrome == VX_CHROME_LINUX) {
        right = caption[0].rect.x - 8.0f;
    }
    const vx_rect clip{0.0f, 0.0f, std::max(0.0f, right), h};
    p.text(title_text, vx_point{x, (h - ts.height) * 0.5f}, ink, &clip);
    if (chrome != VX_CHROME_WIN11) {
        p.fill(vx_rect{0.0f, h - 1.0f, width, 1.0f}, theme.surface_border);
    }
}

vx_result UiWindow::set_chrome(uint32_t preset) {
    if (preset > VX_CHROME_LINUX) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    if (preset == chrome) {
        return VX_OK;
    }
    // Drawn presets switch among themselves on the same borderless window;
    // the OS frame (NATIVE) is chosen when the window is created.
    if (borderless != is_drawn_preset(preset)) {
        return VX_ERROR_UNSUPPORTED;
    }
    const vx_result r = vx_window_set_chrome(window, preset);
    if (VX_FAILED(r)) {
        return r;
    }
    chrome = preset;
    caption_hover = -1;
    refresh_theme();
    damage(vx_rect{0.0f, 0.0f, width, height});
    flush();
    return VX_OK;
}

// ---- focus --------------------------------------------------------------------

void UiWindow::collect_focusable(vx_widget *w, std::vector<vx_widget *> &out) {
    if (!w->shown || !w->is_enabled_in_tree()) {
        return;
    }
    if (w->focusable()) {
        out.push_back(w);
    }
    for (auto &c : w->children) {
        if (!c->overlay) {
            collect_focusable(c.get(), out);
        }
    }
}

void UiWindow::focus_next(bool backward) {
    vx_widget *top = top_overlay();
    if (top != nullptr && top->kind != VX_WIDGET_MODAL) {
        top->close(); // Tab leaves a menu or an open dropdown
        top = top_overlay();
    }
    std::vector<vx_widget *> ring;
    if (top != nullptr) {
        for (auto &c : top->children) {
            collect_focusable(c.get(), ring);
        }
    } else if (root) {
        collect_focusable(root.get(), ring);
    }
    if (ring.empty()) {
        return;
    }
    auto it = std::find(ring.begin(), ring.end(), focus);
    vx_widget *next = nullptr;
    if (it == ring.end()) {
        next = backward ? ring.back() : ring.front();
    } else if (backward) {
        next = it == ring.begin() ? ring.back() : *(it - 1);
    } else {
        next = (it + 1) == ring.end() ? ring.front() : *(it + 1);
    }
    set_focus(next, true);
}

void UiWindow::set_focus(vx_widget *w, bool visible) {
    if (w == focus) {
        if (visible != focus_visible) {
            focus_visible = visible;
            if (focus != nullptr) {
                focus->invalidate();
            }
        }
        return;
    }
    vx_widget *old = focus;
    focus = w;
    focus_visible = visible;
    if (tooltip_shown != nullptr || tooltip_pending != nullptr) {
        hide_tooltip(); // focus moved: the old tooltip no longer applies
    }
    if (old != nullptr) {
        old->on_focus(false);
    }
    if (w != nullptr) {
        w->on_focus(true);
        if (visible) {
            vx_widget_scroll_into_view(w);
            // Keyboard focus shows the widget's tooltip at once (WCAG
            // 1.4.13: what the pointer reveals, the keyboard reveals too).
            if (vx_widget *tip = tooltip_of(w); tip != nullptr && top_overlay() == nullptr) {
                show_tooltip(tip);
            }
        }
    }
    sync_a11y_focus();
}

void UiWindow::sync_a11y_focus() {
    if (a11y_tree == nullptr) {
        return;
    }
    vx_a11y_node *n = nullptr;
    vx_widget *top = top_overlay();
    if (top != nullptr && top->is_menu()) {
        n = top->a11y_focus_node();
    } else if (focus != nullptr) {
        n = focus->a11y_focus_node();
    }
    vx_a11y_tree_set_focus(a11y_tree, n != nullptr ? vx_a11y_node_get_id(n) : 0);
    a11y_dirty = true;
}

void UiWindow::widget_destroyed(vx_widget *w) {
    if (focus == w) {
        focus = nullptr;
        sync_a11y_focus();
    }
    if (hover == w) {
        hover = nullptr;
    }
    if (capture == w) {
        capture = nullptr;
    }
    if (tooltip_shown == w || tooltip_pending == w) {
        cancel_tooltip_timer();
        tooltip_shown = tooltip_shown == w ? nullptr : tooltip_shown;
        tooltip_pending = nullptr;
    }
    key_hooks.erase(std::remove(key_hooks.begin(), key_hooks.end(), w), key_hooks.end());
    if (drop_highlight == w) {
        drop_highlight = nullptr;
    }
    if (os_drop_widget == w) {
        os_drop_widget = nullptr;
        os_drop_answer = 0;
    }
    if (drag_press == w) {
        drag_press = nullptr;
    }
    overlays.erase(std::remove(overlays.begin(), overlays.end(), w), overlays.end());
    std::replace(focus_before_overlay.begin(), focus_before_overlay.end(), w, static_cast<vx_widget *>(nullptr));
}

void UiWindow::open_overlay(vx_widget *w) {
    if (std::find(overlays.begin(), overlays.end(), w) != overlays.end()) {
        return;
    }
    try {
        overlays.push_back(w);
        focus_before_overlay.push_back(focus);
    } catch (const std::bad_alloc &) {
        return;
    }
    if (hover != nullptr) {
        hover->on_hover(false);
        hover = nullptr;
    }
    request_layout();
    layout_now();
    w->invalidate();
}

void UiWindow::close_overlay(vx_widget *w) {
    auto it = std::find(overlays.begin(), overlays.end(), w);
    if (it == overlays.end()) {
        return;
    }
    const size_t index = static_cast<size_t>(it - overlays.begin());
    vx_widget *restore = index < focus_before_overlay.size() ? focus_before_overlay[index] : nullptr;
    w->invalidate();
    // Overlay areas (shadows, dimming) may reach beyond its frame.
    if (w->kind == VX_WIDGET_MODAL) {
        dim_pending = false;
        damage(vx_rect{0.0f, 0.0f, width, height});
    }
    overlays.erase(it);
    if (index < focus_before_overlay.size()) {
        focus_before_overlay.erase(focus_before_overlay.begin() + static_cast<std::ptrdiff_t>(index));
    }
    if (w->is_menu() && !menu_open()) {
        set_access_key_cues(alt_held, false);
    }
    if (w->kind == VX_WIDGET_MODAL || w->is_menu()) {
        if (restore != nullptr && (restore->can_focus() || restore->kind == VX_WIDGET_MENU_BAR)) {
            set_focus(restore, focus_visible);
        } else if (focus != nullptr && !focus->can_focus()) {
            set_focus(nullptr, false);
        }
    }
    sync_a11y_focus();
}

// ---- input --------------------------------------------------------------------

vx_widget *UiWindow::hit(vx_point p) {
    for (auto it = overlays.rbegin(); it != overlays.rend(); ++it) {
        vx_widget *o = *it;
        if (vx_widget *h = o->hit_test(p)) {
            return h;
        }
        if (o->kind == VX_WIDGET_MODAL) {
            return nullptr; // nothing under a dialog
        }
    }
    if (!root || p.y < titlebar_height()) {
        return nullptr;
    }
    return root->hit_test(p);
}

void UiWindow::handle_mouse_move(vx_point p) {
    int ch = -1;
    if (p.y < titlebar_height()) {
        for (int i = 0; i < 3; ++i) {
            if (contains(caption[i].rect, p)) {
                ch = i;
            }
        }
        if (chrome == VX_CHROME_MACOS && ch < 0) {
            // Traffic light symbols show while the pointer is over the group.
            const vx_rect group{8.0f, 0.0f, 64.0f, titlebar_height()};
            if (contains(group, p)) {
                ch = 3;
            }
        }
    }
    if (ch != caption_hover) {
        caption_hover = ch;
        damage(vx_rect{0.0f, 0.0f, width, titlebar_height()});
    }
    if (drag_mouse_move(p)) {
        return; // a widget drag
    }
    if (capture != nullptr) {
        MouseEvent e;
        e.pos = p;
        capture->on_mouse_drag(e);
        return;
    }
    vx_widget *h = hit(p);
    if (h != hover) {
        if (hover != nullptr) {
            hover->on_hover(false);
        }
        hover = h;
        if (hover != nullptr) {
            hover->on_hover(true);
        }
        hover_tooltip(h);
    }
    if (h != nullptr) {
        h->on_mouse_move(p);
    }
}

void UiWindow::handle_mouse_button(const vx_event_mouse &m) {
    MouseEvent e;
    e.pos = m.position;
    e.button = m.button;
    e.clicks = m.clicks;
    e.modifiers = m.modifiers;
    if (drag_mouse_button(m)) {
        return; // dropped (or still dragging)
    }
    if (!m.pressed) {
        if (capture != nullptr) {
            vx_widget *c = capture;
            capture = nullptr;
            c->on_mouse_up(e);
        }
        return;
    }
    focus_visible = false;
    alt_armed = false;
    set_access_key_cues(alt_held, false); // menus opened by mouse hide them
    hide_tooltip(); // a click dismisses a tooltip, as on every desktop
    if (vx_widget *top = top_overlay()) {
        if (top->hit_test(m.position) == nullptr) {
            if (top->kind != VX_WIDGET_MODAL) {
                top->close(); // a click outside dismisses a menu or popup
            }
            return;
        }
    }
    vx_widget *target = hit(m.position);
    if (target == nullptr) {
        return;
    }
    if (m.button == VX_MOUSE_RIGHT) {
        for (vx_widget *w = target; w != nullptr; w = w->parent) {
            if (w->context_menu != nullptr && w->is_enabled_in_tree()) {
                if (w->can_focus()) {
                    set_focus(w, false);
                }
                w->context_menu->open(&m.position);
                return;
            }
        }
    }
    // Focus the nearest focusable widget under the pointer.
    for (vx_widget *w = target; w != nullptr; w = w->parent) {
        if (w->can_focus()) {
            set_focus(w, false);
            break;
        }
    }
    if (focus != nullptr) {
        focus->invalidate(); // drop a keyboard focus ring
    }
    for (vx_widget *w = target; w != nullptr; w = w->parent) {
        if (!w->is_enabled_in_tree()) {
            break;
        }
        if (w->on_mouse_down(e)) {
            capture = w;
            break;
        }
    }
}

void UiWindow::handle_wheel(const vx_event_wheel &wheel) {
    vx_point p{0.0f, 0.0f};
    // The wheel goes to what is under the pointer: use the hovered widget.
    for (vx_widget *w = hover; w != nullptr; w = w->parent) {
        if (w->on_wheel(wheel, p)) {
            return;
        }
    }
}

// ---- access-key underlines --------------------------------------------------------

bool UiWindow::menu_open() const {
    return std::any_of(overlays.begin(), overlays.end(), [](const vx_widget *w) { return w->is_menu(); });
}

bool UiWindow::show_access_keys() const {
    return alt_held || keyboard_cues || vx_window_access_keys_always_underlined(window);
}

void UiWindow::set_access_key_cues(bool alt, bool cues) {
    const bool before = show_access_keys();
    alt_held = alt;
    keyboard_cues = cues;
    if (show_access_keys() == before) {
        return;
    }
    for (vx_widget *w : key_hooks) {
        if (w->kind == VX_WIDGET_MENU_BAR) {
            w->invalidate();
        }
    }
    for (vx_widget *w : overlays) {
        if (w->is_menu()) {
            w->invalidate();
        }
    }
}

// Underlines follow the keyboard: shown while Alt is held, and while a menu
// opened or driven from the keyboard stays open.
bool UiWindow::handle_key(const vx_event_key &k) {
    const bool is_alt = k.keycode == VX_KEY_LEFT_ALT || k.keycode == VX_KEY_RIGHT_ALT;
    const bool menus_before = menu_open();
    const bool handled = route_key(k);
    bool cues = keyboard_cues;
    if (handled && (menus_before || menu_open())) {
        cues = true;
    }
    if (!menu_open()) {
        cues = false;
    }
    set_access_key_cues(is_alt ? k.pressed : alt_held, cues);
    return handled;
}

bool UiWindow::route_key(const vx_event_key &k) {
    if (drag_key(k)) {
        return true; // carrying a drag, or Ctrl+Shift+D
    }
    const bool is_alt = k.keycode == VX_KEY_LEFT_ALT || k.keycode == VX_KEY_RIGHT_ALT;
    if (!k.pressed) {
        // Alt pressed and released with nothing in between: the menu bar.
        if (is_alt && alt_armed) {
            alt_armed = false;
            vx_widget *top = top_overlay();
            if (top == nullptr || top->kind != VX_WIDGET_MODAL) {
                const std::vector<vx_widget *> hooks = key_hooks;
                for (vx_widget *w : hooks) {
                    if (w->is_shown_in_tree() && w->is_enabled_in_tree() && w->on_alt_tap()) {
                        return true;
                    }
                }
            }
        }
        return false;
    }
    if (!is_alt) {
        alt_armed = false; // Alt+F, Alt+Tab...: not a tap
    } else if (!k.repeat) {
        alt_armed = (k.modifiers & (VX_MOD_SHIFT | VX_MOD_CTRL | VX_MOD_SUPER)) == 0U;
    }
    vx_widget *top = top_overlay();
    // Menus and open dropdowns take the keys first.
    if (top != nullptr && top->kind != VX_WIDGET_MODAL && top->on_key(k)) {
        return true;
    }
    if (focus != nullptr && focus->is_enabled_in_tree() && focus->on_key(k)) {
        return true;
    }
    // Then the focused widget's ancestors (Ctrl+Tab in a tab view).
    for (vx_widget *w = focus != nullptr ? focus->parent : nullptr; w != nullptr; w = w->parent) {
        if (w->is_enabled_in_tree() && w->on_ancestor_key(k)) {
            return true;
        }
    }
    const uint32_t mods = k.modifiers & (VX_MOD_SHIFT | VX_MOD_CTRL | VX_MOD_ALT | VX_MOD_SUPER);
    if (k.keycode == VX_KEY_ESCAPE && top != nullptr) {
        top->close();
        return true;
    }
    if (k.keycode == VX_KEY_ESCAPE && tooltip_shown != nullptr) {
        hide_tooltip(); // dismissable without moving focus (WCAG 1.4.13)
        return true;
    }
    if (k.keycode == VX_KEY_TAB && (mods & ~VX_MOD_SHIFT) == 0U) {
        focus_next((mods & VX_MOD_SHIFT) != 0U);
        return true;
    }
    if (k.keycode == VX_KEY_F10 && mods == VX_MOD_SHIFT) {
        for (vx_widget *w = focus; w != nullptr; w = w->parent) {
            if (w->context_menu != nullptr) {
                const vx_point at{w->frame.x + 4.0f, w->frame.y + w->frame.height};
                w->context_menu->open(&at);
                return true;
            }
        }
    }
    auto fire = [&](const std::vector<Shortcut> &list) {
        // Copy: a shortcut may add or remove shortcuts.
        const std::vector<Shortcut> copy = list;
        for (const Shortcut &s : copy) {
            if (s.key == k.keycode && s.modifiers == mods && s.fn != nullptr &&
                s.fn(static_cast<vx_ui_window *>(this), s.id, s.userdata)) {
                return true;
            }
        }
        return false;
    };
    if (top == nullptr || top->kind != VX_WIDGET_MODAL) {
        // Menu bars (F10, Alt+mnemonic) and menu item shortcuts.
        const std::vector<vx_widget *> hooks = key_hooks;
        for (vx_widget *w : hooks) {
            if (std::find(key_hooks.begin(), key_hooks.end(), w) != key_hooks.end() && w->is_enabled_in_tree() &&
                w->on_window_key(k)) {
                return true;
            }
        }
        if (fire(shortcuts) || fire(app.shortcuts)) {
            return true;
        }
    }
    return false;
}

// ---- tooltips -------------------------------------------------------------------

namespace {

constexpr uint32_t kTooltipDelayMs = 500;

void tooltip_due(vx_app *app, void *userdata) {
    (void)app;
    auto *self = static_cast<UiWindow *>(userdata);
    self->tooltip_timer = 0;
    vx_widget *tip = self->tooltip_pending;
    self->tooltip_pending = nullptr;
    if (tip != nullptr && !self->closed && self->top_overlay() == nullptr) {
        self->show_tooltip(tip);
        self->flush();
    }
}

} // namespace

vx_widget *UiWindow::tooltip_of(vx_widget *w) const {
    for (; w != nullptr; w = w->parent) {
        for (auto &c : w->children) {
            if (c->kind == VX_WIDGET_TOOLTIP && !c->text.empty()) {
                return c.get(); // disabled widgets keep theirs: it may say why
            }
        }
        if (w->overlay) {
            break; // nothing inside a menu or dialog inherits from outside it
        }
    }
    return nullptr;
}

void UiWindow::cancel_tooltip_timer() {
    if (tooltip_timer != 0) {
        vx_app_remove_timer(static_cast<vx_app *>(&app), tooltip_timer);
        tooltip_timer = 0;
    }
}

void UiWindow::hover_tooltip(vx_widget *hovered) {
    vx_widget *tip = tooltip_of(hovered);
    if (tip != nullptr && tip == tooltip_shown) {
        return; // still over the same widget
    }
    if (tooltip_shown != nullptr && (focus_visible && tooltip_of(focus) == tooltip_shown)) {
        // The keyboard's tooltip stays until focus moves or Escape.
    } else if (tooltip_shown != nullptr) {
        hide_tooltip();
    }
    if (tip == tooltip_pending) {
        return;
    }
    cancel_tooltip_timer();
    tooltip_pending = nullptr;
    if (tip == nullptr || top_overlay() != nullptr) {
        return;
    }
    // One timer, only after the pointer comes to rest on a widget that has
    // a tooltip: nothing runs while the app is idle.
    if (vx_app_add_timer(static_cast<vx_app *>(&app), kTooltipDelayMs, 0, tooltip_due, this, &tooltip_timer) ==
        VX_OK) {
        tooltip_pending = tip;
    }
}

void UiWindow::show_tooltip(vx_widget *tip) {
    cancel_tooltip_timer();
    tooltip_pending = nullptr;
    if (tooltip_shown == tip) {
        return;
    }
    if (tooltip_shown != nullptr) {
        tooltip_shown->close();
    }
    tooltip_shown = tip->open(nullptr) ? tip : nullptr;
}

void UiWindow::hide_tooltip() {
    cancel_tooltip_timer();
    tooltip_pending = nullptr;
    if (tooltip_shown != nullptr) {
        vx_widget *tip = tooltip_shown;
        tooltip_shown = nullptr;
        tip->close();
    }
}

bool UiWindow::handle_event(const vx_event &ev) {
    if (closed && ev.type != VX_EVENT_CLOSE_REQUESTED) {
        return false;
    }
    bool handled = false;
    bool input = false;
    if (input_blocked > 0) {
        switch (ev.type) {
        case VX_EVENT_MOUSE_MOVE:
        case VX_EVENT_MOUSE_BUTTON:
        case VX_EVENT_MOUSE_WHEEL:
        case VX_EVENT_KEY:
        case VX_EVENT_TEXT_INPUT:
        case VX_EVENT_IME_COMPOSITION:
            return false; // a built-in dialog owned by this window is open
        default: break;
        }
    }
    switch (ev.type) {
    case VX_EVENT_RESIZE: {
        width = static_cast<float>(ev.data.resize.width);
        height = static_cast<float>(ev.data.resize.height);
        vx_surface_desc s{};
        s.struct_size = sizeof(s);
        vx_window_get_surface(window, &s);
        vx_canvas_resize(canvas, &s);
        if (dim_pending) { // the canvas lost its pixels: nothing to dim in place
            dim_pending = false;
            damage(vx_rect{0.0f, 0.0f, width, height});
        }
        layout_chrome();
        request_layout();
        damage(vx_rect{0.0f, 0.0f, width, height});
        break;
    }
    case VX_EVENT_DPI_CHANGED: {
        scale = ev.data.dpi.scale;
        vx_surface_desc s{};
        s.struct_size = sizeof(s);
        vx_window_get_surface(window, &s);
        vx_canvas_resize(canvas, &s);
        vx_a11y_tree_set_scale(a11y_tree, scale);
        dim_pending = false;
        damage(vx_rect{0.0f, 0.0f, width, height});
        break;
    }
    case VX_EVENT_PAINT:
        paint(ev.data.paint.damage);
        return true;
    case VX_EVENT_FOCUS:
        active = ev.data.focus.focused;
        vx_a11y_tree_set_window_focused(a11y_tree, active);
        damage(vx_rect{0.0f, 0.0f, width, titlebar_height()});
        if (focus != nullptr) {
            focus->invalidate(); // caret and focus ring follow window activation
        }
        if (!active) {
            hide_tooltip();
            alt_armed = false;
            set_access_key_cues(false, keyboard_cues); // Alt+Tab: Alt up goes elsewhere
            if (vx_widget *top = top_overlay(); top != nullptr && top->kind != VX_WIDGET_MODAL) {
                top->close();
            }
            app.trim_soon();
        }
        break;
    case VX_EVENT_WINDOW_STATE:
        maximized = ev.data.state.maximized;
        layout_chrome();
        damage(vx_rect{0.0f, 0.0f, width, titlebar_height()});
        if (ev.data.state.minimized) {
            app.trim_soon();
        }
        break;
    case VX_EVENT_MOVE:
        update_a11y_window_bounds();
        break;
    case VX_EVENT_MOUSE_MOVE:
        input = true;
        handle_mouse_move(ev.data.mouse.position);
        break;
    case VX_EVENT_MOUSE_LEAVE:
        if (tooltip_pending != nullptr || (tooltip_shown != nullptr && !focus_visible)) {
            hide_tooltip();
        }
        if (hover != nullptr) {
            hover->on_hover(false);
            hover = nullptr;
        }
        if (caption_hover != -1) {
            caption_hover = -1;
            damage(vx_rect{0.0f, 0.0f, width, titlebar_height()});
        }
        break;
    case VX_EVENT_MOUSE_BUTTON:
        input = true;
        handle_mouse_button(ev.data.mouse);
        handled = true;
        break;
    case VX_EVENT_MOUSE_WHEEL:
        input = true;
        handle_wheel(ev.data.wheel);
        handled = true;
        break;
    case VX_EVENT_KEY:
        input = true;
        handled = handle_key(ev.data.key);
        break;
    case VX_EVENT_TEXT_INPUT:
        input = true;
        if (focus != nullptr && focus->is_enabled_in_tree()) {
            handled = focus->on_text(ev.data.text.utf8);
        }
        break;
    case VX_EVENT_IME_COMPOSITION:
        input = true;
        if (focus != nullptr) {
            focus->on_composition();
            handled = true;
        }
        break;
    case VX_EVENT_CLOSE_REQUESTED:
        close_requested(); // pop-outs dock first
        destroy_resources();
        return true;
    case VX_EVENT_DRAG_ENTER:
    case VX_EVENT_DRAG_OVER:
    case VX_EVENT_DRAG_LEAVE:
    case VX_EVENT_DROP:
    case VX_EVENT_DRAG_FINISHED:
        handled = handle_drag_event(ev);
        break;
    default:
        break;
    }
    if (input) {
        stats.last_input_ns = now_ns();
    }
    flush();
    return handled;
}

// ---- accessibility --------------------------------------------------------------

void UiWindow::register_node(vx_widget *w, vx_a11y_node *n) {
    if (n == nullptr) {
        return;
    }
    try {
        node_owner[vx_a11y_node_get_id(n)] = w;
    } catch (const std::bad_alloc &) {
    }
    a11y_dirty = true;
}

void UiWindow::unregister_node(vx_a11y_node *n) {
    if (n != nullptr) {
        node_owner.erase(vx_a11y_node_get_id(n));
    }
}

void UiWindow::process_a11y_actions() {
    std::vector<A11yAction> actions;
    {
        std::lock_guard<std::mutex> lock(a11y_mutex);
        actions.swap(a11y_queue);
    }
    for (const A11yAction &a : actions) {
        bool caption_hit = false;
        for (const CaptionButton &b : caption) {
            if (b.a11y != nullptr && vx_a11y_node_get_id(b.a11y) == a.target && a.action == VX_A11Y_ACTION_CLICK) {
                caption_hit = true;
                if (b.region == VX_HIT_MINIMIZE) {
                    vx_window_minimize(window);
                } else if (b.region == VX_HIT_MAXIMIZE) {
                    if (vx_window_is_maximized(window)) {
                        vx_window_restore(window);
                    } else {
                        vx_window_maximize(window);
                    }
                } else {
                    vx_window_request_close(window);
                }
            }
        }
        if (caption_hit) {
            continue;
        }
        auto it = node_owner.find(a.target);
        if (it != node_owner.end() && it->second != nullptr) {
            it->second->on_a11y_action(a);
        }
    }
    if (!actions.empty()) {
        flush();
    }
}

void UiWindow::update_a11y_window_bounds() {
    vx_irect client{};
    vx_irect frame{};
    if (a11y_tree != nullptr && vx_window_get_screen_bounds(window, &client, &frame) == VX_OK) {
        const auto to_rect = [](const vx_irect &r) {
            return vx_rect{static_cast<float>(r.x), static_cast<float>(r.y), static_cast<float>(r.width),
                           static_cast<float>(r.height)};
        };
        const vx_rect outer = to_rect(frame);
        const vx_rect inner = to_rect(client);
        vx_a11y_tree_set_window_bounds(a11y_tree, &outer, &inner);
        a11y_dirty = true;
    }
}

void UiWindow::publish_a11y() {
    if (a11y_tree != nullptr && (a11y_dirty || vx_a11y_tree_pending_count(a11y_tree) > 0)) {
        a11y_dirty = false;
        vx_a11y_tree_publish(a11y_tree);
    }
}

} // namespace vexel::ui

using vexel::ui::App;
using vexel::ui::UiWindow;

extern "C" {

vx_result vx_ui_window_create(vx_app *app, const vx_ui_window_desc *desc, vx_ui_window **out_window) {
    if (out_window != nullptr) {
        *out_window = nullptr;
    }
    if (app == nullptr || desc == nullptr || out_window == nullptr || desc->struct_size < sizeof(vx_ui_window_desc) ||
        desc->width <= 0 || desc->height <= 0) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    std::unique_ptr<vx_ui_window> w;
    try {
        w = std::make_unique<vx_ui_window>(*app);
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    vx_result r = VX_OK;
    try {
        r = w->init(*desc);
    } catch (const std::bad_alloc &) {
        r = VX_ERROR_OUT_OF_MEMORY;
    }
    if (r != VX_OK) {
        return r;
    }
    try {
        app->windows.push_back(std::move(w));
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    *out_window = app->windows.back().get();
    vexel::ui::startup_mark("vx_ui_window_create done (the app builds its widgets next)");
    return VX_OK;
}

void vx_ui_window_destroy(vx_ui_window *window) {
    if (window == nullptr) {
        return;
    }
    App &app = window->app;
    window->close_requested(); // pop-outs in it go home, its own pop-outs too
    auto it = std::find_if(app.windows.begin(), app.windows.end(),
                           [window](const std::unique_ptr<vx_ui_window> &p) { return p.get() == window; });
    if (it != app.windows.end()) {
        std::unique_ptr<vx_ui_window> owned = std::move(*it);
        app.windows.erase(it);
    }
}

vx_result vx_ui_window_show(vx_ui_window *window) { return window != nullptr ? window->show() : VX_ERROR_INVALID_ARGUMENT; }

vx_app *vx_ui_window_app(const vx_ui_window *window) {
    return window != nullptr ? static_cast<vx_app *>(&window->app) : nullptr;
}

vx_widget *vx_ui_window_root(vx_ui_window *window) { return window != nullptr ? window->root.get() : nullptr; }

vx_result vx_ui_window_set_chrome(vx_ui_window *window, uint32_t chrome) {
    return window != nullptr ? window->set_chrome(chrome) : VX_ERROR_INVALID_ARGUMENT;
}

uint32_t vx_ui_window_get_chrome(const vx_ui_window *window) {
    return window != nullptr ? window->chrome : static_cast<uint32_t>(VX_CHROME_NATIVE);
}

vx_result vx_ui_window_set_title(vx_ui_window *window, const char *title_utf8) {
    if (window == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    try {
        window->title = vexel::ui::utf8_copy(title_utf8);
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    vx_window_set_title(window->window, window->title.c_str());
    vx_a11y_node_set_label(vx_a11y_tree_root(window->a11y_tree), window->title.c_str());
    window->a11y_dirty = true;
    window->damage(vx_rect{0.0f, 0.0f, window->width, window->titlebar_height()});
    window->flush();
    return VX_OK;
}

const char *vx_ui_window_theme(const vx_ui_window *window) {
    return window != nullptr ? window->theme.name.c_str() : "";
}

vx_widget *vx_ui_window_get_focus(const vx_ui_window *window) { return window != nullptr ? window->focus : nullptr; }

vx_result vx_ui_window_focus_next(vx_ui_window *window, bool backward) {
    if (window == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    window->focus_next(backward);
    window->flush();
    return VX_OK;
}

vx_result vx_ui_window_add_shortcut(vx_ui_window *window, uint32_t key, uint32_t modifiers, vx_shortcut_fn callback,
                                    void *userdata, uint32_t *out_shortcut_id) {
    if (window == nullptr || callback == nullptr || key == VX_KEY_UNKNOWN) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    try {
        const uint32_t id = window->next_shortcut_id++;
        window->shortcuts.push_back(vexel::ui::Shortcut{id, key, modifiers, callback, userdata});
        if (out_shortcut_id != nullptr) {
            *out_shortcut_id = id;
        }
    } catch (const std::bad_alloc &) {
        return VX_ERROR_OUT_OF_MEMORY;
    }
    return VX_OK;
}

vx_result vx_ui_window_remove_shortcut(vx_ui_window *window, uint32_t shortcut_id) {
    if (window == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    auto it = std::find_if(window->shortcuts.begin(), window->shortcuts.end(),
                           [shortcut_id](const vexel::ui::Shortcut &s) { return s.id == shortcut_id; });
    if (it == window->shortcuts.end()) {
        return VX_ERROR_NOT_FOUND;
    }
    window->shortcuts.erase(it);
    return VX_OK;
}

bool vx_ui_window_dispatch_event(vx_ui_window *window, const vx_event *event) {
    if (window == nullptr || event == nullptr) {
        return false;
    }
    vx_event ev = *event;
    ev.window = window->window;
    return window->handle_event(ev);
}

vx_result vx_ui_window_update(vx_ui_window *window) {
    if (window == nullptr) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    if (window->closed) {
        return VX_ERROR_INVALID_STATE;
    }
    window->process_a11y_actions();
    if (window->layout_dirty) {
        window->layout_now();
    }
    // Damage already handed to the OS is painted now too (the OS paint that
    // follows later finds nothing new to draw and repeats it cheaply).
    window->pending_damage = vexel::ui::unite(window->pending_damage, window->flushed_damage);
    if (!vexel::ui::empty(window->pending_damage) || window->dim_pending) {
        window->paint(vx_irect{0, 0, 0, 0}); // paints the pending damage
    }
    window->publish_a11y();
    return VX_OK;
}

vx_result vx_ui_window_get_frame_stats(const vx_ui_window *window, vx_ui_frame_stats *out_stats) {
    if (window == nullptr || out_stats == nullptr || out_stats->struct_size < sizeof(vx_ui_frame_stats)) {
        return VX_ERROR_INVALID_ARGUMENT;
    }
    *out_stats = window->stats;
    out_stats->struct_size = sizeof(vx_ui_frame_stats);
    return VX_OK;
}

void vx_ui_window_reset_frame_stats(vx_ui_window *window) {
    if (window != nullptr) {
        window->stats.worst_frame_ms = 0.0;
    }
}

vx_window *vx_ui_window_native(const vx_ui_window *window) { return window != nullptr ? window->window : nullptr; }

vx_canvas *vx_ui_window_canvas(const vx_ui_window *window) { return window != nullptr ? window->canvas : nullptr; }

vx_a11y_tree *vx_ui_window_a11y_tree(const vx_ui_window *window) {
    return window != nullptr ? window->a11y_tree : nullptr;
}

} // extern "C"
